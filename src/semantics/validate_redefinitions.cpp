#include "semantics/validate_redefinitions.h"
#include "semantics/validate_pointer_init.h"
#include "parser/literal_value.h"
#include "parser/rule_helpers.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope_builder.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

using ast_helpers::child_at;   // #1052 D1 — one definition

// A name the compiler synthesised rather than the user writing it.
// `desugar_range_for_loops` / `desugar_tuple_like_bindings` /
// `synth_coroutine_frames` all inject locals into an existing Block, and
// their uniqueness is their own business — this pass never judges them.
using ast_helpers::is_synthesised_name;   // #1052 D1 — one definition

// ---------------------------------------------------------------------
// Type spelling for signature comparison
// ---------------------------------------------------------------------

// Appends a spelling of the type node `t` to `out`. Returns false when the
// shape cannot be compared safely, in which case the caller must drop the
// whole declaration.
//
// The bar for "safe" is: two types that spell the same MUST be the same
// type. `ReferenceType` fails that bar — the parser folds `T&` and `T&&`
// into the identical node (there is no rvalue-ref marker anywhere on
// `Node`), so `f(int&)` / `f(int&&)`, a legal overload pair, would read as
// a redefinition. Template-ids, member pointers, `decltype`, packs and
// bare function types are unspelled for the same reason: their identity
// depends on machinery that has not run yet.
bool spell_type(const Node* t, std::string& out) {
    if (!t) return false;
    switch (t->kind) {
        case NodeKind::BuiltinType:
            out += "b";
            out += std::to_string(static_cast<int>(t->keyword_id));
            out += ".";
            // #1872: the IDENTITY bits — `f(int)` / `f(signed int)` are
            // one function, `f(char)` / `f(signed char)` two.
            out += std::to_string(static_cast<int>(
                builtin_identity_modifiers(t->keyword_id, t->type_modifiers)));
            return true;
        case NodeKind::NameRef:
            if (t->text.empty()) return false;
            out += "n";
            out += std::string(t->text);
            return true;
        case NodeKind::QualifiedName:
            out += "q";
            for (const auto& c : t->children) {
                if (!c || c->kind != NodeKind::NameRef) return false;
                out += std::string(c->text);
                out += "::";
            }
            return true;
        case NodeKind::PointerType:
            out += "P(";
            if (!spell_type(child_at(*t, 0), out)) return false;
            out += ")";
            return true;
        case NodeKind::QualifiedType:
            out += "Q";
            out += std::to_string(static_cast<int>(t->keyword_id));
            out += "(";
            if (!spell_type(child_at(*t, 0), out)) return false;
            out += ")";
            return true;
        // `T[N]` decays to `T*` as a parameter type, so only the element
        // type is part of the signature — the bound is deliberately not
        // spelled.
        case NodeKind::ArrayType:
            out += "P(";
            if (!spell_type(child_at(*t, 0), out)) return false;
            out += ")";
            return true;
        default:
            return false;
    }
}

// Resolve the named leaves of a non-template parameter in the declaration's
// own scope before asking the shared type-identity reader. Unmodelled types
// are not a proof of a conflicting declaration.
NodePtr using_parameter_type(const Node& type, SymbolTable& st,
                             const Scope* scope, int depth = 0) {
    if (depth > 16 || type.is_dependent) return nullptr;
    if (type.kind == NodeKind::NameRef || type.kind == NodeKind::QualifiedName) {
        LookupRequest req;
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        if (type.kind == NodeKind::NameRef) req.path = {type.text};
        else for (const auto& c : type.children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            req.path.push_back(c->text);
        }
        apply_global_qualifier(st, type, req);
        LookupResult found = lookup(st, req);
        if (found.is_ambiguous) return nullptr;
        const Declaration* decl = nullptr;
        for (const Declaration* d : found.candidates) {
            if (!d || (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias)) continue;
            if (decl && decl != d) return nullptr;
            decl = d;
        }
        if (!decl || decl->is_template || decl->is_dependent || !decl->ast_node) return nullptr;
        if (const Node* alias = ast_helpers::alias_target_of(*decl->ast_node))
            return using_parameter_type(*alias, st, decl->owning_scope, depth + 1);
        if (decl->ast_node->kind != NodeKind::ClassDecl
            && decl->ast_node->kind != NodeKind::EnumDecl) return nullptr;
        auto out = std::make_unique<Node>();
        out->kind = NodeKind::NameRef;
        out->text = decl->name;
        out->resolved_decl = decl;
        return out;
    }
    if (type.kind == NodeKind::BuiltinType) {
        if (type.keyword_id == KeywordId::Auto) return nullptr;
        return deep_copy(type);
    }
    if ((type.kind != NodeKind::QualifiedType && type.kind != NodeKind::ReferenceType
         && type.kind != NodeKind::PointerType && type.kind != NodeKind::ArrayType)
        || type.children.empty() || !type.children[0]) return nullptr;
    NodePtr inner = using_parameter_type(*type.children[0], st, scope, depth + 1);
    if (!inner) return nullptr;
    NodePtr out = deep_copy(type);
    out->children[0] = std::move(inner);
    return out;
}

bool using_function_signature_equal(const Declaration& a, const Declaration& b,
                                    SymbolTable& st) {
    if (a.is_template || b.is_template || !a.ast_node || !b.ast_node) return false;
    const Node* pa = child_at(*a.ast_node, 2);
    const Node* pb = child_at(*b.ast_node, 2);
    if (!pa || !pb || pa->kind != NodeKind::ParamList || pb->kind != NodeKind::ParamList
        || pa->children.size() != pb->children.size()) return false;
    for (std::size_t i = 0; i < pa->children.size(); ++i) {
        const Node* x = pa->children[i].get();
        const Node* y = pb->children[i].get();
        if (!x || !y) return false;
        if (x->kind == NodeKind::VariadicEllipsis && y->kind == x->kind) continue;
        if (x->kind != NodeKind::ParamDecl || y->kind != NodeKind::ParamDecl
            || x->is_pack || y->is_pack || !child_at(*x, 0) || !child_at(*y, 0)) return false;
        auto adjust = [&](const Node& type, const Scope* from) {
            NodePtr t = using_parameter_type(type, st, from);
            const Node* core = ast_helpers::peel_cv(t.get());
            if (core && core->kind == NodeKind::ReferenceType) return deep_copy(*core);
            return decay_auto_inference(std::move(t));
        };
        NodePtr xt = adjust(*x->children[0], a.owning_scope);
        NodePtr yt = adjust(*y->children[0], b.owning_scope);
        if (!xt || !yt || !same_canonical_type(*xt, *yt, st.target_info())) return false;
    }
    return true;
}

