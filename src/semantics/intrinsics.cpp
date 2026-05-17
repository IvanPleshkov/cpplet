#include "semantics/intrinsics.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cmath>
#include <cstddef>
#include <limits>
#include <string_view>

namespace semantics {

namespace {

// Build a BoolLit node carrying the source location of `src`. Used as
// the return value of compile-time predicates so diagnostics that name
// the folded position still point at the original spelling.
NodePtr make_bool_lit(bool value, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BoolLit;
    n->keyword_id = value ? KeywordId::True : KeywordId::False;
    n->int_value = value ? 1 : 0;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// Peel through reference / pointer / qualified / array wrappers and
// return the underlying "leaf" type node. Used by every type-predicate
// intrinsic that's wrapper-transparent (most aren't — `is_class<T*>`
// is false, `is_class<T&>` is false — so callers decide whether to
// peel).
const Node* unwrap_type(const Node* t) {
    while (t) {
        switch (t->kind) {
            case NodeKind::QualifiedType:
                if (t->children.empty()) return t;
                t = t->children[0].get();
                continue;
            default:
                return t;
        }
    }
    return t;
}

// Resolve a type-shape NameRef / QualifiedName to its Declaration via
// the cached `resolved_decl` (set by `mark_dependent_names`) or by
// re-running ordinary lookup from `from_scope`. Returns null when the
// node isn't a name-shape or the lookup misses / ambiguates.
const Declaration* resolve_type_name(const Node& name,
                                      SymbolTable& st,
                                      Scope* from_scope) {
    if (name.resolved_decl) return name.resolved_decl;
    if (name.is_dependent) return nullptr;

    std::vector<std::string_view> path;
    if (name.kind == NodeKind::NameRef) {
        path.push_back(name.text);
    } else if (name.kind == NodeKind::QualifiedName) {
        for (const auto& c : name.children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = from_scope;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    if (res.candidates.size() != 1) return nullptr;
    return res.candidates.front();
}

// Look at the AST shape behind a NameRef / QualifiedName to classify
// the type as class / struct / union / enum. Returns `None` when the
// resolution misses, the decl isn't a record kind, or the argument
// shape is something unrecognised (BuiltinType, PointerType, etc).
struct ClassFlavour {
    enum Kind { None, ClassOrStruct, Union, Enum };
    Kind kind = None;
    bool scoped_enum = false;     // `enum class` / `enum struct`
    bool is_final = false;         // for `__is_final`
    const Node* class_body = nullptr;  // ClassBody AST node, for member walks
};

ClassFlavour classify(const Node& arg_type,
                       SymbolTable& st,
                       Scope* from_scope) {
    ClassFlavour cf;
    const Node* t = unwrap_type(&arg_type);
    if (!t) return cf;

    // Non-name shapes that are not class/union/enum: array, pointer,
    // reference, builtin, function — all classify as "None".
    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return cf;
    }

    const Node* lookup_target = t;
    // For `Foo<int>` template-ids, classify by the primary template's
    // declaration. The template ID's first child is the template name.
    if (t->kind == NodeKind::TemplateId
        && !t->children.empty()
        && t->children[0]) {
        lookup_target = t->children[0].get();
    }

    const Declaration* d = resolve_type_name(*lookup_target, st, from_scope);
    if (!d) return cf;
    if (d->kind != DeclKind::Type) return cf;
    if (!d->ast_node) return cf;

    const Node& decl_ast = *d->ast_node;
    if (decl_ast.kind == NodeKind::ClassDecl) {
        if (decl_ast.keyword_id == KeywordId::Union) {
            cf.kind = ClassFlavour::Union;
        } else {
            cf.kind = ClassFlavour::ClassOrStruct;
        }
        for (const auto& c : decl_ast.children) {
            if (!c) continue;
            if (c->kind == NodeKind::ClassBody) {
                cf.class_body = c.get();
                break;
            }
        }
        cf.is_final = decl_ast.is_final;
    } else if (decl_ast.kind == NodeKind::EnumDecl) {
        cf.kind = ClassFlavour::Enum;
        cf.scoped_enum = (decl_ast.keyword_id == KeywordId::Class
                          || decl_ast.keyword_id == KeywordId::Struct);
    }
    return cf;
}

// True when the class body declares any pure-virtual member function
// (`virtual void f() = 0;`). The parser captures `= 0` on FuncDecl
// via `Node::is_pure_virtual`. We inspect the FuncDecl directly,
// peeling a wrapping DeclModifierList if present.
bool has_pure_virtual_member(const Node& class_body) {
    for (const auto& c : class_body.children) {
        if (!c) continue;
        const Node* probe = c.get();
        if (probe->kind == NodeKind::DeclModifierList
            && !probe->children.empty()) {
            probe = probe->children.back().get();
            if (!probe) continue;
        }
        if (probe->kind == NodeKind::FuncDecl && probe->is_pure_virtual) {
            return true;
        }
    }
    return false;
}

// True when the class body contains any `virtual`-marked member
// function, declaration, or destructor. Walks the immediate children
// of the ClassBody — `virtual` is a member-level modifier in cpplet
// (stored on the wrapping DeclModifierList).
bool has_virtual_member(const Node& class_body) {
    for (const auto& c : class_body.children) {
        if (!c) continue;
        if (c->kind != NodeKind::DeclModifierList) continue;
        for (const auto& m : c->children) {
            if (m && m->kind == NodeKind::TokenKw
                && m->keyword_id == KeywordId::Virtual) {
                return true;
            }
        }
    }
    return false;
}

// True when the class body declares a virtual destructor. Looks for
// DeclModifierList wrapping a DtorDecl / DtorDef and containing the
// `virtual` keyword.
bool has_virtual_destructor(const Node& class_body) {
    for (const auto& c : class_body.children) {
        if (!c) continue;
        if (c->kind != NodeKind::DeclModifierList) continue;
        bool is_virtual = false;
        const Node* inner = nullptr;
        for (const auto& m : c->children) {
            if (!m) continue;
            if (m->kind == NodeKind::TokenKw
                && m->keyword_id == KeywordId::Virtual) {
                is_virtual = true;
            } else if (m->kind != NodeKind::TokenKw) {
                inner = m.get();
            }
        }
        if (!is_virtual || !inner) continue;
        if (inner->kind == NodeKind::DtorDecl
            || inner->kind == NodeKind::DtorDef) {
            return true;
        }
    }
    return false;
}

// Conservatively true: the class body declares no user-written
// non-trivial constructors. Used to give a reasonable answer for the
// "trivially-X" trait family without fully modelling triviality. cpplet
// doesn't yet track user-ctor specifics; this returns the answer for
// the common case (POD-like aggregates) and `false` once user-written
// ctors / dtors appear.
bool looks_trivial(const Node& class_body) {
    for (const auto& c : class_body.children) {
        if (!c) continue;
        const Node* probe = c.get();
        if (probe->kind == NodeKind::DeclModifierList
            && !probe->children.empty()) {
            probe = probe->children.back().get();
        }
        if (!probe) continue;
        if (probe->kind == NodeKind::CtorDef
            || probe->kind == NodeKind::CtorDecl) {
            return false;
        }
        if (probe->kind == NodeKind::DtorDef
            || probe->kind == NodeKind::DtorDecl) {
            return false;
        }
    }
    return true;
}

// Count own non-static data-member declarations in the class body.
// Used by `__is_empty` to decide "no own data".
std::size_t count_own_fields(const Node& class_body) {
    std::size_t n = 0;
    for (const auto& c : class_body.children) {
        if (!c) continue;
        const Node* probe = c.get();
        if (probe->kind == NodeKind::DeclModifierList
            && !probe->children.empty()) {
            probe = probe->children.back().get();
        }
        if (!probe) continue;
        if (probe->kind == NodeKind::VarDecl
            || probe->kind == NodeKind::BitFieldDecl
            || probe->kind == NodeKind::FieldDecl) {
            ++n;
        }
    }
    return n;
}

// Build an IntegerLit node carrying `value` with source location of
// `src`. Used by source-location intrinsics (`__builtin_LINE`).
NodePtr make_int_lit(std::int64_t value, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IntegerLit;
    n->int_value = value;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// Build a FloatLit node carrying `value`. The IEEE 754 specials
// (infinity, NaN) survive the round-trip through `double` and the
// IR's `FloatConst`-with-`float_value` carrier — runtime arithmetic
// on them behaves per the host's float semantics. Used by the
// `__builtin_huge_val* / __builtin_inf* / __builtin_nan*` family
// of FP-special intrinsics that `<limits>` / `<cmath>` consume.
NodePtr make_float_lit(double value, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::FloatLit;
    n->float_value = value;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// Walk a class Declaration's own non-static data members in
// declaration order. Looks at the `ClassDecl`'s `ClassBody`
// children and pairs each `VarDecl` with its Declaration via the
// class's `introduced_scope` ordinary lookup. Skipping static
// members is deferred — the scope-builder doesn't yet hoist the
// `static` modifier onto the Declaration record, so every
// `VarDecl` in the body is counted as non-static for now (the
// common-case behaviour; tighten when modifier flags back-fill).
//
// Used by `nonstatic_data_members_count` / `nonstatic_data_member_at`
// metafunctions in the C1-Tier-4 fold path.
std::vector<const Declaration*> own_data_members(
    const Declaration* cls, const SymbolTable& /*st*/) {
    std::vector<const Declaration*> out;
    if (!cls || cls->kind != DeclKind::Type) return out;
    if (!cls->ast_node) return out;
    if (cls->ast_node->kind != NodeKind::ClassDecl) return out;
    // Locate the ClassBody — usually the last child, but a
    // `BaseSpec` may sit between the name and the body.
    const Node* body = nullptr;
    for (const auto& c : cls->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) {
            body = c.get();
            break;
        }
    }
    if (!body || !cls->introduced_scope) return out;
    for (const auto& m : body->children) {
        if (!m) continue;
        if (m->kind != NodeKind::VarDecl
            && m->kind != NodeKind::BitFieldDecl
            && m->kind != NodeKind::FieldDecl) continue;
        // Field name is at `children[1]` (Type / Name / [Init]).
        if (m->children.size() < 2) continue;
        const Node& name_n = *m->children[1];
        if (name_n.kind != NodeKind::NameRef) continue;
        const auto* hit = cls->introduced_scope->find_direct(name_n.text);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d && d->kind == DeclKind::Variable
                && d->ast_node == m.get()) {
                out.push_back(d);
                break;
            }
        }
    }
    return out;
}

// Synthesise a `ReflectionExpr` AST node that reflects the
// Declaration `d`. The operand subtree is a fresh NameRef with
// `resolved_decl` pinned to `d` (the simplest shape — the
// metafunction folder later reads `ReflectionExpr.resolved_decl`,
// which we set directly). `src` carries the source location of
// the call we're replacing so diagnostics keep tracking the
// user-written site.
NodePtr make_reflection_of(const Declaration* d, const Node& src) {
    auto rx = std::make_unique<Node>();
    rx->kind = NodeKind::ReflectionExpr;
    rx->start_loc = src.start_loc;
    rx->end_loc = src.end_loc;
    rx->resolved_decl = d;
    // Synth operand: a NameRef whose text matches the declaration's
    // name. Mostly cosmetic — downstream folds read `resolved_decl`
    // off `rx`, not the operand. Empty name when `d` is null
    // (sentinel returned when an indexed lookup overflows).
    auto op = std::make_unique<Node>();
    op->kind = NodeKind::NameRef;
    op->start_loc = src.start_loc;
    op->end_loc = src.end_loc;
    op->text = d ? d->name : std::string_view{};
    op->resolved_decl = d;
    rx->children.push_back(std::move(op));
    return rx;
}

}  // namespace

NodePtr try_fold_intrinsic_call(const Node& call,
                                  SymbolTable& st,
                                  std::string_view file_name,
                                  std::string_view enclosing_function_name) {
    if (call.kind != NodeKind::CallExpr || call.children.size() < 2) {
        return nullptr;
    }
    const Node& callee = *call.children[0];
    const Node& args = *call.children[1];

    // C1 reflection metafunctions — `std::meta::<fn>(info)` shape.
    // Callee is a QualifiedName(std, meta, fn); arg[0] is expected
    // to be a `ReflectionExpr` whose `resolved_decl` was pinned by
    // `fold_reflection_operator`. We fold the call at AST time so
    // the metafunction's `consteval` body never runs.
    // Helper: detect a `std::meta::<fn>` qualified callee. Returns
    // the metafunction's local name on success (empty otherwise).
    // Accepts the bare NameRef shape too — `using namespace
    // std::meta;` flattens the callee to an unqualified name and
    // ordinary lookup resolves it; we only need to recognise the
    // known metafunction names to fold.
    auto match_std_meta = [&](const Node& cn) -> std::string_view {
        if (cn.kind == NodeKind::NameRef) {
            const std::string_view name = cn.text;
            // Allow-list. Keeps the matcher tight — random user
            // functions named `extract` etc. don't accidentally
            // fold. The list mirrors the metafunctions cpplet
            // currently folds; extend together with new tiers.
            if (name == "identifier_of" || name == "has_identifier"
                || name == "display_string_of"
                || name == "type_of" || name == "parent_of"
                || name == "is_type" || name == "is_variable"
                || name == "is_function" || name == "is_namespace"
                || name == "is_enumerator" || name == "is_template"
                || name == "is_template_specialization"
                || name == "is_specialization"
                || name == "is_class" || name == "is_union"
                || name == "is_type_alias" || name == "is_alias"
                || name == "is_concept" || name == "is_explicit"
                || name == "is_noexcept"
                || name == "is_virtual" || name == "is_pure_virtual"
                || name == "is_static_member" || name == "is_mutable_member"
                || name == "is_public" || name == "is_private"
                || name == "is_protected"
                || name == "is_constructor" || name == "is_destructor"
                || name == "is_const" || name == "is_volatile"
                || name == "is_consteval" || name == "is_constexpr"
                || name == "is_constinit" || name == "is_inline"
                || name == "is_final"
                || name == "nonstatic_data_members_count"
                || name == "nonstatic_data_member_at"
                || name == "bases_count" || name == "base_at"
                || name == "reflect_constant" || name == "extract"
                || name == "template_of"
                || name == "has_template_arguments") {
                return name;
            }
            return {};
        }
        if (cn.kind != NodeKind::QualifiedName) return {};
        if (cn.children.size() != 3) return {};
        if (cn.children[0]->kind != NodeKind::NameRef
            || cn.children[0]->text != "std") return {};
        if (cn.children[1]->kind != NodeKind::NameRef
            || cn.children[1]->text != "meta") return {};
        if (cn.children[2]->kind != NodeKind::NameRef) return {};
        return cn.children[2]->text;
    };

    // Tier 11 — `std::meta::extract<T>(info)` is a TemplateId
    // callee, not a plain QualifiedName. The head of the
    // TemplateId is the metafunction's qualified name; the
    // template arg holds the target type T. cpplet's info is
    // aliased to `int`, so for the MVP `extract` is a no-op on
    // the argument's IntegerLit (the int IS the recovered
    // value). Later tiers will narrow / cast as needed.
    if (callee.kind == NodeKind::TemplateId
        && callee.children.size() >= 1) {
        const Node& head = *callee.children[0];
        const std::string_view fn = match_std_meta(head);
        if (fn == "extract"
            && args.kind == NodeKind::ArgList
            && !args.children.empty()
            && args.children[0]) {
            const Node& a0 = *args.children[0];
            if (a0.kind == NodeKind::IntegerLit
                || a0.kind == NodeKind::BoolLit
                || a0.kind == NodeKind::FloatLit
                || a0.kind == NodeKind::CharLit
                || a0.kind == NodeKind::StringLit) {
                return deep_copy(a0);
            }
        }
    }

    {
        const std::string_view fn_check = match_std_meta(callee);
        if (!fn_check.empty()
            && args.kind == NodeKind::ArgList
            && !args.children.empty()) {
        const std::string_view fn = fn_check;
        const Node& arg = *args.children[0];

        // Tier 11 — `reflect_constant(<literal>)` returns the
        // literal unchanged. cpplet's `info` is an alias for
        // `int`, so the literal IS its own reflection payload;
        // any user code that later runs `extract<T>` recovers
        // the same value. Supports the constant literal kinds
        // the constexpr machinery already folds elsewhere.
        if (fn == "reflect_constant") {
            if (arg.kind == NodeKind::IntegerLit
                || arg.kind == NodeKind::BoolLit
                || arg.kind == NodeKind::FloatLit
                || arg.kind == NodeKind::CharLit
                || arg.kind == NodeKind::StringLit) {
                return deep_copy(arg);
            }
        }

        if (arg.kind == NodeKind::ReflectionExpr) {
            const Declaration* d = arg.resolved_decl;

            // Tier 3 — names.
            if (fn == "identifier_of") {
                auto n = std::make_unique<Node>();
                n->kind = NodeKind::StringLit;
                n->start_loc = call.start_loc;
                n->end_loc = call.end_loc;
                n->text = d ? st.intern(d->name) : std::string_view{};
                return n;
            }
            if (fn == "has_identifier") {
                return make_bool_lit(d != nullptr, call);
            }
            if (fn == "display_string_of") {
                auto n = std::make_unique<Node>();
                n->kind = NodeKind::StringLit;
                n->start_loc = call.start_loc;
                n->end_loc = call.end_loc;
                // display form mirrors identifier for the Tier 3
                // MVP — refinement (qualifiers, namespaces) lands
                // alongside Tier 5 predicates.
                n->text = d ? st.intern(d->name) : std::string_view{};
                return n;
            }

            // Tier 12 — template_of / has_template_arguments.
            // `^^X` whose operand is a `TemplateId(NameRef Tmpl,
            // ArgList<...>)` carries the "Tmpl with explicit args"
            // shape on the operand subtree. We inspect that subtree
            // (resolved_decl already points at the primary template
            // Declaration in either case — Tmpl<args> or bare Tmpl).
            const Node* op_subtree = arg.children.empty()
                ? nullptr : arg.children[0].get();
            const bool operand_is_templateid =
                op_subtree && op_subtree->kind == NodeKind::TemplateId;
            if (fn == "has_template_arguments") {
                return make_bool_lit(operand_is_templateid, call);
            }
            if (fn == "template_of") {
                // Build `^^Tmpl` — same Declaration, but operand
                // collapsed to the bare NameRef of the primary
                // template. For inputs that aren't already
                // TemplateId-shaped, return the reflection
                // unchanged (the entity IS the template, e.g.
                // `template_of(^^Box)` → `^^Box`).
                if (operand_is_templateid
                    && !op_subtree->children.empty()
                    && op_subtree->children[0]->kind == NodeKind::NameRef) {
                    return make_reflection_of(d, call);
                }
                return make_reflection_of(d, call);
            }

            // Tier 4 — member iteration (indexed-access subset).
            // Full `nonstatic_data_members_of` returning an
            // `initializer_list<info>` defers until cpplet has a
            // runtime info-id registry + constexpr-aware iteration;
            // for now we expose two indexed accessors that fold at
            // AST time when both args are literal:
            //   `nonstatic_data_members_count(^^Foo)` → IntegerLit N
            //   `nonstatic_data_member_at(^^Foo, K)` → ReflectionExpr
            // The `at` form returns a synthetic ReflectionExpr so
            // every downstream metafunction (`identifier_of`,
            // `is_variable`, …) keeps folding through the same
            // recognised shape.
            if (fn == "nonstatic_data_members_count") {
                auto members = own_data_members(d, st);
                return make_int_lit(
                    static_cast<std::int64_t>(members.size()), call);
            }
            if (fn == "nonstatic_data_member_at"
                && args.children.size() >= 2
                && args.children[1]
                && args.children[1]->kind == NodeKind::IntegerLit) {
                auto members = own_data_members(d, st);
                const std::int64_t idx = args.children[1]->int_value;
                if (idx >= 0
                    && idx < static_cast<std::int64_t>(members.size())) {
                    return make_reflection_of(
                        members[static_cast<std::size_t>(idx)], call);
                }
                // Out-of-range — fall through to a sentinel "null"
                // reflection so the caller can detect the miss.
                return make_reflection_of(nullptr, call);
            }
            if (fn == "bases_count") {
                std::size_t n =
                    (d && d->kind == DeclKind::Type) ? d->bases.size() : 0;
                return make_int_lit(static_cast<std::int64_t>(n), call);
            }
            if (fn == "base_at"
                && args.children.size() >= 2
                && args.children[1]
                && args.children[1]->kind == NodeKind::IntegerLit) {
                const std::int64_t idx = args.children[1]->int_value;
                const Declaration* picked = nullptr;
                if (d && d->kind == DeclKind::Type
                    && idx >= 0
                    && idx < static_cast<std::int64_t>(d->bases.size())) {
                    picked = d->bases[static_cast<std::size_t>(idx)];
                }
                return make_reflection_of(picked, call);
            }

            // Tier 5 — entity classification predicates.
            // `^^int` and `^^::` carry no Declaration; we infer
            // classification from the operand subtree where
            // possible (builtins → is_type=true).
            const Node* operand = arg.children.empty()
                ? nullptr : arg.children[0].get();
            const bool is_builtin_type =
                operand && operand->kind == NodeKind::BuiltinType;
            const bool is_global_ns =
                operand && operand->kind == NodeKind::NameRef
                && operand->text == "::";

            if (fn == "is_type") {
                bool yes = is_builtin_type
                    || (d && d->kind == DeclKind::Type)
                    || (d && d->kind == DeclKind::TypeAlias);
                return make_bool_lit(yes, call);
            }
            if (fn == "is_variable") {
                return make_bool_lit(
                    d && d->kind == DeclKind::Variable, call);
            }
            if (fn == "is_function") {
                return make_bool_lit(
                    d && d->kind == DeclKind::Function, call);
            }
            if (fn == "is_namespace") {
                return make_bool_lit(
                    is_global_ns
                    || (d && d->kind == DeclKind::Namespace), call);
            }
            if (fn == "is_enumerator") {
                return make_bool_lit(
                    d && d->kind == DeclKind::Enumerator, call);
            }
            if (fn == "is_template") {
                return make_bool_lit(d && d->is_template, call);
            }
            if (fn == "is_template_specialization"
                || fn == "is_specialization") {
                return make_bool_lit(d && d->is_specialization, call);
            }
            if (fn == "is_class") {
                // True for class / struct ClassDecls (not unions).
                bool yes = false;
                if (d && d->kind == DeclKind::Type && d->ast_node
                    && d->ast_node->kind == NodeKind::ClassDecl) {
                    const KeywordId k = d->ast_node->keyword_id;
                    yes = (k == KeywordId::Class
                            || k == KeywordId::Struct);
                }
                return make_bool_lit(yes, call);
            }
            if (fn == "is_union") {
                bool yes = false;
                if (d && d->kind == DeclKind::Type && d->ast_node
                    && d->ast_node->kind == NodeKind::ClassDecl) {
                    yes = (d->ast_node->keyword_id == KeywordId::Union);
                }
                return make_bool_lit(yes, call);
            }
            if (fn == "is_type_alias" || fn == "is_alias") {
                return make_bool_lit(
                    d && d->kind == DeclKind::TypeAlias, call);
            }
            if (fn == "is_concept") {
                return make_bool_lit(
                    d && d->kind == DeclKind::Concept, call);
            }
            if (fn == "is_explicit") {
                return make_bool_lit(d && d->is_explicit, call);
            }
            if (fn == "is_noexcept") {
                return make_bool_lit(d && d->is_noexcept, call);
            }
            // Tier 5 modifier predicates — scope-builder hoists
            // `DeclModifierList` siblings + class-body access
            // markers onto `Declaration` (see declaration.h's
            // `is_virtual`, `is_static_member`, `access`, etc.).
            if (fn == "is_virtual") {
                return make_bool_lit(d && d->is_virtual, call);
            }
            if (fn == "is_pure_virtual") {
                return make_bool_lit(d && d->is_pure_virtual, call);
            }
            if (fn == "is_static_member") {
                return make_bool_lit(d && d->is_static_member, call);
            }
            if (fn == "is_mutable_member") {
                return make_bool_lit(d && d->is_mutable_member, call);
            }
            if (fn == "is_inline") {
                return make_bool_lit(d && d->is_inline, call);
            }
            if (fn == "is_constexpr") {
                return make_bool_lit(d && d->is_constexpr, call);
            }
            if (fn == "is_consteval") {
                return make_bool_lit(d && d->is_consteval, call);
            }
            if (fn == "is_constinit") {
                return make_bool_lit(d && d->is_constinit, call);
            }
            if (fn == "is_const") {
                // Per [meta]: `is_const(^^member-fn)` is true for a
                // cv-`const`-qualified member function. cpplet
                // doesn't yet model `const`-qualified variables /
                // types via Declaration, so other targets return
                // conservative `false`.
                return make_bool_lit(d && d->is_const_method, call);
            }
            if (fn == "is_final") {
                return make_bool_lit(d && d->is_final_member, call);
            }
            if (fn == "is_public") {
                return make_bool_lit(
                    d && d->access == Declaration::Access::Public, call);
            }
            if (fn == "is_private") {
                return make_bool_lit(
                    d && d->access == Declaration::Access::Private, call);
            }
            if (fn == "is_protected") {
                return make_bool_lit(
                    d && d->access == Declaration::Access::Protected, call);
            }
            // The remaining modifier predicates aren't yet modelled
            // — cpplet has no separate Ctor/Dtor `DeclKind` (both
            // ride as Function with a synthetic name), no `volatile`
            // method qualifier, and no override flag. Conservative
            // `false` until those land.
            if (fn == "is_constructor" || fn == "is_destructor"
                || fn == "is_volatile") {
                return make_bool_lit(false, call);
            }
            // Anything else (Tier 4 list returns, value reflections,
            // accessibility queries) is left untouched here and
            // surfaces later as a real call — which currently fails
            // to lower until the corresponding tier lands.
        }
        }
    }

    if (callee.kind != NodeKind::NameRef) return nullptr;
    const std::string_view name = callee.text;
    if (name.size() < 4 || name.substr(0, 2) != "__") return nullptr;

    // `__builtin_addressof(x)` — bypass any user-defined `operator&`.
    // We rewrite the call to `UnaryOp(AddrOf, deep_copy(x))`; the
    // regular lowering path then emits an IR address-of. cpplet's
    // `&`-operator lowering currently doesn't dispatch through
    // overload resolution anyway, but rewriting to the bare unary
    // future-proofs us against a user-overloaded `operator&` once
    // we wire that path.
    if (name == "__builtin_addressof" && !args.children.empty()
        && args.children[0]) {
        auto u = std::make_unique<Node>();
        u->kind = NodeKind::UnaryOp;
        u->punct_id = PunctuatorId::Amp;
        u->start_loc = call.start_loc;
        u->end_loc = call.end_loc;
        u->children.push_back(deep_copy(*args.children[0]));
        return u;
    }
    // `__builtin_unreachable()` — UB if reached. v1 lowers to an
    // empty Block; later we can wire a terminate-style call.
    if (name == "__builtin_unreachable") {
        auto b = std::make_unique<Node>();
        b->kind = NodeKind::Block;
        b->start_loc = call.start_loc;
        b->end_loc = call.end_loc;
        return b;
    }
    // Source-location intrinsics fire even on empty arg lists.
    if (name == "__builtin_LINE") {
        return make_int_lit(
            static_cast<std::int64_t>(call.start_loc.line), call);
    }
    // IEEE 754 special-value intrinsics used by `<limits>` / `<cmath>`.
    // The host's `double` representation carries Inf / NaN through to
    // IR `FloatConst`, and runtime arithmetic on them obeys the
    // standard's rules. The `_f` / `_l` (`float` / `long double`)
    // variants share the same value because cpplet treats every
    // FP literal as a `double` until the IR types narrow.
    if (name == "__builtin_huge_val"
        || name == "__builtin_huge_valf"
        || name == "__builtin_huge_vall"
        || name == "__builtin_inf"
        || name == "__builtin_inff"
        || name == "__builtin_infl") {
        return make_float_lit(
            std::numeric_limits<double>::infinity(), call);
    }
    if (name == "__builtin_nan"
        || name == "__builtin_nanf"
        || name == "__builtin_nanl") {
        return make_float_lit(
            std::numeric_limits<double>::quiet_NaN(), call);
    }
    if (name == "__builtin_nans"
        || name == "__builtin_nansf"
        || name == "__builtin_nansl") {
        return make_float_lit(
            std::numeric_limits<double>::signaling_NaN(), call);
    }
    // __builtin_FILE / __builtin_FUNCTION fold to interned StringLit
    // text — SymbolTable's pool keeps the storage alive for the
    // AST's lifetime, which is exactly what consumers (StringLit's
    // `text` view, lowering's StringConst payload) need.
    if (name == "__builtin_FILE") {
        auto n = std::make_unique<Node>();
        n->kind = NodeKind::StringLit;
        n->start_loc = call.start_loc;
        n->end_loc = call.end_loc;
        n->text = st.intern(file_name);
        return n;
    }
    if (name == "__builtin_FUNCTION") {
        auto n = std::make_unique<Node>();
        n->kind = NodeKind::StringLit;
        n->start_loc = call.start_loc;
        n->end_loc = call.end_loc;
        n->text = st.intern(enclosing_function_name);
        return n;
    }

    // First-arg fast path. Every type-predicate intrinsic implemented
    // here takes a single type argument; we resolve scope via the
    // CallExpr's enclosing scope, captured at fold-time by the caller.
    Scope* scope = st.scope_for(&call);
    // Walk up the AST? We don't have parent pointers. The caller's
    // `fold_intrinsics` traversal threads `current_scope` down; here
    // we accept what `scope_for(&call)` returns (often null for
    // non-scope-introducing nodes), and the per-arg `resolved_decl`
    // bound by `mark_dependent_names` plugs the gap.
    (void)scope;

    if (args.kind != NodeKind::ArgList || args.children.empty()) {
        return nullptr;
    }
    // Bail on any dependent argument — the intrinsic will be re-tried
    // post-substitution.
    for (const auto& a : args.children) {
        if (a && a->is_dependent) return nullptr;
    }

    auto classify_arg0 = [&] {
        return classify(*args.children[0], st, nullptr);
    };

    // Type-classification predicates ([meta.unary.cat] / [meta.unary.prop]).
    if (name == "__is_class") {
        return make_bool_lit(
            classify_arg0().kind == ClassFlavour::ClassOrStruct, call);
    }
    if (name == "__is_union") {
        return make_bool_lit(
            classify_arg0().kind == ClassFlavour::Union, call);
    }
    if (name == "__is_enum") {
        return make_bool_lit(
            classify_arg0().kind == ClassFlavour::Enum, call);
    }
    if (name == "__is_scoped_enum") {
        ClassFlavour cf = classify_arg0();
        return make_bool_lit(
            cf.kind == ClassFlavour::Enum && cf.scoped_enum, call);
    }
    if (name == "__is_final") {
        return make_bool_lit(classify_arg0().is_final, call);
    }
    if (name == "__is_polymorphic") {
        ClassFlavour cf = classify_arg0();
        if (cf.kind != ClassFlavour::ClassOrStruct
            && cf.kind != ClassFlavour::Union) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(false, call);
        return make_bool_lit(has_virtual_member(*cf.class_body), call);
    }
    if (name == "__is_abstract") {
        ClassFlavour cf = classify_arg0();
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(false, call);
        return make_bool_lit(has_pure_virtual_member(*cf.class_body), call);
    }
    if (name == "__is_empty") {
        ClassFlavour cf = classify_arg0();
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(true, call);
        const bool no_fields = count_own_fields(*cf.class_body) == 0;
        const bool no_virtual = !has_virtual_member(*cf.class_body);
        return make_bool_lit(no_fields && no_virtual, call);
    }
    if (name == "__is_aggregate") {
        ClassFlavour cf = classify_arg0();
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(true, call);
        // Aggregate: no user-declared ctor + no virtual functions.
        // (`final` / base-class rules deferred.)
        return make_bool_lit(
            looks_trivial(*cf.class_body)
            && !has_virtual_member(*cf.class_body),
            call);
    }
    if (name == "__is_trivial"
        || name == "__is_trivially_copyable"
        || name == "__is_trivially_destructible"
        || name == "__is_standard_layout") {
        // v1 conservative: trivially-X holds for classes without
        // user-declared ctors / dtors. Built-in types are trivially
        // X by definition, so we report true for them too.
        ClassFlavour cf = classify_arg0();
        if (cf.kind == ClassFlavour::None) {
            // Builtin / pointer / reference / array / enum: all are
            // trivially-X for the purposes most type-traits care
            // about.
            return make_bool_lit(true, call);
        }
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(true, call);
        return make_bool_lit(looks_trivial(*cf.class_body), call);
    }
    if (name == "__has_virtual_destructor") {
        ClassFlavour cf = classify_arg0();
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(false, call);
        return make_bool_lit(has_virtual_destructor(*cf.class_body), call);
    }
    if (name == "__is_base_of" && args.children.size() >= 2) {
        // [meta.rel] `__is_base_of(B, D)` — public/private agnostic
        // here since we don't model access specifiers.
        const Node* b = unwrap_type(args.children[0].get());
        const Node* d = unwrap_type(args.children[1].get());
        if (!b || !d) return make_bool_lit(false, call);
        const Declaration* bd = resolve_type_name(*b, st, nullptr);
        const Declaration* dd = resolve_type_name(*d, st, nullptr);
        if (!bd || !dd) return make_bool_lit(false, call);
        if (bd == dd) return make_bool_lit(true, call);
        return make_bool_lit(is_derived_from(dd, bd), call);
    }
    // Constructibility / assignability ([meta.unary.prop]) use the
    // SFINAE-style probe in overload.cpp: walk the candidate ctor /
    // operator= set, rank each via `conversion_rank`, and report
    // `true` iff at least one ranks compatibly with the arg pack.
    // `_trivially_*` and `_nothrow_*` variants narrow the candidate
    // set further. Probe runs without scope context here (the
    // intrinsic's args carry their own `resolved_decl` from
    // `mark_dependent_names`, which the probe consults via
    // `probe_resolve_class_decl`).
    if (name == "__is_constructible"
        || name == "__is_trivially_constructible"
        || name == "__is_nothrow_constructible") {
        const bool trivial = (name == "__is_trivially_constructible");
        const bool nothrow = (name == "__is_nothrow_constructible");
        if (args.children.empty()) return make_bool_lit(false, call);
        std::vector<const Node*> ctor_args;
        for (std::size_t k = 1; k < args.children.size(); ++k) {
            if (args.children[k]) ctor_args.push_back(args.children[k].get());
        }
        return make_bool_lit(
            can_construct_type(*args.children[0], ctor_args, st,
                                nullptr, trivial, nothrow),
            call);
    }
    if (name == "__is_assignable"
        || name == "__is_trivially_assignable"
        || name == "__is_nothrow_assignable") {
        if (args.children.size() < 2 || !args.children[0]
            || !args.children[1]) {
            return make_bool_lit(false, call);
        }
        const bool trivial = (name == "__is_trivially_assignable");
        const bool nothrow = (name == "__is_nothrow_assignable");
        return make_bool_lit(
            can_assign_type(*args.children[0], *args.children[1], st,
                             nullptr, trivial, nothrow),
            call);
    }
    // C++23 reference-binding traits — not yet probed; conservative
    // `true` keeps std headers compiling.
    if (name == "__has_unique_object_representations"
        || name == "__reference_constructs_from_temporary"
        || name == "__reference_converts_from_temporary") {
        return make_bool_lit(true, call);
    }
    // [meta.rel] layout compat / pointer-interconvertible — true when
    // the two type names resolve to the same Declaration. Approximate
    // for non-class arguments via textual match on the unwrapped
    // BuiltinType keyword.
    if ((name == "__is_layout_compatible"
         || name == "__is_pointer_interconvertible_base_of")
        && args.children.size() >= 2) {
        const Node* a = unwrap_type(args.children[0].get());
        const Node* b = unwrap_type(args.children[1].get());
        if (!a || !b) return make_bool_lit(false, call);
        if (name == "__is_pointer_interconvertible_base_of") {
            // Same shape as __is_base_of but bool-only — re-use that
            // analysis. The actual standard predicate has stricter
            // first-non-static-member alignment rules which we don't
            // model; accept all base relationships.
            const Declaration* bd = resolve_type_name(*a, st, nullptr);
            const Declaration* dd = resolve_type_name(*b, st, nullptr);
            if (!bd || !dd) return make_bool_lit(false, call);
            if (bd == dd) return make_bool_lit(true, call);
            return make_bool_lit(is_derived_from(dd, bd), call);
        }
        // __is_layout_compatible.
        const Declaration* ad = resolve_type_name(*a, st, nullptr);
        const Declaration* bd = resolve_type_name(*b, st, nullptr);
        if (ad && bd) return make_bool_lit(ad == bd, call);
        if (a->kind == NodeKind::BuiltinType
            && b->kind == NodeKind::BuiltinType) {
            return make_bool_lit(a->keyword_id == b->keyword_id, call);
        }
        return make_bool_lit(false, call);
    }
    if (name == "__is_convertible_to" && args.children.size() >= 2) {
        // v1 simplification: same-type or derived→base. Conversion
        // ranks (`is_convertible` in full) plug in via the overload
        // engine; for the type_traits caller's purposes this covers
        // the common cases.
        const Node* from = unwrap_type(args.children[0].get());
        const Node* to = unwrap_type(args.children[1].get());
        if (!from || !to) return make_bool_lit(false, call);
        const Declaration* fd = resolve_type_name(*from, st, nullptr);
        const Declaration* td = resolve_type_name(*to, st, nullptr);
        if (!fd || !td) {
            // If either side is a builtin (no Declaration), fall
            // back to "true when the names match textually" — a
            // crude but adequate proxy for arithmetic conversions.
            if (from->kind == NodeKind::BuiltinType
                && to->kind == NodeKind::BuiltinType) {
                return make_bool_lit(
                    from->keyword_id == to->keyword_id, call);
            }
            return make_bool_lit(false, call);
        }
        if (fd == td) return make_bool_lit(true, call);
        return make_bool_lit(is_derived_from(fd, td), call);
    }

    return nullptr;
}

namespace {

// Recursively walk `node`, folding each CallExpr child where the
// callee names an intrinsic. Replacement happens in the parent's
// `children` slot — so the caller does NOT receive the rewritten node,
// it rewrites in place. Children of the replacement are NOT re-walked
// (the result is a literal anyway). `enclosing_fn` carries the
// FuncDef name we're currently inside (or empty at namespace scope)
// so `__builtin_FUNCTION()` folds to the right text.
void walk(Node& node, SymbolTable& st,
          std::string_view file_name,
          std::string_view enclosing_fn) {
    // Update the enclosing-function cursor when entering a FuncDef.
    // The FuncDef's name slot is `children[1]` for free / member
    // functions; ctors/dtors put the name at children[0]. We accept
    // whatever NameRef is present in those slots without trying to
    // be clever about which one.
    std::string_view here_fn = enclosing_fn;
    if (node.kind == NodeKind::FuncDef && node.children.size() >= 2
        && node.children[1] && node.children[1]->kind == NodeKind::NameRef) {
        here_fn = node.children[1]->text;
    } else if ((node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::DtorDef)
               && !node.children.empty() && node.children[0]
               && node.children[0]->kind == NodeKind::NameRef) {
        here_fn = node.children[0]->text;
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        Node* child = node.children[i].get();
        if (!child) continue;
        // `__make_integer_seq<Tmpl, T, N>` — rewrites the TemplateId
        // into `Tmpl<T, 0, 1, …, N-1>`. The instantiation machinery
        // then picks up `Tmpl<…>` as a normal template-id with
        // concrete args. N must be a concrete IntegerLit (post
        // `fold_template_arg_constants`); dependent N is left
        // untouched and re-tried after substitution.
        if (child->kind == NodeKind::TemplateId
            && child->children.size() >= 2
            && child->children[0]
            && child->children[0]->kind == NodeKind::NameRef
            && child->children[0]->text == "__make_integer_seq") {
            const Node& args = *child->children[1];
            if (args.kind == NodeKind::TemplateArgList
                && args.children.size() == 3
                && args.children[0]
                && args.children[0]->kind == NodeKind::NameRef
                && args.children[1]
                && args.children[2]
                && args.children[2]->kind == NodeKind::IntegerLit) {
                const std::string_view tmpl_name = args.children[0]->text;
                const Node& elem_type = *args.children[1];
                const std::int64_t count = args.children[2]->int_value;
                auto rep = std::make_unique<Node>();
                rep->kind = NodeKind::TemplateId;
                rep->start_loc = child->start_loc;
                rep->end_loc = child->end_loc;
                auto name = std::make_unique<Node>();
                name->kind = NodeKind::NameRef;
                name->text = tmpl_name;
                name->start_loc = child->start_loc;
                rep->children.push_back(std::move(name));
                auto arg_list = std::make_unique<Node>();
                arg_list->kind = NodeKind::TemplateArgList;
                arg_list->start_loc = child->start_loc;
                arg_list->children.push_back(deep_copy(elem_type));
                for (std::int64_t k = 0; k < count; ++k) {
                    auto lit = std::make_unique<Node>();
                    lit->kind = NodeKind::IntegerLit;
                    lit->int_value = k;
                    lit->start_loc = child->start_loc;
                    arg_list->children.push_back(std::move(lit));
                }
                rep->children.push_back(std::move(arg_list));
                node.children[i] = std::move(rep);
                child = node.children[i].get();
                // Fall through to recurse into the new TemplateId so
                // nested intrinsics (if any) get a chance to fold.
            }
        }
        if (child->kind == NodeKind::CallExpr) {
            // Post-order for CallExpr: recurse into the args first
            // so nested intrinsic calls (`is_variable(at(^^Foo,
            // 0))`) fold their innermost layer before we try the
            // outer. Pre-order misses this — the outer fold runs
            // with the inner still in raw CallExpr shape and bails.
            walk(*child, st, file_name, here_fn);
            if (auto folded = try_fold_intrinsic_call(*child, st,
                                                      file_name, here_fn)) {
                node.children[i] = std::move(folded);
            }
            continue;
        }
        walk(*child, st, file_name, here_fn);
    }
}

}  // namespace

void fold_intrinsics(Node& root, SymbolTable& st,
                     std::string_view file_name) {
    walk(root, st, file_name, {});
}

}  // namespace semantics
