#include "semantics/validate_const_correctness.h"

#include "semantics/validate_scalar_conversions.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/adl.h"
#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/lower_lambdas.h"
#include "semantics/object_class.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_pointer_init.h"
#include "semantics/value_category.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

using ast_helpers::child_at;   // #1052 D1 — one definition

bool is_assignment(const Node& n) {
    if (n.kind != NodeKind::BinaryOp) return false;
    switch (n.punct_id) {
        case PunctuatorId::Assign:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign:
            return true;
        default:
            return false;
    }
}

bool is_inc_dec(const Node& n) {
    if (n.kind != NodeKind::UnaryOp && n.kind != NodeKind::PostfixUnaryOp) {
        return false;
    }
    return n.punct_id == PunctuatorId::PlusPlus
           || n.punct_id == PunctuatorId::MinusMinus;
}

// `const` written on the entity itself, not on what it points to:
// `const int`, `const int&` and `int* const` all qualify; `const int*`
// qualifies the pointee, so the pointer stays mutable. A `constexpr`
// slot carries no `QualifiedType` wrapper at all and is therefore
// invisible here — deliberately, since that keeps the pass to the one
// spelling it can read exactly.
bool declared_const(const Node* type) {
    if (type && type->kind == NodeKind::ReferenceType) {
        type = child_at(*type, 0);
    }
    while (type && type->kind == NodeKind::QualifiedType) {
        if (type->keyword_id == KeywordId::Const) return true;
        type = child_at(*type, 0);
    }
    return false;
}

// The slot a pointer points at / a reference binds to has to be a
// concrete built-in scalar spelled out in the source. `auto`, `decltype`,
// class types and template parameters can all deduce or substitute to
// something const — `auto& r = c;` is `const int&` and perfectly legal —
// so none of them is judged. This is also what keeps the compiler's own
// `auto&&` range-for binding out of the pass's way.
bool concrete_builtin(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type && type->kind == NodeKind::BuiltinType
           && type->keyword_id != KeywordId::Auto;
}

const Node* declared_type_of(const Declaration& d) {
    const Node* decl = d.ast_node;
    if (!decl) return nullptr;
    if (decl->kind != NodeKind::VarDecl && decl->kind != NodeKind::ParamDecl
        && decl->kind != NodeKind::BitFieldDecl) {
        return nullptr;
    }
    return child_at(*decl, 0);
}

bool is_data_member(const Declaration& d) {
    return d.kind == DeclKind::Variable && d.owning_scope
           && d.owning_scope->kind == ScopeKind::Class
           && !d.is_static_member && !d.is_mutable_member;
}

// A member function whose shape this pass can read off the AST at face
// value: `(FuncDef|FuncDecl <ret> <name> (ParamList) …)` with an empty
// parameter list. Anything the parser folded differently is refused.
const Node* nullary_member_return_type(const Declaration& d) {
    if (d.kind != DeclKind::Function) return nullptr;
    const Node* fn = d.ast_node;
    if (!fn) return nullptr;
    if (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl) {
        return nullptr;
    }
    const Node* params = child_at(*fn, 2);
    if (!params || params->kind != NodeKind::ParamList) return nullptr;
    if (!params->children.empty()) return nullptr;
    return child_at(*fn, 0);
}

// `using X = …;` / `typedef … X;` — the type the alias stands for.
const Node* alias_target(const Declaration& d) {
    const Node* n = d.ast_node;
    if (!n) return nullptr;
    if (n->kind == NodeKind::UsingAliasDecl) return child_at(*n, 1);
    if (n->kind == NodeKind::TypedefDecl) return child_at(*n, 0);
    return nullptr;
}

// A written type slot together with the scope its spelling is read in.
struct WrittenType {
    const Node* type = nullptr;
    Scope* from = nullptr;
};

constexpr int kMaxAliasHops = 8;

bool builtin_scalar_type(const Node* type, bool& is_const, SymbolTable& st) {
    is_const = value_category::is_const_qualified_type(type);
    std::vector<NodePtr> held;
    for (int hops = 0; type && hops != 16; ++hops) {
        if (type->kind == NodeKind::ReferenceType) {
            type = child_at(*type, 0);
            is_const = value_category::is_const_qualified_type(type);
        } else if (type->kind == NodeKind::QualifiedType) {
            type = child_at(*type, 0);
        } else if (const Node* alias = value_category::alias_hop_through_pin(type)) {
            type = alias;
        } else if (type->kind == NodeKind::TemplateId && !tree_has_dependent_name_ref(*type)) {
            NodePtr named = alias_reduce_hook(st)(*type);   // an alias template
            if (!named) break;
            type = named.get();
            is_const = is_const || value_category::is_const_qualified_type(type);
            held.push_back(std::move(named));
        } else break;
    }
    return type && (type->kind == NodeKind::PointerType || concrete_builtin(type));
}

// #3096 / #888 — `t` (an inferred type) is, through references, cv and
// aliases, a pointer or an array: the operand of a BUILT-IN `*` / `[]`.
static bool pointer_or_array_type(const Node* t, SymbolTable& st) {
    std::vector<NodePtr> held;
    for (int hops = 0; t && hops != 16; ++hops) {
        if (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType) {
            t = child_at(*t, 0);
        } else if (const Node* alias = value_category::alias_hop_through_pin(t)) {
            t = alias;
        } else if (t->kind == NodeKind::TemplateId && !tree_has_dependent_name_ref(*t)) {
            held.push_back(alias_reduce_hook(st)(*t));   // an alias template
            t = held.back().get();
        } else break;
    }
    return t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType);
}