// ---------------------------------------------------------------------
// Parameter lists
// ---------------------------------------------------------------------

// `int f(void)` parses as one ParamDecl holding a bare `void` type and no
// name — the C spelling for an empty parameter list.
bool is_void_param_list(const Node& params) {
    if (params.children.size() != 1) return false;
    const Node* p = params.children[0].get();
    if (!p || p->kind != NodeKind::ParamDecl) return false;
    if (p->children.size() != 1) return false;
    const Node* t = p->children[0].get();
    return t && t->kind == NodeKind::BuiltinType
        && t->keyword_id == KeywordId::Void;
}

struct Arity {
    std::size_t required = 0;   // parameters with no default argument
    std::size_t total = 0;      // all parameters
    bool variadic = false;      // trailing `, ...`
    bool usable = false;        // false ⇒ the caller must stay silent
};

// ParamList children are ParamDecls plus an optional trailing
// VariadicEllipsis. A ParamDecl is (Type, NameRef[, DefaultArg]) — unnamed
// parameters still get an empty NameRef, so children[2] is reliably the
// default argument when present.
Arity arity_of(const Node* params) {
    Arity a;
    if (!params || params->kind != NodeKind::ParamList) return a;
    if (is_void_param_list(*params)) {
        a.usable = true;
        return a;
    }
    std::size_t defaulted = 0;
    for (const auto& c : params->children) {
        if (!c) return a;
        if (c->kind == NodeKind::VariadicEllipsis) {
            a.variadic = true;
            continue;
        }
        if (c->kind != NodeKind::ParamDecl) return a;   // unmodelled shape
        // A function parameter pack lives on `ParamDecl::is_pack`; its
        // arity is a deduction result, not a syntactic count.
        if (c->is_pack) return a;
        ++a.total;
        if (c->children.size() >= 3 && c->children[2]) ++defaulted;
    }
    a.required = a.total - defaulted;
    a.usable = true;
    return a;
}

// The arguments that a call of `fn` writes: the object of an explicit object parameter is none
// of them ([over.match.funcs.general]/3).
Arity written_arity_of(const Node& fn) {
    Arity a = arity_of(child_at(fn, 2));
    if (ast_helpers::has_explicit_object_parameter(fn)) {
        if (a.required > 0) --a.required;
        if (a.total > 0) --a.total;
    }
    return a;
}

// ---------------------------------------------------------------------
// Integral constant expressions (case labels)
// ---------------------------------------------------------------------

struct ConstVal {
    std::int64_t value = 0;
    bool known = false;
};