// #3096 / #888 — `*p` / `p[i]` whose operand `p` is provably a pointer
// or an array: the built-in indirection, whose result is an lvalue of
// the pointee / element type with ITS cv ([expr.unary.op]/1,
// [expr.sub]/2). A class operand (an overloaded `operator*` /
// `operator[]`), `i[p]` and anything whose operand type is unknown are
// not judged.
static bool builtin_indirection(const Node& e, SymbolTable& st, const Scope* scope) {
    const Node* operand = nullptr;
    if (e.kind == NodeKind::UnaryOp && e.punct_id == PunctuatorId::Star
        && e.children.size() == 1) {
        operand = child_at(e, 0);
    } else if (e.kind == NodeKind::SubscriptExpr && e.children.size() == 2) {
        operand = child_at(e, 0);
    }
    if (!operand) return false;
    NodePtr t = infer_type(*operand, st, scope, st.instance_registry());
    return pointer_or_array_type(t.get(), st);
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    bool deduced_mutations_only = false;
    // The DeclModifierList the node being walked sits in (its `constexpr`
    // / `extern`), or null.
    mutable const Node* modifiers_ = nullptr;
    // The LambdaExpr nodes that enclose the node being walked: a lambda's
    // ORIGINAL body is judged through its hoisted closure instead.
    mutable std::vector<const Node*> lambdas_;

    // Exactly one declaration for `name` as seen from `s`, or null.
    // Ambiguity and overload sets both mean "not pinned down".
    // `at` — the asking node's `tu_order`: a block-scope declaration
    // made after it is not visible there (#2612, lookup.h
    // `lookup_declared_before`).
    const Declaration* sole(std::string_view name, Scope* s,
                            std::uint32_t at = 0) const {
        if (name.empty()) return nullptr;
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup_declared_before(st, req, at);
        if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
        return res.candidates[0];
    }

    // A template parameter, or an alias template or a member type that is not read yet: no class,
    // no class template and no enumeration.
    bool may_name_argument(const Node& type, const Scope* scope) const {
        if (type.kind == NodeKind::BuiltinType || type.kind == NodeKind::PointerType) return false;
        // The member of a closure hoisted out of the template that its lambda is
        // in: no scope around it declares the parameter.
        const Node* const head = type.kind == NodeKind::QualifiedName ? child_at(type, 0) : &type;
        if (head && head->kind == NodeKind::NameRef && head->is_dependent) return true;
        LookupRequest req;
        const Node* last = nullptr;
        const auto add = [&](const Node* part) {
            if (part && part->kind == NodeKind::TemplateId) part = child_at(*part, 0);
            last = part;
            if (part && part->kind == NodeKind::NameRef) req.path.push_back(part->text);
            return part && part->kind == NodeKind::NameRef;
        };
        // `n::V<T>` has the template's name `n::V` for its head.
        const Node* named = type.kind == NodeKind::TemplateId ? child_at(type, 0) : &type;
        bool plain = named;
        if (named && named->kind == NodeKind::QualifiedName) {
            for (std::size_t i = 0; plain && i < named->children.size(); ++i)
                plain = add(named->children[i].get())
                    && (i + 1 == named->children.size() || named->children[i]->kind == NodeKind::NameRef);
        } else if (named) {
            plain = add(named);
        }
        const Declaration* d = plain && last ? last->resolved_decl : nullptr;
        if (plain && !d) {
            req.from_scope = const_cast<Scope*>(scope);
            const LookupResult res = lookup_declared_before(st, req, type.tu_order);
            if (res.candidates.size() == 1) d = res.candidates[0];
        }
        if (d && d->ast_node
            && (d->ast_node->kind == NodeKind::ClassDecl || d->ast_node->kind == NodeKind::EnumDecl)) return false;
        if (type.kind == NodeKind::NameRef) return d && d->kind == DeclKind::TemplateParam;
        return !class_decl_for_type(type, st, scope, st.instance_registry());
    }

    // `declared_const` for the type of `d`, or of a declaration in `scope`. The const of
    // `const L` with `using L = int&` is ignored ([dcl.ref]/1); so may be the one of a
    // `const T` in a template, whose instances the lowering judges.
    bool names_const(const Node* type, const Scope* scope) const {
        if (!declared_const(type)) return false;
        const Node* core = type;
        while (core && (core->kind == NodeKind::QualifiedType || core->kind == NodeKind::ReferenceType))
            core = child_at(*core, 0);
        if (!core || (core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
                      && core->kind != NodeKind::TemplateId && core->kind != NodeKind::DecltypeExpr))
            return true;
        const Node* named = core->kind == NodeKind::DecltypeExpr
            ? core : peel_type_alias_chain(core, st, scope, st.instance_registry());
        if (!named) named = core;
        if (may_name_argument(*named, scope)) return false;
        const NodePtr collapsed = collapsed_reference_argument(*type, st, scope);
        return !collapsed || declared_const(collapsed.get());
    }
    bool names_const(const Declaration& d) const {
        return names_const(declared_type_of(d), d.owning_scope);
    }

    // Constness belongs to the implicit object that owns this member.
    // A closure's const operator() does not make its captured outer this
    // const. Follow the same lexical closure edge as lookup, and match the
    // declaration through the class-only member set before reading cv.
    bool member_object_is_const(const Declaration& member, Scope* from) const {
        LambdaEdgeWalk edge;
        for (const Scope* scope = from; scope; scope = edge.next(scope)) {
            if (edge.skips(scope) || scope->kind != ScopeKind::Function) continue;
            const Node* fn = scope->ast_node;
            if (!fn || (fn->kind != NodeKind::FuncDef
                        && fn->kind != NodeKind::CtorDef
                        && fn->kind != NodeKind::DtorDef)) continue;
            const Scope* owner = scope->parent;
            while (owner && owner->kind == ScopeKind::TemplateParams) {
                owner = owner->parent;
            }
            if (!owner || owner->kind != ScopeKind::Class) continue;
            std::vector<Declaration*> members;
            class_own_member_set(owner, member.name, members);
            bool ambiguous = false;
            bool undecided = false;
            if (members.empty() && owner->owning_decl) {
                collect_class_base_members(owner->owning_decl, member.name,
                                           members, ambiguous, &undecided);
            }
            if (ambiguous || undecided || members.size() != 1
                || members[0] != &member) continue;
            return fn->kind == NodeKind::FuncDef
                && fn->keyword_id == KeywordId::Const;
        }
        return false;
    }

    // #2840 — may a function the operator expression `op` calls on a
    // const object of class `cls` bind it? For a class operand `c = x`,
    // `c += x`, `++c` call an operator function ([over.match.oper]/2-3),
    // and a const-qualified member — or a non-member taking `const C&` —
    // binds a const object ([over.match.funcs]/4); only the BUILT-IN
    // operators need a modifiable lvalue ([expr.assign]/1). False only
    // when every candidate provably cannot: the class's own `operator@`
    // members (for `=`; the implicit copy / move assignment is a
    // non-const member, [class.copy.assign]/2-4, and hides a base's), its
    // own or inherited ones otherwise, are all plain non-const,
    // non-template functions without an explicit object parameter, and —
    // for an operator other than `=`, which only a member may declare
    // ([over.ass]/1) — no non-member of that name is visible from the use
    // or declared in the class's own scope (a friend) or its enclosing
    // scope (ADL). Anything undecided answers true.
    bool class_operator_may_bind_const(const Declaration& cls, const Node& op,
                                       Scope* s) const {
        const std::string_view name = op_name_for_punct(op.punct_id);
        const Scope* body = class_scope_of(cls);
        if (name.empty() || !body) return true;
        const bool assign = op.punct_id == PunctuatorId::Assign;
        std::vector<Declaration*> members;
        class_own_member_set(body, name, members);
        bool ambiguous = false;
        bool undecided = false;
        if (members.empty() && !assign) {
            collect_class_base_members(&cls, name, members, ambiguous, &undecided);
        }
        if (ambiguous || undecided) return true;
        for (const Declaration* m : members) {
            if (!m || m->kind != DeclKind::Function || m->is_template
                || m->is_const_method || m->is_static_member
                || (assign && m->owning_scope != body)
                || (m->ast_node && ast_helpers::has_explicit_object_parameter(*m->ast_node))) {
                return true;
            }
        }
        if (assign) return false;
        if (const auto* own = body->find_direct(name); own && own->size() != members.size())
            return true;   // a friend declared in the class
        // A friend that only its definition in the class declares, a base's or
        // a specialization's too, is found by the operand alone.
        std::vector<const Node*> operands;
        for (const auto& c : op.children) if (c) operands.push_back(c.get());
        const AdlAssociated associated = associated_entities(operands, st, s, st.instance_registry());
        if (!adl_lookup_functions(name, associated.namespaces, associated.classes, s).empty()) return true;
        if (const Scope* home = cls.owning_scope) {
            while (home && home->kind == ScopeKind::TemplateParams) home = home->parent;
            if (home) {
                if (const auto* found = home->find_direct(name); found && !found->empty())
                    return true;
            }
        }
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        for (const Declaration* c : res.candidates) {
            if (!c || !c->owning_scope || c->owning_scope->kind != ScopeKind::Class)
                return true;
        }
        return res.is_ambiguous;
    }

    // The mutated entity of an assignment / `++` / `--`, when it is a
    // bare identifier or `this->m`. Every other target shape (member of
    // another object, subscript, dereference, call result, cast) is
    // reported as null and left alone.
    const Node* target_name(const Node* target, bool in_const_method) const {
        if (!target) return nullptr;
        if (target->kind == NodeKind::NameRef) return target;
        if (in_const_method && target->kind == NodeKind::MemberAccess
            && target->punct_id == PunctuatorId::Arrow) {
            const Node* obj = child_at(*target, 0);
            const Node* member = child_at(*target, 1);
            if (obj && obj->kind == NodeKind::ThisExpr && obj->children.empty() && member
                && member->kind == NodeKind::NameRef) {
                return member;
            }
        }
        return nullptr;
    }


    // The object the target `v`, `v.x`, `v[i]` of a mutation is in is a copy that a
    // `mutable` lambda around it made: a member of that closure, not of the one
    // around the lambda. The closure's own `operator()` is walked too.
    bool in_a_mutable_copy(const Node* target) const {
        while (target && (target->kind == NodeKind::ParenExpr || target->kind == NodeKind::SubscriptExpr
                          || (target->kind == NodeKind::MemberAccess && target->punct_id == PunctuatorId::Dot)))
            target = child_at(*target, 0);
        if (!target || target->kind != NodeKind::NameRef) return false;
        for (auto lambda = lambdas_.rbegin(); lambda != lambdas_.rend(); ++lambda) {
            const Node* const list = child_at(**lambda, 0);
            if (!list || list->kind != NodeKind::CaptureList) return false;
            for (const NodePtr& c : list->children) {
                const Node* const name = c && c->kind == NodeKind::Capture ? child_at(*c, 0) : nullptr;
                if (name && name->text == target->text && !c->is_pack)   // by reference: the one around it
                    return !lambda_call_operator_is_const(**lambda);
            }
        }
        return false;
    }

    // The class of `const auto p = P{};` and of `const Box<int> b;` is known
    // when types are deduced and instances are made.
    static bool class_is_read_later(const Node& type) {
        const Node* core = &type;
        while (core && (core->kind == NodeKind::QualifiedType || core->kind == NodeKind::ReferenceType))
            core = child_at(*core, 0);
        return core && (core->kind == NodeKind::TemplateId || ast_helpers::is_auto_builtin(*core));
    }

    // That object then: no operator of its class takes a constant.
    void check_const_class_object(const Node& op, Scope* s, bool in_const_method,
                                  const char* verb) const {
        const Node* name = target_name(child_at(op, 0), in_const_method);
        if (!name || name->text.empty() || diag.has_error_at(loc_of(*name))) return;
        const Declaration* d = sole(name->text, s, name->tu_order);
        const Node* type = d && d->kind == DeclKind::Variable ? declared_type_of(*d) : nullptr;
        const Declaration* cls = type ? class_decl_for_type(*type, st, s, st.instance_registry()) : nullptr;
        if (!cls || !names_const(*d) || class_operator_may_bind_const(*cls, op, s)) return;
        diag.error(loc_of(*name), "cannot " + std::string(verb) + " const variable '"
                                      + std::string(name->text) + "'");
    }

    void check_mutation(const Node& op, Scope* s, bool in_const_method,
                        const char* verb) const {
        // #2505 — a desugared INITIALIZATION spelled `=` (ast.h
        // `is_init_assign`: a coroutine frame's copy of a `const T&`
        // parameter) binds or constructs its target; it mutates nothing.
        if (op.is_init_assign || in_a_mutable_copy(child_at(op, 0))) return;
        if (deduced_mutations_only) {
            // The tree still holds a lambda's ORIGINAL body next to its
            // hoisted closure `operator()` (both are walked), so a `[*this]`
            // write is seen twice — once per copy; report it once.
            if (const Node* name = const_builtin_mutation_target(op, st, s)) {
                if (!diag.has_error_at(loc_of(*name))) {
                    diag.error(loc_of(*name), "cannot " + std::string(verb)
                        + " " + const_mutation_subject(*name));
                }
            } else if (const Node* rv = rvalue_builtin_mutation_target(op, s);
                       rv && !diag.has_error_at(loc_of(*rv))) {
                diag.error(loc_of(*rv), "cannot " + std::string(verb) + " an rvalue");
            } else {
                check_const_class_object(op, s, in_const_method, verb);
            }
            return;
        }
        // A class or enum RHS can supply a free compound operator.
        // The lowering mutation check knows when the built-in was selected;
        // the pre-resolution pass must not reject that overload first.
        if (is_assignment(op) && op.punct_id != PunctuatorId::Assign) {
            const Node* rhs = child_at(op, 1);
            NodePtr type = rhs ? infer_type(*rhs, st, s, st.instance_registry()) : nullptr;
            bool ignored = false;
            if (!builtin_scalar_type(type.get(), ignored, st)) return;
        }
        const Node* name = target_name(child_at(op, 0), in_const_method);
        // (A lambda's body is walked twice, see `lambdas_`.)
        if (!name || name->text.empty() || diag.has_error_at(loc_of(*name))) return;
        const Declaration* d = sole(name->text, s, name->tu_order);
        if (!d || d->kind != DeclKind::Variable) return;

        const Node* type = declared_type_of(*d);
        // #2840 — a CLASS object whose written type names a class with
        // an operator that may bind a const object is overload
        // resolution's to judge (its no-viable verdicts), not this pass's.
        const Declaration* cls = type
            ? class_decl_for_type(*type, st, s, st.instance_registry()) : nullptr;
        if (cls ? class_operator_may_bind_const(*cls, op, s) : type && class_is_read_later(*type)) {
            return;
        }
        if (names_const(*d)) {
            diag.error(loc_of(*name),
                       "cannot " + std::string(verb) + " const variable '"
                           + std::string(name->text) + "'");
            return;
        }
        // #2111 — const qualifies the member object, not a reference
        // member's referent. This also covers by-reference captures in
        // the now correctly const-qualified closure call operator.
        const Node* written = ast_helpers::peel_cv(type);
        if (in_const_method && written
            && (written->kind == NodeKind::NameRef || written->kind == NodeKind::QualifiedName
                || written->kind == NodeKind::TemplateId)) {
            if (const Node* named = peel_type_alias_chain(written, st, d->owning_scope, st.instance_registry()))
                written = named;
            if ((written->kind == NodeKind::NameRef || written->kind == NodeKind::QualifiedName
                 || written->kind == NodeKind::TemplateId) && may_name_argument(*written, d->owning_scope)) return;
        }
        const auto category = value_category::return_type_category(written);
        if (in_const_method && is_data_member(*d)
            && member_object_is_const(*d, s)
            && category != value_category::OpCallCategory::LValue
            && category != value_category::OpCallCategory::XValue) {
            diag.error(loc_of(*name),
                       "cannot " + std::string(verb) + " member '"
                           + std::string(name->text)
                           + "' from a const member function");
        }
    }

    // `T* p = &c;` and `T& r = c;` where `c` is a const variable and the
    // pointee / referent slot is not itself const. The declared type has
    // to be written out — an `auto` slot, a cast or a call in the
    // initializer all fail the shape test and are skipped.
    void check_binding(const Node& var, Scope* s) const {
        const Node* type = child_at(var, 0);
        const Node* init = child_at(var, 2);
        if (!type || !init) return;

        const Node* source = nullptr;
        const char* what = nullptr;
        if (type->kind == NodeKind::PointerType) {
            if (init->kind != NodeKind::UnaryOp
                || init->punct_id != PunctuatorId::Amp) {
                return;
            }
            source = child_at(*init, 0);
            what = "pointer to non-const";
        } else if (type->kind == NodeKind::ReferenceType) {
            source = init;
            what = "non-const reference";
        } else {
            return;
        }
        if (names_const(type, s)) return;  // `int* const` / `const int&`
        // The pointee / referent slot: const there makes the binding the
        // legal one, and anything deduced or dependent is not judged.
        const Node* inner = child_at(*type, 0);
        if (declared_const(inner) || !concrete_builtin(inner)) return;
        if (!source || source->kind != NodeKind::NameRef
            || source->text.empty()) {
            return;
        }
        const Declaration* d = sole(source->text, s, source->tu_order);
        if (!d || d->kind != DeclKind::Variable) return;
        if (!names_const(*d)) return;
        // A conversion function of a const object may return the reference
        // that binds ([dcl.init.ref]/5.1.2): `int& r = c;` with
        // `C::operator int&() const`.
        if (type->kind == NodeKind::ReferenceType
            && class_decl_for_type(*declared_type_of(*d), st, s, st.instance_registry())) {
            return;
        }

        diag.error(loc_of(*source),
                   "cannot bind " + std::string(what)
                       + " to const variable '" + std::string(source->text)
                       + "'");
    }

    // #888 — `T& r = e;` with `T` a written non-const built-in scalar or
    // pointer and `e` an lvalue whose INFERRED type is const: a member of
    // a const object (`cs.x`, `p->x` through a `const S*`), a built-in
    // `*p` / `p[i]` over a pointer to const, a constexpr name. A
    // non-const lvalue reference binds neither a const lvalue
    // ([dcl.init.ref]/5.1: `T` is less cv-qualified) nor a temporary
    // (/5.2-5.4 require a const reference), so the declaration is
    // ill-formed whatever `e`'s own type is; only its const is read. A
    // class `e` (a conversion function may yield a `T&`) is not judged.
    // #2498 — `T* p = &e;` is the same binding: `&e` of a const lvalue is a
    // `const T*`, which does not convert to `T*` ([conv.qual]) — `int* q =
    // &n;` for a data member `n` in a const member function.
    // The operand `e` of an ill-formed declaration, or null.
    const Node* const_lvalue_bound_by(const Node& var, const Scope* s) const {
        const Node* type = child_at(var, 0);
        while (type && type->kind == NodeKind::QualifiedType) type = child_at(*type, 0);
        const bool pointer = type && type->kind == NodeKind::PointerType;
        if (!type || (!pointer
                      && (type->kind != NodeKind::ReferenceType
                          || type->punct_id != PunctuatorId::Amp))) {
            return nullptr;
        }
        const Node* inner = child_at(*type, 0);
        if (declared_const(inner)) return nullptr;
        const Node* bare = inner;
        while (bare && bare->kind == NodeKind::QualifiedType) bare = child_at(*bare, 0);
        if (!bare || (bare->kind != NodeKind::PointerType && !concrete_builtin(bare))
            || (pointer && bare->keyword_id == KeywordId::Void)) {
            return nullptr;
        }
        const Node* src = ast_helpers::peel_parens(child_at(var, 2));
        if (pointer) {
            if (!src || src->kind != NodeKind::UnaryOp
                || src->punct_id != PunctuatorId::Amp || src->children.size() != 1) {
                return nullptr;
            }
            src = ast_helpers::peel_parens(child_at(*src, 0));
        }
        if (!src) return nullptr;
        const bool shape = src->kind == NodeKind::NameRef
            || src->kind == NodeKind::MemberAccess
            || ((src->kind == NodeKind::UnaryOp || src->kind == NodeKind::SubscriptExpr)
                && builtin_indirection(*src, st, s));
        if (!shape) return nullptr;
        NodePtr t = infer_type(*src, st, s, st.instance_registry());
        bool is_const = false;
        if (!builtin_scalar_type(t.get(), is_const, st)) return nullptr;
        if (!is_const && !expression_object_provably_const(*src, st, s)) return nullptr;
        return src;
    }

    static const char* const_binding_message(const Node& var) {
        const Node* type = child_at(var, 0);
        while (type && type->kind == NodeKind::QualifiedType) type = child_at(*type, 0);
        return type && type->kind == NodeKind::PointerType
            ? "cannot bind pointer to non-const to a const lvalue"
            : "cannot bind non-const reference to a const lvalue";
    }

    void check_deduced_binding(const Node& var, Scope* s) const {
        // `auto** p = &c;` that was not deduced is reported as that (validate_placeholders).
        if (child_at(var, 0) && type_has_auto_placeholder(*child_at(var, 0))) return;
        const Node* src = const_lvalue_bound_by(var, s);
        if (!src || diag.has_error_at(loc_of(*src))) return;
        diag.error(loc_of(*src), const_binding_message(var));
    }

    // #2542 — `T& r = e;` / `T&& r = e;` with a WRITTEN reference type
    // outside any template: the binding a call argument gets at a
    // parameter of that type, judged by the same proven verdict
    // (`reference_init_provably_ill_formed`, refbind S4) — a temporary
    // for a reference that cannot bind one (`unsigned& r = int_lv;`,
    // `const volatile unsigned& r = int_lv;`, [dcl.init.ref]/5.2), an
    // rvalue reference to a related lvalue (/5.4.4), a dropped cv
    // (/5.1). Run after the resolver, so the initializer's calls and
    // operators are pinned. A brace initializer, a lambda's original
    // body and a template body are not judged.
    void check_reference_init(const Node& var, Scope* s) const {
        if (var.children.size() != 3 || !lambdas_.empty() || scope_inside_template(s))
            return;
        const Node* type = child_at(var, 0);
        const Node* name = child_at(var, 1);
        const Node* init = child_at(var, 2);
        // A tuple-like structured binding's synthesized `r_i`
        // ([dcl.struct.bind]/4) and a compiler-named variable (`__sb_K`,
        // `__range`) are not the user's declarations.
        if (!type || !name || !init || type->kind != NodeKind::ReferenceType
            || name->kind != NodeKind::NameRef || name->text.empty()
            || name->text.substr(0, 2) == "__" || var.is_tuple_like_binding
            || init->kind == NodeKind::InitList) {
            return;
        }
        const Declaration* d = name->resolved_decl;
        if (!d) d = sole(name->text, s, name->tu_order);
        if (!d || d->kind != DeclKind::Variable || d->ast_node != &var) return;
        std::string why;
        if (!reference_init_provably_ill_formed(*type, *init, *d, st, s, why)) return;
        // One report per declaration (`check_deduced_binding` reads the
        // unparenthesised initializer).
        const Node* bare = ast_helpers::peel_parens(init);
        if (diag.has_error_at(loc_of(*init)) || (bare && diag.has_error_at(loc_of(*bare))))
            return;
        diag.error(loc_of(*init), why);
    }

    // `[&r = e]` declares `auto& r = e;` ([expr.prim.lambda.capture]/6).
    void check_reference_captures(const Node& lambda, Scope* s) const {
        if (scope_inside_template(s) || std::any_of(lambdas_.begin(), lambdas_.end(), [&](const Node* l) { return l != &lambda; }))
            return;
        for (const NodePtr& list : lambda.children) {
            if (!list || list->kind != NodeKind::CaptureList) continue;
            for (const NodePtr& c : list->children) {
                const Node* const name = c && c->kind == NodeKind::Capture && c->is_pack ? child_at(*c, 0) : nullptr;
                const Node* const init = name && name->kind == NodeKind::NameRef ? child_at(*c, 1) : nullptr;
                NodePtr of = init && init->kind != NodeKind::InitList
                    ? infer_operand_type(*init, st, s, st.instance_registry()) : nullptr;
                if (of && of->kind == NodeKind::ReferenceType) {
                    NodePtr referent = of->children.empty() ? nullptr : std::move(of->children[0]);
                    of = std::move(referent);
                }
                if (!of) continue;
                Node type;
                type.kind = NodeKind::ReferenceType;
                type.punct_id = PunctuatorId::Amp;
                type.start_loc = c->start_loc;
                type.children.push_back(std::move(of));
                Declaration declared;
                declared.kind = DeclKind::Variable;
                declared.name = name->text;
                declared.owning_scope = s;
                std::string why;
                if (reference_init_provably_ill_formed(type, *init, declared, st, s, why) && !diag.has_error_at(loc_of(*init)))
                    diag.error(loc_of(*init), why);
            }
        }
    }

    static bool has_keyword(const Node& mods, KeywordId keyword) {
        for (const auto& m : mods.children) {
            if (m && m->kind == NodeKind::TokenKw && m->keyword_id == keyword) return true;
        }
        return false;
    }

    // #1797 — a block-scope `const T x;` / `constexpr T x;` with no
    // initializer, `T` a built-in scalar or a pointer: a const object of
    // non-class type is never const-default-constructible ([dcl.init]/7,
    // "a program that calls for default-initialization of an object of a
    // const-qualified type T, T shall be a const-default-constructible
    // class type"), and a constexpr object shall be initialized
    // ([dcl.constexpr]/10). A class `T` (`const S s;` is valid with a
    // user-provided default constructor), an array, `auto`,
    // a dependent type, an `extern` declaration (`extern "C" const int
    // z;` too), a qualified name and a class scope (a static member
    // declaration) are not judged. A NAMESPACE-scope `const int z;` is a
    // definition too ([basic.def]/2), as ill-formed as the block-scope one.
    // A reference is one without `const` too ([dcl.ref]/5).
    void check_uninitialized_const(const Node& var, Scope* s,
                                   const Node* mods) const {
        if (var.children.size() != 2 || !s
            || (s->kind != ScopeKind::Block && s->kind != ScopeKind::Function
                && s->kind != ScopeKind::Namespace && s->kind != ScopeKind::Global
                && s->kind != ScopeKind::Class)) {
            return;
        }
        // #3199 — a static data member's in-class declaration is a
        // definition only when `inline` ([class.static.data]/4); a member
        // of a class template is instantiated on use.
        if (s->kind == ScopeKind::Class
            && (!mods || scope_inside_template(s)
                || !has_keyword(*mods, KeywordId::Static)
                || !has_keyword(*mods, KeywordId::Inline))) {
            return;
        }
        bool is_constexpr = false;
        if (mods) {
            for (const auto& m : mods->children) {
                if (!m || m->kind != NodeKind::TokenKw) continue;
                if (m->keyword_id == KeywordId::Extern) return;
                if (m->keyword_id == KeywordId::Constexpr) is_constexpr = true;
            }
        }
        const Node* type = child_at(var, 0);
        const Node* name = child_at(var, 1);
        if (!type || !name || name->kind != NodeKind::NameRef || name->text.empty()) return;
        if (type->kind == NodeKind::ReferenceType) {   // [dcl.ref]/5
            if (!diag.has_error_at(loc_of(*name)))
                diag.error(loc_of(*name), "the reference '" + std::string(name->text) + "' requires an initializer");
            return;
        }
        if (!is_constexpr && !declared_const(type)) return;
        const Node* bare = type;
        while (bare && bare->kind == NodeKind::QualifiedType) bare = child_at(*bare, 0);
        if (!bare || (bare->kind != NodeKind::PointerType && !concrete_builtin(bare))) {
            return;
        }
        // A lambda's body is walked twice — the original next to its
        // hoisted closure `operator()` — so report a declaration once.
        if (diag.has_error_at(loc_of(*name))) return;
        diag.error(loc_of(*name), std::string(is_constexpr ? "constexpr" : "const")
                                      + " variable '" + std::string(name->text)
                                      + "' requires an initializer");
    }

    // #1255 / #1483 — a plain non-static member function that is not
    // const-qualified: not viable for a const implicit object argument
    // ([over.match.funcs]/4-5). Templates, static members, const
    // members, an explicit object parameter and anything that is not a
    // written member function answer false.
    static bool plain_nonconst_member_function(const Declaration* d) {
        if (!d || d->kind != DeclKind::Function || d->is_template
            || d->is_static_member || d->is_const_method || !d->owning_scope
            || d->owning_scope->kind != ScopeKind::Class || !d->ast_node) {
            return false;
        }
        const Node& fn = *d->ast_node;
        if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) return false;
        return !ast_helpers::has_explicit_object_parameter(fn);
    }

    // #1255 — the innermost function enclosing `s` is a `const` member
    // function DEFINED in the class whose scope is `owner` (an
    // out-of-line definition, a constructor, a destructor or an explicit
    // object parameter answer false).
    static bool enclosing_const_member_of(const Scope* owner, const Scope* s) {
        for (const Scope* sc = s; sc; sc = sc->parent) {
            if (sc->kind != ScopeKind::Function) continue;
            const Node* fn = sc->ast_node;
            if (!fn || fn->kind != NodeKind::FuncDef || fn->keyword_id != KeywordId::Const
                || ast_helpers::has_explicit_object_parameter(*fn)) {
                return false;
            }
            const Scope* cls = sc->parent;
            while (cls && cls->kind == ScopeKind::TemplateParams) cls = cls->parent;
            return cls == owner;
        }
        return false;
    }

    // #1255 / #1483 — a call whose implicit object argument is provably
    // const and every candidate of which is a plain non-const member:
    //   * `m(args)` named bare in a const member function is
    //     `(*this).m(args)` ([class.mfct.non.static]/2) on a const
    //     object, when ordinary lookup finds nothing but such members of
    //     the class the const member function is defined in (ADL is not
    //     performed once a class member is found, [basic.lookup.argdep]/3);
    //   * `f(args)` on a variable whose written type is `const C` /
    //     `const C&` calls `C::operator()` ([over.call.object]/1), when
    //     `C` (own or inherited) declares only such `operator()`s and has
    //     no conversion function — so no surrogate call function.
    // A non-static member function that is not const-qualified is not
    // viable ([over.match.funcs]/4-5), so the call is ill-formed. Not
    // judged inside a template or a lambda's original body.
    void check_const_receiver_call(const Node& call, Scope* s, bool in_const_method) const {
        if (!lambdas_.empty() || scope_inside_template(s)) return;
        const Node* callee = child_at(call, 0);
        if (!callee || callee->kind != NodeKind::NameRef || callee->text.empty()) return;
        LookupRequest req;
        req.path.push_back(callee->text);
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup_declared_before(st, req, callee->tu_order);
        if (res.is_ambiguous || res.candidates.empty()) return;
        if (res.candidates.size() == 1 && res.candidates[0]
            && res.candidates[0]->kind == DeclKind::Variable) {
            check_const_callable_object(*callee, *res.candidates[0], s);
            return;
        }
        if (!in_const_method) return;
        const Scope* owner = nullptr;
        for (const Declaration* d : res.candidates) {
            if (!plain_nonconst_member_function(d)) return;
            if (owner && owner != d->owning_scope) return;
            owner = d->owning_scope;
        }
        if (!owner || !enclosing_const_member_of(owner, s)) return;
        if (diag.has_error_at(loc_of(*callee))) return;
        diag.error(loc_of(*callee), "cannot call non-const member function '"
                                        + std::string(callee->text)
                                        + "' from a const member function");
    }

    void check_const_callable_object(const Node& callee, const Declaration& var,
                                     Scope* s) const {
        const Node* type = declared_type_of(var);
        if (!type || !names_const(var)) return;
        const Declaration* cls = class_decl_for_type(*type, st, s, st.instance_registry());
        if (!cls || cls->is_template) return;
        const Scope* body = class_scope_of(*cls);
        if (!body || !class_provably_has_no_conversion_function(*cls, st)) return;
        std::vector<Declaration*> members;
        class_own_member_set(body, "operator()", members);
        bool ambiguous = false;
        bool undecided = false;
        if (members.empty()) {
            collect_class_base_members(cls, "operator()", members, ambiguous, &undecided);
        }
        if (ambiguous || undecided || members.empty()) return;
        for (const Declaration* d : members) {
            if (!plain_nonconst_member_function(d)) return;
        }
        if (diag.has_error_at(loc_of(callee))) return;
        diag.error(loc_of(callee), "cannot call non-const 'operator()' of const object '"
                                       + std::string(callee.text) + "'");
    }

    // #1896 — the target of a built-in `=` / `op=` / `++` / `--` that is
    // provably an RVALUE of scalar type: `f()` calling a function whose
    // declared return type is not a reference (a prvalue,
    // [expr.call]/14), or `g().m` naming a non-static, non-reference data
    // member of such a call's class prvalue (an xvalue, [expr.ref]/6.2).
    // A built-in assignment or increment needs a modifiable LVALUE
    // ([expr.assign]/1, [expr.pre.incr]/1). The callee must be a bare
    // name that ordinary lookup pins to ONE non-template function (no
    // overload set whose pick could return a reference); a class
    // operand, a member call, a functional cast and an unknown type are
    // not judged. Ordinary lookup is the whole candidate set only when
    // argument-dependent lookup adds nothing ([basic.lookup.argdep]/3):
    // every argument must be provably free of associated namespaces and
    // classes (a class or enum argument, or a pointer or reference to
    // one, may bring in an overload returning `T&` — a hidden friend, a
    // function of the enum's namespace), and the call must not sit in a
    // template, where a dependent call's ADL runs at instantiation.
    // Null otherwise.
    const Node* rvalue_builtin_mutation_target(const Node& op, Scope* s) const {
        if (op.is_init_assign
            || (op.resolved_decl && op.resolved_decl->kind == DeclKind::Function)) {
            return nullptr;
        }
        if (scope_inside_template(s)) return nullptr;
        const Node* target = ast_helpers::peel_parens(child_at(op, 0));
        if (!target) return nullptr;
        const InstanceRegistry* registry = st.instance_registry();
        const Node* call = target;
        const bool member = target->kind == NodeKind::MemberAccess
                            && target->punct_id == PunctuatorId::Dot;
        if (member) {
            call = ast_helpers::peel_parens(child_at(*target, 0));
            const Declaration* field = member_access_field_decl(*target, st, s, registry);
            if (!field || field->kind != DeclKind::Variable || field->is_static_member
                || !value_category::type_provably_non_reference(declared_type_of(*field))) {
                return nullptr;
            }
        }
        if (!call || call->kind != NodeKind::CallExpr) return nullptr;
        const Node* callee = child_at(*call, 0);
        if (!callee || callee->kind != NodeKind::NameRef || callee->text.empty()) return nullptr;
        const Node* args = child_at(*call, 1);
        if (args) {
            if (args->kind != NodeKind::ArgList) return nullptr;
            for (const auto& a : args->children) {
                if (!a || !argument_cannot_add_adl(st, *a, s)) return nullptr;
            }
        }
        const Declaration* fn = sole(callee->text, s, callee->tu_order);
        if (!fn || fn->kind != DeclKind::Function || fn->is_template || !fn->ast_node
            || (fn->ast_node->kind != NodeKind::FuncDef
                && fn->ast_node->kind != NodeKind::FuncDecl)) {
            return nullptr;
        }
        if (value_category::return_type_category(value_category::decl_return_slot(*fn))
            != value_category::OpCallCategory::PRValue) {
            return nullptr;
        }
        NodePtr type = infer_type(*target, st, s, registry);
        bool ignored = false;
        if (!builtin_scalar_type(type.get(), ignored, st)) return nullptr;
        if (member) {
            NodePtr object = infer_type(*call, st, s, registry);
            if (!object || !class_decl_for_type(*object, st, s, registry)) return nullptr;
        }
        if (is_assignment(op) && op.punct_id != PunctuatorId::Assign) {
            // A class or enum right operand may supply a free compound
            // operator taking the scalar by value.
            const Node* rhs = child_at(op, 1);
            NodePtr other = rhs ? infer_type(*rhs, st, s, registry) : nullptr;
            if (!builtin_scalar_type(other.get(), ignored, st)) return nullptr;
        }
        return target;
    }

    // ---- #518: mutation through a `const T&`-returning `operator*` -----
    //
    // The PRE segment has no types, so the whole chain below is name
    // lookup over WRITTEN spellings and bails at the first step that is
    // not pinned to exactly one declaration. That keeps the rule
    // one-sided: a `const_iterator` whose `reference` alias spells out
    // `const T&` is caught, and everything the pass cannot read exactly
    // — dependent receivers, deduced types, inherited or overloaded
    // `operator*`, a non-const receiver with two viable overloads —
    // stays silent.

    // Follow `using` / `typedef` hops while the slot is still a bare type
    // name that resolves to exactly one alias. The target is spelled where
    // the alias was declared, so the reading scope moves with it.
    WrittenType peel_aliases(const Node* type, Scope* from) const {
        for (int hop = 0; type && hop < kMaxAliasHops; ++hop) {
            const Node* bare = type;
            while (bare && bare->kind == NodeKind::QualifiedType) {
                bare = child_at(*bare, 0);
            }
            if (!bare || bare->kind != NodeKind::NameRef) break;
            const Declaration* d = sole(bare->text, from, bare->tu_order);
            if (!d || d->kind != DeclKind::Type) break;
            const Node* target = alias_target(*d);
            if (!target) break;
            type = target;
            if (d->owning_scope) from = d->owning_scope;
        }
        return {type, from};
    }

    // The slot is (after alias hops) a reference whose referent is
    // written `const`. `const T&` counts even with a dependent `T`:
    // the qualifier is on the spelling, not on the argument.
    bool provably_const_ref(const Node* type, Scope* from) const {
        WrittenType t = peel_aliases(type, from);
        const Node* n = t.type;
        while (n && n->kind == NodeKind::QualifiedType) n = child_at(*n, 0);
        if (!n || n->kind != NodeKind::ReferenceType) return false;
        return declared_const(n);
    }

    // Every `operator*()` `cls` declares directly returns a provably
    // const reference. An empty set (including an inherited operator,
    // which `find_direct` cannot see) is not a proof and returns false.
    bool deref_yields_const_ref(const Declaration& cls) const {
        const Scope* body = class_scope_of(cls);
        if (!body) return false;
        const auto* found = body->find_direct("operator*");
        if (!found || found->empty()) return false;
        for (const Declaration* d : *found) {
            if (!d) return false;
            const Node* ret = nullary_member_return_type(*d);
            if (!ret) return false;
            if (!provably_const_ref(ret, const_cast<Scope*>(body))) {
                return false;
            }
        }
        return true;
    }

    // The class of the value `*` is applied to, for the two shapes the
    // pass can pin down: a bare variable, and `c.m()` on a variable
    // declared const — where const-ness is what selects the overload.
    const Declaration* deref_operand_class(const Node& e, Scope* s) const {
        if (e.kind == NodeKind::NameRef) {
            return object_class_or_template(st, e, s, /*arrow=*/false);
        }
        if (e.kind != NodeKind::CallExpr) return nullptr;
        const Node* callee = child_at(e, 0);
        const Node* args = child_at(e, 1);
        if (!callee || callee->kind != NodeKind::MemberAccess) return nullptr;
        if (callee->punct_id != PunctuatorId::Dot) return nullptr;
        if (!args || args->kind != NodeKind::ArgList
            || !args->children.empty()) {
            return nullptr;
        }
        const Node* obj = child_at(*callee, 0);
        const Node* member = child_at(*callee, 1);
        if (!obj || obj->kind != NodeKind::NameRef) return nullptr;
        if (!member || member->kind != NodeKind::NameRef
            || member->text.empty()) {
            return nullptr;
        }
        const Declaration* var = sole(obj->text, s, obj->tu_order);
        if (!var || var->kind != DeclKind::Variable) return nullptr;
        const bool recv_const = names_const(*var);

        const Declaration* recv =
            object_class_or_template(st, *obj, s, /*arrow=*/false);
        if (!recv) return nullptr;
        const Scope* body = class_scope_of(*recv);
        if (!body) return nullptr;
        const auto* found = body->find_direct(member->text);
        if (!found || found->empty()) return nullptr;
        // Nullary member functions differ only in cv-qualification, so
        // "exactly one viable candidate" is the whole of overload
        // resolution here. A const receiver drops the non-const
        // overloads; a mutable one keeps both `begin()` and
        // `begin() const` viable, and ranking those is not this pass's
        // job — two survivors means "not pinned down".
        const Node* ret = nullptr;
        for (const Declaration* d : *found) {
            if (!d || d->kind != DeclKind::Function) return nullptr;
            if (recv_const && !d->is_const_method) continue;
            const Node* r = nullary_member_return_type(*d);
            if (!r) return nullptr;
            if (ret) return nullptr;
            ret = r;
        }
        if (!ret) return nullptr;
        WrittenType t = peel_aliases(ret, const_cast<Scope*>(body));
        if (!t.type) return nullptr;
        return class_named_by_type(st, *t.type, t.from);
    }

    void check_deref_mutation(const Node& op, Scope* s,
                              const char* verb) const {
        const Node* target = child_at(op, 0);
        if (!target || target->kind != NodeKind::UnaryOp
            || target->punct_id != PunctuatorId::Star) {
            return;
        }
        const Node* operand = child_at(*target, 0);
        if (!operand) return;
        const Declaration* cls = deref_operand_class(*operand, s);
        if (!cls || !deref_yields_const_ref(*cls)) return;
        diag.error(loc_of(*target),
                   "cannot " + std::string(verb)
                       + " the const reference returned by '"
                       + std::string(cls->name) + "::operator*'");
    }

    void walk(Node& n, Scope* outer, bool in_const_method) const {
        Scope* s = st.scope_for(&n);
        if (!s) s = outer;
        bool inner_const = in_const_method;
        switch (n.kind) {
            // A nested class body starts a fresh context: its members are
            // not the enclosing const method's members.
            case NodeKind::ClassDecl:
                inner_const = false;
                break;
            case NodeKind::FuncDef:
            case NodeKind::CtorDef:
            case NodeKind::DtorDef:
                inner_const = n.keyword_id == KeywordId::Const;
                break;
            case NodeKind::VarDecl:
                if (!deduced_mutations_only) {
                    check_binding(n, s);
                    check_uninitialized_const(n, s, modifiers_);
                } else {
                    check_deduced_binding(n, s);
                    check_reference_init(n, s);
                }
                break;
            case NodeKind::LambdaExpr:
                if (deduced_mutations_only) check_reference_captures(n, s);
                break;
            case NodeKind::CallExpr:
                if (!deduced_mutations_only) check_const_receiver_call(n, s, in_const_method);
                break;
            default:
                if (is_assignment(n)) {
                    check_mutation(n, s, in_const_method, "assign to");
                    if (!deduced_mutations_only)
                        check_deref_mutation(n, s, "assign to");
                } else if (is_inc_dec(n)) {
                    check_mutation(n, s, in_const_method, "modify");
                    if (!deduced_mutations_only)
                        check_deref_mutation(n, s, "modify");
                }
                break;
        }
        if (n.kind == NodeKind::LambdaExpr) lambdas_.push_back(&n);
        for (auto& c : n.children) {
            if (!c) continue;
            const Node* saved = modifiers_;
            modifiers_ = n.kind == NodeKind::DeclModifierList ? &n : nullptr;
            walk(*c, s, inner_const);
            modifiers_ = saved;
        }
        if (n.kind == NodeKind::LambdaExpr) lambdas_.pop_back();
    }
};

}  // namespace

void validate_const_correctness(SymbolTable& st, Diagnostics& diag,
                                Node& root) {
    Checker ck{st, diag};
    ck.walk(root, &st.root(), false);
}

void validate_deduced_const_mutations(SymbolTable& st, Diagnostics& diag,
                                      Node& root) {
    Checker ck{st, diag, true};
    ck.walk(root, &st.root(), false);
}

const Node* instance_binding_error(const Node& var, SymbolTable& st,
                                   Scope* scope, Diagnostics& diag,
                                   std::string& why) {
    if (var.children.size() != 3 || tree_has_dependent_name_ref(var)) return nullptr;
    const Checker ck{st, diag, true};
    if (const Node* src = ck.const_lvalue_bound_by(var, scope)) {
        why = Checker::const_binding_message(var);
        return src;
    }
    const Node* type = child_at(var, 0);
    const Node* name = child_at(var, 1);
    const Node* init = child_at(var, 2);
    if (!type || !name || !init || type->kind != NodeKind::ReferenceType
        || name->kind != NodeKind::NameRef || init->kind == NodeKind::InitList
        || var.is_tuple_like_binding) {
        return nullptr;
    }
    const Declaration* decl = name->resolved_decl;
    if (!decl) decl = ck.sole(name->text, scope, name->tu_order);
    if (!decl || decl->kind != DeclKind::Variable || decl->ast_node != &var) {
        return nullptr;
    }
    if (reference_init_provably_ill_formed(*type, *init, *decl, st, scope, why)) return init;
    why = reference_binds_nothing(var, st, scope, diag);
    return why.empty() ? nullptr : init;
}