// Every enumerator of `enum_decl` carries a value the scope-builder could
// compute from a literal (or from "previous + 1"). Scope-builder silently
// falls back to 0 for any initialiser it cannot fold, which would make two
// unrelated enumerators compare equal — so an enum containing even one
// non-literal initialiser is rejected wholesale.
bool enum_values_are_literal(const Node& enum_decl) {
    for (const auto& c : enum_decl.children) {
        if (!c || c->kind != NodeKind::Enumerator) continue;
        if (c->children.size() < 2) continue;          // no initialiser
        const Node* init = c->children[1].get();
        if (!init) continue;
        if (init->kind == NodeKind::IntegerLit
            || init->kind == NodeKind::CharLit
            || init->kind == NodeKind::BoolLit) {
            continue;
        }
        if (init->kind == NodeKind::UnaryOp && init->children.size() == 1
            && init->children[0]
            && init->children[0]->kind == NodeKind::IntegerLit) {
            continue;
        }
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------

// The identifier in a ClassDecl head: `struct X` spells it as a bare
// NameRef, a specialization head (`struct X<char>`) as a TemplateId.
std::string_view class_head_name(const Node& class_decl) {
    const Node* head = child_at(class_decl, 0);
    if (head && head->kind == NodeKind::TemplateId) head = child_at(*head, 0);
    if (!head || head->kind != NodeKind::NameRef) return {};
    return head->text;
}

// Names spelled by more than one ClassDecl head anywhere in the TU.
// scope_builder does NOT attach a class template's explicit or partial
// specializations to the template's Declaration — a specialization's
// class scope is parented straight to the enclosing scope under its own
// TemplateParams scope, invisible to lookup — so the primary's member
// set is the only one the symbol table offers, and it is NOT
// authoritative for a receiver that names a specialized instance. Same
// for a class template whose declaration and definition are separate
// (`template<class T, class A> class deque;` then the definition):
// lookup finds the empty forward declaration. Any name that occurs
// twice is therefore off limits to the template tier of the arity
// check. #530.
void collect_multiply_declared_classes(
        const Node& n, std::unordered_map<std::string_view, int>& counts, const target::TargetInfo& ti) {
    if (n.kind == NodeKind::ClassDecl) {
        const std::string_view name = class_head_name(n);
        if (!name.empty()) ++counts[name];
    }
    for (const auto& c : n.children) {
        if (c) collect_multiply_declared_classes(*c, counts, ti);
    }
}

struct Checker {
    // Distinct namespace owners do not establish distinct entities when
    // a language-linkage specification can make their names denote one.
    std::unordered_set<const Node*> language_linkage_functions;
    void collect_language_linkage(const Node& node, bool active = false) {
        active = active || node.is_linkage_spec;
        if (node.kind == NodeKind::DeclModifierList) {
            bool ext = false, language = false;
            for (const auto& c : node.children) {
                if (!c) continue;
                ext |= c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Extern;
                language |= c->kind == NodeKind::StringLit;
            }
            active |= ext && language;
        }
        if (node.kind == NodeKind::ClassDecl || node.kind == NodeKind::TemplateDecl) active = false;
        if (node.kind == NodeKind::FuncDef || node.kind == NodeKind::FuncDecl) {
            if (active) language_linkage_functions.insert(&node);
            return;
        }
        for (const auto& c : node.children) if (c) collect_language_linkage(*c, active);
    }
    bool language_linkage_unknown(const Declaration& d) const {
        if (language_linkage_functions.count(d.ast_node)) return true;
        const auto* redecls = d.owning_scope ? d.owning_scope->find_direct(d.name) : nullptr;
        if (redecls) for (const Declaration* r : *redecls)
            if (r && r->owning_scope == d.owning_scope
                && language_linkage_functions.count(r->ast_node)) return true;
        return false;
    }
    SymbolTable& st;
    Diagnostics& diag;
    std::unordered_map<std::string_view, int> class_head_counts;
    bool names_are_pinned = false;   // the constant folder reads a label then

    Scope* scope_in(Node& n, Scope* outer) const {
        Scope* s = st.scope_for(&n);
        return s ? s : outer;
    }

    // ---- [stmt.switch]/5 — case labels ------------------------------

    ConstVal const_value(const Node* e, Scope* from) const {
        ConstVal r;
        while (e && e->kind == NodeKind::ParenExpr && !e->children.empty()) {
            e = e->children[0].get();
        }
        if (!e) return r;
        if (names_are_pinned) {
            if (const auto v = tree_has_dependent_name_ref(*e) ? std::nullopt : semantics::nttp_value(*e, st.target_info())) {
                r.value = *v;
                r.known = true;
            }
            return r;
        }
        switch (e->kind) {
            case NodeKind::IntegerLit:
                r.value = e->int_value;
                r.known = true;
                return r;
            case NodeKind::CharLit:
                if (!e->ud_suffix.empty()) return r;
                if (const auto value = ast_literals::character_value(*e, st.target_info())) {
                    r.value = *value;
                    r.known = true;
                }
                return r;
            case NodeKind::BoolLit:
                // A written `true` is its `keyword_id` (`int_value` stays 0), a
                // synthesised one may carry `int_value` alone.
                r.value = (e->keyword_id == KeywordId::True || e->int_value != 0) ? 1 : 0;
                r.known = true;
                return r;
            case NodeKind::UnaryOp: {
                if (e->children.size() != 1 || !e->children[0]) return r;
                ConstVal inner = const_value(e->children[0].get(), from);
                if (!inner.known) return r;
                if (e->punct_id == PunctuatorId::Minus) {
                    r.value = -inner.value;
                    r.known = true;
                } else if (e->punct_id == PunctuatorId::Plus) {
                    r = inner;
                }
                return r;
            }
            // A bare enumerator name. The qualified spelling `E::v` is not
            // handled: unscoped enums introduce no scope for `::`, so the
            // lookup below would miss it anyway.
            case NodeKind::NameRef: {
                if (e->text.empty()) return r;
                LookupRequest req;
                req.path.push_back(e->text);
                req.from_scope = from;
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup_declared_before(st, req, e->tu_order);   // #2612
                if (!res.found_any() || res.is_ambiguous) return r;
                if (res.candidates.size() != 1) return r;
                const Declaration* d = res.candidates[0];
                if (d->kind != DeclKind::Enumerator) return r;
                if (!d->enum_decl_node
                    || !enum_values_are_literal(*d->enum_decl_node)) {
                    return r;
                }
                const std::optional<std::int64_t> v = semantics::enumerator_value(*d, st.target_info());
                if (!v) return r;
                r.value = *v;
                r.known = true;
                return r;
            }
            // `bool(3)`, `(bool)3`, `static_cast<char>(260)`: the operand
            // converted to a builtin type ([expr.static.cast]/4), as the
            // constant folder computes it; what it cannot fold is unknown.
            case NodeKind::CallExpr:
            case NodeKind::CastExpr:
            case NodeKind::NamedCast: {
                const Node* target = child_at(*e, 0);
                if (!target || target->kind != NodeKind::BuiltinType) return r;
                if (const auto v = semantics::nttp_value(*e, st.target_info())) {
                    r.value = *v;
                    r.known = true;
                }
                return r;
            }
            default:
                return r;
        }
    }

    // Collect the labels belonging to *this* switch. A nested switch owns
    // its own labels, so its subtree is not descended into.
    void collect_labels(Node& n, Scope* outer,
                        std::map<std::int64_t, std::int64_t>& seen,
                        const Node** default_label) {
        Scope* inner = scope_in(n, outer);
        if (n.kind == NodeKind::CaseLabel) {
            const ConstVal v = const_value(child_at(n, 0), inner);
            const ConstVal to = n.children.size() > 1 ? const_value(child_at(n, 1), inner) : v;
            if (!v.known || !to.known || to.value < v.value) return;
            // `seen` maps the first value of a label to its last one; no two overlap.
            const auto after = seen.upper_bound(to.value);
            if (after != seen.begin() && std::prev(after)->second >= v.value) {
                diag.error(loc_of(n), "duplicate case value '"
                                          + std::to_string(std::max(v.value, std::prev(after)->first)) + "'");
                return;
            }
            seen.emplace(v.value, to.value);
            return;
        }
        if (n.kind == NodeKind::DefaultLabel) {
            if (*default_label != nullptr) {
                diag.error(loc_of(n),
                           "multiple default labels in one switch");
            } else {
                *default_label = &n;
            }
            return;
        }
        if (n.kind == NodeKind::SwitchStmt) return;
        for (auto& c : n.children) {
            if (c) collect_labels(*c, inner, seen, default_label);
        }
    }

    // SwitchStmt children = (cond, body).
    void check_switch(Node& n, Scope* outer) {
        Node* body = n.children.size() >= 2 ? n.children[1].get() : nullptr;
        if (!body) return;
        std::map<std::int64_t, std::int64_t> seen;   // the ranges of the labels
        const Node* default_label = nullptr;
        Scope* inner = scope_in(n, outer);
        collect_labels(*body, inner, seen, &default_label);
    }

    void check_switches(Node& n, Scope* outer) {
        if (n.kind == NodeKind::TemplateDecl) return;
        Scope* const inner = scope_in(n, outer);
        if (n.kind == NodeKind::SwitchStmt) check_switch(n, outer);
        for (auto& c : n.children)
            if (c) check_switches(*c, inner);
    }

    // ---- [expr.call]/1 — argument count -----------------------------

    // The argument count is not a property of the call alone: a pack
    // expansion stands for an unknown number of arguments.
    static bool has_ambiguous_separator(const Node& n) {
        if (n.kind == NodeKind::ParenExpr || n.kind == NodeKind::ArgList
            || n.kind == NodeKind::TemplateArgList) return false;
        if (n.kind == NodeKind::Ambiguous && n.ambig_rel_chain
            && n.children.size() == 2 && n.children[1]
            && n.children[1]->kind == NodeKind::CommaExpr) return true;
        for (const auto& c : n.children)
            if (c && has_ambiguous_separator(*c)) return true;
        return false;
    }

    static bool arg_count_is_known(const Node& args) {
        for (const auto& a : args.children) {
            if (!a || a->kind == NodeKind::PackExpansion
                || has_ambiguous_separator(*a)) return false;
        }
        return true;
    }

    void report_arity(const Node& call, const std::string& callee_name,
                      const Arity& a, std::size_t argc, const char* what) {
        if (argc < a.required) {
            diag.error(loc_of(call),
                       "too few arguments to " + std::string(what) + " '"
                           + callee_name + "': expected "
                           + std::to_string(a.required) + ", have "
                           + std::to_string(argc));
        } else if (!a.variadic && argc > a.total) {
            diag.error(loc_of(call),
                       "too many arguments to " + std::string(what) + " '"
                           + callee_name + "': expected "
                           + std::to_string(a.total) + ", have "
                           + std::to_string(argc));
        }
    }

    // A member using-declaration ([namespace.udecl]/14) merges the NAMED
    // base's overloads of that member into the derived class's own lookup
    // set, so the class's direct declarations are no longer the whole
    // candidate set. Collects the extra candidates a `using Base::member;`
    // contributes into `out`.
    //
    // Returns false when the body carries a using-declaration this pass
    // cannot read — an unread declaration might be the very overload that
    // fits the call, so the whole check has to stand down (as it did
    // wholesale before #560). Unreadable means: a qualifier that is not a
    // plain class name (template-id, dependent or namespace-qualified
    // nested-name-specifier, alias), a base that only INHERITS the name
    // rather than declaring it, or an `operator` spelling when the call
    // being checked names an operator. A using-declaration for a
    // DIFFERENT member cannot contribute a candidate for this call and is
    // skipped, so it no longer suppresses the check.
    //
    // Only a using-DECLARATION (`UsingDecl`, #1064) can name a member;
    // `using namespace N;` is a `UsingDirective` and never reaches this
    // loop, and `using enum E;` introduces enumerators, not members.
    bool collect_using_decl_candidates(
            const Node& cls, std::string_view member, Scope* from,
            std::vector<const Declaration*>& out) {
        const bool member_is_operator =
            member.compare(0, 8, "operator") == 0;
        for (const auto& c : cls.children) {
            if (!c || c->kind != NodeKind::ClassBody) continue;
            for (const auto& m : c->children) {
                if (!m) continue;
                const Node* inner = m.get();
                while (inner->kind == NodeKind::DeclModifierList
                       && !inner->children.empty()
                       && inner->children.back()) {
                    inner = inner->children.back().get();
                }
                if (inner->kind != NodeKind::UsingDecl) continue;
                if (inner->keyword_id == KeywordId::Enum) continue;
                const Node* tgt = child_at(*inner, 0);
                if (!tgt || tgt->kind != NodeKind::QualifiedName
                    || tgt->children.size() < 2) {
                    return false;
                }
                const Node* qual =
                    tgt->children[tgt->children.size() - 2].get();
                const Node* nm = tgt->children.back().get();
                if (!qual || !nm) return false;
                if (nm->kind != NodeKind::NameRef) {
                    // `using B::operator();` — only an operator call can
                    // be affected by it.
                    if (member_is_operator) return false;
                    continue;
                }
                if (qual->kind == NodeKind::NameRef
                    && qual->text == nm->text) {
                    continue;              // `using A::A;` — inheriting ctor
                }
                if (nm->text != member) continue;
                const Declaration* base = class_named_by_type(st, *qual, from);
                if (!base || base->is_template) return false;
                const Scope* base_body = class_scope_of(*base);
                if (!base_body) return false;
                const auto* hits = base_body->find_direct(member);
                if (!hits || hits->empty()) return false;
                for (const Declaration* d : *hits) out.push_back(d);
            }
        }
        return true;
    }

    // `obj.f(args)` / `p->f(args)`. Name lookup for a member call stops at
    // the first class that declares the name ([class.member.lookup]/4):
    // when the receiver's own class declares `f`, the bases are not
    // searched at all, so a hidden base overload can never rescue an
    // argument count the derived declaration rejects (#236) — the call is
    // ill-formed even though a base `f` with a matching arity exists.
    void check_member_call_arity(const Node& call, const Node& access,
                                 const Node& args, Scope* from) {
        const bool arrow = access.punct_id == PunctuatorId::Arrow;
        if (!arrow && access.punct_id != PunctuatorId::Dot) return;
        const Node* obj = child_at(access, 0);
        const Node* member = child_at(access, 1);
        if (!obj || !member) return;
        if (member->kind != NodeKind::NameRef || member->text.empty()) return;
        // Synthesised receivers (`__promise`, the range-for `__range`, …)
        // are the desugaring passes' own business, and a `__`-spelled
        // member is an intrinsic whose parameter list does not model the
        // real calling convention.
        if (is_synthesised_name(member->text)) return;
        if (obj->kind == NodeKind::NameRef && is_synthesised_name(obj->text)) {
            return;
        }

        // The template tier (#530) covers `std::deque<int> d; d.insert(a,
        // b, c);` — a concrete instance of a class template. A parameter
        // list's LENGTH does not depend on the template arguments, so the
        // primary definition answers the arity question for every
        // instance; the members' own gating below keeps the pass out of
        // anything whose arity is a deduction result.
        const Declaration* cls =
            object_class_or_template(st, *obj, from, arrow);
        if (!cls) return;
        if (cls->is_template) {
            const auto it = class_head_counts.find(cls->name);
            if (it == class_head_counts.end() || it->second != 1) return;
        }
        const Scope* body = class_scope_of(*cls);
        if (!body || !body->ast_node) return;
        // #560 — the candidate set is the class's own declarations of the
        // name PLUS the ones a `using Base::name;` merged in, and nothing
        // else: the bases a using-declaration does NOT name stay hidden
        // behind the derived declaration.
        std::vector<const Declaration*> unhidden;
        if (!collect_using_decl_candidates(*body->ast_node, member->text,
                                           from, unhidden)) {
            return;
        }

        const auto* found = body->find_direct(member->text);
        if ((!found || found->empty()) && unhidden.empty()) return;
        // Every declaration of the name must be a plain member function
        // with a readable parameter list. A field, a nested type, a
        // member template or an explicit specialization means the
        // candidate set is not this pass's business — and one unreadable
        // member disqualifies the whole set, since it might have been the
        // one that fits.
        std::vector<Arity> arities;
        std::vector<const Declaration*> candidates;
        if (found) candidates.assign(found->begin(), found->end());
        candidates.insert(candidates.end(), unhidden.begin(), unhidden.end());
        arities.reserve(candidates.size());
        for (const Declaration* d : candidates) {
            if (!d || d->kind != DeclKind::Function) return;
            if (d->is_template || d->is_specialization) return;
            if (d->is_compiler_builtin) return;
            if (!d->ast_node) return;
            if (d->ast_node->kind != NodeKind::FuncDef
                && d->ast_node->kind != NodeKind::FuncDecl) {
                return;
            }
            // A member of a class template is `is_dependent` whenever its
            // signature mentions a template parameter; that says nothing
            // about how many parameters it has, so only a dependent
            // member of a NON-template class (an unmodelled shape) bails.
            if (d->is_dependent && !cls->is_template) return;
            Arity a = written_arity_of(*d->ast_node);
            if (!a.usable) return;
            arities.push_back(a);
        }
        if (arities.empty()) return;

        const std::size_t argc = args.children.size();
        if (arities.size() == 1) {
            report_arity(call,
                         std::string(cls->name) + "::"
                             + std::string(member->text),
                         arities[0], argc, "member function");
            return;
        }
        // An overload set: only the "no overload fits at all" verdict is
        // decidable here. Choosing among several viable arities is
        // overload resolution's job, and reporting a too-few/too-many
        // count against one arbitrary member would be wrong. #530.
        for (const Arity& a : arities) {
            if (argc < a.required) continue;
            if (a.variadic || argc <= a.total) return;
        }
        diag.error(loc_of(call),
                   "no member '" + std::string(cls->name) + "::"
                       + std::string(member->text) + "' overload accepts "
                       + std::to_string(argc) + " argument(s)");
    }

    // CallExpr children = (callee, ArgList).
    void check_call_arity(Node& n, Scope* outer) {
        const Node* callee = child_at(n, 0);
        const Node* args = child_at(n, 1);
        if (!callee || !args || args->kind != NodeKind::ArgList) return;
        if (!arg_count_is_known(*args)) return;
        if (callee->kind == NodeKind::MemberAccess) {
            check_member_call_arity(n, *callee, *args, scope_in(n, outer));
            return;
        }
        if (callee->kind != NodeKind::NameRef) return;
        if (callee->text.empty()) return;
        // Compiler intrinsics are spelled `__name` and are backed by
        // synthesised declarations whose parameter lists do not model the
        // real calling convention (`__builtin_va_start`, …).
        if (is_synthesised_name(callee->text)) return;

        LookupRequest req;
        req.path.push_back(callee->text);
        req.from_scope = scope_in(n, outer);
        req.kind = LookupKind::Ordinary;
        // #2469 — `::operator delete(p)` (or any `::f(…)`) inside a member
        // of a class that declares its own `operator delete(void*, size_t)`
        // names the GLOBAL function: without the qualifier the lookup
        // started in the class scope and counted the call's arguments
        // against the member ("too few arguments … expected 2").
        apply_global_qualifier(st, *callee, req);
        LookupResult res = lookup_declared_before(st, req, callee->tu_order);   // #2612
        if (!res.found_any() || res.is_ambiguous) return;
        // Exactly one ordinary function: an overload set, a mixed result
        // (a type and its constructors, say) or a variable of callable
        // type all mean "not this pass's business".
        if (res.candidates.size() != 1) return;
        const Declaration* d = res.candidates[0];
        if (d->kind != DeclKind::Function) return;
        if (d->is_template || d->is_dependent || d->is_specialization) return;
        if (d->is_compiler_builtin) return;
        if (!d->ast_node) return;
        if (d->ast_node->kind != NodeKind::FuncDef
            && d->ast_node->kind != NodeKind::FuncDecl) {
            return;
        }
        Arity a = written_arity_of(*d->ast_node);
        if (!a.usable) return;

        // #1675 — [basic.lookup.argdep]/1: a namespace-scope function found
        // here does not hide the functions of the arguments' own
        // namespaces; one of those may take these arguments.
        const ScopeKind home = d->owning_scope ? d->owning_scope->kind : ScopeKind::Global;
        if ((home == ScopeKind::Namespace || home == ScopeKind::Global)
            && declares_other_free_function(*d)) {
            for (const auto& arg : args->children)
                if (!argument_cannot_add_adl(st, *arg, scope_in(n, outer))) return;
        }

        report_arity(n, std::string(callee->text), a, args->children.size(),
                     "function");
    }

    // Is a function of `d`'s name, other than `d`, declared in some
    // namespace or as a friend of some class?
    bool declares_other_free_function(const Declaration& d) {
        if (!free_functions_collected) {
            free_functions_collected = true;
            if (const Node* root = st.tu_root())
                collect_free_functions(*root, /*in_class=*/false, /*is_friend=*/false);
        }
        const auto it = free_functions.find(std::string(d.name));
        if (it == free_functions.end()) return false;
        for (const Node* fn : it->second)
            if (fn != d.ast_node) return true;
        return false;
    }

    void collect_free_functions(const Node& n, bool in_class, bool is_friend) {
        if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl) {
            const Node* name = child_at(n, 1);
            if (name && name->kind == NodeKind::NameRef && (!in_class || is_friend))
                free_functions[std::string(name->text)].push_back(&n);
            in_class = is_friend = false;
        } else if (n.kind == NodeKind::ClassBody) {
            in_class = true;
            is_friend = false;
        } else if (n.kind == NodeKind::DeclModifierList) {
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Friend)
                    is_friend = true;
        }
        for (const auto& c : n.children)
            if (c) collect_free_functions(*c, in_class, is_friend);
    }

    std::unordered_map<std::string, std::vector<const Node*>> free_functions;
    bool free_functions_collected = false;

    // ---- [basic.def.odr]/1 — redefinitions ---------------------------

    // Peels a `DeclModifierList` wrapper (its inner declaration is the
    // last child) and reports whether the prefix carried a keyword that
    // makes the declaration something other than a plain definition in
    // this region.
    struct Peeled {
        Node* decl = nullptr;
        bool disqualified = false;   // extern / friend / a template head
    };

    static Peeled peel_modifiers(Node& n) {
        Peeled p;
        Node* cur = &n;
        while (cur->kind == NodeKind::DeclModifierList) {
            if (cur->children.empty()) return p;
            for (std::size_t i = 0; i + 1 < cur->children.size(); ++i) {
                const Node* m = cur->children[i].get();
                if (!m) continue;
                if (m->keyword_id == KeywordId::Extern
                    || m->keyword_id == KeywordId::Friend) {
                    p.disqualified = true;
                }
            }
            Node* inner = cur->children.back().get();
            if (!inner) return p;
            cur = inner;
        }
        p.decl = cur;
        return p;
    }

    // A signature key for a namespace-scope / block-scope function
    // definition: name plus the spelled parameter types. Returns false
    // when any part is unspellable.
    //
    // Class members are deliberately out of scope: `int get();` and
    // `int get() const;` are distinct overloads that share this key, and
    // the cv/ref-qualifier does not live on the FuncDef node.
    static bool signature_key(const Node& fn, std::string& out) {
        const Node* name = child_at(fn, 1);
        const Node* params = child_at(fn, 2);
        if (!params || params->kind != NodeKind::ParamList) return false;
        // #1411 — an OUT-OF-LINE definition (`int ns::g(int v) { … }`,
        // `void C::m() { … }`) spells its declarator as a
        // `QualifiedName`, which this pass used to refuse outright, so
        // writing the same one TWICE in one region was accepted in
        // silence while the in-namespace spelling of the same mistake
        // was diagnosed. The qualified path is the key: every
        // component must be a plain `NameRef` (a template-id or a
        // decltype qualifier is not judged), and the trailing cv- /
        // ref-qualifier joins the key because THOSE are what make
        // `int C::get()` and `int C::get() const` two different
        // members — the very reason the bare-NameRef arm below stays
        // restricted to namespace scope.
        if (name && name->kind == NodeKind::QualifiedName
            && name->children.size() >= 2) {
            out.clear();
            for (const auto& c : name->children) {
                if (!c || c->kind != NodeKind::NameRef || c->text.empty()) {
                    return false;
                }
                if (!out.empty()) out += "::";
                out.append(c->text.data(), c->text.size());
            }
            if (fn.keyword_id == KeywordId::Const) out += " const";
            if (fn.punct_id == PunctuatorId::Amp) out += " &";
            if (fn.punct_id == PunctuatorId::LogicalAnd) out += " &&";
            out += "(";
        } else if (name && name->kind == NodeKind::NameRef
                   && !name->text.empty()) {
            out = std::string(name->text);
            out += "(";
        } else {
            return false;
        }
        if (!is_void_param_list(*params)) {
            for (const auto& c : params->children) {
                if (!c) return false;
                if (c->kind == NodeKind::VariadicEllipsis) {
                    out += "...,";
                    continue;
                }
                if (c->kind != NodeKind::ParamDecl) return false;
                if (c->is_pack) return false;
                // [dcl.fct]/5: a parameter's TOP-LEVEL cv is
                // not part of the function type, so `h(const int)` and
                // `h(int)` define ONE function twice. Spelled with the
                // qualifier, the two keys differed and the second body
                // silently became an overload the ranker then picked by
                // declaration order (run/local/1052rv-f.in).
                const Node* pt = child_at(*c, 0);
                while (pt && pt->kind == NodeKind::QualifiedType
                       && (pt->keyword_id == KeywordId::Const
                           || pt->keyword_id == KeywordId::Volatile)) {
                    pt = child_at(*pt, 0);
                }
                if (!spell_type(pt, out)) return false;
                out += ",";
            }
        }
        out += ")";
        return true;
    }

    // A node the rule-rewriting parser never reduced. Its presence among a
    // region's children means the region did not parse: `std/type_traits`
    // leaves `template` `<` `size_t Len` … stranded in the namespace body
    // for the `aligned_storage` / `aligned_storage_t` pair, and the
    // stranded template heads read as two definitions of `Len`. Since the
    // parser emits no syntax error (CLAUDE.md: "absence of an error
    // message means nothing"), this is the only signal available.
    static bool is_unreduced_token(NodeKind k) {
        switch (k) {
            case NodeKind::TokenKw:
            case NodeKind::TokenId:
            case NodeKind::TokenIntLit:
            case NodeKind::TokenFloatLit:
            case NodeKind::TokenStringLit:
            case NodeKind::TokenCharLit:
            case NodeKind::TokenPunct:
                return true;
            default:
                return false;
        }
    }

    static bool region_parsed_cleanly(const Node& region) {
        for (const auto& c : region.children) {
            if (c && is_unreduced_token(c->kind)) return false;
        }
        return true;
    }

    // `Root` / `NamespaceBody` / `Block` are the declarative regions this
    // pass judges. Only direct children count, which is exactly the C++
    // rule: a nested block, a `for`-init declaration and a class body are
    // all separate regions and appear as separate nodes here.
    void check_region(Node& region) {
        if (!region_parsed_cleanly(region)) return;
        // #798: under `--program` the merged Root holds EVERY TU's
        // top-level declarations as siblings, and "redefinition" is a
        // per-TU rule — two TUs may each declare `static int helper()`
        // or reopen their own unnamed namespace. Prefixing the key with
        // the declaration's TU stamp keeps the check exactly as strict
        // WITHIN one TU and silent across TUs. Cross-TU duplicates of
        // externally-linked entities are not this pass's business: the
        // ProgramMerger has already dropped or diagnosed them by the
        // time we run. Single-TU runs stamp 0 everywhere, so the prefix
        // is constant and the behaviour is byte-identical.
        auto tu_key = [](std::string base, const Node& d) {
            if (d.tu_index != 0) {
                base += '\x01';
                base += std::to_string(d.tu_index);
            }
            return base;
        };
        std::unordered_set<std::string> vars;
        std::unordered_set<std::string> funcs;
        // A variable and a template of variables cannot share a name ([temp.pre]).
        std::unordered_set<std::string> variable_templates;
        for (auto& raw : region.children) {
            if (!raw) continue;
            if (raw->kind == NodeKind::TemplateDecl) {
                const Node* const inner = template_wrapped_decl(*raw);
                const Node* const name = inner && inner->kind == NodeKind::VarDecl ? child_at(*inner, 1) : nullptr;
                if (!name || name->kind != NodeKind::NameRef || name->text.empty()) continue;
                std::string key = tu_key(std::string(name->text), *inner);
                if (vars.count(key)) diag.error(loc_of(*inner), "redefinition of '" + std::string(name->text) + "'");
                variable_templates.insert(std::move(key));
                continue;
            }
            Peeled p = peel_modifiers(*raw);
            if (!p.decl || p.disqualified) continue;
            Node& d = *p.decl;
            if (d.kind == NodeKind::VarDecl) {
                const Node* name = child_at(d, 1);
                if (!name || name->kind != NodeKind::NameRef) continue;
                if (name->text.empty()) continue;
                if (is_synthesised_name(name->text)) continue;
                // C++26 / P2169 — `_` is a placeholder: redeclaring it in
                // the same region is explicitly allowed, the earlier name
                // just becomes unnameable.
                if (name->text == "_") continue;
                const std::string key = tu_key(std::string(name->text), d);
                if (!vars.insert(key).second || variable_templates.count(key)) {
                    diag.error(loc_of(d), "redefinition of '"
                                              + std::string(name->text)
                                              + "'");
                }
            } else if (d.kind == NodeKind::FuncDef) {
                std::string key;
                if (!signature_key(d, key)) continue;
                const Node* name = child_at(d, 1);
                // #1411 — a QualifiedName declarator carries no text of
                // its own; the entity's name is its LAST component.
                if (name && name->kind == NodeKind::QualifiedName
                    && !name->children.empty()
                    && name->children.back()) {
                    name = name->children.back().get();
                }
                if (!name) continue;
                if (!funcs.insert(tu_key(std::move(key), d)).second) {
                    diag.error(loc_of(d), "redefinition of '"
                                              + std::string(name->text)
                                              + "'");
                }
            }
        }
    }

    // [basic.scope.block]: a control header's name cannot be redeclared
    // in the outermost block of its substatement, even though that body
    // has a separate scope. This also applies to the implicit blocks
    // around declaration-statements (#2248).
    void check_control_body_redeclarations(Node& n) {
        std::size_t body_begin = 0;
        switch (n.kind) {
            case NodeKind::ForStmt: body_begin = 3; break;
            case NodeKind::IfStmt:
            case NodeKind::SwitchStmt:
                body_begin = n.children.size() > 1 && n.children[0]
                    && rules::is_header_stmt(n.children[0].get())
                    && n.children[1] && rules::is_expr_kind(n.children[1]->kind)
                    ? 2 : 1;
                break;
            case NodeKind::WhileStmt: body_begin = 1; break;
            default: return;
        }
        if (body_begin >= n.children.size()) return;
        std::unordered_set<std::string_view> names;
        auto remember = [&](Node& raw) {
            // A structured binding init-statement (#2720) declares
            // each name in its bracket list.
            if (raw.kind == NodeKind::StructuredBindingDecl) {
                const Node* bracket = child_at(raw, 1);
                if (bracket && bracket->kind == NodeKind::BracketGroup)
                    for (const auto& b : bracket->children)
                        if (b && b->kind == NodeKind::NameRef
                            && !b->text.empty() && b->text != "_")
                            names.insert(b->text);
                return;
            }
            Peeled p = peel_modifiers(raw);
            if (!p.decl || p.decl->kind != NodeKind::VarDecl) return;
            const Node* name = child_at(*p.decl, 1);
            if (name && name->kind == NodeKind::NameRef
                && !name->text.empty() && name->text != "_"
                && !is_synthesised_name(name->text)) names.insert(name->text);
        };
        for (std::size_t i = 0; i < body_begin; ++i) {
            if (!n.children[i]) continue;
            Node& header = *n.children[i];
            if (header.kind == NodeKind::Block) {
                for (auto& c : header.children) if (c) remember(*c);
            } else remember(header);
        }
        if (names.empty()) return;
        auto check_name = [&](const Node& decl, const Node* name) {
            if (name && name->kind == NodeKind::NameRef && names.count(name->text))
                diag.error(loc_of(decl), "redefinition of '"
                           + std::string(name->text) + "' in control-flow body");
        };
        for (std::size_t i = body_begin; i < n.children.size(); ++i) {
            if (!n.children[i] || n.children[i]->kind != NodeKind::Block) continue;
            for (auto& raw : n.children[i]->children) {
                if (!raw) continue;
                Peeled p = peel_modifiers(*raw);
                if (!p.decl || p.disqualified) continue;
                const Node* name = nullptr;
                switch (p.decl->kind) {
                    case NodeKind::VarDecl:
                    case NodeKind::TypedefDecl:
                        name = child_at(*p.decl, 1); break;
                    case NodeKind::UsingAliasDecl:
                        name = child_at(*p.decl, 0); break;
                    case NodeKind::UsingDecl: {
                        if (p.decl->keyword_id == KeywordId::Enum) break;
                        name = child_at(*p.decl, 0);
                        if (name && name->kind == NodeKind::QualifiedName)
                            name = name->children.empty()
                                ? nullptr : name->children.back().get();
                        // Importing a class/enum tag can coexist with a
                        // variable. Judge only a known non-tag target.
                        const Scope* body_scope = st.scope_for(n.children[i].get());
                        const auto* entries = body_scope && name
                            ? body_scope->find_direct(name->text) : nullptr;
                        bool conflicts = false;
                        if (entries) for (const Declaration* d : *entries) {
                            if (d && d->ast_node
                                && (d->is_template
                                    || (d->ast_node->kind != NodeKind::ClassDecl
                                        && d->ast_node->kind != NodeKind::EnumDecl)))
                                conflicts = true;
                        }
                        if (!conflicts) name = nullptr;
                        break;
                    }
                    case NodeKind::EnumDecl:
                        if (p.decl->keyword_id != KeywordId::Class) {
                            for (const auto& e : p.decl->children)
                                if (e && e->kind == NodeKind::Enumerator)
                                    check_name(*e, child_at(*e, 0));
                        }
                        break;
                    // A block-scope function declaration targets the
                    // enclosing namespace, not this block's scope.
                    default: break;
                }
                check_name(*p.decl, name);
            }
        }
    }

    void check_using_function_conflict(const Node& n, const Scope* scope) {
        if (!scope || (scope->kind != ScopeKind::Namespace && scope->kind != ScopeKind::Global)
            || n.keyword_id == KeywordId::Enum || n.children.empty() || !n.children[0]) return;
        const auto name = ast_helpers::member_function_name(*n.children[0]);
        if (!name.qualified || !name.leaf) return;
        std::string_view spelling = declared_name_of(*name.leaf, st);
        const auto* entries = scope->find_direct(spelling);
        if (!entries) return;
        for (const auto& origin : scope->using_origins) {
            const Declaration* imported = origin.declaration;
            if (!imported || imported->name != spelling || imported->kind != DeclKind::Function || of_the_c_library(imported)
                || imported->owning_scope == scope || origin.tu != n.tu_index
                || origin.order != n.tu_order) continue;
            for (const Declaration* own : *entries) {
                if (!own || own->kind != DeclKind::Function || own->owning_scope != scope
                    || (own->ast_node && own->ast_node->tu_index && n.tu_index
                        && own->ast_node->tu_index != n.tu_index)) continue;
                if (language_linkage_unknown(*own) || language_linkage_unknown(*imported)) continue;
                if (using_function_signature_equal(*own, *imported, st)) {
                    diag.error(loc_of(n), "using-declaration conflicts with function '"
                        + std::string(spelling) + "' declared in this namespace");
                    return;
                }
            }
        }
    }

    // ---- explicit object parameters ([dcl.fct]/6) ----------------------

    // `this S& self` belongs to a member function that is neither static nor virtual and has no
    // cv-qualifier, and to a lambda that is not mutable ([expr.prim.lambda.general]/4).
    void check_explicit_object(const Node& n, const Scope* outer) {
        if (n.kind == NodeKind::DeclModifierList) {
            const Node* fn = n.children.empty() ? nullptr : n.children.back().get();
            while (fn && fn->kind == NodeKind::TemplateDecl && !fn->children.empty()) fn = fn->children.back().get();
            if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
                || !ast_helpers::has_explicit_object_parameter(*fn)) return;
            for (const auto& word : n.children) {
                if (!word || (word->kind != NodeKind::TokenKw)) continue;
                if (word->keyword_id == KeywordId::Static || word->keyword_id == KeywordId::Virtual)
                    diag.error(loc_of(*fn), std::string("a function with an explicit object parameter cannot be ")
                        + (word->keyword_id == KeywordId::Static ? "static" : "virtual"));
            }
            return;
        }
        const bool lambda = n.kind == NodeKind::LambdaExpr;
        if ((!lambda && n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl)
            || !ast_helpers::has_explicit_object_parameter(n)) return;
        if (lambda) {
            if (n.keyword_id == KeywordId::Mutable || n.keyword_id == KeywordId::Static)
                diag.error(loc_of(n), std::string("a lambda with an explicit object parameter cannot be ")
                    + (n.keyword_id == KeywordId::Mutable ? "mutable" : "static"));
            return;
        }
        if (n.keyword_id == KeywordId::Const || n.is_volatile_method)
            diag.error(loc_of(n), "a function with an explicit object parameter cannot have a cv-qualifier");
        while (outer && outer->kind == ScopeKind::TemplateParams) outer = outer->parent;
        const Node* const name = child_at(n, 1);
        if (outer && (outer->kind == ScopeKind::Namespace || outer->kind == ScopeKind::Global)
            && name && name->kind == NodeKind::NameRef)
            diag.error(loc_of(n), "an explicit object parameter belongs to a member function");
    }

    // ---- driver ------------------------------------------------------

    void walk(Node& n, Scope* outer, bool in_template, bool arity_only = false) {
        Scope* inner = scope_in(n, outer);
        if (!arity_only) check_explicit_object(n, outer);
        bool child_in_template = in_template;
        switch (n.kind) {
            // A template's body is checked at instantiation time, not
            // here: its parameter types are dependent, its calls deduce,
            // and its `case` labels can be non-type arguments.
            case NodeKind::TemplateDecl:
            case NodeKind::ConceptDecl:
            case NodeKind::RequiresExpr:
                child_in_template = true;
                break;
            default:
                break;
        }

        // This is a lexical name conflict, independent of template
        // substitution or expression viability.
        if (!arity_only) check_control_body_redeclarations(n);
        if (!in_template) {
            switch (n.kind) {
                case NodeKind::Root:
                case NodeKind::NamespaceBody:
                case NodeKind::Block:
                    if (!arity_only) check_region(n);
                    break;
                case NodeKind::SwitchStmt:
                    if (!arity_only) check_switch(n, inner);
                    break;
                case NodeKind::UsingDecl:
                    if (!arity_only) check_using_function_conflict(n, inner);
                    break;
                case NodeKind::CallExpr:
                    check_call_arity(n, inner);
                    break;
                default:
                    break;
            }
        }

        for (auto& c : n.children) {
            if (c) walk(*c, inner, child_in_template, arity_only);
        }
    }
};

}  // namespace