bool returns_const_builtin_lvalue(const Node& fn, SymbolTable& st) {
    if ((fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) || !child_at(fn, 0)) return false;
    bool is_const = false;
    return builtin_scalar_type(child_at(fn, 0), is_const, st) && is_const;
}

std::string const_mutation_subject(const Node& target) {
    if (target.kind == NodeKind::NameRef && !target.text.empty())
        return "const variable '" + std::string(target.text) + "'";
    return "a const lvalue";
}

const Node* const_builtin_mutation_target(const Node& op, SymbolTable& st,
                                          const Scope* scope, bool builtin_selected) {
    if ((!is_assignment(op) && !is_inc_dec(op))
        || (op.resolved_decl && op.resolved_decl->kind == DeclKind::Function))
        return nullptr;
    const Node* name = ast_helpers::peel_parens(child_at(op, 0));
    if (!name) return nullptr;
    const bool indirection = (name->kind == NodeKind::UnaryOp
                              || name->kind == NodeKind::SubscriptExpr)
                             && builtin_indirection(*name, st, scope);
    if (name->kind != NodeKind::NameRef && name->kind != NodeKind::MemberAccess
        && !indirection) return nullptr;
    NodePtr type = infer_type(*name, st, scope, st.instance_registry());
    bool is_const = false;
    if (!builtin_scalar_type(type.get(), is_const, st)) return nullptr;
    is_const = is_const || expression_object_provably_const(*name, st, scope);
    if (!is_const) return nullptr;
    if (!builtin_selected && is_assignment(op) && op.punct_id != PunctuatorId::Assign) {
        const Node* rhs = child_at(op, 1);
        if (!rhs) return nullptr;
        NodePtr other = infer_type(*rhs, st, scope, st.instance_registry());
        bool ignored = false;
        // A class or enum RHS may supply a free overloaded operator.
        if (!builtin_scalar_type(other.get(), ignored, st)) return nullptr;
    }
    return name->kind == NodeKind::MemberAccess ? child_at(*name, 1) : name;
}