void validate_redefinitions(SymbolTable& st, Diagnostics& diag, Node& root) {
    for (const SourceLocation& source : st.incompatible_template_parameters()) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(source.line);
        loc.column = static_cast<std::uint32_t>(source.column);
        diag.error(loc, "incompatible template parameter list in class template redeclaration");
    }
    for (const SourceLocation& source : st.redefined_template_defaults()) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(source.line);
        loc.column = static_cast<std::uint32_t>(source.column);
        diag.error(loc, "redefinition of default template argument");
    }
    for (const auto& [source, what] : st.ill_formed_templates()) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(source.line);
        loc.column = static_cast<std::uint32_t>(source.column);
        diag.error(loc, what);
    }
    Checker ck{{}, st, diag, {}};
    ck.collect_language_linkage(root);
    collect_multiply_declared_classes(root, ck.class_head_counts, st.target_info());
    ck.walk(root, &st.root(), /*in_template=*/false);
}

// `case 1 + 1:` beside `case 2:`, `case k * 3:` beside `case 6:`.
void validate_case_values(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker ck{{}, st, diag, {}, true};
    ck.check_switches(root, &st.root());
}

// The early pass cannot count commas hidden in an unresolved template
// alternative. Reuse the same call checker once the resolver has chosen.
void validate_resolved_call_arity(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker ck{{}, st, diag, {}};
    collect_multiply_declared_classes(root, ck.class_head_counts, st.target_info());
    ck.walk(root, &st.root(), /*in_template=*/false, /*arity_only=*/true);
}
