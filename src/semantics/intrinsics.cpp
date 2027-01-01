#include "semantics/fold_variable_templates.h"
#include "semantics/requirement_parameters.h"
#include "semantics/adl.h"
#include "semantics/intrinsics.h"

#include "semantics/ast_helpers.h"
#include "semantics/ast_layout.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "ir/softfloat.h"
#include "semantics/aggregate.h"
#include "semantics/builtin_kinds.h"
#include "semantics/constraint.h"
#include "semantics/bind_capture_types.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/instantiate_internal.h"
#include "semantics/lookup.h"
#include "semantics/lower_lambdas.h"
#include "semantics/object_class.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/overload_internal.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/types_over_calls.h"
#include "semantics/validate_member_access.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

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

// Name of the namespace a `ScopeKind::Namespace` scope stands for.
// Scopes carry no name of their own — the spelling lives on the
// `NamespaceDecl` they were built from (scope_builder binds it as
// `ast_node`). Empty for anything that isn't a named namespace scope
// (anonymous namespaces included).
std::string_view namespace_scope_name(const Scope& s) {
    if (s.kind != ScopeKind::Namespace || !s.ast_node) return {};
    const Node& nd = *s.ast_node;
    if (nd.kind != NodeKind::NamespaceDecl || nd.children.empty()) return {};
    const Node& nm = *nd.children[0];
    if (nm.kind != NodeKind::NameRef) return {};
    return nm.text;
}

// True when `d` was declared inside `namespace std { namespace meta
// { … } }` — i.e. it really is one of the reflection metafunctions
// the folder is allowed to replace, and not a same-named user
// declaration.
bool declared_in_std_meta(const Declaration& d) {
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (namespace_scope_name(*s) != "meta") continue;
        for (const Scope* p = s->parent; p; p = p->parent) {
            if (namespace_scope_name(*p) == "std") return true;
        }
        return false;
    }
    return false;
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

// #954 — the ONE answer to "which Declaration does this type-shape node
// name?", for every alias walk in this file.
//
// Three walks peel `using` / `typedef` chains here — the file-scope
// `peel_type_alias_global` below, the trait matcher's big
// `peel_type_alias` lambda, and the decltype-exposing `walk_aliases`
// lambda — and all three start by answering this question. They used
// to answer it with three hand-copied blocks, and the copies drifted:
// `walk_aliases` was missing the post-substitute leg, so
// `is_integral_v<Box<int>::size_type>` (a member alias of a class
// TEMPLATE, whose chain ends in `decltype(sizeof(0))`) was a silent
// FALSE while the identical alias on a non-template class answered
// true. One function, three callers, no fourth drift.
//
// Two ways a name reaches its Declaration:
//   1. `resolved_decl`, pinned on the node itself or on a
//      QualifiedName's trailing component by `mark_dependent_names`.
//   2. The post-substitute case: a `QualifiedName(base, member)` left
//      by instantiation or concept-body substitution may have NEITHER
//      pinned even though `base` resolves to a concrete class. Walk
//      into that class's scope and look the trailing component up
//      directly. A `TemplateId` base is peeled to its head leaf first,
//      and a class template's `introduced_scope` is its
//      TemplateParams scope, so descend to the Class scope inside it.
//
// Deliberately conservative: a lookup that misses or ambiguates
// returns null, and the caller keeps the node unpeeled.
const Declaration* type_node_decl(const Node* t) {
    if (!t) return nullptr;
    if ((t->kind == NodeKind::NameRef
          || t->kind == NodeKind::QualifiedName)
        && t->resolved_decl) {
        return t->resolved_decl;
    }
    if (t->kind == NodeKind::QualifiedName
        && !t->children.empty()
        && t->children.back()
        && t->children.back()->resolved_decl) {
        return t->children.back()->resolved_decl;
    }
    if (t->kind != NodeKind::QualifiedName
        || t->children.size() < 2
        || !t->children.front()
        || !t->children.back()
        || t->children.back()->kind != NodeKind::NameRef) {
        return nullptr;
    }
    const Node* base_n = t->children.front().get();
    if (base_n->kind == NodeKind::TemplateId
        && !base_n->children.empty()
        && base_n->children[0]) {
        base_n = base_n->children[0].get();
    }
    const Declaration* base_decl = nullptr;
    if (base_n && base_n->resolved_decl) {
        base_decl = base_n->resolved_decl;
    } else if (base_n
               && base_n->kind == NodeKind::QualifiedName
               && !base_n->children.empty()
               && base_n->children.back()) {
        base_decl = base_n->children.back()->resolved_decl;
    }
    if (!base_decl || base_decl->kind != DeclKind::Type
        || !base_decl->introduced_scope) {
        return nullptr;
    }
    const Scope* member_scope = base_decl->introduced_scope;
    if (member_scope->kind == ScopeKind::TemplateParams) {
        for (Scope* sc : member_scope->children) {
            if (sc && sc->kind == ScopeKind::Class) {
                member_scope = sc;
                break;
            }
        }
    }
    const auto* hit = member_scope->find_direct(t->children.back()->text);
    if (hit && hit->size() == 1) return hit->front();
    return nullptr;
}

// File-level peel-aliases helper. Mirrors the local lambda used
// inside the trait matcher: walks `using` / `typedef` aliases via
// `resolved_decl`. Also handles the post-substitute QualifiedName
// case where the substituted base resolves to a class type but the
// QualifiedName itself isn't pinned — looks up the trailing
// component in the base's class scope.
const Node* peel_type_alias_global(const Node* t) {
    for (int depth = 0; t && depth < 16; ++depth) {
        const Declaration* d = type_node_decl(t);
        if (!d || !d->ast_node) return t;
        const Node& an = *d->ast_node;
        const Node* target = nullptr;
        if (an.kind == NodeKind::UsingAliasDecl
            && an.children.size() >= 2) {
            target = an.children[1].get();
        } else if (an.kind == NodeKind::TypedefDecl
                    && !an.children.empty()) {
            target = an.children[0].get();
        }
        if (!target) return t;
        t = target;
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
    // #2898 — `G<long>::E`: ordinary lookup cannot walk a template-id
    // component; the member is the materialised instance's.
    if (qualified_name_has_template_id(name)) {
        return qualified_member_type_decl(name, st, from_scope);
    }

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

// The declared return type of the function a callee name refers to,
// or null when the name doesn't unambiguously name one.
//
// `decltype(f(args))` needs this because a `decltype` operand is never
// resolved as a call — it is a type, so overload resolution leaves no
// pin on the CallExpr and `infer_type` has nothing to answer from.
// Looking the callee up from the enclosing scope closes that gap
// ([dcl.type.decltype]/1).
//
// "Unambiguously" is deliberately strict: an overload SET needs the
// arguments to pick from, which is overload resolution's job and not
// the fold's, so it is rejected. An ordinary redeclaration is not an
// overload set though — a prototype plus its definition are two
// Declarations of one function — so candidates that agree on their
// return type answer, and only a genuine disagreement declines.

// #2717 — does a `decltype` operand hold an operator expression that
// nothing has pinned yet and that an OPERATOR FUNCTION could still
// answer: `w[0]`, `*it`, `a + b` over a class or enumeration operand
// whose `operator@` candidate set is not provably empty of viable
// functions ([over.match.oper]/3.1-3.2, [over.sub]/1 — members only for
// a subscript). Such an expression is a call, and the authority can
// answer it only once that function is known — through the unevaluated
// ranker (`unevaluated_member_operator_type`) or, when the ranker
// cannot see the members yet (`W<int>::operator[]` before `W<int>` is
// instantiated, which `operator_candidates` reports as an incomplete
// set), from resolve_overloads' pin.
//
// The candidate question is the operator resolution's own
// (`operator_candidates`, #2509), asked as every other "no user
// operator applies" reader asks it: `complete && !any_viable` is the
// built-in operator. A built-in operator — over a fundamental, pointer
// or array operand, or over a class with no `operator@` at all, reached
// through a conversion function (`struct S { operator int() const; }`,
// `s + 1`) — never gets a pin, so a decline over it would be permanent
// (the #2717 review): it is not counted, and the fold answers as
// it did before.
//
// The decline is bounded by the pipeline's LAST fold (`t_final_fold`):
// `operator_candidates` counts a template candidate as possibly viable
// (`std::true_type{} + 1` sees std's `operator+` templates through
// ADL), and a pin that has not come by then never will — that pass
// answers as the fold did before this decline existed.
thread_local bool t_final_fold = false;
// Where `destructor_callable` notes that a class is not known yet.
thread_local bool* t_destructor_waits = nullptr;

struct FinalFoldScope {
    bool saved;
    explicit FinalFoldScope(bool final_pass) : saved(t_final_fold) {
        if (final_pass) t_final_fold = true;
    }
    ~FinalFoldScope() { t_final_fold = saved; }
    FinalFoldScope(const FinalFoldScope&) = delete;
    FinalFoldScope& operator=(const FinalFoldScope&) = delete;
};

bool has_unpinned_operator_call(const Node& n, SymbolTable& st,
                                const Scope* scope) {
    if (n.kind == NodeKind::DecltypeExpr) return false;
    const bool subscript = n.kind == NodeKind::SubscriptExpr;
    const bool postfix = n.kind == NodeKind::PostfixUnaryOp;
    const bool op = subscript || postfix
        || n.kind == NodeKind::UnaryOp
        || n.kind == NodeKind::BinaryOp;
    bool all_children = !n.children.empty();
    for (const auto& c : n.children) all_children = all_children && c;
    if (op && !n.resolved_decl && all_children) {
        // Only a class or enumeration operand (seen through references,
        // cv and alias spellings) can have an `operator@` candidate the
        // written operands select; a type nothing names is left to the
        // fold, as before.
        auto peel = [](const Node* t) {
            while (t && (t->kind == NodeKind::ReferenceType
                         || t->kind == NodeKind::QualifiedType)) {
                t = t->children.empty() ? nullptr : t->children[0].get();
            }
            return t;
        };
        auto names_class_or_enum = [&](const Node& operand) {
            NodePtr ot = infer_unevaluated_type(operand, st, scope);
            const Node* o = peel(ot.get());
            if (o && (o->kind == NodeKind::NameRef
                      || o->kind == NodeKind::QualifiedName
                      || o->kind == NodeKind::TemplateId)) {
                if (const Node* pv = peel(
                        peel_type_alias_chain(o, st, scope, nullptr))) {
                    o = pv;
                }
            }
            return o && (o->kind == NodeKind::NameRef
                         || o->kind == NodeKind::QualifiedName
                         || o->kind == NodeKind::TemplateId);
        };
        const std::string_view name = subscript
            ? std::string_view("operator[]")
            : op_name_for_punct(n.punct_id);
        if (!name.empty() && names_class_or_enum(*n.children[0])) {
            // The operands as the candidates see them: `a[i]` is
            // `(a).operator[](i)`, `a@` (postfix) `(a).operator@(0)`
            // ([over.inc]/1).
            std::vector<const Node*> args;
            for (const auto& c : n.children) args.push_back(c.get());
            Node zero;
            if (postfix) {
                zero.kind = NodeKind::IntegerLit;
                zero.text = "0";
                zero.int_value = 0;
                zero.start_loc = n.start_loc;
                zero.end_loc = n.end_loc;
                args.push_back(&zero);
            }
            const OperatorCandidates cands =
                operator_candidates(st, args, scope, name, nullptr);
            if (!cands.complete || cands.any_viable) return true;
        }
        // #2597 — `x <=> y` also has the SYNTHESIZED candidates of
        // `y <=> x` ([over.match.oper]/3.4.3): with no `operator<=>`
        // that takes `x` first, `a <=> b` selects `B::operator<=>(const
        // A&)` reversed, and is `0 <=> (b <=> a)` — typed by that
        // operator's result, which only its pin answers.
        if (n.kind == NodeKind::BinaryOp
            && n.punct_id == PunctuatorId::Spaceship
            && names_class_or_enum(*n.children[1])) {
            const OperatorCandidates reversed = operator_candidates(
                st, {n.children[1].get(), n.children[0].get()}, scope, name,
                nullptr);
            if (!reversed.complete || reversed.any_viable) return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && has_unpinned_operator_call(*c, st, scope)) return true;
    }
    return false;
}

// #2755 — does a `decltype` operand name a member THROUGH ITS CLASS
// anywhere in it: a class member access (`p.v`, `pp->v`, `n.m.v`, the
// `p.v` of `p.v + 1`) or a qualified name whose qualifier is a
// template-id (`P<long>::si`). The member's declared type
// ([dcl.type.decltype]/1.1) is the INSTANCE's — the primary's pattern
// spells it in the primary's own parameters (`T v;`), and a partial or
// explicit specialisation may declare it differently or not at all —
// so before `instantiate_all` has made the instance the authority has
// nothing to look in. This is only the FILTER; the decline below asks
// the authority and declines only when it has no answer.
bool names_member_through_class(const Node& operand) {
    if (operand.kind == NodeKind::MemberAccess) return true;
    if (operand.kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i + 1 < operand.children.size(); ++i) {
            if (operand.children[i]
                && operand.children[i]->kind == NodeKind::TemplateId) {
                return true;
            }
        }
    }
    for (const auto& c : operand.children) {
        if (c && names_member_through_class(*c)) return true;
    }
    return false;
}

// Does the type `n` name something that no declaration is known for?
bool holds_unbound_type_name(const Node& n) {
    if (n.kind == NodeKind::NameRef) return !n.resolved_decl && !n.text.empty();
    if (n.kind == NodeKind::QualifiedName || n.kind == NodeKind::DecltypeExpr) return false;
    return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_unbound_type_name(*c); });
}

bool names_template_id(const Node& n) {
    if (n.kind == NodeKind::TemplateId) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_template_id(*c); });
}

bool contains_dependent_node(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && contains_dependent_node(*c)) return true;
    }
    return false;
}

// #2755 — the ONE question a trait fold asks of each argument before
// it may commit: does the argument's type tree hold a `decltype` whose
// answer is not available YET because its operand names a member
// through its class (above)? The walk reaches every place such a
// `decltype` can sit in a written argument — the argument itself, a
// cv / pointer / reference / array wrapper, a template argument
// (`Box<decltype(p.v)>`, `remove_cvref_t<decltype(p.v)>`), the target
// of a plain alias it names (`using A = decltype(p.v);` then
// `remove_cvref_t<A>`), the operand of another `decltype` — and, for
// each such `decltype`, the authority's answer: none, or an answer
// that still holds such a `decltype` (`decltype(x)` for
// `decltype(p.v) x;`). That absence was read as "not this type": the
// traits compare a raw `DecltypeExpr` structurally, so
// `__is_same(decltype(p.v)*, long*)` committed false for `P<long> p`.
// One-sided: an operand the authority answers (a member of a
// non-template class, an instance already made) never declines, and a
// dependent operand is left to the fold's own dependence bail. The
// caller asks only before the pipeline's last fold (`t_final_fold`),
// which answers as the fold always did, so the decline is bounded.
// `seen` holds every alias / variable declaration already followed: a
// second visit adds nothing (a DAG of aliases is walked once, and a
// valid program holds no alias cycle). `depth` counts the alias targets
// and answers followed; past the bound the walk DECLINES rather than
// answers, so a long chain only delays the fold to the final pass,
// which answers as the fold always did — never a silent `false`.
bool holds_unanswered_member_decltype(
        const Node& t, SymbolTable& st, const Scope* scope,
        std::unordered_set<const Declaration*>& seen, int depth) {
    if (depth > 64) return true;
    if (t.kind == NodeKind::DecltypeExpr && t.children.size() == 1
        && t.children[0] && names_member_through_class(*t.children[0])
        && !contains_dependent_node(*t.children[0])) {
        NodePtr ty = infer_decltype_type(t, st, scope);
        if (!ty) return true;
        return holds_unanswered_member_decltype(*ty, st, scope, seen,
                                                depth + 1);
    }
    // Wave d13 residue — `decltype(gl(0))` of a function whose return
    // type is still to be deduced (`auto gl(int k) { return k * 3L; }`):
    // its answer is that deduction's, which `resolve_auto_types` makes
    // after every fold but the last; until then the declared `auto` is
    // no type, and `__is_same(box<decltype(gl(0))>, box<long>)` (an
    // alias `RL` of it, a template argument) compared the raw
    // `DecltypeExpr` structurally and committed false.
    if (t.kind == NodeKind::DecltypeExpr && t.children.size() == 1
        && t.children[0]) {
        const Node* op = t.children[0].get();
        while (op->kind == NodeKind::ParenExpr && op->children.size() == 1
               && op->children[0]) {
            op = op->children[0].get();
        }
        if (op->kind == NodeKind::CallExpr && !op->children.empty()
            && op->children[0] && !contains_dependent_node(*op)) {
            const Node* ret = unique_callee_return_type(
                *op->children[0], st, const_cast<Scope*>(scope));
            if (ret && type_contains_auto_anchor(*ret)) return true;
        }
        // The same of a function template or a function object, and of an
        // operator: no answer, or one that names such a `decltype`
        // (`common_comparison_category_t<decltype(f(a)), …>`).
        if ((op->kind == NodeKind::CallExpr || op->kind == NodeKind::BinaryOp
             || op->kind == NodeKind::UnaryOp)
            && !contains_dependent_node(*op)) {
            NodePtr ty = infer_decltype_type(t, st, scope, st.instance_registry());
            if (!ty || type_contains_auto_anchor(*ty)) return true;
            return holds_unanswered_member_decltype(*ty, st, scope, seen, depth + 1);
        }
    }
    // `decltype(x)` for a variable declared `decltype(p.v) x;`: its
    // answer is that declared type, so the question is asked of it.
    if (t.kind == NodeKind::DecltypeExpr && t.children.size() == 1
        && t.children[0]) {
        const Node* op = t.children[0].get();
        while (op->kind == NodeKind::ParenExpr && op->children.size() == 1
               && op->children[0]) {
            op = op->children[0].get();
        }
        const Declaration* d =
            op->kind == NodeKind::NameRef ? op->resolved_decl : nullptr;
        // A name `[v]` declares in the lambda as written: the closure's member
        // is what has the type, `T` of the instance in a template.
        if (d && d->ast_node && d->ast_node->kind == NodeKind::Capture) return true;
        if (d && d->ast_node && seen.insert(d).second
            && (d->ast_node->kind == NodeKind::VarDecl
                || d->ast_node->kind == NodeKind::ParamDecl
                || d->ast_node->kind == NodeKind::FieldDecl)
            && !d->ast_node->children.empty() && d->ast_node->children[0]
            && holds_unanswered_member_decltype(*d->ast_node->children[0],
                                                st, scope, seen, depth + 1)) {
            return true;
        }
    }
    // A plain alias (`using A = decltype(p.v);`, `typedef … A;`) names
    // its target; an alias TEMPLATE's pattern is written in its own
    // parameters and reaches the argument only through them, which
    // this walk visits where they are written.
    if (t.kind == NodeKind::NameRef || t.kind == NodeKind::QualifiedName) {
        const Declaration* d = type_node_decl(&t);
        std::size_t k = 0;
        if (!d && t.kind == NodeKind::QualifiedName)   // `ns::It::value_type` (#1945)
            d = declaration_past_namespaces(t, st, k);
        if (d && !d->is_template && d->ast_node && seen.insert(d).second) {
            const Node& an = *d->ast_node;
            const Node* target = nullptr;
            if (an.kind == NodeKind::UsingAliasDecl
                && an.children.size() >= 2) {
                target = an.children[1].get();
            } else if (an.kind == NodeKind::TypedefDecl
                       && !an.children.empty()) {
                target = an.children[0].get();
            }
            if (target && target != &t
                && holds_unanswered_member_decltype(*target, st, scope, seen,
                                                    depth + 1)) {
                return true;
            }
        }
    }
    // An alias-template id is the type it is an alias of.
    if (t.kind == NodeKind::TemplateId && !contains_dependent_node(t)) {
        if (NodePtr target = try_reduce_alias_template_id(t, st)) {
            return holds_unanswered_member_decltype(*target, st, scope, seen, depth + 1);
        }
    }
    // A member alias of a class-template SPECIALISATION (`Arr<3>::NT`,
    // `S<int>::A`): its target is written in the class's scope, where a
    // `decltype` names the class's own members (`using A = decltype(a);`,
    // `Id<decltype(n)>`). Read the way the key speller reads it (the
    // primary substituted, the members qualified by the head —
    // `decltype(Arr<3>::n)`), which is the member-through-class shape
    // the first arm declines until the instance exists.
    if (t.kind == NodeKind::QualifiedName && t.children.size() >= 2) {
        bool through_template_id = false;
        for (std::size_t i = 0; i + 1 < t.children.size(); ++i) {
            if (t.children[i]
                && t.children[i]->kind == NodeKind::TemplateId) {
                through_template_id = true;
            }
        }
        if (through_template_id && !contains_dependent_node(t)) {
            if (NodePtr target = reduce_member_alias_for_key(t, st)) {
                if (holds_unanswered_member_decltype(*target, st, scope, seen,
                                                     depth + 1)) {
                    return true;
                }
            }
        }
    }
    for (const auto& c : t.children) {
        if (c && holds_unanswered_member_decltype(*c, st, scope, seen,
                                                  depth)) {
            return true;
        }
    }
    return false;
}

bool holds_unanswered_member_decltype(const Node& t, SymbolTable& st,
                                      const Scope* scope) {
    std::unordered_set<const Declaration*> seen;
    return holds_unanswered_member_decltype(t, st, scope, seen, 0);
}
}  // namespace

bool in_final_fold() { return t_final_fold; }

const Node* unique_callee_return_type(const Node& callee,
                                       SymbolTable& st,
                                       Scope* from_scope) {
    std::vector<std::string_view> path;
    if (callee.kind == NodeKind::NameRef) {
        path.push_back(callee.text);
    } else if (callee.kind == NodeKind::QualifiedName) {
        for (const auto& c : callee.children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    if (callee.is_dependent) return nullptr;

    // #2868 — a function whose declared return type is the `decltype`
    // being answered right now (`decltype(f()) f()` after `int f();`)
    // is the declaration that `decltype` belongs to: its own return
    // type cannot answer `f()`. Its earlier declarations do.
    const auto return_type_in_progress = [](const Declaration* d) {
        const Node* fn = d ? d->ast_node.get() : nullptr;
        return fn
            && (fn->kind == NodeKind::FuncDef || fn->kind == NodeKind::FuncDecl)
            && !fn->children.empty() && fn->children[0]
            && decltype_type_in_progress(*fn->children[0]);
    };
    std::vector<const Declaration*> candidates;
    if (callee.resolved_decl
        && !return_type_in_progress(callee.resolved_decl)) {
        candidates.push_back(callee.resolved_decl);
    } else {
        LookupRequest req;
        req.path = std::move(path);
        // `ps` of `ps::f(...)` in an alias template is what it is where the alias is written.
        const Node& first = callee.kind == NodeKind::QualifiedName ? *callee.children[0] : callee;
        req.from_scope = first.ordinary_lookup_scope ? const_cast<Scope*>(first.ordinary_lookup_scope) : from_scope;
        // #2868 — a pin refused above is looked up again, among its
        // redeclarations, from the scope it was declared in.
        if (!req.from_scope && callee.resolved_decl)
            req.from_scope = callee.resolved_decl->owning_scope;
        req.kind = LookupKind::Ordinary;
        apply_global_qualifier(st, callee, req);
        LookupResult res = lookup_declared_before(st, req, callee.tu_order);   // #2612
        if (!res.found_any() || res.is_ambiguous) return nullptr;
        candidates = res.candidates;
    }

    const Node* ret = nullptr;
    for (const Declaration* d : candidates) {
        if (!d || d->kind != DeclKind::Function || d->is_dependent) {
            return nullptr;
        }
        const Node* fn = d->ast_node;
        if (!fn
            || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
            || fn->children.empty() || !fn->children[0]) {
            return nullptr;
        }
        if (return_type_in_progress(d)) continue;   // #2868
        const Node* here = fn->children[0].get();
        if (!ret) {
            ret = here;
        } else if (!types_equal(*ret, *here)) {
            return nullptr;
        }
    }
    return ret;
}

namespace {
// w118 (#2136) — does the declared return type `t` still name a
// template parameter (`mark_dependent_names` flags every such name)?
bool template_param_named_in(const Node& t) {
    if (t.is_dependent) return true;
    for (const auto& c : t.children) {
        if (c && template_param_named_in(*c)) return true;
    }
    return false;
}
}  // namespace

// #2031 — see intrinsics.h. The unique-name answer first (a single
// function needs no ranking, and it answers scope-lessly from a pin);
// an overload SET goes through the one ranker, `pick_unevaluated_call`
// (overload_selection.cpp) — never a "first candidate" shortcut here.
NodePtr call_expr_return_type(const Node& call,
                              SymbolTable& st,
                              Scope* from_scope) {
    if (call.kind != NodeKind::CallExpr || call.children.empty()
        || !call.children[0]) {
        return nullptr;
    }
    const Node& callee = *call.children[0];
    // w118 (#2136) — a TemplateId callee (`dv<S>()`, `h<long>(1)`)
    // names a function TEMPLATE with explicit arguments: its head is
    // the name looked up, and the declared return type names the
    // template's parameters, so only the ranker — which substitutes
    // the explicit and the deduced bindings — answers it.
    const bool explicit_targs = callee.kind == NodeKind::TemplateId;
    const Node* head = &callee;
    if (explicit_targs) {
        if (callee.children.empty() || !callee.children[0]) return nullptr;
        head = callee.children[0].get();
    }
    if (head->kind != NodeKind::NameRef
        && head->kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    // A unique ordinary function is not the complete candidate set when
    // arguments can add ADL candidates, and its parameters must be viable.
    if (!explicit_targs && (callee.kind == NodeKind::QualifiedName
        || is_global_qualified_name(callee)
        || (call.children.size() >= 2 && call.children[1]
            && call.children[1]->children.empty()))) {
        if (const Node* rt =
                unique_callee_return_type(callee, st, from_scope)) {
            // w118 (#2136) — a unique function TEMPLATE's declared
            // return type still names its parameters (`T h(T)` for
            // `h(1L)` answered the bare `T`); that is no answer. The
            // ranker below deduces and substitutes it, and finds the
            // specialization that says what `auto` stands for.
            if (!template_param_named_in(*rt) && !type_contains_auto_anchor(*rt)) return deep_copy(*rt);
        }
    }
    // Ranking needs the arguments and a scope to look the set up in.
    // w118 (#2136) — a PINNED callee is ranked too (the unique-name
    // answer above declined: a template), from the scope the pin was
    // declared in when the caller has none — `collect_call_candidates`
    // re-scopes an unqualified pinned name to that set anyway (#1601).
    const Declaration* pin = head->resolved_decl;
    if (!pin && head->kind == NodeKind::QualifiedName
        && !head->children.empty() && head->children.back()) {
        pin = head->children.back()->resolved_decl;
    }
    const Node* const first = head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children[0]
        ? head->children[0].get() : head;
    Scope* rank_scope = from_scope ? from_scope
        : const_cast<Scope*>(first->ordinary_lookup_scope);
    if (!rank_scope && pin && pin->kind == DeclKind::Function) {
        rank_scope = pin->owning_scope;
    }
    // `std::begin(e)` out of an alias template: a qualified name is looked up
    // from its first component, and an overload set has no pin of its own.
    if (!rank_scope && head->kind == NodeKind::QualifiedName && head->children.size() > 1) {
        const Node* first = head->children.front().get();
        if (first && first->kind == NodeKind::TemplateId && !first->children.empty()) first = first->children[0].get();
        if (first && first->resolved_decl) rank_scope = first->resolved_decl->owning_scope;
    }
    if (!rank_scope || call.children.size() < 2 || !call.children[1]) {
        return nullptr;
    }
    if (callee.resolved_decl && !explicit_targs
        && callee.resolved_decl->kind != DeclKind::Function) {
        return nullptr;
    }
    UnevaluatedPick up = pick_unevaluated_call(st, callee, rank_scope,
                                               *call.children[1]);
    if (up.owned_return) return std::move(up.owned_return);
    // #2868 — the picked function's return type is the `decltype` being
    // answered: no answer (see `unique_callee_return_type`).
    if (up.return_type && decltype_type_in_progress(*up.return_type))
        return nullptr;
    return up.return_type ? deep_copy(*up.return_type) : nullptr;
}

namespace {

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
    const Declaration* decl = nullptr; // the class Declaration, for base walks
};

ClassFlavour flavour_of(const Declaration* d);
bool names_template_specialization(const Node& type);
bool null_base_awaits_specialization(const Declaration& cls, const std::vector<const Declaration*>& concrete);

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

    return flavour_of(resolve_type_name(*lookup_target, st, from_scope));
}

ClassFlavour flavour_of(const Declaration* d) {
    ClassFlavour cf;
    if (!d || d->kind != DeclKind::Type || !d->ast_node) return cf;
    const Node& decl_ast = *d->ast_node;
    cf.decl = d;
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

// The same for a type that has to be complete: the specialization or the instance a template-id
// names, not the primary template. `waits` is set where it is not made yet, and the primary
// stands for it.
ClassFlavour classify_made(const Node& type, SymbolTable& st, const Scope* scope, bool* waits) {
    const ClassFlavour named = classify(type, st, const_cast<Scope*>(scope));
    const Node* const t = unwrap_type(&type);
    // `W::It` with `using W = V<int>;` names a member of an instance too: its pin is the member of the template.
    const bool of_template = named.decl && scope_inside_template(named.decl->owning_scope);
    if (!t || (!of_template && !names_template_specialization(*t))) return named;
    const Declaration* const made = class_instance_for_type(*t, st, scope, st.instance_registry());
    if (made && !made->template_decl_node && !made->is_template) return flavour_of(made);
    if (waits && named.decl) {
        *waits = true;
        if (t->kind == NodeKind::TemplateId) (void)request_class_instance(*t, st);
        else (void)request_qualifying_classes(*t, st);
    }
    return named;
}

// `peel_member`, `is_ctor_node`, `class_body_of`, `has_virtual_member`,
// `any_in_hierarchy`, `default_member_access` and the whole aggregate
// predicate moved to semantics/aggregate.{h,cpp} (#882 step 1) so the
// trait arm, the lowerer's `ir::Class` stamp and the future validate
// pass read ONE spelling. Unqualified uses below resolve to those.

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

bool is_dtor_node(const Node& n) {
    return n.kind == NodeKind::DtorDef || n.kind == NodeKind::DtorDecl;
}

// #3006 — a class-body member written with the `virtual` specifier (the
// `DeclModifierList` wrapper `has_virtual_destructor` reads).
bool member_declared_virtual(const Node& member) {
    if (member.kind != NodeKind::DeclModifierList) return false;
    for (const auto& m : member.children)
        if (m && m->kind == NodeKind::TokenKw && m->keyword_id == KeywordId::Virtual)
            return true;
    return false;
}

// #2910 — does the class body declare a destructor with a trailing
// requires-clause, i.e. possibly several prospective destructors?
bool declares_constrained_destructor(const Node& class_body) {
    for (const auto& c : class_body.children) {
        const Node* m = peel_member(c.get());
        if (!m || !is_dtor_node(*m)) continue;
        for (const auto& part : m->children)
            if (part && part->kind == NodeKind::RequiresClause) return true;
    }
    return false;
}

// A ctor with an empty parameter list is the class's *default* ctor —
// the one triviality is defined over. `(CtorDecl (NameRef S) (ParamList))`.
bool is_default_ctor(const Node& ctor) {
    for (const auto& c : ctor.children) {
        if (c && c->kind == NodeKind::ParamList) return c->children.empty();
    }
    return true;  // no ParamList spelled at all
}


// Conservatively true: the class body declares no ctor/dtor that would
// break triviality. Used to give a reasonable answer for the
// "trivially-X" trait family without fully modelling triviality.
//
// A ctor/dtor defaulted on its first declaration is *not* user-provided,
// so it stays trivial ([class.default.ctor], [class.dtor]) — that is why
// `is_defaulted` members are skipped rather than rejected. `= delete` is
// a different story and still returns false: a class whose only default
// ctor is deleted has no eligible non-deleted default ctor, and a deleted
// destructor is not trivially destructible.
//
// Declaring any constructor suppresses the implicit default constructor,
// so a class that only defaults its copy/move ctor is left with no default
// ctor and is not trivial either.
bool looks_trivial(const Node& class_body) {
    bool saw_ctor = false;
    bool saw_defaulted_default_ctor = false;
    for (const auto& c : class_body.children) {
        const Node* probe = peel_member(c.get());
        if (!probe) continue;
        const bool ctor = is_ctor_node(*probe);
        if (!ctor && !is_dtor_node(*probe)) continue;
        // User-provided or deleted: triviality is gone either way.
        if (!probe->is_defaulted) return false;
        if (ctor) {
            saw_ctor = true;
            if (is_default_ctor(*probe)) saw_defaulted_default_ctor = true;
        }
    }
    return !saw_ctor || saw_defaulted_default_ctor;
}

// One non-static data member of a class body, paired with the access
// level in effect where it is declared. `__is_standard_layout` needs
// the access ([class.prop]/3.3, "same access control for all non-static
// data members"); `__is_empty` only ever counts them.
struct DataMember {
    const Node* decl = nullptr;   // VarDecl / BitFieldDecl / FieldDecl
    KeywordId access = KeywordId::Public;
};

// Walk a class body's immediate children and collect its own non-static
// data members in declaration order, tracking `public:` / `private:` /
// `protected:` markers the way `scope_builder` does. Default access
// mirrors the class-key — `class` starts private, `struct` / `union`
// public ([class.access.general]) — and the key is on the ClassBody node.
void collect_data_members(const Node& class_body,
                          std::vector<DataMember>& out) {
    KeywordId access = (class_body.keyword_id == KeywordId::Class)
                           ? KeywordId::Private
                           : KeywordId::Public;
    for (const auto& c : class_body.children) {
        if (!c) continue;
        if (c->kind == NodeKind::AccessSpec) {
            if (c->keyword_id == KeywordId::Public
                || c->keyword_id == KeywordId::Private
                || c->keyword_id == KeywordId::Protected) {
                access = c->keyword_id;
            }
            continue;
        }
        // A `static` data member is not a non-static data member — it
        // doesn't count for emptiness / layout ([meta.unary.prop]); the
        // shared predicate (#785) peels `mutable` / `alignas` wrappers
        // and refuses the static ones.
        if (const Node* probe = ast_helpers::nonstatic_data_member(c.get())) {
            out.push_back(DataMember{probe, access});
        }
    }
}

// The same with the members of the anonymous unions and structs in it, which follow the class's
// own ([class.union.anon]/1). `variant[i]`: is the i-th one a member of a union?
void collect_members_deep(const Node& class_body, bool in_union, std::vector<DataMember>& out,
                          std::vector<bool>& variant) {
    collect_data_members(class_body, out);
    variant.resize(out.size(), in_union);
    for (const auto& child : class_body.children) {
        const Node* const n = child ? peel_member(child.get()) : nullptr;
        if (n && n->kind == NodeKind::ClassDecl && !n->children.empty() && n->children[0]
            && n->children[0]->kind == NodeKind::ClassBody)
            collect_members_deep(*n->children[0], n->keyword_id == KeywordId::Union, out, variant);
    }
}

// Count own non-static data-member declarations in the class body.
// Used by `__is_empty` to decide "no own data".
std::size_t count_own_fields(const Node& class_body) {
    std::vector<DataMember> members;
    collect_data_members(class_body, members);
    return members.size();
}


// A virtual member function / destructor gives the class a vptr (so it
// is not trivial, trivially-copyable or standard-layout), and a user-
// declared ctor/dtor also breaks triviality.
bool body_blocks_trivial(const Node& body) {
    return !looks_trivial(body)
        || has_virtual_member(body)
        || has_virtual_destructor(body);
}

// A non-static data member or a virtual function makes a class non-
// empty ([meta.unary.prop]); applied across the hierarchy this also
// rejects a non-empty (data-carrying) base.
bool body_makes_nonempty(const Node& body) {
    return count_own_fields(body) > 0 || has_virtual_member(body);
}

// The direct bases of a class. `Declaration::bases` records the primary template for a base written as
// a template-id (CB-211); this is the specialization or the instance the base names. `waits` is set
// where it is not made yet, and the primary stands for it.
std::vector<const Declaration*> bases_made(const Declaration& d, SymbolTable& st, bool* waits) {
    std::vector<const Declaration*> out = concrete_member_bases(&d, st, st.instance_registry());
    if (waits && (null_base_awaits_specialization(d, out)
                  || std::any_of(out.begin(), out.end(), [&](const Declaration* b) {
                         // `Out<int>::In` is the member of the template until `Out<int>` is made.
                         return b && (b->template_decl_node || (scope_inside_template(b->owning_scope) && !scope_inside_template(d.owning_scope)));
                     })))
        *waits = true;
    return out;
}

// The class and every base of it, each once (the primaries of recursive templates form cycles, #1625).
void collect_hierarchy(const Declaration* d, SymbolTable& st, bool* waits, std::vector<const Declaration*>& out) {
    if (!d || std::find(out.begin(), out.end(), d) != out.end()) return;
    out.push_back(d);
    for (const Declaration* base : bases_made(*d, st, waits)) collect_hierarchy(base, st, waits, out);
}

bool any_in_hierarchy(const Declaration* d, bool (*pred)(const Node&), SymbolTable& st, bool* waits) {
    std::vector<const Declaration*> classes;
    collect_hierarchy(d, st, waits, classes);
    return std::any_of(classes.begin(), classes.end(), [&](const Declaration* c) {
        const Node* const body = class_body_of(c);
        return body && pred(*body); });
}

// A pure virtual function of a hierarchy, and the last declaration that overrides it. A function of a
// virtual base is one function on all the paths to it (`shared`).
struct FinalOverrider { const Node* function; const Scope* scope; const Node* origin;
    // Up to the nearest virtual base, `shared`: the classes that lead to the subobject with the function.
    std::vector<const Declaration*> path; bool shared; };

std::vector<bool> virtual_bases(const Node& class_decl) {   // for each base specifier
    std::vector<bool> out;
    for (const auto& c : class_decl.children) {
        if (c && c->kind == NodeKind::BaseSpec) out.push_back(c->int_value == 1);
        if (c && c->kind == NodeKind::BaseSpecList)
            for (const auto& b : c->children)
                if (b && b->kind == NodeKind::BaseSpec) out.push_back(b->int_value == 1);
    }
    return out;
}

// `d`'s own functions after those of its bases: each overrides what it agrees with ([class.virtual]/2),
// and a destructor, the implicit one too, the destructors of the bases.
void collect_overriders(const Declaration* d, std::vector<FinalOverrider>& last,
                        SymbolTable& st, bool* waits, int depth = 0) {
    // The primaries of recursive templates form cycles (#1625).
    if (!d || depth > 16) return;
    const Node* const body = class_body_of(d);
    if (!body) return;
    const std::vector<const Declaration*> bases = bases_made(*d, st, waits);
    const std::vector<bool> is_virtual = virtual_bases(*d->ast_node);
    for (std::size_t i = 0; i < bases.size(); ++i) {   // no function of a base overrides one of another base
        std::vector<FinalOverrider> of_base;
        collect_overriders(bases[i], of_base, st, waits, depth + 1);
        for (FinalOverrider& f : of_base) {
            if (f.shared) continue;
            f.path.push_back(bases[i]);
            f.shared = is_virtual.size() == bases.size() && is_virtual[i];
        }
        last.insert(last.end(), of_base.begin(), of_base.end());
    }
    // An overrider on one path to a virtual base is the final one on the others ([class.virtual]/2).
    std::vector<const FinalOverrider*> overridden;
    for (const FinalOverrider& f : last)
        if (f.shared && f.function != f.origin) overridden.push_back(&f);
    std::vector<FinalOverrider> kept;
    for (const FinalOverrider& f : last)
        if (!f.shared || f.function != f.origin || std::none_of(overridden.begin(), overridden.end(), [&](const FinalOverrider* o) {
                return o->origin == f.origin && o->path == f.path; })) kept.push_back(f);
    last = std::move(kept);
    last.erase(std::remove_if(last.begin(), last.end(),
                              [](const FinalOverrider& f) { return is_dtor_node(*f.function); }), last.end());
    const auto name_of = [](const Node& fn) {
        return is_dtor_node(fn) || fn.children.size() < 2 ? nullptr : fn.children[1].get();
    };
    for (const NodePtr& child : body->children) {
        const Node* const fn = child ? peel_member(child.get()) : nullptr;
        if (!fn || (!is_dtor_node(*fn) && fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)) continue;
        const Node* const name = name_of(*fn);
        if (!is_dtor_node(*fn) && !name) continue;
        for (FinalOverrider& f : last) {
            const Node* const other = name_of(*f.function);
            if (!name || !other || name->kind != other->kind
                || !(name->kind == NodeKind::OperatorName ? same_operator_name(*name, *other)
                                                          : name->kind == NodeKind::NameRef && name->text == other->text)
                || !may_override(*fn, d->introduced_scope, *f.function, f.scope, st)) continue;
            f.function = fn;
            f.scope = d->introduced_scope;
        }
        if (fn->is_pure_virtual) last.push_back({fn, d->introduced_scope, fn, {}, false});
    }
}

// Has the class a virtual function whose final overrider is pure ([class.abstract]/4)?
bool hierarchy_is_abstract(const Declaration* d, SymbolTable& st, bool* waits = nullptr) {
    std::vector<FinalOverrider> last;
    collect_overriders(d, last, st, waits);
    return std::any_of(last.begin(), last.end(), [](const FinalOverrider& f) { return f.function->is_pure_virtual; });
}

// --- [class.prop]/3: standard-layout ---------------------------------
//
// `__is_standard_layout` used to share `body_blocks_trivial` with the
// trivially-X family, which is wrong in BOTH directions: a user-provided
// ctor/dtor breaks triviality but not layout (`struct S { int a; S(); }`
// is standard-layout), while mixed member access, a data-carrying base,
// a reference member and a non-standard-layout member all break layout
// without touching triviality. The two properties are independent, so
// the trait gets its own model below (#403).
//
// The trait stays one-sided (answers a too-permissive `true`) for a
// member type it cannot resolve.

bool class_is_standard_layout(const Declaration* d, SymbolTable& st,
                              int depth, bool* waits);

// `P` of `P`, `const P` and `P[2][3]`.
const Node* array_element_behind_cv(const Node& type_node) {
    const Node* t = peel_type_alias_global(&type_node);
    for (int i = 0; t && i < 16; ++i) {
        const bool cv = t->kind == NodeKind::QualifiedType
            && (t->keyword_id == KeywordId::Const || t->keyword_id == KeywordId::Volatile);
        if ((!cv && t->kind != NodeKind::ArrayType) || t->children.empty()) break;
        t = peel_type_alias_global(t->children[0].get());
    }
    return t;
}

// Is `type_node` — as spelled in a member declaration — a standard-layout
// type? Scalars, pointers and enums are; arrays are iff their element is;
// references never are ([class.prop]/3.1); class types recurse.
bool type_is_standard_layout(const Node& type_node, SymbolTable& st, const Scope* scope,
                             int depth, bool* waits) {
    if (depth > 16) return true;
    // `const P arr[3]` is standard-layout exactly when `P` is.
    const Node* const t = array_element_behind_cv(type_node);
    if (!t) return true;
    if (t->kind == NodeKind::ReferenceType) return false;
    ClassFlavour cf = classify_made(*t, st, scope, waits);
    if (cf.kind == ClassFlavour::ClassOrStruct
        || cf.kind == ClassFlavour::Union) {
        return class_is_standard_layout(cf.decl, st, depth + 1, waits);
    }
    // Builtin / pointer / enum / unresolved: standard-layout (or
    // unknown, and this trait errs permissive).
    return true;
}

// A non-static data member of a class in the order of declaration: `type`, or the body of an anonymous
// union or struct. An unnamed bit-field is no member ([class.bit]/2).
struct LayoutMember {
    const Node* type = nullptr;
    const Node* anonymous = nullptr;
    KeywordId access = KeywordId::Public;
};

std::vector<LayoutMember> layout_members(const Node& class_body) {
    std::vector<LayoutMember> out;
    KeywordId access = default_member_access(class_body);
    for (const auto& c : class_body.children) {
        if (!c) continue;
        if (c->kind == NodeKind::AccessSpec) {
            access = c->keyword_id;
        } else if (ast_helpers::is_anonymous_member(*c)) {
            for (const auto& body : c->children)
                if (body && body->kind == NodeKind::ClassBody) out.push_back({nullptr, body.get(), access});
        } else if (const Node* const m = ast_helpers::nonstatic_data_member(c.get());
                   m && !ast_helpers::is_unnamed_bit_field(*m)) {
            out.push_back({m->children.empty() ? nullptr : m->children[0].get(), nullptr, access});
        }
    }
    return out;
}

// [class.prop]/3.1, /3.3: the members have one access and are of standard-layout types, no references.
bool members_are_standard_layout(const Node& class_body, SymbolTable& st, const Scope* scope, int depth, bool* waits) {
    const std::vector<LayoutMember> members = layout_members(class_body);
    return std::all_of(members.begin(), members.end(), [&](const LayoutMember& m) {
        return m.access == members.front().access
            && (m.anonymous ? members_are_standard_layout(*m.anonymous, st, scope, depth, waits)
                            : !m.type || type_is_standard_layout(*m.type, st, scope, depth, waits)); });
}

// The classes among the types M(S) of [class.prop]/3.7, which are at the address of an object of the class
// with this body: the type of the first member, of each member of a union, and what is first in those.
void collect_types_at_the_start(const Node& class_body, SymbolTable& st, const Scope* scope, int depth, bool* waits,
                                std::vector<const Declaration*>& out) {
    if (depth > 16) return;
    for (const LayoutMember& m : layout_members(class_body)) {
        const Node* const t = m.type ? array_element_behind_cv(*m.type) : nullptr;
        if (m.anonymous) {
            collect_types_at_the_start(*m.anonymous, st, scope, depth + 1, waits, out);
        } else if (t && t->kind != NodeKind::ReferenceType) {
            const ClassFlavour cf = classify_made(*t, st, scope, waits);
            if (cf.decl) out.push_back(cf.decl);
            if (const Node* const body = class_body_of(cf.decl))
                collect_types_at_the_start(*body, st, cf.decl->introduced_scope, depth + 1, waits, out);
        }
        if (class_body.keyword_id != KeywordId::Union) return;
    }
}

// Number of classes in `d`'s hierarchy that declare at least one
// non-static data member. [class.prop]/3.6 requires all non-static data
// members to be declared in the SAME class, so more than one carrier
// disqualifies — that is what makes `struct D : B { int y; }` with a
// non-empty `B` not standard-layout while an empty base is fine.
std::size_t count_data_carriers(const Declaration* d, SymbolTable& st, int depth) {
    if (!d || depth > 16) return 0;
    std::size_t n = 0;
    if (const Node* body = class_body_of(d)) {
        if (count_own_fields(*body) > 0 || !layout_members(*body).empty()) n = 1;
    }
    for (const Declaration* base : bases_made(*d, st, nullptr)) {
        n += count_data_carriers(base, st, depth + 1);
    }
    return n;
}

// True when the class declares a `virtual` base ([class.prop]/3.2).
// `virtual` is recorded as `int_value == 1` on the BaseSpec node, which
// hangs off the ClassDecl directly or off a BaseSpecList for multiple
// bases.
bool declares_virtual_base(const Declaration* d) {
    if (!d || d->kind != DeclKind::Type || !d->ast_node) return false;
    if (d->ast_node->kind != NodeKind::ClassDecl) return false;
    auto is_virtual_spec = [](const Node& n) {
        return n.kind == NodeKind::BaseSpec && n.int_value == 1;
    };
    for (const auto& c : d->ast_node->children) {
        if (!c) continue;
        if (is_virtual_spec(*c)) return true;
        if (c->kind != NodeKind::BaseSpecList) continue;
        for (const auto& b : c->children) {
            if (b && is_virtual_spec(*b)) return true;
        }
    }
    return false;
}

// #2376: trivial copyability concerns eligible copy/move operations and
// destruction, not default construction. Keep a separate state per special
// member so a deleted operation does not poison a usable trivial sibling.
enum class CopyOperation { CopyCtor, MoveCtor, CopyAssign, MoveAssign, Dtor };
struct CopyOperationState {
    bool declared = false;
    // False for a user-declared member whose requires-clause is decided
    // false: it still SUPPRESSES the implicit members ([class.copy.ctor]/6
    // and /8, [class.copy.assign]/2 and /4), but it is never viable
    // ([over.match.viable]/3) and so never eligible ([special]/6).
    bool viable = true;
    bool eligible = true;
    bool trivial = true;
    bool defaulted = true;
    KeywordId access = KeywordId::Public;
    unsigned parameter_cv = 1; // implicit copy takes const C&, move takes C&&
    unsigned object_cv = 0;
    bool by_value = false;
    // A user-declared member whose requires-clause is decided TRUE: more
    // constrained than an unconstrained one of the same kind (#2910).
    bool constraint_satisfied = false;
    // The user-declared member (null for an implicit one): two satisfied
    // prospective destructors are ordered by their clauses (#3005).
    const Node* decl = nullptr;
};
// A copy or move of a subobject that its operand can call, for `copyability_state`.
struct ViableCopyOperation {
    const CopyOperationState* op;
    bool rvalue_ref;
};
struct CopyabilityState {
    // Eligibility model below does not rank constrained/ref-qualified
    // special members. Those shapes cannot provide a definitive
    // assignment-selection proof. A private one does: what it deletes is
    // deleted for a friend too, and `deleted_or_inaccessible` asks for the
    // access of the one that is selected.
    bool assignment_proof_known = true;
    bool has_member_templates = false;
    std::vector<std::vector<CopyOperationState>> operations = std::vector<std::vector<CopyOperationState>>(5);
    bool known = true;
    // A subobject's class is a template specialisation whose instance is
    // not materialised (or not found) yet (#2902). The state reads the
    // primary template there, or is not `known` when there is none to
    // read; a trait folded before the pipeline's last fold waits for a
    // later one instead of answering from it.
    bool pending = false;
    // [class.default.ctor]/3: the default constructor is not user-provided, no member has
    // an initializer, and those of the bases and members are trivial too. A deleted one is
    // not eligible ([special]/6), a private one is.
    bool default_ctor_trivial = true;
};

// `int x = 1;`, `int b : 3 = 1;`
bool has_member_initializer(const Node& member) {
    return member.children.size() > (member.kind == NodeKind::BitFieldDecl ? 3u : 2u);
}

bool declares_member_initializer(const Node& class_body) {
    std::vector<DataMember> members;
    collect_data_members(class_body, members);
    for (const DataMember& m : members)
        if (m.decl && has_member_initializer(*m.decl)) return true;
    for (const auto& c : class_body.children)
        if (c && c->kind == NodeKind::ClassDecl && !c->children.empty() && c->children[0]
            && c->children[0]->kind == NodeKind::ClassBody
            && declares_member_initializer(*c->children[0])) return true;
    return false;
}

// Does `type` name a class template specialisation (`Box<int>`,
// `std::unique_ptr<int>`)?
bool names_template_specialization(const Node& type) {
    if (type.kind == NodeKind::TemplateId) return true;
    if (type.kind == NodeKind::QualifiedName && !type.children.empty()) {
        const Node* last = type.children.back().get();
        return last && last->kind == NodeKind::TemplateId;
    }
    return false;
}

// #2921 — does a base of `cls` whose CONCRETE slot (`concrete`, from
// overload_types.cpp `concrete_member_bases`) is still null spell a
// specialisation anywhere in its specifier (`struct B7 : Tr<int>::BT`,
// `BT = NCT<T>`)? Its class is then not known until that instance is
// materialised, and a trait folded before the pipeline's last fold
// waits for a later one rather than reading the base as absent.
bool null_base_awaits_specialization(const Declaration& cls,
        const std::vector<const Declaration*>& concrete) {
    if (!cls.ast_node) return false;
    std::vector<const Node*> specs;
    for (const auto& c : cls.ast_node->children) {
        if (c && c->kind == NodeKind::BaseSpec) specs.push_back(c.get());
        if (c && c->kind == NodeKind::BaseSpecList)
            for (const auto& b : c->children)
                if (b && b->kind == NodeKind::BaseSpec) specs.push_back(b.get());
    }
    if (specs.size() != concrete.size()) return false;
    const auto spells = [](const Node* n, auto& self) -> bool {
        if (!n) return false;
        if (n->kind == NodeKind::TemplateId) return true;
        for (const auto& c : n->children)
            if (self(c.get(), self)) return true;
        return false;
    };
    for (std::size_t i = 0; i < specs.size(); ++i)
        if (!concrete[i] && spells(specs[i], spells)) return true;
    return false;
}

// What a class template says about its bases before its arguments are read.
enum class UnboundBases { Unknown, None, Fixed };

UnboundBases bases_whatever_the_arguments(const Declaration& primary, const SymbolTable& st) {
    const auto specs_of = [](const Declaration& cls, std::vector<const Node*>& out) {
        if (!cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl || !class_body_of(&cls)) return false;
        for (const auto& c : cls.ast_node->children) {
            if (c && c->kind == NodeKind::BaseSpec) out.push_back(c.get());
            if (c && c->kind == NodeKind::BaseSpecList)
                for (const auto& b : c->children) if (b) out.push_back(b.get());
        }
        return true;
    };
    std::vector<const Node*> own, others;
    if (!specs_of(primary, own)) return UnboundBases::Unknown;
    const auto& versions = st.specializations_of(&primary);
    for (const Declaration* v : versions)
        if (!v || !specs_of(*v, others)) return UnboundBases::Unknown;
    if (own.empty() && others.empty()) return UnboundBases::None;
    if (!versions.empty()) return UnboundBases::Unknown;
    for (const Node* b : own)
        if (b->is_pack || contains_dependent_node(*b)) return UnboundBases::Unknown;
    return UnboundBases::Fixed;
}

// The class template a template-id names, null when its head is no pin.
const Declaration* template_named(const Node& id) {
    if (id.kind != NodeKind::TemplateId || id.children.empty() || !id.children[0]) return nullptr;
    const Node* head = id.children[0].get();
    if (!head->resolved_decl && head->kind == NodeKind::QualifiedName && !head->children.empty()
        && head->children.back()) head = head->children.back().get();
    const Declaration* c = head->resolved_decl;
    return c && c->kind == DeclKind::Type && c->is_template ? c : nullptr;
}

// Does a function of the class that is no template (`assign`: an `operator=`) take an xvalue
// of the class, of the cv `cv`, as well as the template `chosen` does (null: as any may)?
static bool taken_by_non_template(const CopyabilityState& s, bool assign, unsigned cv, const MovingTemplate* chosen) {
    const auto move = static_cast<std::size_t>(assign ? CopyOperation::MoveAssign : CopyOperation::MoveCtor);
    const auto copy = static_cast<std::size_t>(assign ? CopyOperation::CopyAssign : CopyOperation::CopyCtor);
    for (const CopyOperationState& op : s.operations[move]) {
        // A defaulted move that is deleted is ignored ([class.copy.ctor]/10).
        if (!op.viable || !(op.eligible || (op.declared && !op.defaulted)) || (cv & ~op.parameter_cv)) continue;
        // The less cv-qualified of two references is better ([over.ics.rank]/3.2.6).
        if (!(op.parameter_cv & ~(chosen ? chosen->parameter_cv : cv)) || (chosen && !chosen->by_rvalue_reference))
            return true;
    }
    for (const CopyOperationState& op : s.operations[copy])
        if (op.viable && (op.by_value || (chosen && !chosen->by_rvalue_reference && op.parameter_cv == 1u))) return true;
    return false;
}
// `using B::operator=;`
static bool uses_an_assignment(const Node& member) {
    const Node* name = member.kind == NodeKind::UsingDecl && !member.children.empty() ? member.children.back().get() : nullptr;
    if (name && name->kind == NodeKind::QualifiedName && !name->children.empty()) name = name->children.back().get();
    return name && name->kind == NodeKind::OperatorName && name->punct_id == PunctuatorId::Assign;
}
// The templates of `operator=` in the class, and those that such a declaration brings from its bases.
static std::vector<const Node*> assignment_templates(const Declaration& cls, int depth = 0) {
    std::vector<const Node*> found;
    const Node* const body = depth < 16 ? class_body_of(&cls) : nullptr;
    if (!body) return found;
    for (const NodePtr& m : body->children) {
        const Node* const fn = m && m->kind == NodeKind::TemplateDecl ? template_wrapped_decl(*m) : nullptr;
        if (fn && (fn->kind == NodeKind::FuncDef || fn->kind == NodeKind::FuncDecl) && fn->children.size() > 1
            && fn->children[1] && fn->children[1]->kind == NodeKind::OperatorName
            && fn->children[1]->punct_id == PunctuatorId::Assign) found.push_back(fn);
        if (!m || !uses_an_assignment(*m)) continue;
        for (const Declaration* const base : cls.bases) {
            if (!base) continue;
            const std::vector<const Node*> more = assignment_templates(*base, depth + 1);
            found.insert(found.end(), more.begin(), more.end());
        }
    }
    return found;
}
// Does no template of `operator=` in the class assign a `const` object?
static bool no_template_assigns_const(const Declaration& cls) {
    const std::vector<const Node*> templates = assignment_templates(cls);
    return std::none_of(templates.begin(), templates.end(), [](const Node* fn) {
        return fn->keyword_id == KeywordId::Const || ast_helpers::has_explicit_object_parameter(*fn); });
}
// The template, or null where a function that is no template is chosen.
static std::optional<MovingTemplate> moving_template_of(const Declaration& cls, const CopyabilityState& s, bool assign,
                                                        unsigned cv, SymbolTable& st) {
    if (!s.has_member_templates || taken_by_non_template(s, assign, cv, nullptr)) return std::nullopt;
    std::optional<MovingTemplate> chosen = template_taking_own_xvalue(cls, assign, cv != 0, st);
    if (chosen && taken_by_non_template(s, assign, cv, &*chosen)) return std::nullopt;
    return chosen;
}

// Is it known what assigns an object of the class, no const and no volatile one, to such an object? `const C&` and `C`
// take a const lvalue as well as any template does, and are preferred to it ([over.match.best.general]/2.6). An xvalue
// may be taken by a template: `reverse_iterator` has `operator=(const reverse_iterator<U>&)` beside its own two.
static bool own_assignment_is_known(const Declaration& cls, const CopyabilityState& s, SymbolTable& st) {
    const std::vector<CopyOperationState>& copies = s.operations[static_cast<std::size_t>(CopyOperation::CopyAssign)];
    if (std::none_of(copies.begin(), copies.end(), [](const CopyOperationState& op) {
            return op.viable && (op.by_value || op.parameter_cv == 1u); })) return false;
    bool none = false;
    return taken_by_non_template(s, true, 0, nullptr) || template_taking_own_xvalue(cls, true, false, st, &none) || none;
}

// The type that `type` stands for, read through its aliases, an id of an alias template and a
// `decltype`: `iterator_t<V> current;` has the type of the call `begin()`. A `decltype` or an id
// that has no answer yet is given back as it is. `answers` keeps the types that are made here.
const Node* type_behind_names(const Node* type, SymbolTable& st, const Scope* scope, std::vector<NodePtr>& answers) {
    for (int hops = 0; hops < 8; ++hops) {
        type = peel_type_alias_chain(type, st, scope, st.instance_registry());
        if (!type || (type->kind != NodeKind::DecltypeExpr && type->kind != NodeKind::TemplateId)) return type;
        NodePtr answer = type->kind == NodeKind::DecltypeExpr
            ? infer_decltype_type(*type, st, scope, st.instance_registry())
            : try_reduce_alias_template_id_decided(*type, st);
        if (answer && type->kind == NodeKind::TemplateId && answer->kind == NodeKind::DecltypeExpr)
            answer = infer_decltype_type(*answer, st, scope, st.instance_registry());
        if (!answer || answer->kind == NodeKind::DecltypeExpr) return type;
        answers.push_back(std::move(answer));
        type = answers.back().get();
    }
    return type;
}

CopyabilityState copyability_state(const Declaration* cls, SymbolTable& st, int depth) {
    CopyabilityState result;
    const Node* body = class_body_of(cls);
    if (!body || depth > 32) { result.known = false; return result; }
    auto index = [](CopyOperation op) { return static_cast<std::size_t>(op); };
    const Scope* scope = cls->introduced_scope;
    if (scope && scope->kind == ScopeKind::TemplateParams) {
        for (const Scope* child : scope->children)
            if (child && child->kind == ScopeKind::Class) { scope = child; break; }
    }
    const auto core = [&](const Node* type) {
        type = peel_type_alias_chain(type, st, scope, st.instance_registry());
        while (type && (type->kind == NodeKind::QualifiedType || type->kind == NodeKind::ReferenceType)
               && !type->children.empty()) {
            type = peel_type_alias_chain(type->children[0].get(), st, scope, st.instance_registry());
        }
        return type;
    };
    KeywordId access = default_member_access(*body);
    bool declares_ctor = false, declares_default_ctor = false;
    std::vector<const Node*> default_ctors;
    for (const auto& child : body->children) {
        if (!child) continue;
        if (child->kind == NodeKind::AccessSpec) { access = child->keyword_id; continue; }
        const Node* fn = peel_member(child.get());
        if (!fn) continue;
        // An anonymous union's member with an initializer.
        if (fn->kind == NodeKind::ClassDecl && !fn->children.empty() && fn->children[0]
            && fn->children[0]->kind == NodeKind::ClassBody
            && declares_member_initializer(*fn->children[0])) {
            result.default_ctor_trivial = false;
        }
        const Node* const plain = fn->kind == NodeKind::TemplateDecl
            ? template_wrapped_decl(*fn) : fn;
        if (plain && is_ctor_node(*plain)) {
            declares_ctor = true;
            const auto params = std::find_if(plain->children.begin(), plain->children.end(),
                [](const NodePtr& c) { return c && c->kind == NodeKind::ParamList; });
            if (plain == fn && (params == plain->children.end()
                || std::all_of((*params)->children.begin(), (*params)->children.end(),
                       [](const NodePtr& p) { return p && p->children.size() >= 3; }))) {
                declares_default_ctor = true;
                default_ctors.push_back(fn);
            }
        }
        if (uses_an_assignment(*fn)) {
            result.has_member_templates |= !assignment_templates(*cls).empty();
            continue;
        }
        if (fn->kind == NodeKind::TemplateDecl) {
            result.has_member_templates = true;
            continue;
        }
        int op = -1;
        unsigned parameter_cv = 0;
        bool by_value = false;
        if (is_dtor_node(*fn)) op = static_cast<int>(CopyOperation::Dtor);
        else {
            const bool ctor = is_ctor_node(*fn);
            bool assign = false;
            if (fn->kind == NodeKind::FuncDecl || fn->kind == NodeKind::FuncDef) {
                for (const auto& c : fn->children)
                    if (c && c->kind == NodeKind::OperatorName && c->punct_id == PunctuatorId::Assign)
                        assign = true;
            }
            if (!ctor && !assign) continue;
            const Node* params = nullptr;
            for (const auto& c : fn->children)
                if (c && c->kind == NodeKind::ParamList) params = c.get();
            if (!params || params->children.empty() || !params->children[0]
                || params->children[0]->children.empty()) continue;
            bool rest_defaulted = true;
            for (std::size_t i = 1; i < params->children.size(); ++i)
                if (!params->children[i] || params->children[i]->children.size() < 3) rest_defaulted = false;
            if ((ctor && !rest_defaulted) || (assign && params->children.size() != 1)) continue;
            const Node* parameter = peel_type_alias_chain(params->children[0]->children[0].get(),
                st, scope, st.instance_registry());
            parameter = ast_helpers::peel_cv(parameter);
            const bool ref = parameter && parameter->kind == NodeKind::ReferenceType;
            by_value = !ref;
            const Node* referent = ref && !parameter->children.empty() ? parameter->children[0].get() : parameter;
            referent = peel_type_alias_chain(referent, st, scope, st.instance_registry());
            while (referent && referent->kind == NodeKind::QualifiedType && !referent->children.empty()) {
                parameter_cv |= referent->keyword_id == KeywordId::Const ? 1u :
                    referent->keyword_id == KeywordId::Volatile ? 2u : 0u;
                referent = referent->children[0].get();
            }
            if (ctor && !ref) continue;
            const Node* self_type = core(parameter);
            if (!self_type) { result.known = false; continue; }
            const Declaration* self = class_decl_for_type(*self_type, st, scope, st.instance_registry());
            bool is_self = self == cls;
            // Injected names can still be pinned at a template primary.
            if (!is_self && self_type->kind == NodeKind::NameRef) {
                std::string_view head = cls->name;
                const std::size_t lt = head.find('<');
                if (lt != std::string_view::npos) head = head.substr(0, lt);
                is_self = self_type->text == cls->name || self_type->text == head;
            }
            if (!is_self) continue;
            const bool move = ref && parameter->punct_id == PunctuatorId::LogicalAnd;
            op = static_cast<int>(ctor ? (move ? CopyOperation::MoveCtor : CopyOperation::CopyCtor)
                                     : (move ? CopyOperation::MoveAssign : CopyOperation::CopyAssign));
        }
        if (fn->keyword_id == KeywordId::Const
            || fn->is_volatile_method || fn->punct_id == PunctuatorId::Amp
            || fn->punct_id == PunctuatorId::LogicalAnd)
            result.assignment_proof_known = false;
        // A trailing requires-clause the class makes false takes the
        // member out of overload resolution ([over.match.viable]/3), so it
        // is never the selected candidate: `operator=(const C&) requires P`
        // beside its deleted complement `requires (!P) = delete` is one
        // usable operator, never an ambiguous pair. It is still
        // USER-DECLARED, so it keeps suppressing the implicit copy and move
        // members, and it is not eligible for triviality ([special]/6,
        // [class.prop]/1). Only a clause decided false does this; an
        // undecided one (a template primary's own, still dependent) leaves
        // the member viable, as before.
        bool constraint_false = false;
        bool constraint_true = false;
        for (const auto& part : fn->children) {
            if (!part || part->kind != NodeKind::RequiresClause) continue;
            result.assignment_proof_known = false;
            if (part->children.empty() || !part->children[0]) continue;
            const ConstraintResult cr = evaluate_constraint(*part->children[0], {}, {}, st, scope);
            if (!cr.satisfied && !cr.undecided) constraint_false = true;
            if (cr.satisfied && !cr.undecided) constraint_true = true;
        }
        CopyOperationState state;
        state.declared = true;
        state.viable = !constraint_false;
        state.eligible = !fn->is_deleted && state.viable;
        state.trivial = state.defaulted = fn->is_defaulted;
        // #3006 — a virtual destructor is never trivial ([class.dtor]/8.1),
        // defaulted or not; an implicit one is virtual exactly when a base's
        // is, which the base's own non-trivial state carries in below.
        if (op == static_cast<int>(CopyOperation::Dtor)
            && member_declared_virtual(*child)) {
            state.trivial = false;
        }
        state.access = access;
        state.parameter_cv = parameter_cv;
        state.object_cv = (fn->keyword_id == KeywordId::Const ? 1u : 0u)
            | (fn->is_volatile_method ? 2u : 0u);
        state.by_value = by_value;
        state.constraint_satisfied = constraint_true;
        state.decl = fn;
        result.operations[static_cast<std::size_t>(op)].push_back(state);
    }
    // The default constructor that is chosen, `S() requires C = default;` beside `S() {}` ([special]/6): one whose
    // clause does not hold is none, and one whose clause holds is better than one without.
    if (default_ctors.size() > 1) {
        std::vector<const Node*> with_clause;
        for (std::size_t i = 0; i < default_ctors.size();) {
            const auto& parts = default_ctors[i]->children;
            const auto clause = std::find_if(parts.begin(), parts.end(), [](const NodePtr& c) {
                return c && c->kind == NodeKind::RequiresClause && !c->children.empty() && c->children[0]; });
            if (clause != parts.end()) {
                const ConstraintResult cr = evaluate_constraint(*(*clause)->children[0], {}, {}, st, scope);
                if (!cr.satisfied && !cr.undecided) {
                    default_ctors.erase(default_ctors.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                if (cr.satisfied && !cr.undecided) with_clause.push_back(default_ctors[i]);
            }
            ++i;
        }
        if (!with_clause.empty()) {
            const Scope* const at = scope ? scope : &st.root();
            default_ctors.clear();
            for (const Node* const a : with_clause)
                if (std::none_of(with_clause.begin(), with_clause.end(), [&](const Node* b) {
                        return b != a && member_more_constrained(*b, *a, st, at); })) default_ctors.push_back(a);
        }
    }
    for (const Node* const fn : default_ctors)
        if (!fn->is_defaulted || fn->is_deleted) result.default_ctor_trivial = false;
    // #2910 — a class may declare several PROSPECTIVE destructors
    // ([class.dtor]/4); the selected one is viable and more constrained
    // than every other viable one, and a constrained declaration is more
    // constrained than an unconstrained one ([temp.constr.order]). An
    // unconstrained destructor beside one whose clause holds is therefore
    // not eligible ([special]/6) — `~X() requires C<T> = default;` beside
    // `~X() { … }` — and every reader takes the destructor as `front()`,
    // so the viable ones go first.
    {
        auto& dtors = result.operations[index(CopyOperation::Dtor)];
        bool constrained_viable = false;
        for (const auto& d : dtors)
            if (d.viable && d.constraint_satisfied) constrained_viable = true;
        if (constrained_viable)
            for (auto& d : dtors)
                if (!d.constraint_satisfied) d.viable = d.eligible = false;
        // #3005 — of two satisfied clauses the less constrained one is not
        // selected (`~P() requires A<T>` beside `~P() requires AB<T>`,
        // `AB<T> = A<T> && …`); a pair neither subsumes stays as it is.
        std::vector<bool> beaten(dtors.size(), false);
        for (std::size_t i = 0; i < dtors.size(); ++i) {
            if (!dtors[i].viable || !dtors[i].constraint_satisfied || !dtors[i].decl) continue;
            for (std::size_t j = 0; j < dtors.size() && !beaten[i]; ++j) {
                if (j == i || !dtors[j].viable || !dtors[j].constraint_satisfied
                    || !dtors[j].decl) continue;
                if (member_more_constrained(*dtors[j].decl, *dtors[i].decl, st,
                                            scope ? scope : &st.root())) {
                    beaten[i] = true;
                }
            }
        }
        for (std::size_t i = 0; i < dtors.size(); ++i)
            if (beaten[i]) dtors[i].viable = dtors[i].eligible = false;
        std::stable_partition(dtors.begin(), dtors.end(),
                              [](const CopyOperationState& d) { return d.viable; });
    }
    // The same among copy and move members with one parameter and object type
    // ([special]/6): `S(const S&) requires C = default` makes `S(const S&)`
    // beside it not eligible.
    for (std::size_t i = 0; i < result.operations.size(); ++i) {
        if (i == index(CopyOperation::Dtor)) continue;
        for (auto& plain : result.operations[i]) {
            if (!plain.viable || !plain.decl) continue;
            for (const auto& other : result.operations[i]) {
                if (&other == &plain || !other.viable || !other.constraint_satisfied || !other.decl
                    || other.by_value != plain.by_value || other.parameter_cv != plain.parameter_cv
                    || other.object_cv != plain.object_cv
                    || other.decl->punct_id != plain.decl->punct_id) continue;
                if (!plain.constraint_satisfied
                    || member_more_constrained(*other.decl, *plain.decl, st,
                                               scope ? scope : &st.root())) {
                    plain.viable = plain.eligible = false;
                    break;
                }
            }
        }
    }
    const bool user_move = !result.operations[index(CopyOperation::MoveCtor)].empty()
        || !result.operations[index(CopyOperation::MoveAssign)].empty();
    const bool suppress_move = user_move
        || !result.operations[index(CopyOperation::CopyCtor)].empty()
        || !result.operations[index(CopyOperation::CopyAssign)].empty()
        || !result.operations[index(CopyOperation::Dtor)].empty();
    for (std::size_t i = 0; i < result.operations.size(); ++i) {
        if (!result.operations[i].empty()) continue;
        CopyOperationState implicit;
        const bool move = i == index(CopyOperation::MoveCtor) || i == index(CopyOperation::MoveAssign);
        const bool copy = i == index(CopyOperation::CopyCtor) || i == index(CopyOperation::CopyAssign);
        if ((move && suppress_move) || (copy && user_move)) implicit.eligible = false;
        implicit.parameter_cv = copy ? 1u : 0u;
        result.operations[i].push_back(implicit);
    }
    const bool union_type = cls->ast_node->keyword_id == KeywordId::Union;
    // `variant`: a member of a union, or of an anonymous one of this class ([class.union.anon]/1).
    auto incorporate = [&](const Declaration* sub_class, const CopyabilityState& sub, bool base, unsigned member_cv,
                           bool befriended, bool variant) {
        result.known &= sub.known;
        result.pending |= sub.pending;
        result.default_ctor_trivial &= sub.default_ctor_trivial;
        result.assignment_proof_known &= sub.assignment_proof_known
            && (!sub.has_member_templates
                || (member_cv ? member_cv == 1u && no_template_assigns_const(*sub_class) : own_assignment_is_known(*sub_class, sub, st)));
        // Subobject templates may supply an assignment absent from this
        // special-member-only model (e.g. a volatile object's operator=).
        const auto accessible = [&](const CopyOperationState& op) {
            return befriended || (op.access != KeywordId::Private && (base || op.access != KeywordId::Protected));
        };
        // A subobject whose state could not be built (no class body: an
        // incomplete or unresolved class) has no operation lists at all —
        // its answer is unknown, never a read of an empty list (#2520).
        if (sub.operations[index(CopyOperation::Dtor)].empty()) {
            result.known = false;
            return;
        }
        const auto& dtor = sub.operations[index(CopyOperation::Dtor)].front();
        for (std::size_t i = 0; i < result.operations.size(); ++i) {
            for (auto& current : result.operations[i]) {
                if (!current.eligible || !current.defaulted) continue;
                const bool move = i == index(CopyOperation::MoveCtor) || i == index(CopyOperation::MoveAssign);
                const bool copy = i == index(CopyOperation::CopyCtor) || i == index(CopyOperation::CopyAssign);
                const bool assign = i == index(CopyOperation::CopyAssign) || i == index(CopyOperation::MoveAssign);
                const unsigned source_cv = i == index(CopyOperation::Dtor) ? 0u : current.parameter_cv | member_cv;
                std::vector<ViableCopyOperation> candidates;
                const auto consider = [&](const CopyOperationState& op, bool rvalue_ref) {
                    if (!op.viable) return;
                    if (!op.by_value && (source_cv & ~op.parameter_cv)) return;
                    // The object is an lvalue ([over.match.funcs.general]/5).
                    if (assign && ((member_cv & ~op.object_cv)
                                   || (op.decl && op.decl->punct_id == PunctuatorId::LogicalAnd))) return;
                    // No rvalue binds to `M&` or `volatile M&`.
                    if (move && !rvalue_ref && !op.by_value && op.parameter_cv != 1u) return;
                    candidates.push_back({&op, rvalue_ref});
                };
                for (const auto& op : sub.operations[i]) {
                    // Defaulted-deleted moves are ignored, explicitly deleted
                    // moves remain candidates and block the copy fallback.
                    if (move && !op.eligible && (!op.declared || op.defaulted)) continue;
                    consider(op, move);
                }
                if (move) for (const auto& op : sub.operations[i - 1]) consider(op, false);
                // [over.match.best]/2: better for the operand or for the object, and worse for neither. A by-value `M`
                // is an identity conversion as every binding is ([over.best.ics.general]/6): only two references are
                // ordered (#1406, #1446). Beside a member template, which is no candidate here, the fewer qualifiers win.
                const auto fewer = [](unsigned a, unsigned b) { return a == b ? 0 : (a & b) == a ? 1 : (a & b) == b ? -1 : 2; };
                const auto better = [&](const ViableCopyOperation& a, const ViableCopyOperation& b) {
                    const int operand = (a.op->by_value || b.op->by_value) && !sub.has_member_templates ? 0
                        : a.rvalue_ref != b.rvalue_ref ? (a.rvalue_ref ? 1 : -1)
                        : fewer(a.op->parameter_cv, b.op->parameter_cv);
                    const int object = assign ? fewer(a.op->object_cv, b.op->object_cv) : 0;
                    return operand >= 0 && operand != 2 && object >= 0 && object != 2 && operand + object > 0;
                };
                const CopyOperationState* selected = nullptr;
                for (const ViableCopyOperation& a : candidates)
                    if (std::all_of(candidates.begin(), candidates.end(), [&](const ViableCopyOperation& b) { return a.op == b.op || better(a, b); }))
                        selected = a.op;
                // `template <class U> M(U&&)` beside `M(const M&)`: the template moves (#2905).
                if (move && sub_class && !(source_cv & 2u) && !(assign && member_cv)) {
                    if (const auto chosen = moving_template_of(*sub_class, sub, assign, source_cv, st)) {
                        if (chosen->unusable_from(scope) || variant
                            || (!assign && (!dtor.eligible || !accessible(dtor)))) current.eligible = false;
                        current.trivial = false;
                        continue;
                    }
                }
                if (!selected || !selected->eligible || !accessible(*selected)
                    || (variant && !selected->trivial)) current.eligible = false;
                if (selected) current.trivial &= selected->trivial;
                if (i == index(CopyOperation::CopyCtor) || i == index(CopyOperation::MoveCtor))
                    if (!dtor.eligible || !accessible(dtor)) current.eligible = false;
            }
        }
    };
    struct Subobject { const Declaration* cls; CopyabilityState state; bool base; unsigned cv; bool variant; };
    const auto friend_of = [&](const Declaration* sub) {
        return sub && sub->ast_node && may_be_a_friend(*sub->ast_node, class_scope_of(*cls));
    };
    std::vector<Subobject> subobjects;
    // A base written as a template-id is recorded in `bases` as the
    // primary template (CB-211); its members still name the parameters.
    // Read the INSTANCE the specifier names, as member lookup does
    // (overload_types.cpp `concrete_member_bases`). One not found yet is read
    // as the primary, as before, and marks the state `pending` (#2902);
    // so does a null slot spelled through a specialisation (#2921).
    const auto concrete = concrete_member_bases(cls, st, st.instance_registry());
    if (null_base_awaits_specialization(*cls, concrete)) result.pending = true;
    for (const Declaration* base : concrete) {
        if (base && base->template_decl_node) result.pending = true;
        subobjects.push_back({base, copyability_state(base, st, depth + 1), true, 0, false});
    }
    std::vector<DataMember> members;
    std::vector<bool> variants;
    collect_members_deep(*body, union_type, members, variants);
    const std::size_t direct = count_own_fields(*body);
    // [expr.prim.lambda.closure]/13: a closure type whose lambda has a
    // lambda-capture has a DELETED copy assignment operator and no move
    // assignment operator; one without has defaulted ones. The lowered
    // class declares neither, so both implicit entries are refused here.
    // "Has a lambda-capture" is the lambda's syntax (#2904: an `[=]` that
    // captures nothing has one), the predicate the lowering's
    // implicit-member synthesis asks too (ir/lower_collect.cpp
    // `capturing_closure`, which a USE reaches through
    // ir/lower_operators.cpp `refuse_deleted_assign`).
    // What is deleted by one of these is so whatever the other members have.
    const bool own_assignments_known = result.assignment_proof_known;
    bool assignments_deleted = false;
    if (cls->ast_node && is_closure_class_decl(*cls->ast_node)
        && closure_has_lambda_capture(*cls->ast_node, !members.empty())) {
        assignments_deleted = true;
        for (CopyOperation op : {CopyOperation::CopyAssign, CopyOperation::MoveAssign})
            for (auto& state : result.operations[index(op)])
                if (!state.declared) state.eligible = false;
        // Nor has it a default constructor.
        result.default_ctor_trivial = false;
    }
    // A member type spelled `decltype(e)` — `std::nullptr_t` is one,
    // through its alias — is the type the one authority answers for it
    // (`infer_decltype_type`), read on like any other spelling (#2903).
    // No answer, or one still a `decltype`, leaves the class unknown.
    // An id of an alias template (`conditional_t<B, char, int> i;`) is
    // the type it names, which need not be a class.
    std::vector<NodePtr> answers;
    const auto member_type = [&](const Node* type) {
        type = type_behind_names(type, st, scope, answers);
        return type && type->kind == NodeKind::DecltypeExpr ? nullptr : type;
    };
    for (std::size_t m = 0; m < members.size(); ++m) {
        const DataMember& member = members[m];
        if (!member.decl || member.decl->children.empty()) { result.known = false; continue; }
        if (has_member_initializer(*member.decl)) result.default_ctor_trivial = false;
        const Node* type = member_type(member.decl->children[0].get());
        bool constant = false, volatile_member = false;
        while (type && (type->kind == NodeKind::QualifiedType || type->kind == NodeKind::ArrayType)
               && !type->children.empty()) {
            constant |= type->kind == NodeKind::QualifiedType && type->keyword_id == KeywordId::Const;
            volatile_member |= type->kind == NodeKind::QualifiedType && type->keyword_id == KeywordId::Volatile;
            type = member_type(type->children[0].get());
        }
        if (!type) { result.known = false; continue; }
        // #2931 — a closure's init-capture member (`[m = MO()]`) is
        // declared `auto` until its initializer's type is deduced
        // (`resolve_capture_auto_types`, inside the resolve rounds), so
        // an early fold that read it as a scalar answered "copyable" for
        // a move-only capture. Undeduced: wait for a later fold.
        if (type->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Auto) {
            result.pending = true;
            continue;
        }
        // (A `const` scalar in an anonymous union deletes no assignment for clang++, and does for g++.)
        if (type->kind == NodeKind::ReferenceType
            || (constant && m < direct && !class_decl_for_type(*type, st, scope, st.instance_registry()))) {
            assignments_deleted = true;
            for (CopyOperation op : {CopyOperation::CopyAssign, CopyOperation::MoveAssign}) {
                for (auto& state : result.operations[index(op)])
                    if (state.defaulted) state.eligible = false;
            }
            if (type->kind == NodeKind::ReferenceType && type->punct_id == PunctuatorId::LogicalAnd) {
                for (auto& copy : result.operations[index(CopyOperation::CopyCtor)])
                    if (copy.defaulted) copy.eligible = false;
            }
        }
        if (type->kind == NodeKind::ReferenceType || type->kind == NodeKind::PointerType
            || type->kind == NodeKind::MemberPointerType || type->kind == NodeKind::BuiltinType) continue;
        // #2520 — `class_decl_for_type` answers an ENUMERATION's
        // Declaration too. An enumeration member is trivially copyable
        // and contributes no special member; recursing into it built a
        // `CopyabilityState` with no operations (no class body), and
        // `incorporate` read the front of its empty lists — a host
        // segfault on `struct S { E e; }` under `__is_trivially_copyable`.
        // The instance a template-id names, through an alias template
        // too (`ANC<T> n;` in an instance, overload_types.cpp
        // `class_instance_for_type`).
        const Declaration* sub = class_instance_for_type(*type, st, scope, st.instance_registry());
        if (sub && sub->ast_node && sub->ast_node->kind == NodeKind::EnumDecl)
            continue;
        // A primary template standing for a specialisation whose
        // instance is not found yet is read as before, and marks the
        // state `pending`; so does a specialisation not resolved at all
        // (#2902).
        if (names_template_specialization(*type) && (!sub || sub->template_decl_node))
            result.pending = true;
        if (sub)
            subobjects.push_back({sub, copyability_state(sub, st, depth + 1), false,
                (constant ? 1u : 0u) | (volatile_member ? 2u : 0u), variants[m]});
        else if (classify(*type, st, const_cast<Scope*>(scope)).kind != ClassFlavour::Enum)
            result.known = false;
    }
    if (declares_ctor && !declares_default_ctor) result.default_ctor_trivial = false;
    // Determine the implicit copy signature from ALL subobjects before
    // selecting any operation; field order cannot change eligibility.
    for (CopyOperation op : {CopyOperation::CopyCtor, CopyOperation::CopyAssign}) {
        auto& own = result.operations[index(op)].front();
        if (own.declared) continue;
        for (const auto& sub : subobjects) {
            bool accepts_const = false;
            for (const auto& candidate : sub.state.operations[index(op)])
                accepts_const |= candidate.by_value || (candidate.parameter_cv & 1u);
            if (!accepts_const) own.parameter_cv = 0;
        }
    }
    for (const auto& sub : subobjects)
        incorporate(sub.cls, sub.state, sub.base, sub.cv, friend_of(sub.cls), sub.variant);
    if (assignments_deleted) result.assignment_proof_known = own_assignments_known;
    // #3006 — not the destructor: [class.dtor]/8 asks only whether it is
    // virtual itself (stamped where it is declared, and carried in from a
    // base's), never about other virtual functions or virtual bases.
    if (has_virtual_member(*body) || declares_virtual_base(cls)) {
        result.default_ctor_trivial = false;
        for (std::size_t i = 0; i < result.operations.size(); ++i) {
            if (i == index(CopyOperation::Dtor)) continue;
            for (auto& op : result.operations[i]) op.trivial = false;
        }
    }
    return result;
}

// The class `type`, or of the elements of the array `type`; null for another type or one not seen yet.
const Declaration* class_of_elements(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    for (int hops = 0; t && hops < 32; ++hops) {
        t = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (t && (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ArrayType)
            && !t->children.empty()) t = t->children[0].get();
        else break;
    }
    if (!t || t->kind == NodeKind::ReferenceType) return nullptr;
    const Declaration* cls = class_decl_for_type(*t, st, scope, st.instance_registry());
    return cls && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl ? cls : nullptr;
}

// Has the class `type` a trivial default constructor? Unknown for a class not seen yet.
std::optional<bool> default_ctor_trivial(const Node& type, SymbolTable& st, const Scope* scope) {
    const Declaration* cls = class_of_elements(type, st, scope);
    if (!cls || cls->is_dependent || cls->is_template) return std::nullopt;
    const CopyabilityState state = copyability_state(cls, st, 0);
    if (state.pending && !t_final_fold) return std::nullopt;
    if (!state.default_ctor_trivial) return false;
    return state.known ? std::optional<bool>(true) : std::nullopt;
}

// The same of its destructor.
std::optional<bool> dtor_trivial(const Node& type, SymbolTable& st, const Scope* scope) {
    const Declaration* cls = class_of_elements(type, st, scope);
    if (!cls || cls->is_dependent || cls->is_template) return std::nullopt;
    const CopyabilityState state = copyability_state(cls, st, 0);
    if (!state.known || (state.pending && !t_final_fold)) return std::nullopt;
    return state.operations[static_cast<std::size_t>(CopyOperation::Dtor)].front().trivial;
}

}  // namespace

// See intrinsics.h.
std::optional<bool> type_trivially_copyable(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    for (int hops = 0; t && hops < 32; ++hops) {
        t = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (t && (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ArrayType)
            && !t->children.empty()) t = t->children[0].get();
        else break;
    }
    if (!t) return std::nullopt;
    if (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::FunctionType) return false;
    if (t->kind == NodeKind::PointerType || t->kind == NodeKind::MemberPointerType) return true;
    if (t->kind == NodeKind::BuiltinType) {
        if (t->keyword_id == KeywordId::Auto) return std::nullopt;
        return t->keyword_id != KeywordId::Void;
    }
    if (classify(*t, st, const_cast<Scope*>(scope)).kind == ClassFlavour::Enum) return true;
    const Declaration* cls = class_decl_for_type(*t, st, scope, st.instance_registry());
    if (!cls || cls->is_dependent || cls->is_template) return std::nullopt;
    const auto state = copyability_state(cls, st, 0);
    if (!state.known || (state.pending && !t_final_fold)) return std::nullopt;
    const auto& dtor = state.operations[static_cast<std::size_t>(CopyOperation::Dtor)].front();
    if (!dtor.eligible || !dtor.trivial) return false;
    bool eligible = false;
    for (std::size_t i = 0; i < static_cast<std::size_t>(CopyOperation::Dtor); ++i) {
        for (const auto& op : state.operations[i]) {
            if (!op.eligible) continue;
            eligible = true;
            if (!op.trivial) return false;
        }
    }
    return eligible;
}

namespace {

// #2892 — [meta.unary.prop] `is_nothrow_destructible<T>`:
// is_destructible_v<T> and `noexcept(declval<T&>().~T())`. A reference
// is destructible and calls nothing; `void`, a function type and an
// array of unknown bound are not destructible; an array of known bound
// is its element. A class answers by its destructor: deleted or not
// public ([meta.unary.prop]/9 checks access as from a context unrelated
// to T) is not destructible; a noexcept-specifier decides by itself
// (`function_is_nothrow`, undecided = no answer yet); a destructor
// declared WITHOUT one, like the implicit one, is potentially-throwing
// iff some potentially constructed subobject's destructor is
// ([except.spec]/8) — a deleted or private base destructor, or a
// deleted or non-public member one, deletes it ([class.dtor]/7). A
// subobject whose type this cannot see keeps the historical answer
// (non-throwing): only a destructor in hand that can throw, or cannot
// be called, moves the answer to false — the rule fold_constants.cpp's
// `noexcept` operator follows for unknown callees.
// #3012 — `nothrow` false asks `is_destructible<T>` alone: the same walk
// without the exception specifications. A user-provided destructor that
// is neither deleted nor inaccessible is callable whatever its subobjects
// (a subobject it cannot destroy makes its DEFINITION ill-formed); a
// defaulted or implicit one is deleted by such a subobject ([class.dtor]/7).
std::optional<bool> type_nothrow_destructible(const Node& type, SymbolTable& st,
                                              const Scope* scope, int depth,
                                              bool subobject, bool nothrow = true,
                                              const Declaration* user = nullptr);

// Does a member of a union of this type delete its destructor ([class.dtor]/7.1)?
bool variant_member_deletes_destructor(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    for (int hops = 0; t && hops < 32; ++hops) {
        t = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (!t || (t->kind != NodeKind::QualifiedType && t->kind != NodeKind::ArrayType) || t->children.empty()) break;
        t = t->children[0].get();
    }
    const Declaration* const cls = t ? class_instance_for_type(*t, st, scope, st.instance_registry()) : nullptr;
    if (!cls || cls->is_dependent || cls->is_template || cls->template_decl_node) return false;
    const CopyabilityState state = copyability_state(cls, st, 0);
    const auto& dtor = state.operations[static_cast<std::size_t>(CopyOperation::Dtor)];
    return state.known && !state.pending && !dtor.empty() && !(dtor.front().eligible && dtor.front().trivial);
}

// `accessible_from`: the weakest access the caller can use — Public for
// the trait itself and a member subobject, Protected for a base.
std::optional<bool> class_nothrow_destructible(const Declaration* cls, SymbolTable& st,
                                               int depth, KeywordId accessible_from,
                                               bool nothrow = true, const Declaration* user = nullptr) {
    const Node* body = class_body_of(cls);
    if (!body || depth > 32) return std::nullopt;
    const Scope* scope = cls->introduced_scope;
    if (scope && scope->kind == ScopeKind::TemplateParams) {
        for (const Scope* child : scope->children)
            if (child && child->kind == ScopeKind::Class) { scope = child; break; }
    }
    KeywordId access = default_member_access(*body);
    // Of several prospective destructors the one whose constraints hold ([class.dtor]/4).
    const Node* selected = nullptr;
    if (declares_constrained_destructor(*body)) {
        bool constrained = false;
        for (const auto& child : body->children) {
            const Node* const fn = child ? peel_member(child.get()) : nullptr;
            if (!fn || !is_dtor_node(*fn)) continue;
            const auto clause = std::find_if(fn->children.begin(), fn->children.end(), [](const NodePtr& c) {
                return c && c->kind == NodeKind::RequiresClause; });
            if (clause == fn->children.end()) {
                if (!constrained) selected = fn;
                continue;
            }
            if ((*clause)->children.empty() || !(*clause)->children[0]) return std::nullopt;
            const ConstraintResult holds = evaluate_constraint(*(*clause)->children[0], {}, {}, st, scope);
            if (holds.undecided || (holds.satisfied && constrained)) return std::nullopt;
            if (holds.satisfied) selected = fn;
            constrained = constrained || holds.satisfied;
        }
        if (!selected) return false;
    }
    bool provided = false;
    for (const auto& child : body->children) {
        if (!child) continue;
        if (child->kind == NodeKind::AccessSpec) { access = child->keyword_id; continue; }
        const Node* fn = peel_member(child.get());
        if (!fn || !is_dtor_node(*fn) || (selected && fn != selected)) continue;
        if (fn->is_deleted) return false;
        if ((access == KeywordId::Private
             || (access == KeywordId::Protected && accessible_from == KeywordId::Public))
            && user != cls && !(user && may_be_a_friend(*cls->ast_node, class_scope_of(*user)))) {
            return false;
        }
        if (!nothrow && !fn->is_defaulted) return true;   // #3012
        provided = !fn->is_defaulted;
        if (!nothrow) break;
        if (exception_spec_of(*fn) || fn->is_noexcept) {
            bool undecided = false;
            const bool value = function_is_nothrow(*fn, st, scope, &undecided);
            if (undecided) return std::nullopt;
            return value;
        }
        break;
    }
    const std::vector<const Declaration*> bases = concrete_member_bases(cls, st, st.instance_registry());
    if (t_destructor_waits)
        for (const auto& specifiers : cls->ast_node->children)
            if (specifiers && specifiers->kind == NodeKind::BaseSpecList && specifiers->children.size() != bases.size())
                *t_destructor_waits = true;
    for (const Declaration* base : bases) {
        if (t_destructor_waits && base && (base->is_template || base->template_decl_node)) *t_destructor_waits = true;
        if (!base || base == cls || !class_body_of(base)) continue;
        const auto answer = class_nothrow_destructible(base, st, depth + 1,
                                                       KeywordId::Protected, nothrow, cls);
        if (!answer) return std::nullopt;
        if (!*answer) return false;
    }
    std::vector<DataMember> members;
    std::vector<bool> variants;
    collect_members_deep(*body, cls->ast_node->keyword_id == KeywordId::Union, members, variants);
    const std::size_t direct = count_own_fields(*body);
    for (std::size_t m = 0; m < members.size(); ++m) {
        const DataMember& member = members[m];
        if (!member.decl || member.decl->children.empty()
            || !member.decl->children[0] || (variants[m] && m >= direct)) {
            continue;
        }
        const auto answer = type_nothrow_destructible(*member.decl->children[0], st,
                                                      scope, depth + 1, true, nothrow, cls);
        if (!answer) return std::nullopt;
        if (!*answer) return false;
    }
    if (provided) return true;   // it destroys no member of a union
    for (std::size_t m = 0; m < members.size(); ++m)
        if (variants[m] && members[m].decl && !members[m].decl->children.empty() && members[m].decl->children[0]
            && variant_member_deletes_destructor(*members[m].decl->children[0], st, scope)) return false;
    return true;
}

std::optional<bool> type_nothrow_destructible(const Node& type, SymbolTable& st,
                                              const Scope* scope, int depth,
                                              bool subobject, bool nothrow, const Declaration* user) {
    if (depth > 32) return std::nullopt;
    // A type this cannot see: a subobject keeps the historical answer,
    // and so does the trait's own argument once the pipeline's LAST
    // fold has come (an instance not materialised by then never is);
    // before it, the question waits for a later fold.
    const Node* t = &type;
    const auto unknown = [&]() -> std::optional<bool> {
        if (t_destructor_waits) {
            *t_destructor_waits = true;
            if (t && t->kind == NodeKind::TemplateId) (void)request_class_instance(*t, st);
        }
        if (subobject || t_final_fold) return true;
        return std::nullopt;
    };
    std::vector<NodePtr> answers;
    for (int hops = 0; t && hops < 32; ++hops) {
        t = type_behind_names(t, st, scope, answers);
        if (t) t = peel_type_alias_global(t);
        if (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
        } else {
            break;
        }
    }
    if (!t) return unknown();
    switch (t->kind) {
        case NodeKind::ReferenceType:
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
            return true;
        case NodeKind::FunctionType:
            return false;
        case NodeKind::ArrayType:
            if (t->children.size() < 2 || !t->children[0]) return false;
            return type_nothrow_destructible(*t->children[0], st, scope, depth + 1,
                                             subobject, nothrow, user);
        case NodeKind::BuiltinType:
            if (t->keyword_id == KeywordId::Auto) {
                return unknown();
            }
            return t->keyword_id != KeywordId::Void;
        default:
            break;
    }
    if (classify(*t, st, const_cast<Scope*>(scope)).kind == ClassFlavour::Enum) return true;
    const Declaration* cls = class_instance_for_type(*t, st, scope, st.instance_registry());
    if (!cls) cls = class_decl_for_type(*t, st, scope, st.instance_registry());
    if (!cls || cls->is_dependent || cls->is_template
        || (cls->ast_node && cls->ast_node->kind != NodeKind::ClassDecl)) {
        return unknown();
    }
    return class_nothrow_destructible(cls, st, depth, KeywordId::Public, nothrow, user);
}

bool type_lacks_default_init(const Node& type, SymbolTable& st, const Scope* scope, int depth,
                             bool constant, bool variant, const Declaration* user, bool* waits);

// Is the constraint of the constructor template `written` of `cls` not satisfied for a call without arguments:
// `template <class... A> requires (sizeof...(A) > 0) B(A...);`?
bool refuses_no_arguments(const Declaration& cls, const Node& written, SymbolTable& st, const Scope* scope) {
    for (const Declaration* const d : overload_internal::class_constructor_candidates(cls, &st)) {
        if (!d || d->template_decl_node != &written) continue;
        overload_internal::PickProbe probe;
        (void)overload_internal::pick_best({d}, {}, st, scope, /*explicit_template_args=*/nullptr, st.instance_registry(), &probe);
        return probe.substitution_fails > 0 && probe.viable == 0 && !probe.undecided && !probe.constraint_undecided;
    }
    return false;
}

// Has an object of class `cls` provably no initialization without arguments? Its default
// constructor is missing ([class.default.ctor]/1), ambiguous, deleted, inaccessible, or,
// implicit or defaulted on its first declaration, deleted by a subobject it cannot initialize
// (/2). The object is a base (`is_base`) or a member of `user`, or stands alone (null).
// `constant`: a const object, which a class without a user-provided default constructor
// initializes only when it leaves no member without a value ([dcl.init.general]/8). `waits` is
// set where the answer false may change: a specialization is not materialized yet. `initialized`: the base
// whose constructor `cls` inherits and calls; it asks for the other parts of the object. `missing`: each constructor
// takes an argument.
bool class_lacks_default_init(const Declaration* cls, SymbolTable& st, int depth, bool constant,
                              const Declaration* user, bool is_base, bool* waits,
                              const Declaration* initialized = nullptr, bool* missing = nullptr) {
    const Node* const body = class_body_of(cls);
    if (!body || depth > 32 || cls->is_template || cls->template_decl_node) return false;
    if (is_closure_class_decl(*cls->ast_node)) {   // [expr.prim.lambda.closure]/15
        std::vector<DataMember> captures;
        collect_data_members(*body, captures);
        return closure_has_lambda_capture(*cls->ast_node, !captures.empty());
    }
    const Scope* scope = cls->introduced_scope;
    if (scope && scope->kind == ScopeKind::TemplateParams)
        for (const Scope* child : scope->children)
            if (child && child->kind == ScopeKind::Class) { scope = child; break; }
    bool declared = false, plain_choice = false;
    const Node* chosen = nullptr;
    KeywordId access = default_member_access(*body), chosen_access = access;
    for (const auto& child : body->children) {
        if (!child || initialized) continue;
        if (child->kind == NodeKind::AccessSpec) { access = child->keyword_id; continue; }
        const Node* const fn = peel_member(child.get());
        if (!fn) continue;
        const bool pattern = fn->kind == NodeKind::TemplateDecl;
        const Node* const plain = pattern ? template_wrapped_decl(*fn) : fn;
        if (!plain || !is_ctor_node(*plain)) continue;
        declared = true;
        bool needs_argument = false, viable = true, simple = !pattern;
        for (const auto& c : plain->children) {
            if (c && c->kind == NodeKind::ParamList)
                simple = simple && std::none_of(c->children.begin(), c->children.end(), [](const NodePtr& p) {
                    return p && p->kind != NodeKind::ParamDecl;
                });
            if (c && c->kind == NodeKind::ParamList)
                needs_argument = std::any_of(c->children.begin(), c->children.end(), [](const NodePtr& p) {
                    return p && p->kind == NodeKind::ParamDecl && !p->is_pack && p->children.size() < 3
                        && !(p->children.size() == 1 && p->children[0]
                             && p->children[0]->kind == NodeKind::BuiltinType
                             && p->children[0]->keyword_id == KeywordId::Void);
                });
            if (c && c->kind == NodeKind::RequiresClause && !needs_argument) {
                if (pattern) continue;
                if (c->children.empty() || !c->children[0]) return false;
                const ConstraintResult holds = evaluate_constraint(*c->children[0], {}, {}, st, scope);
                if (holds.undecided) {
                    if (waits) *waits = true;
                    return false;
                }
                viable = holds.satisfied;
                simple = false;
            }
        }
        if (needs_argument || !viable || (pattern && refuses_no_arguments(*cls, *fn, st, scope))) continue;
        // Two that take no argument are ambiguous, unless one is a template or constrained.
        if (chosen && plain_choice && simple) return true;
        if (pattern || chosen) return false;
        plain_choice = simple;
        chosen = plain;
        chosen_access = access;
    }
    if (declared && !chosen) {
        const InheritedDefaultConstructor inherited = inherited_default_constructor(*cls, st);
        if (inherited.waits && waits) {
            *waits = true;
            return false;
        }
        if (missing) *missing = !inherited.base;
        if (!inherited.base) return true;
        if (inherited.constructor) initialized = inherited.base;   // an implicit one is judged below
    }
    if (chosen) {
        if (chosen->is_deleted) return true;
        if ((chosen_access == KeywordId::Private || (chosen_access == KeywordId::Protected && !is_base))
            && user != cls && !(user && may_be_a_friend(*cls->ast_node, class_scope_of(*user)))) return true;
        // `X<T>::X() = default;` outside the class is user-provided ([dcl.fct.def.default]/5); the instance
        // has it as a definition.
        if (!chosen->is_defaulted || chosen->kind == NodeKind::CtorDef) return false;
    }
    // Nor is it there where the destructor of a subobject is not (/2.10).
    for (const Declaration* base : concrete_member_bases(cls, st, st.instance_registry())) {
        if (!base || base == cls) continue;
        if (waits && base->template_decl_node) *waits = true;
        if (class_body_of(base)
            && class_nothrow_destructible(base, st, depth + 1, KeywordId::Protected, false, cls) == false) return true;
        if (base == initialized) continue;
        const bool holds_it = initialized && concrete_base_relation(base, initialized, st) != BaseRelation::None;
        if (class_lacks_default_init(base, st, depth + 1, constant, cls, /*is_base=*/true, waits,
                                     holds_it ? initialized : nullptr)) return true;
    }
    const std::function<bool(const Node&, bool)> members_lack = [&](const Node& in, bool is_union) {
        std::vector<DataMember> members;
        collect_data_members(in, members);
        const auto has_initializer = [](const Node& field) {
            const std::size_t at = field.kind == NodeKind::BitFieldDecl ? 3 : 2;
            return field.children.size() > at && field.children[at];
        };
        // A member of a union counts, and so does one with an initializer (/2.10).
        for (const DataMember& m : members)
            if (m.decl && !m.decl->children.empty() && m.decl->children[0]
                && type_nothrow_destructible(*m.decl->children[0], st, scope, depth + 1, true, false, cls) == false)
                return true;
        // At most one variant member has an initializer, and then no other is initialized.
        if (is_union && std::any_of(members.begin(), members.end(),
                                    [&](const DataMember& m) { return m.decl && has_initializer(*m.decl); }))
            return false;
        if (is_union && constant && !members.empty()) return true;
        for (const DataMember& m : members)
            if (m.decl && !m.decl->children.empty() && m.decl->children[0] && !has_initializer(*m.decl)
                && type_lacks_default_init(*m.decl->children[0], st, scope, depth + 1, constant, is_union, cls,
                                           waits)) return true;
        for (const auto& child : in.children) {
            const Node* const n = child ? peel_member(child.get()) : nullptr;
            if (n && n->kind == NodeKind::ClassDecl && !n->children.empty() && n->children[0]
                && n->children[0]->kind == NodeKind::ClassBody
                && members_lack(*n->children[0], n->keyword_id == KeywordId::Union)) return true;
        }
        return false;
    };
    return members_lack(*body, cls->ast_node->keyword_id == KeywordId::Union);
}

// The same for a subobject or object of any type. `variant`: a member of a union, whose
// default constructor must be trivial.
bool type_lacks_default_init(const Node& type, SymbolTable& st, const Scope* scope, int depth,
                             bool constant, bool variant, const Declaration* user, bool* waits) {
    const Node* t = &type;
    std::vector<NodePtr> answers;
    for (int hops = 0; t && hops < 32; ++hops) {
        t = type_behind_names(t, st, scope, answers);
        if (!t || t->children.empty() || !t->children[0]) break;
        if (t->kind == NodeKind::QualifiedType) constant = constant || t->keyword_id == KeywordId::Const;
        else if (t->kind != NodeKind::ArrayType) break;
        t = t->children[0].get();
    }
    if (!t) return false;
    switch (t->kind) {
    case NodeKind::ReferenceType: return true;
    case NodeKind::PointerType: case NodeKind::MemberPointerType: return constant && !variant;
    case NodeKind::BuiltinType:
        return constant && !variant && t->keyword_id != KeywordId::Auto;
    default: break;
    }
    if (classify(*t, st, const_cast<Scope*>(scope)).kind == ClassFlavour::Enum) return constant && !variant;
    const Declaration* const cls = class_instance_for_type(*t, st, scope, st.instance_registry());
    if (waits && names_template_specialization(*t) && (!cls || cls->template_decl_node)) *waits = true;
    if (!cls || cls->is_dependent || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) return false;
    return class_lacks_default_init(cls, st, depth, constant, user, /*is_base=*/false, waits)
        || (variant && default_ctor_trivial(*t, st, scope) == false);
}

// Collect the whole transitive base list (with repeats) so
// [class.prop]/3.5 — "at most one base class subobject of any given
// type" — can reject a non-virtual diamond.
void collect_bases(const Declaration* d, SymbolTable& st, int depth,
                   std::vector<const Declaration*>& out) {
    if (!d || depth > 16) return;
    for (const Declaration* base : bases_made(*d, st, nullptr)) {
        // H6 r3 — a null slot is an UNKNOWN base (scope_builder keeps
        // one slot per BaseSpec, so `W<int>::V, W<long>::V` is two
        // nulls). Listing it would make two unknowns read as the same
        // base twice in the 3.5 check below; it is skipped, the
        // permissive answer the trait gives any class it cannot see.
        if (!base) continue;
        out.push_back(base);
        collect_bases(base, st, depth + 1, out);
    }
}

// One `: [virtual] [access] Base` edge of a class. `Declaration::bases`
// keeps only the resolved base Declaration — the access specifier and
// the `virtual` marker live on the BaseSpec AST node, and both decide
// whether a derived→base CONVERSION is legal (`__is_base_of` is
// deliberately blind to them, so the two questions can't share a
// walker).
struct BaseEdge {
    const Declaration* base = nullptr;
    bool is_public = true;
    bool is_virtual = false;
};

// Pair a class's BaseSpec nodes with its resolved `bases` entries.
// scope_builder fills `bases` by walking the same BaseSpec nodes in the
// same order (pushing a null for an unresolvable base), so a positional
// zip is exact whenever the two lists have equal length. When they
// don't — a degenerate base-clause shape scope_builder skipped without
// recording a slot — fall back to "every base public and non-virtual",
// which reproduces the pre-existing access-blind behaviour rather than
// inventing an answer.
std::vector<BaseEdge> base_edges(const Declaration* d) {
    std::vector<BaseEdge> out;
    if (!d || d->kind != DeclKind::Type) return out;
    std::vector<const Node*> specs;
    if (d->ast_node && d->ast_node->kind == NodeKind::ClassDecl) {
        for (const auto& c : d->ast_node->children) {
            if (!c) continue;
            if (c->kind == NodeKind::BaseSpec) {
                specs.push_back(c.get());
            } else if (c->kind == NodeKind::BaseSpecList) {
                for (const auto& b : c->children) {
                    if (b && b->kind == NodeKind::BaseSpec) specs.push_back(b.get());
                }
            }
        }
    }
    const bool zip = specs.size() == d->bases.size();
    // Unspecified access follows the class-key ([class.access.base]/2):
    // public for `struct` / `union`, private for `class`.
    const bool default_public =
        !(d->ast_node && d->ast_node->keyword_id == KeywordId::Class);
    for (std::size_t i = 0; i < d->bases.size(); ++i) {
        BaseEdge e;
        e.base = d->bases[i];
        if (zip && specs[i]) {
            const KeywordId acc = specs[i]->keyword_id;
            e.is_public = acc == KeywordId::Public
                || (acc != KeywordId::Private && acc != KeywordId::Protected
                    && default_public);
            e.is_virtual = specs[i]->int_value == 1;
        }
        out.push_back(e);
    }
    return out;
}

// One derivation path from a class down to a base, reduced to the base
// SUBOBJECT it designates. Every virtual base of a given type is a
// single shared subobject, so two paths that agree from their last
// virtual edge onwards reach the same subobject even when they differ
// above it — that is what makes the virtual diamond unambiguous and the
// non-virtual one ambiguous.
struct BasePath {
    std::vector<const Declaration*> subobject;
    bool through_virtual = false;
    bool accessible = true;
};

void collect_base_paths(const Declaration* cur, const Declaration* target,
                        std::vector<const Declaration*>& chain,
                        int last_virtual, bool accessible,
                        std::vector<BasePath>& out, int depth, bool* incomplete = nullptr) {
    // The path cap is a runaway guard for a wide hierarchy; hitting it
    // can only add paths, i.e. report ambiguity, never invent one.
    if (!cur || depth > 16 || out.size() > 64) {
        if (incomplete) *incomplete = true;
        return;
    }
    if (cur == target) {
        BasePath p;
        const std::size_t start =
            last_virtual < 0 ? 0u : static_cast<std::size_t>(last_virtual);
        p.subobject.assign(chain.begin() + static_cast<std::ptrdiff_t>(start),
                            chain.end());
        p.accessible = accessible;
        p.through_virtual = last_virtual >= 0;
        out.push_back(std::move(p));
        return;
    }
    for (const BaseEdge& e : base_edges(cur)) {
        if (!e.base) {
            if (incomplete) *incomplete = true;
            continue;
        }
        chain.push_back(e.base);
        collect_base_paths(e.base, target, chain,
                            e.is_virtual ? static_cast<int>(chain.size()) - 1
                                          : last_virtual,
                            accessible && e.is_public, out, depth + 1, incomplete);
        chain.pop_back();
    }
}

// [conv.ptr]/3 and [dcl.init.ref]/5: `D*` → `B*` (and `D&` → `B&`, and
// the by-value slice) require B to be an ACCESSIBLE, UNAMBIGUOUS base
// class of D. `is_derived_from` answers the weaker "is B anywhere in
// D's base graph", which is right for `__is_base_of` but reports a
// private base and a non-virtual diamond as convertible.
bool derived_to_base_convertible_impl(const Declaration* d,
                                 const Declaration* base) {
    if (!d || !base) return false;
    if (d == base) return true;
    std::vector<const Declaration*> chain;
    std::vector<BasePath> paths;
    collect_base_paths(d, base, chain, -1, true, paths, 0);
    if (paths.empty()) return false;
    bool accessible = false;
    for (const BasePath& p : paths) {
        // A second, distinct subobject makes the conversion ambiguous —
        // no path is chosen and access never comes up.
        if (p.subobject != paths.front().subobject) return false;
        accessible = accessible || p.accessible;
    }
    return accessible;
}

bool class_is_standard_layout(const Declaration* d, SymbolTable& st,
                              int depth, bool* waits) {
    if (!d || depth > 16) return true;
    const Node* body = class_body_of(d);
    // Opaque / forward-declared: nothing to inspect, stay permissive.
    if (!body) return true;

    // 3.2 — no virtual functions and no virtual base classes, anywhere
    // in the hierarchy.
    if (any_in_hierarchy(d, has_virtual_member, st, waits)
        || any_in_hierarchy(d, has_virtual_destructor, st, waits)) {
        return false;
    }
    if (declares_virtual_base(d)) return false;
    std::vector<const Declaration*> bases;
    collect_bases(d, st, 0, bases);
    for (const Declaration* b : bases) {
        if (declares_virtual_base(b)) return false;
    }

    // 3.5 — at most one base class subobject of any given type.
    for (std::size_t i = 0; i < bases.size(); ++i) {
        for (std::size_t j = i + 1; j < bases.size(); ++j) {
            if (bases[i] == bases[j]) return false;
        }
    }

    if (!members_are_standard_layout(*body, st, d->introduced_scope, depth, waits)) return false;

    // 3.7 — no base is of a type that is at the address of the first member: the two would share it.
    if (!bases.empty()) {
        std::vector<const Declaration*> at_start;
        collect_types_at_the_start(*body, st, d->introduced_scope, depth, waits, at_start);
        for (const Declaration* const b : bases)
            if (!b->template_decl_node && std::find(at_start.begin(), at_start.end(), b) != at_start.end()) return false;
    }

    // 3.4 — every base class is itself standard-layout, and 3.6 — the
    // non-static data members are all declared in one class.
    for (const Declaration* b : bases_made(*d, st, waits)) {
        if (!class_is_standard_layout(b, st, depth + 1, waits)) return false;
    }
    return count_data_carriers(d, st, 0) <= 1;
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

// Walk a class Declaration's own non-static data members in
// declaration order. Looks at the `ClassDecl`'s `ClassBody`
// children and pairs each `VarDecl` with its Declaration via the
// class's `introduced_scope` ordinary lookup. A modified member
// (`mutable int m;`, `static int s;`) parses as
// DeclModifierList(<keywords>, VarDecl), so the body child is
// peeled down to the inner declaration — which is also the node
// the member's `Declaration::ast_node` points at. `static` members
// are then dropped on the back-filled `is_static_member` flag
// (scope_builder.cpp hoists the modifier keywords onto the
// Declaration); `mutable` ones are non-static data members and
// count.
//
// Used by `nonstatic_data_members_count` / `nonstatic_data_member_at`
// metafunctions in the C1-Tier-4 fold path.
using semantics::own_data_members;

// Walk a class's ClassBody in source order and resolve each
// member-shaped child to its `Declaration` via the introduced
// scope's by-name map. Returns every kind of member: data
// fields, static data, member functions, type aliases, nested
// types, ... Used by Tier 4 broadening — `members_count` /
// `member_at` / their static-only / function-only siblings. The
// `keep` predicate filters down to the kind the caller wants;
// pass an always-true predicate for the full `members_of` view.
template <class Keep>
std::vector<const Declaration*> walk_class_members(
        const Declaration* cls, Keep keep) {
    std::vector<const Declaration*> out;
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node) return out;
    if (cls->ast_node->kind != NodeKind::ClassDecl) return out;
    if (!cls->introduced_scope) return out;
    const Node* body = nullptr;
    for (const auto& c : cls->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    }
    if (!body) return out;

    // Peel a wrapping DeclModifierList to reach the inner member
    // node (the one that carries the name slot); `static` data
    // members and modified methods land that way.
    auto inner_of = [](const Node* n) -> const Node* {
        if (!n) return nullptr;
        if (n->kind == NodeKind::DeclModifierList && !n->children.empty()) {
            return n->children.back().get();
        }
        return n;
    };
    // Where in the inner shape the member's name slot lives.
    auto name_node = [](const Node* inner) -> const Node* {
        if (!inner) return nullptr;
        switch (inner->kind) {
            case NodeKind::VarDecl:
            case NodeKind::ParamDecl:
            case NodeKind::FieldDecl:
            case NodeKind::BitFieldDecl:
                // Children = (Type, Name, [Init])
                return inner->children.size() >= 2 ? inner->children[1].get()
                                                    : nullptr;
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
                return inner->children.size() >= 2 ? inner->children[1].get()
                                                    : nullptr;
            case NodeKind::CtorDef:
            case NodeKind::CtorDecl:
            case NodeKind::DtorDef:
            case NodeKind::DtorDecl:
                return inner->children.empty() ? nullptr
                                                : inner->children[0].get();
            case NodeKind::ClassDecl:
                return inner->children.empty() ? nullptr
                                                : inner->children[0].get();
            case NodeKind::UsingAliasDecl:
                return inner->children.empty() ? nullptr
                                                : inner->children[0].get();
            case NodeKind::EnumDecl:
                // The one layout reader: an unnamed `enum : u64 {…}`
                // has no name slot — its first child is the base (n1).
                return ast_helpers::enum_decl_parts(*inner).name;
            default:
                return nullptr;
        }
    };

    for (const auto& mc : body->children) {
        if (!mc) continue;
        if (mc->kind == NodeKind::AccessSpec) continue;
        if (mc->kind == NodeKind::StaticAssertDecl) continue;
        const Node* inner = inner_of(mc.get());
        if (!inner) continue;
        const Node* nm = name_node(inner);
        if (!nm || nm->kind != NodeKind::NameRef) continue;
        const auto* hit = cls->introduced_scope->find_direct(nm->text);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d && d->ast_node == inner && keep(*d)) {
                out.push_back(d);
                break;
            }
        }
    }
    return out;
}

// Walk an EnumDecl's Enumerator children in source order, mapping
// each to its Declaration via the enclosing scope (or the enum's
// `introduced_scope` for `enum class`). Used by `enumerators_count`
// / `enumerator_at` metafunctions in the C1-Tier-4 fold path.
std::vector<const Declaration*> own_enumerators(
    const Declaration* enm, const SymbolTable& /*st*/) {
    std::vector<const Declaration*> out;
    if (!enm || enm->kind != DeclKind::Type) return out;
    if (!enm->ast_node) return out;
    const Node& ed = *enm->ast_node;
    if (ed.kind != NodeKind::EnumDecl) return out;
    // Unscoped enum: enumerators live in the enclosing scope.
    // `enum class`: in the enum's own `introduced_scope`.
    const Scope* host_scope = enm->introduced_scope
                                 ? enm->introduced_scope
                                 : enm->owning_scope;
    if (!host_scope) return out;
    const std::size_t first = ast_helpers::enum_decl_parts(ed).first_enumerator;
    for (std::size_t i = first; i < ed.children.size(); ++i) {
        const Node* e = ed.children[i].get();
        if (!e || e->kind != NodeKind::Enumerator || e->children.empty()) continue;
        const Node& name_n = *e->children[0];
        if (name_n.kind != NodeKind::NameRef) continue;
        const auto* hit = host_scope->find_direct(name_n.text);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d && d->kind == DeclKind::Enumerator
                && d->ast_node == e) {
                out.push_back(d);
                break;
            }
        }
    }
    return out;
}

// Flatten `Declaration::annotations` into a single sequence of
// attribute payloads in source order. Each entry on
// `Declaration::annotations` is an `AttributeList` (one `[[…]]`
// chunk); its children mix two flavours:
//   * Legacy C++ attributes (`nodiscard`, `deprecated("…")`, …):
//     each child is one attribute (NameRef / CallExpr / …).
//   * P3394 annotations (`[[=expr]]`): the `=` sits as a stray
//     `TokenPunct` followed by the value Expr. We collapse the
//     pair into a single payload pointing at the value Expr —
//     that's what user-visible `annotation_at(k)` reflects.
std::vector<const Node*> own_annotations(const Declaration* d) {
    std::vector<const Node*> out;
    if (!d) return out;
    for (const Node* al : d->annotations) {
        if (!al || al->kind != NodeKind::AttributeList) continue;
        for (std::size_t i = 0; i < al->children.size(); ++i) {
            const Node* c = al->children[i].get();
            if (!c) continue;
            // P3394 `[[=expr]]` shape: TokenPunct(=) followed by
            // the value Expr.
            if (c->kind == NodeKind::TokenPunct
                && c->punct_id == PunctuatorId::Equal
                && i + 1 < al->children.size()
                && al->children[i + 1]) {
                out.push_back(al->children[i + 1].get());
                ++i;   // skip the value we just consumed
                continue;
            }
            if (c->kind == NodeKind::TokenPunct) continue;  // stray
            out.push_back(c);
        }
    }
    return out;
}

// Build a synth `ReflectionExpr` whose operand is a deep-copy of
// an attribute node (NameRef "nodiscard", CallExpr(deprecated,
// …), etc.). cpplet has no Declaration for an attribute, so the
// reflection's `resolved_decl` stays null; the runtime id slot is
// left at the null-reflection sentinel (id 0). `identifier_of`
// peels the attribute's spelling off the operand subtree when the
// reflection has no Declaration, which is the primary user query
// for Tier 15. Source location is borrowed from `src` so
// diagnostics point at the user-written metafunction call.
NodePtr make_annotation_reflection(const Node* attr_node, const Node& src) {
    auto rx = std::make_unique<Node>();
    rx->kind = NodeKind::ReflectionExpr;
    rx->start_loc = src.start_loc;
    rx->end_loc = src.end_loc;
    rx->resolved_decl = nullptr;
    if (attr_node) {
        rx->children.push_back(deep_copy(*attr_node));
    }
    return rx;
}

// Pull the spelling off an attribute node — the NameRef text
// directly for bare `[[nodiscard]]`, the callee's NameRef text
// for argumented `[[deprecated("…")]]`, the QualifiedName leaf
// for namespaced attributes. Returns empty when the attribute
// doesn't carry a recognisable identifier.
std::string_view annotation_identifier(const Node& attr) {
    if (attr.kind == NodeKind::NameRef) return attr.text;
    if (attr.kind == NodeKind::CallExpr && !attr.children.empty()) {
        return annotation_identifier(*attr.children[0]);
    }
    if (attr.kind == NodeKind::QualifiedName && !attr.children.empty()) {
        const Node& leaf = *attr.children.back();
        if (leaf.kind == NodeKind::NameRef) return leaf.text;
    }
    return {};
}

// Synthesise a `ReflectionExpr` AST node that reflects the
// Declaration `d`. The operand subtree is a fresh NameRef with
// `resolved_decl` pinned to `d` (the simplest shape — the
// metafunction folder later reads `ReflectionExpr.resolved_decl`,
// which we set directly). `src` carries the source location of
// the call we're replacing so diagnostics keep tracking the
// user-written site.
NodePtr make_reflection_of(const Declaration* d, const Node& src,
                             SymbolTable& st) {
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
    // Pin the runtime id so this synth reflection lowers to the
    // same `IntConst` a literal `^^X` would. Without this, the
    // synth `int_value` defaults to 0 (the null-reflection
    // sentinel) and equality / runtime metafunction dispatch
    // against literal forms breaks.
    rx->int_value = static_cast<std::int64_t>(st.register_reflection(d));
    return rx;
}

// Innermost-first lookup of a block-scope alias by spelling. Null when
// the name was not declared by any enclosing block we walked through.
const Node* find_local_alias(const std::vector<LocalTypeAlias>* aliases,
                              std::string_view name) {
    if (!aliases || name.empty()) return nullptr;
    for (auto it = aliases->rbegin(); it != aliases->rend(); ++it) {
        if (it->name == name) return it->target;
    }
    return nullptr;
}

// #2966 — [conv.qual]/3 below an outer pointer (or reference,
// [dcl.init.ref]/4 asks the same of "pointer to T2" → "pointer to T1"):
// is the pointee `from` qualification-convertible to `to`? Both are
// read as written (aliases and cv not yet peeled) and split at every
// pointer / member-pointer level ([conv.qual]/1). An array is no level
// of its own: its cv is its element's ([basic.type.qualifier]/3,
// [conv.qual]/1 "taken as the cv-qualifiers of the array"), so a run
// of array bounds and the element below them share ONE cv — the
// reading clang and GCC both implement (`int(*)[]` → `volatile
// int(*)[]` converts). The rule: every cv_j only ADDS (cv1_j ⊆
// cv2_j), an array bound stays or is dropped (`int[2]` → `int[]`,
// never the reverse), the levels match (pointer / member pointer of
// one class), the bottom U is one type, and wherever level j changes
// every cv2_k with 0 < k < j holds `const` (`int**` → `const int**`
// is no conversion, `int**` → `const int* const*` is).
//
// Answers `Unknown` unless BOTH pointees are such compound types and
// every datum compared is provably read — a one-level pointee (class
// derived → base, `void*`) is the caller's own arm, and an unpeeled
// alias, a non-literal bound or a member-pointer class the canonical
// speller cannot equate is never taken as "no conversion".
enum class QualConv { Unknown, Yes, No };

QualConv qualification_convertible(const Node* from, const Node* to,
                                   SymbolTable& st) {
    constexpr unsigned kConst = 1u, kVolatile = 2u;
    enum class P { Pointer, MemberPointer, Bottom };
    struct Level {
        unsigned cv = 0;
        std::vector<const Node*> bounds;   // array bounds (null: unknown)
        P kind = P::Bottom;
        const Node* extra = nullptr;   // member-pointer class / bottom U
    };
    auto peel_cv = [&](const Node* t, unsigned& cv) {
        for (int d = 0; t && d < 16; ++d) {
            t = peel_type_alias_global(t);
            if (!t || t->kind != NodeKind::QualifiedType
                || t->children.empty()) {
                break;
            }
            if (t->keyword_id == KeywordId::Const) cv |= kConst;
            if (t->keyword_id == KeywordId::Volatile) cv |= kVolatile;
            t = t->children[0].get();
        }
        return t;
    };
    auto decompose = [&](const Node* t, std::vector<Level>& levels) {
        for (int guard = 0; t && guard < 64; ++guard) {
            Level lv;
            t = peel_cv(t, lv.cv);
            // A cv on the array (`const A`, A an array alias) is the
            // element's, and the element's is the array's: one cv.
            while (t && t->kind == NodeKind::ArrayType
                   && !t->children.empty() && t->children[0]) {
                lv.bounds.push_back(t->children.size() >= 2
                                        ? t->children[1].get() : nullptr);
                t = peel_cv(t->children[0].get(), lv.cv);
            }
            if (!t) return false;
            if (t->kind == NodeKind::PointerType && !t->children.empty()
                && t->children[0]) {
                lv.kind = P::Pointer;
                levels.push_back(std::move(lv));
                t = t->children[0].get();
                continue;
            }
            if (t->kind == NodeKind::MemberPointerType
                && t->children.size() == 2 && t->children[0]
                && t->children[1]) {
                lv.kind = P::MemberPointer;
                lv.extra = t->children[1].get();
                levels.push_back(std::move(lv));
                t = t->children[0].get();
                continue;
            }
            lv.kind = P::Bottom;
            lv.extra = t;
            levels.push_back(std::move(lv));
            return true;
        }
        return false;
    };
    auto compound = [&](const Node* t) {
        unsigned ignored = 0;
        t = peel_cv(t, ignored);
        return t && (t->kind == NodeKind::PointerType
                     || t->kind == NodeKind::ArrayType
                     || t->kind == NodeKind::MemberPointerType);
    };
    if (!compound(from) || !compound(to)) return QualConv::Unknown;
    std::vector<Level> fl, tl;
    if (!decompose(from, fl) || !decompose(to, tl)) return QualConv::Unknown;
    const target::TargetInfo& ti = st.target_info();
    auto same_type = [&](const Node& a, const Node& b) {
        return types_equal(a, b) || same_canonical_type(a, b, ti);
    };
    // Different depths or two different bottoms: not similar, and so no
    // conversion — but only once the bottoms are provably distinct (two
    // fundamental types), never on an unread spelling.
    const Node* fu = fl.back().extra;
    const Node* tu = tl.back().extra;
    if (fl.size() != tl.size() || !same_type(*fu, *tu)) {
        const bool fundamental = fu->kind == NodeKind::BuiltinType
                                 && tu->kind == NodeKind::BuiltinType;
        return fundamental ? QualConv::No : QualConv::Unknown;
    }
    bool const_so_far = true;   // every cv2_k, 0 < k < j, holds const
    for (std::size_t j = 0; j < fl.size(); ++j) {
        const Level& a = fl[j];
        const Level& b = tl[j];
        if (a.kind != b.kind || a.bounds.size() != b.bounds.size()) {
            return QualConv::No;
        }
        if (a.cv & ~b.cv) return QualConv::No;
        bool changed = a.cv != b.cv;
        for (std::size_t i = 0; i < a.bounds.size(); ++i) {
            const Node* x = a.bounds[i];
            const Node* y = b.bounds[i];
            if (!y) {
                changed = changed || x;   // the bound is dropped
            } else if (!x) {
                return QualConv::No;      // `int[]` never gains one
            } else if (x->kind == NodeKind::IntegerLit
                       && y->kind == NodeKind::IntegerLit) {
                if (x->int_value != y->int_value) return QualConv::No;
            } else if (!types_equal(*x, *y)) {
                return QualConv::Unknown;
            }
        }
        if (a.kind == P::MemberPointer && !same_type(*a.extra, *b.extra)) {
            return QualConv::Unknown;
        }
        if (changed && !const_so_far) return QualConv::No;
        const_so_far = const_so_far && (b.cv & kConst) != 0;
    }
    return QualConv::Yes;
}

// The answer of one INVOKE form ([func.require]/1) for
// `__is_invocable` / `__is_nothrow_invocable`.
enum class Invocable { No, Yes, Undecided };

}  // namespace

bool class_is_abstract(const Declaration& cls, SymbolTable& st, bool& waits) {
    bool pending = false;
    const bool abstract = hierarchy_is_abstract(&cls, st, &pending);
    waits = waits || pending;
    return abstract && !pending;
}
bool class_is_polymorphic(const Declaration& cls, SymbolTable& st, bool& waits) {
    return any_in_hierarchy(&cls, has_virtual_member, st, &waits);
}
bool class_lacks_default_init(const Declaration& cls, const Declaration& initialized, SymbolTable& st, bool& waits) {
    return class_lacks_default_init(&cls, st, 0, false, nullptr, /*is_base=*/false, &waits, &initialized);
}

bool class_lacks_default_init(const Node& type, SymbolTable& st, const Scope* scope, bool& waits) {
    return type_lacks_default_init(type, st, scope, 0, false, false, nullptr, &waits);
}

const char* default_initialization_error(const Node& type, bool const_rule, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    bool constant = false, waits = false;
    for (int hops = 0; t && hops < 32; ++hops) {
        t = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (!t || t->children.empty() || !t->children[0]) break;
        if (t->kind == NodeKind::QualifiedType) constant = constant || t->keyword_id == KeywordId::Const;
        else if (t->kind != NodeKind::ArrayType) break;
        t = t->children[0].get();
    }
    if (!t || t->kind == NodeKind::ReferenceType || tree_has_dependent_name_ref(*t)) return nullptr;
    const bool any = type_lacks_default_init(*t, st, scope, 0, false, false, nullptr, &waits);
    if (!any && const_rule && constant && type_lacks_default_init(*t, st, scope, 0, true, false, nullptr, &waits) && !waits)
        return "default-initialization leaves an object of a const type without a value";
    const Declaration* const cls = any ? class_instance_for_type(*t, st, scope, st.instance_registry()) : nullptr;
    if (!cls || waits) return nullptr;
    const Node* const body = class_body_of(cls);
    if (!body) return nullptr;
    const bool declares = std::any_of(body->children.begin(), body->children.end(), [](const NodePtr& m) {
        const Node* const fn = m ? peel_member(m.get()) : nullptr;
        const Node* const plain = fn && fn->kind == NodeKind::TemplateDecl ? template_wrapped_decl(*fn) : fn;
        return plain && is_ctor_node(*plain);
    });
    if (!declares) return "default-initialization calls an implicitly deleted default constructor";
    // One that is private is judged where it is called.
    bool missing = false;
    if (!class_lacks_default_init(cls, st, 0, false, /*user=*/cls, false, &waits, nullptr, &missing) || waits) return nullptr;
    return missing ? kNoDefaultConstructor : kDeletedDefaultConstructor;
}

std::optional<bool> destructor_callable(const Node& type, SymbolTable& st, const Scope* scope,
                                        bool nothrow, bool* waits) {
    bool* const outer = t_destructor_waits;
    t_destructor_waits = waits;
    const std::optional<bool> answer = type_nothrow_destructible(type, st, scope, 0, false, nothrow);
    t_destructor_waits = outer;
    return answer;
}

bool base_provably_ambiguous(const Declaration* derived,
                              const Declaration* base) {
    std::vector<const Declaration*> chain;
    std::vector<BasePath> paths;
    collect_base_paths(derived, base, chain, -1, true, paths, 0);
    for (const BasePath& path : paths) {
        if (path.subobject != paths.front().subobject) return true;
    }
    return false;
}

bool base_provably_inaccessible(const Declaration* derived,
                                const Declaration* base) {
    std::vector<const Declaration*> chain;
    std::vector<BasePath> paths;
    bool incomplete = false;
    collect_base_paths(derived, base, chain, -1, true, paths, 0, &incomplete);
    if (incomplete || paths.empty()) return false;
    for (const BasePath& path : paths) {
        if (path.accessible) return false;
    }
    return true;
}

bool base_provably_virtual(const Declaration* derived, const Declaration* base) {
    std::vector<const Declaration*> chain;
    std::vector<BasePath> paths;
    collect_base_paths(derived, base, chain, -1, true, paths, 0);
    for (const BasePath& path : paths)
        if (path.through_virtual) return true;
    return false;
}

bool derived_to_base_convertible(const Declaration* derived,
                                 const Declaration* base) {
    return derived_to_base_convertible_impl(derived, base);
}

std::vector<BaseSpecifierFacts> base_specifier_facts(const Declaration* cls) {
    std::vector<BaseSpecifierFacts> out;
    for (const BaseEdge& e : base_edges(cls)) {
        out.push_back({e.is_public, e.is_virtual});
    }
    return out;
}

std::optional<target::IntKind> resolved_int_kind(const Node& type,
                                                 SymbolTable& st,
                                                 const Scope* scope) {
    std::vector<NodePtr> storage;
    const Node* t = &type;
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t) break;
        if (const std::optional<target::IntKind> k = int_kind_of(*t)) return k;
        if (t->kind == NodeKind::DecltypeExpr) {
            // The one authority on what a `decltype` denotes (#1203).
            NodePtr ty = infer_decltype_type(*t, st, scope);
            if (!ty) return std::nullopt;
            reduce_inferred_alias_ids(ty, st);
            storage.push_back(std::move(ty));
            t = storage.back().get();
            continue;
        }
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            t = next;
            continue;
        }
        if (const Declaration* d = type_node_decl(t); d && d->ast_node) {
            if (const Node* target = ast_helpers::alias_target_of(*d->ast_node)) {
                if (d->owning_scope) scope = d->owning_scope;
                t = target;
                continue;
            }
        }
        if (t->kind == NodeKind::TemplateId) {
            if (NodePtr reduced = try_reduce_alias_template_id(*t, st)) {
                storage.push_back(std::move(reduced));
                t = storage.back().get();
                continue;
            }
        }
        break;
    }
    return std::nullopt;
}

std::optional<bool> enum_values_fit_resolved(const Declaration& ed,
                                             target::IntKind to,
                                             SymbolTable& st,
                                             EnumValuesRefusal* why) {
    if (!ed.ast_node || ed.ast_node->kind != NodeKind::EnumDecl) {
        if (why) *why = EnumValuesRefusal::NotAnEnum;
        return std::nullopt;
    }
    const Node& decl = *ed.ast_node;
    std::optional<target::IntKind> base;
    if (const Node* written = ast_helpers::enum_decl_parts(decl).base) {
        // The enum-base is looked up where the enumeration is declared.
        base = resolved_int_kind(*written, st, ed.owning_scope);
    }
    return enum_values_fit(decl, to, st.target_info(), base, why);
}

// C2 (wave 8) — `T t(declval<U>());` for a REFERENCE `T` whose
// referred-to type is REFERENCE-RELATED to `U`'s ([dcl.init.ref]/4: the
// same type or a base class of it, cv aside). Such a binding is decided
// by [dcl.init.ref]/5 without any conversion: valid iff the reference is
// at least as cv-qualified as the operand (/5.4.4), an rvalue reference
// is not bound to an lvalue (/5.4.4), and an lvalue reference binds an
// rvalue only when it is to a const, non-volatile type (/5.2, /5.3).
// `declval<U>()` is an lvalue for an lvalue-reference `U` and an xvalue
// otherwise ([declval]). nullopt when the shape is anything else — a
// non-reference target, an unstamped reference, an operand the types
// cannot be proven related to — and the caller keeps its own answer.
static std::optional<bool> reference_binds_related(const Node& to_type,
        const Node& from_type, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry) {
    NodePtr to = deep_copy(to_type);
    reduce_inferred_alias_ids(to, st);
    NodePtr from = deep_copy(from_type);
    reduce_inferred_alias_ids(from, st);
    if (!to || !from) return std::nullopt;
    // The reference shape of a type as [dcl.ref] reads it: a cv-qualifier
    // applied to a reference is ignored (/1) and a reference to a
    // reference collapses, to an lvalue reference when either is one
    // (/6) -- `const T&` with `T = S&` is `S&`, which substitution may
    // leave spelled `ReferenceType(const ReferenceType(S))`. `cv` is the
    // referred-to type's; null for an unstamped reference (the
    // ReferenceType landmine: no category, so no answer).
    const unsigned kConst = 1u, kVolatile = 2u;
    struct RefShape { const Node* base = nullptr; bool is_ref = false;
                      bool lvalue = false; unsigned cv = 0; };
    const auto ref_shape = [&](const Node* n) {
        RefShape r;
        while (n) {
            if (n->kind == NodeKind::QualifiedType && !n->children.empty()) {
                if (n->keyword_id == KeywordId::Const) r.cv |= kConst;
                else if (n->keyword_id == KeywordId::Volatile) r.cv |= kVolatile;
                else return RefShape{};
                n = n->children[0].get();
                continue;
            }
            if (n->kind == NodeKind::ReferenceType) {
                if (n->children.empty()
                    || (n->punct_id != PunctuatorId::Amp
                        && n->punct_id != PunctuatorId::LogicalAnd)) {
                    return RefShape{};
                }
                r.lvalue = r.lvalue || n->punct_id == PunctuatorId::Amp;
                r.is_ref = true;
                r.cv = 0;
                n = n->children[0].get();
                continue;
            }
            break;
        }
        r.base = n;
        return r;
    };
    const RefShape ts = ref_shape(to.get());
    if (!ts.base || !ts.is_ref) return std::nullopt;
    const RefShape fs = ref_shape(from.get());
    if (!fs.base) return std::nullopt;
    const bool to_rvalue = !ts.lvalue;
    const bool src_lvalue = fs.is_ref && fs.lvalue;
    const unsigned cv1 = ts.cv, cv2 = fs.cv;
    const Node* t0 = ts.base;
    const Node* u0 = fs.base;
    if (!t0 || !u0 || t0->kind == NodeKind::ReferenceType
        || u0->kind == NodeKind::ReferenceType) {
        return std::nullopt;
    }
    // The cv of an array is that of its elements ([basic.type.qualifier]/3), which `can_construct_type` reads.
    if (t0->kind == NodeKind::ArrayType && u0->kind == NodeKind::ArrayType) return std::nullopt;
    // An alias the caller could not peel to a non-dependent type (the
    // generic body's `using D = T;`) may still name a reference, void or
    // a function type per instance: not a type this rule can read.
    const auto holds_alias_name = [](const Node* n) {
        std::vector<const Node*> work{n};
        while (!work.empty()) {
            const Node* cur = work.back();
            work.pop_back();
            if (!cur) continue;
            const Declaration* d = (cur->kind == NodeKind::NameRef
                                    || cur->kind == NodeKind::QualifiedName)
                ? type_node_decl(cur) : nullptr;
            if (d && d->ast_node
                && (d->ast_node->kind == NodeKind::UsingAliasDecl
                    || d->ast_node->kind == NodeKind::TypedefDecl)) {
                return true;
            }
            for (const auto& c : cur->children) work.push_back(c.get());
        }
        return false;
    };
    // `N::It` with `using N = Range<int>;` where the instance has a class `It`.
    const auto member_class = [&](const Node* n) {
        const Declaration* const d = n->kind == NodeKind::QualifiedName ? member_in_instance(*n, st, scope) : nullptr;
        return d && d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl;
    };
    const bool members = member_class(t0) || member_class(u0);
    if ((holds_alias_name(t0) && !member_class(t0)) || (holds_alias_name(u0) && !member_class(u0))) return std::nullopt;
    // Reference-related ([dcl.init.ref]/4) is a question of TYPE
    // IDENTITY, never of spelling: two local `struct L` (or `Box<L>` of
    // each) are spelled alike and are different types, so the
    // structural `types_equal` is not an answer. A class is the same
    // class by its declaration (the instance's, for a template-id); any
    // other type by the #1454 identity-checked comparison. A class
    // template's primary standing in for an unmaterialised
    // specialisation proves nothing (its `bases` are the CB-211
    // approximation), and a shape neither side can identify keeps the
    // caller's answer.
    const target::TargetInfo& ti = st.target_info();
    const Scope* at = scope ? scope : &st.root();
    const Declaration* td = class_instance_for_type(*t0, st, at, registry);
    const Declaration* ud = class_instance_for_type(*u0, st, at, registry);
    if (td || ud) {
        if (!td || !ud || td->is_template || ud->is_template) {
            return std::nullopt;
        }
        if (td == ud) {
            // One declaration; the spellings must still agree by
            // identity (a decoy instance shared by two keys is not one
            // type).
            if (!members && !types_equal_with_identity(*t0, *u0, ti)
                && !same_canonical_type(*t0, *u0, ti)) {
                return std::nullopt;
            }
        } else if (is_derived_from(ud, td)) {
            // A base reached through an inaccessible or ambiguous path
            // is reference-related, and the binding is ill-formed
            // ([dcl.init.ref]/5.4.4 via [conv.ptr]/3 / [class.access.base]):
            // `is_constructible` is false.
            if (base_provably_ambiguous(ud, td)
                || base_provably_inaccessible(ud, td)) {
                return false;
            }
        } else {
            // A base written as a template-id (#1960).
            const BaseRelation base = concrete_base_relation(ud, td, st);
            if (base == BaseRelation::None) return std::nullopt;
            if (base != BaseRelation::Convertible) return false;
        }
    } else if (!types_equal_with_identity(*t0, *u0, ti)) {
        return std::nullopt;
    }
    // A function operand is an lvalue whatever reference names it
    // ([basic.lval]/1: `declval<void(&&)()>()` is a function lvalue),
    // and every reference to a function binds it directly, an rvalue
    // reference included ([dcl.init.ref]/5.3.1); a function type has no
    // cv-qualification.
    if (t0->kind == NodeKind::FunctionType) return true;
    if ((cv1 & cv2) != cv2) return false;
    if (to_rvalue) return !src_lvalue;
    if (src_lvalue) return true;
    return cv1 == kConst;
}

namespace {
// Whether one of two (reduced) types still has a `decltype` without a type, behind an alias
// template or not, or is a member of a class that has no instance yet, which is requested here.
bool type_is_not_read_yet(const Node* a, const Node* b, SymbolTable& st) {
    if ((a && constraint_reaches_decltype(*a)) || (b && constraint_reaches_decltype(*b))) return true;
    const bool waits = a && request_qualifying_classes(*a, st);
    return (b && request_qualifying_classes(*b, st)) || waits;
}

// Does `t` name a local alias, `using B = decltype(l());` with a lambda `l`, whose type is not known yet?
bool names_local_type_known_later(const Node& t, SymbolTable& st, int depth = 0) {
    const Declaration* const d = t.kind == NodeKind::NameRef && depth < 16 ? t.resolved_decl : nullptr;
    const Scope* const in = d && !d->is_template && d->ast_node ? d->owning_scope : nullptr;
    if (in && (in->kind == ScopeKind::Block || in->kind == ScopeKind::Function))
        if (const Node* const target = ast_helpers::alias_target_of(*d->ast_node)) {
            if (target->kind != NodeKind::DecltypeExpr) return names_local_type_known_later(*target, st, depth + 1);
            const NodePtr type = infer_decltype_type(*target, st, in, st.instance_registry());
            // (`T` of the template is the type of `l()` until `l` is the lambda of the instance.)
            return !type || holds_unbound_type_name(*type) || decltype_answer_not_yet_a_value(*target, type.get());
        }
    return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) { return c && names_local_type_known_later(*c, st, depth); });
}
}  // namespace

// Whether `t`, or the type an alias in it names, has a template argument that is an
// expression without a value yet: the specialization it picks is not known.
static bool names_unfolded_argument(const Node& t, SymbolTable& st, int depth) {
    if (t.kind == NodeKind::TemplateId && t.children.size() > 1 && t.children[1])
        for (const auto& arg : t.children[1]->children)
            if (arg && (arg->kind == NodeKind::ParenExpr || arg->kind == NodeKind::BinaryOp
                        || arg->kind == NodeKind::UnaryOp || arg->kind == NodeKind::TernaryExpr
                        || arg->kind == NodeKind::CallExpr)
                && !nttp_value(*arg, st.target_info())) return true;
    if (t.kind == NodeKind::NameRef || t.kind == NodeKind::QualifiedName) {
        const Declaration* const d = depth < 16 ? type_node_decl(&t) : nullptr;
        const Node* const target = d && d->ast_node && !d->is_template
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target && names_unfolded_argument(*target, st, depth + 1)) return true;
    }
    for (const auto& c : t.children)
        if (c && names_unfolded_argument(*c, st, depth)) return true;
    return false;
}

static NodePtr fold_intrinsic_call(const Node& call, SymbolTable& st, std::string_view file_name,
                                   std::string_view enclosing_function_name, InstanceRegistry* registry,
                                   Diagnostics* diagnostics, const Node* enclosing_class,
                                   const std::vector<LocalTypeAlias>* local_aliases, Scope* enclosing_scope);

namespace {
// Would the evaluation of `e` change an object or call a function?
bool has_side_effect(const Node& e) {
    if (e.kind == NodeKind::CallExpr || e.kind == NodeKind::PostfixUnaryOp
        || (e.kind == NodeKind::BinaryOp && rules::is_assign_punct(e.punct_id))
        || (e.kind == NodeKind::UnaryOp
            && (e.punct_id == PunctuatorId::PlusPlus || e.punct_id == PunctuatorId::MinusMinus))) return true;
    return std::any_of(e.children.begin(), e.children.end(), [](const NodePtr& c) { return c && has_side_effect(*c); });
}
}  // namespace

NodePtr try_fold_intrinsic_call(const Node& call,
                                  SymbolTable& st,
                                  std::string_view file_name,
                                  std::string_view enclosing_function_name,
                                  InstanceRegistry* registry,
                                  Diagnostics* diagnostics,
                                  const Node* enclosing_class,
                                  const std::vector<LocalTypeAlias>*
                                      local_aliases,
                                  Scope* enclosing_scope) {
    const long guesses = undecided_alias_pick_count();
    NodePtr value = fold_intrinsic_call(call, st, file_name, enclosing_function_name, registry, diagnostics, enclosing_class,
                                        local_aliases, enclosing_scope);
    // `__is_same(R, E)` with an alias `R` for `conditional_t<is_floating_point<int>::value, G, E>`: while the condition
    // has no value the pick is a guess, and a later pass answers.
    const InstanceRegistry* const made = st.instance_registry();
    return (!made || !made->root_ast()) && undecided_alias_pick_count() != guesses ? nullptr : std::move(value);
}

static NodePtr fold_intrinsic_call(const Node& call, SymbolTable& st, std::string_view file_name,
                                   std::string_view enclosing_function_name, InstanceRegistry* registry,
                                   Diagnostics* diagnostics, const Node* enclosing_class,
                                   const std::vector<LocalTypeAlias>* local_aliases, Scope* enclosing_scope) {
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
            // The bare-name shape is inherently ambiguous, so when the
            // callee actually resolved, honour that resolution: a user
            // function that merely shares a metafunction's spelling
            // must keep its own body (#402). Only a null
            // `resolved_decl` (dependent context, or a name the
            // resolver never reached) falls back to the allow-list
            // alone.
            if (cn.resolved_decl && !declared_in_std_meta(*cn.resolved_decl)) {
                return {};
            }
            // Allow-list. Keeps the matcher tight — random user
            // functions named `extract` etc. don't accidentally
            // fold. The list mirrors the metafunctions cpplet
            // currently folds; extend together with new tiers.
            if (name == "identifier_of" || name == "has_identifier"
                || name == "display_string_of"
                || name == "type_of" || name == "parent_of"
                || name == "dealias" || name == "source_location_of"
                || name == "line_of" || name == "column_of"
                || name == "file_of" || name == "function_of"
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
                || name == "enumerators_count" || name == "enumerator_at"
                || name == "annotations_count" || name == "annotation_at"
                || name == "is_accessible"
                || name == "members_count" || name == "member_at"
                || name == "static_data_members_count"
                || name == "static_data_member_at"
                || name == "member_functions_count"
                || name == "member_function_at"
                || name == "nonstatic_data_members_of"
                || name == "static_data_members_of"
                || name == "member_functions_of"
                || name == "members_of"
                || name == "enumerators_of"
                || name == "bases_of"
                || name == "reflect_constant" || name == "extract"
                || name == "reflect_object"
                || name == "object_of" || name == "constant_of"
                || name == "template_of"
                || name == "has_template_arguments"
                || name == "substitute") {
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
            // Tier 15 P3394 — `extract<T>(annotation_at(^^X, k))`.
            // The annotation reflection synthesised by
            // `make_annotation_reflection` carries the `[[=expr]]`
            // value Expr on its operand subtree. Recover it when
            // the operand is a literal — same supported set as the
            // direct literal-arg path above.
            if (a0.kind == NodeKind::ReflectionExpr
                && !a0.children.empty() && a0.children[0]) {
                const Node& op = *a0.children[0];
                if (op.kind == NodeKind::IntegerLit
                    || op.kind == NodeKind::BoolLit
                    || op.kind == NodeKind::FloatLit
                    || op.kind == NodeKind::CharLit
                    || op.kind == NodeKind::StringLit) {
                    return deep_copy(op);
                }
                // Constant-expression operand (e.g. from a P3394
                // `[[=N+1]]` annotation) — fold through the const
                // engine before bailing.
                if (auto folded = try_fold_constant(op, st.target_info())) {
                    return folded;
                }
            }
            // Arg itself is a non-literal expr (constexpr arithmetic
            // chain that the user wrote directly as `extract`'s arg
            // bypassing `reflect_constant`). Try folding.
            if (auto folded = try_fold_constant(a0, st.target_info())) {
                return folded;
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
            // Tier 11 rich-payload — try the constant-expression
            // folder. Covers arithmetic / comparison / logical /
            // unary chains over literal operands; with cpplet's
            // post-instantiation `enforce_consteval_calls` running
            // later, even constexpr function results that survive
            // to this point reach `reflect_constant`.
            if (auto folded = try_fold_constant(arg, st.target_info())) {
                if (folded->kind == NodeKind::IntegerLit
                    || folded->kind == NodeKind::BoolLit
                    || folded->kind == NodeKind::FloatLit
                    || folded->kind == NodeKind::CharLit
                    || folded->kind == NodeKind::StringLit) {
                    return folded;
                }
            }
        }

        // Tier 11 — `reflect_object(x)` wraps an lvalue as an
        // `info`. cpplet's pragmatic MVP recognises NameRef /
        // QualifiedName arguments and folds to `^^<entity>` —
        // sufficient for the `reflect_object(var) == ^^var` use
        // case. Runtime values (e.g. results of computed
        // expressions) need a side-table the rich-payload work
        // hasn't landed yet; the fold defers silently and the
        // call survives as an unresolved consteval.
        if (fn == "reflect_object") {
            const Declaration* target = nullptr;
            if (arg.kind == NodeKind::NameRef) {
                target = arg.resolved_decl;
            } else if (arg.kind == NodeKind::QualifiedName
                        && !arg.children.empty()) {
                target = arg.resolved_decl
                            ? arg.resolved_decl
                            : arg.children.back()->resolved_decl;
            }
            if (target) return make_reflection_of(target, call, st);
        }

        if (arg.kind == NodeKind::ReflectionExpr) {
            const Declaration* d = arg.resolved_decl;

            // Tier 3 — names.
            if (fn == "identifier_of") {
                std::string_view name;
                if (d) {
                    name = st.intern(d->name);
                } else if (!arg.children.empty()) {
                    // Tier 15 — attribute reflections (`annotation_at`
                    // returns a Declaration-less ReflectionExpr whose
                    // operand subtree carries the attribute's spell).
                    // Peel the spelling off the operand directly.
                    const std::string_view ann =
                        annotation_identifier(*arg.children[0]);
                    if (!ann.empty()) name = st.intern(ann);
                }
                auto n = std::make_unique<Node>();
                n->kind = NodeKind::StringLit;
                n->start_loc = call.start_loc;
                n->end_loc = call.end_loc;
                n->text = name;
                return n;
            }
            if (fn == "has_identifier") {
                // Tier 15 — attribute reflections carry their name on
                // the operand subtree even though no Declaration is
                // attached. Treat that as "has identifier" too.
                if (!d && !arg.children.empty()
                    && !annotation_identifier(*arg.children[0]).empty()) {
                    return make_bool_lit(true, call);
                }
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

            // Tier 3 — `type_of(^^X)` returns a reflection of X's
            // declared type. cpplet looks up children[0] of the
            // decl's `ast_node` (the canonical type slot for
            // VarDecl / ParamDecl / FieldDecl). When the reflected
            // entity IS a type (`^^int`, `^^Foo`), the standard
            // says `type_of` is ill-formed; we conservatively
            // return the same reflection so call sites don't trip.
            if (fn == "type_of") {
                if (d && (d->kind == DeclKind::Variable
                          || d->kind == DeclKind::Enumerator)
                    && d->ast_node) {
                    const Node& an = *d->ast_node;
                    if ((an.kind == NodeKind::VarDecl
                         || an.kind == NodeKind::ParamDecl
                         || an.kind == NodeKind::FieldDecl)
                        && !an.children.empty()) {
                        // Build a ReflectionExpr whose operand is
                        // a deep-copy of the variable's type slot.
                        auto rx = std::make_unique<Node>();
                        rx->kind = NodeKind::ReflectionExpr;
                        rx->start_loc = call.start_loc;
                        rx->end_loc = call.end_loc;
                        rx->children.push_back(deep_copy(*an.children[0]));
                        // resolved_decl stays null — the operand
                        // subtree carries the type's identity for
                        // BuiltinType shapes, and downstream
                        // mark_dependent_names re-pins it for
                        // class / alias references on the next
                        // walk through.
                        return rx;
                    }
                }
                // Entity-as-type (`^^Foo`) — already a type;
                // return reflection unchanged.
                if (d && (d->kind == DeclKind::Type
                          || d->kind == DeclKind::TypeAlias)) {
                    return make_reflection_of(d, call, st);
                }
                return make_reflection_of(nullptr, call, st);
            }

            // Tier 3 — `parent_of(^^X)` returns a reflection of the
            // enclosing entity. Class members reach their owning
            // class via `Scope::owning_decl`; other entities fall
            // back to a null reflection because cpplet doesn't yet
            // back-map a Namespace Scope to its `Declaration`
            // (multiple re-opens share one Scope).
            if (fn == "parent_of") {
                const Declaration* parent = nullptr;
                if (d && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class) {
                    parent = d->owning_scope->owning_decl;
                }
                return make_reflection_of(parent, call, st);
            }

            // Tier 11 — `object_of(^^var)` / `constant_of(^^var)`
            // return a reflection of the same entity (the object or
            // its constant value, depending on which the user
            // chose). Rich-payload value reflections need the
            // info-id-to-runtime-Value side-table that hasn't
            // landed; for now both fold to identity-on-Declaration,
            // which is correct when the reflected entity IS the
            // object / constant the user named.
            if (fn == "object_of" || fn == "constant_of") {
                return make_reflection_of(d, call, st);
            }

            // Tier 3 — source-location queries. cpplet's class-
            // prvalue path doesn't yet materialise
            // `std::source_location` values cleanly, so we expose
            // the same data through scalar-returning helpers:
            // `line_of(^^X)`, `column_of(^^X)`, `file_of(^^X)`,
            // `function_of(^^X)`. Each reads from `Declaration::
            // location` (line/column) or the per-file context that
            // `__builtin_FILE` / `_FUNCTION` already provide. The
            // standard `source_location_of(^^X)` returns the same
            // info as the input (identity) so call sites can chain
            // `line_of(source_location_of(^^X))` against the
            // standard signature.
            if (fn == "source_location_of") {
                return make_reflection_of(d, call, st);
            }
            if (fn == "line_of") {
                std::int64_t line = 0;
                if (d) line = static_cast<std::int64_t>(d->location.line);
                return make_int_lit(line, call);
            }
            if (fn == "column_of") {
                std::int64_t col = 0;
                if (d) col = static_cast<std::int64_t>(d->location.column);
                return make_int_lit(col, call);
            }
            if (fn == "file_of") {
                auto n = std::make_unique<Node>();
                n->kind = NodeKind::StringLit;
                n->start_loc = call.start_loc;
                n->end_loc = call.end_loc;
                n->text = st.intern(file_name);
                return n;
            }
            if (fn == "function_of") {
                auto n = std::make_unique<Node>();
                n->kind = NodeKind::StringLit;
                n->start_loc = call.start_loc;
                n->end_loc = call.end_loc;
                n->text = st.intern(enclosing_function_name);
                return n;
            }

            // Tier 3 — `dealias(^^X)` strips a type-alias layer if
            // present, otherwise returns the same reflection. cpplet
            // doesn't yet thread the alias's underlying-type
            // Declaration onto `Declaration` records, so for the
            // MVP we treat every input as already-dealiased.
            if (fn == "dealias") {
                return make_reflection_of(d, call, st);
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
                // For a Declaration that's a template specialisation
                // (`specialization_of` set — e.g. the result of
                // `substitute(^^Tmpl, {^^A})`), return a reflection
                // of the primary template. For everything else,
                // return the same reflection unchanged.
                const Declaration* primary =
                    (d && d->specialization_of) ? d->specialization_of : d;
                return make_reflection_of(primary, call, st);
            }

            // Tier 12 — `substitute(^^Tmpl, {^^T1, ^^T2, …})` bridges
            // reflection to `instantiate_on_demand`. Reads the
            // primary template's `template_decl_node`, pairs its
            // TemplateParamList children with the args' operand
            // subtrees, and calls the instantiator. Returns a
            // reflection of the resulting specialisation
            // Declaration. Requires `registry` + `diagnostics`
            // threading (the fold defers silently when they're
            // null — `dump-symbols` and pre-instantiate pipelines
            // skip Tier 12 cleanly).
            if (fn == "substitute") {
                if (!registry || !diagnostics) return nullptr;
                if (!d || !d->is_template
                    || !d->template_decl_node) {
                    return make_reflection_of(nullptr, call, st);
                }
                if (args.kind != NodeKind::ArgList
                    || args.children.size() < 2) {
                    return make_reflection_of(nullptr, call, st);
                }
                // The args subtree may be a single InitList
                // (`substitute(^^T, {^^A, ^^B})`) or a flat sequence
                // (`substitute(^^T, ^^A, ^^B)` — variadic spelling).
                // Both reduce to a list of `ReflectionExpr` operands.
                std::vector<const Node*> arg_types;
                auto collect_arg = [&](const Node& a) {
                    if (a.kind == NodeKind::ReflectionExpr
                        && !a.children.empty()) {
                        arg_types.push_back(a.children[0].get());
                    }
                };
                if (args.children.size() == 2
                    && args.children[1]
                    && args.children[1]->kind == NodeKind::InitList) {
                    for (const auto& a : args.children[1]->children) {
                        if (a) collect_arg(*a);
                    }
                } else {
                    for (std::size_t i = 1; i < args.children.size(); ++i) {
                        if (args.children[i]) collect_arg(*args.children[i]);
                    }
                }
                // Match arg list against the template's
                // TemplateParamList. We don't yet handle packs
                // (`template<class… Ts>`) here — single-value
                // mapping covers the C++26 `substitute` MVP.
                const Node& tmpl_decl = *d->template_decl_node;
                if (tmpl_decl.kind != NodeKind::TemplateDecl
                    || tmpl_decl.children.empty()
                    || tmpl_decl.children[0]->kind
                           != NodeKind::TemplateParamList) {
                    return make_reflection_of(nullptr, call, st);
                }
                const Node& params = *tmpl_decl.children[0];
                if (params.children.size() != arg_types.size()) {
                    return make_reflection_of(nullptr, call, st);
                }
                SubstitutionMap mapping;
                for (std::size_t i = 0; i < params.children.size(); ++i) {
                    const Node* p = params.children[i].get();
                    if (!p) continue;
                    std::string_view pname;
                    if (p->kind == NodeKind::TemplateTypeParam
                        && !p->children.empty()
                        && p->children[0]->kind == NodeKind::NameRef) {
                        pname = p->children[0]->text;
                    } else if (p->kind == NodeKind::TemplateNonTypeParam
                                && p->children.size() >= 2
                                && p->children[1]->kind == NodeKind::NameRef) {
                        pname = p->children[1]->text;
                    } else if (p->kind == NodeKind::TemplateTemplateParam
                                && p->children.size() >= 2
                                && p->children[1]->kind == NodeKind::NameRef) {
                        pname = p->children[1]->text;
                    }
                    if (pname.empty()) continue;
                    mapping[pname] = arg_types[i];
                }
                // #1201 — a request root: only ask for what can be
                // filed (the gate now ASSERTS on a dependent key).
                SubstitutionPackMap no_packs;
                if (request_key_is_dependent(mapping, no_packs)) {
                    return nullptr;
                }
                Declaration* inst = instantiate_on_demand(
                    tmpl_decl, mapping, st, *registry, *diagnostics);
                return make_reflection_of(inst, call, st);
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
            // Tier 4 — `*_of(^^Cls)` returning a sequence of info
            // reflections. cpplet folds these into an `InitList`
            // of synth `ReflectionExpr` nodes (one per member),
            // which `template for` can iterate over directly:
            //   `template for (auto m : nonstatic_data_members_of(^^Cls)) { … }`
            // Standard returns `vector<info>`; the InitList form
            // is the same shape `template for`'s range slot
            // accepts, so the surface is interoperable.
            auto build_member_list = [&](
                    const std::vector<const Declaration*>& list) -> NodePtr {
                auto il = std::make_unique<Node>();
                il->kind = NodeKind::InitList;
                il->start_loc = call.start_loc;
                il->end_loc = call.end_loc;
                for (const Declaration* m : list) {
                    il->children.push_back(make_reflection_of(m, call, st));
                }
                return il;
            };
            if (fn == "nonstatic_data_members_of") {
                return build_member_list(own_data_members(d, st));
            }
            if (fn == "static_data_members_of") {
                return build_member_list(walk_class_members(d,
                    [](const Declaration& m) {
                        return m.kind == DeclKind::Variable
                                && m.is_static_member;
                    }));
            }
            if (fn == "member_functions_of") {
                return build_member_list(walk_class_members(d,
                    [](const Declaration& m) {
                        return m.kind == DeclKind::Function;
                    }));
            }
            if (fn == "members_of") {
                return build_member_list(walk_class_members(d,
                    [](const Declaration&) { return true; }));
            }
            if (fn == "enumerators_of") {
                return build_member_list(own_enumerators(d, st));
            }
            if (fn == "bases_of") {
                std::vector<const Declaration*> bases;
                if (d && d->kind == DeclKind::Type) {
                    for (Declaration* b : d->bases) {
                        if (b) bases.push_back(b);
                    }
                }
                return build_member_list(bases);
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
                        members[static_cast<std::size_t>(idx)], call, st);
                }
                // Out-of-range — fall through to a sentinel "null"
                // reflection so the caller can detect the miss.
                return make_reflection_of(nullptr, call, st);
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
                return make_reflection_of(picked, call, st);
            }

            // Tier 4 — enumerator iteration (indexed-access subset).
            // Full `enumerators_of(^^Enum) -> initializer_list<info>`
            // defers alongside `nonstatic_data_members_of`. The
            // indexed `_count` / `_at` pair folds at AST time when
            // both args are literal.
            if (fn == "enumerators_count") {
                auto enums = own_enumerators(d, st);
                return make_int_lit(
                    static_cast<std::int64_t>(enums.size()), call);
            }
            if (fn == "enumerator_at"
                && args.children.size() >= 2
                && args.children[1]
                && args.children[1]->kind == NodeKind::IntegerLit) {
                auto enums = own_enumerators(d, st);
                const std::int64_t idx = args.children[1]->int_value;
                const Declaration* picked = nullptr;
                if (idx >= 0
                    && idx < static_cast<std::int64_t>(enums.size())) {
                    picked = enums[static_cast<std::size_t>(idx)];
                }
                return make_reflection_of(picked, call, st);
            }

            // Tier 4 broadening — `members_of` / `static_data_members_of`
            // / `member_functions_of`. Same indexed-access shape as
            // the existing `nonstatic_data_members_*` pair; each
            // siblings differs only in the filter predicate run on
            // candidate Declarations.
            {
                auto always = [](const Declaration&) { return true; };
                auto is_static = [](const Declaration& m) {
                    return m.kind == DeclKind::Variable
                            && m.is_static_member;
                };
                auto is_method = [](const Declaration& m) {
                    return m.kind == DeclKind::Function;
                };

                auto pick_at = [&](auto pred) -> NodePtr {
                    auto members = walk_class_members(d, pred);
                    const std::int64_t idx = args.children[1]->int_value;
                    const Declaration* picked = nullptr;
                    if (idx >= 0
                        && idx < static_cast<std::int64_t>(members.size())) {
                        picked = members[static_cast<std::size_t>(idx)];
                    }
                    return make_reflection_of(picked, call, st);
                };

                if (fn == "members_count") {
                    return make_int_lit(
                        static_cast<std::int64_t>(
                            walk_class_members(d, always).size()),
                        call);
                }
                if (fn == "static_data_members_count") {
                    return make_int_lit(
                        static_cast<std::int64_t>(
                            walk_class_members(d, is_static).size()),
                        call);
                }
                if (fn == "member_functions_count") {
                    return make_int_lit(
                        static_cast<std::int64_t>(
                            walk_class_members(d, is_method).size()),
                        call);
                }
                if ((fn == "member_at"
                     || fn == "static_data_member_at"
                     || fn == "member_function_at")
                    && args.children.size() >= 2
                    && args.children[1]
                    && args.children[1]->kind == NodeKind::IntegerLit) {
                    if (fn == "member_at")              return pick_at(always);
                    if (fn == "static_data_member_at")  return pick_at(is_static);
                    if (fn == "member_function_at")     return pick_at(is_method);
                }
            }

            // Tier 15 — annotations. cpplet's pragmatic MVP exposes
            // attribute iteration via the same `_count` / `_at`
            // indexed-access shape used elsewhere. Per-attribute
            // reflections carry the attribute syntax on the operand
            // subtree (no Declaration); `identifier_of` peels the
            // name off (`nodiscard`, `deprecated`, …). Full P3394
            // `[[=value]]` value reflections defer alongside
            // Tier 11's rich-payload work.
            if (fn == "annotations_count") {
                auto ann = own_annotations(d);
                return make_int_lit(
                    static_cast<std::int64_t>(ann.size()), call);
            }
            if (fn == "annotation_at"
                && args.children.size() >= 2
                && args.children[1]
                && args.children[1]->kind == NodeKind::IntegerLit) {
                auto ann = own_annotations(d);
                const std::int64_t idx = args.children[1]->int_value;
                const Node* picked = nullptr;
                if (idx >= 0
                    && idx < static_cast<std::int64_t>(ann.size())) {
                    picked = ann[static_cast<std::size_t>(idx)];
                }
                return make_annotation_reflection(picked, call);
            }

            // Tier 14 — `is_accessible(^^X, access_context)` is the
            // gate `members_of(...)` would consult to filter by
            // visibility. cpplet recognises the second arg's call
            // shape to decide which semantic to apply:
            //   * `access_context::unchecked()` → always `true`.
            //   * `access_context::current()` → conservative
            //     "public-only" filter (the calling scope's view
            //     when called from any non-member context).
            //   * any other ctx expression → fall back to unchecked.
            //
            // The "current() means public-only" simplification
            // matches the standard's view from namespace-scope code;
            // refining to consider in-class callers needs the
            // access-tracked consteval engine work that hasn't
            // landed yet.
            if (fn == "is_accessible") {
                enum class CtxKind { Unchecked, Current, Unknown };
                CtxKind ctx_kind = CtxKind::Unknown;
                if (args.children.size() >= 2 && args.children[1]) {
                    const Node& ctx = *args.children[1];
                    // Match `std::meta::access_context::current()` and
                    // `…::unchecked()` (and their bare-name flavours
                    // post `using namespace`).
                    if (ctx.kind == NodeKind::CallExpr
                        && !ctx.children.empty()) {
                        const Node* cc = ctx.children[0].get();
                        std::string_view leaf;
                        if (cc && cc->kind == NodeKind::QualifiedName
                            && !cc->children.empty()
                            && cc->children.back()->kind == NodeKind::NameRef) {
                            leaf = cc->children.back()->text;
                        } else if (cc && cc->kind == NodeKind::NameRef) {
                            leaf = cc->text;
                        }
                        if (leaf == "unchecked") ctx_kind = CtxKind::Unchecked;
                        else if (leaf == "current") ctx_kind = CtxKind::Current;
                    }
                }
                if (ctx_kind == CtxKind::Current) {
                    // Members with no recorded access (free entities,
                    // namespace decls, builtins) are universally
                    // accessible. Public always passes. Private +
                    // protected pass when the fold is firing from
                    // inside the member's owning class (we recognise
                    // that via `enclosing_class` — the ClassDecl
                    // node on the active walk path).
                    bool yes = !d
                        || d->access == Declaration::Access::Public
                        || d->access == Declaration::Access::Unspecified;
                    if (!yes && enclosing_class && d->owning_scope
                        && d->owning_scope->kind == ScopeKind::Class
                        && d->owning_scope->ast_node == enclosing_class) {
                        yes = true;
                    }
                    return make_bool_lit(yes, call);
                }
                // Unchecked or unrecognised → permissive.
                return make_bool_lit(true, call);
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
                // `class_key_of` is shared with the runtime dispatcher
                // in backends/interp_ops.cpp so both answer alike.
                const ClassKey k = class_key_of(d);
                return make_bool_lit(k == ClassKey::Class
                                         || k == ClassKey::Struct, call);
            }
            if (fn == "is_union") {
                return make_bool_lit(class_key_of(d) == ClassKey::Union,
                                     call);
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

    // `__builtin_bit_cast(Type, expr)` — bit-preserving
    // reinterpretation. The parser folds this as
    // `CallExpr(NameRef __builtin_bit_cast, ArgList(Type, expr))`.
    // We rewrite to a `NamedCast`-shaped node carrying the target
    // type and the operand, then mark its IR Convert with
    // `int_value == 1` so the interpreter does a bit-pattern copy
    // rather than a value-preserving conversion. Built into the
    // intrinsic-fold pass so `std::bit_cast` (whose body just
    // delegates here) gets the same routing once the std-side
    // body is wired.
    auto is_type_shape = [](NodeKind k) {
        return k == NodeKind::BuiltinType
            || k == NodeKind::NameRef
            || k == NodeKind::QualifiedName
            || k == NodeKind::TemplateId
            || k == NodeKind::PointerType
            || k == NodeKind::MemberPointerType
            || k == NodeKind::ReferenceType
            || k == NodeKind::QualifiedType
            || k == NodeKind::ArrayType;
    };
    if (name == "__builtin_bit_cast" && args.children.size() == 2
        && args.children[0] && args.children[1]
        && is_type_shape(args.children[0]->kind)) {
        auto cast = std::make_unique<Node>();
        cast->kind = NodeKind::NamedCast;
        cast->keyword_id = KeywordId::ReinterpretCast;
        cast->start_loc = call.start_loc;
        cast->end_loc = call.end_loc;
        cast->int_value = 1;  // bit_cast marker; threaded through
                              // to IR Convert in lower_named_cast.
        cast->children.push_back(deep_copy(*args.children[0]));
        cast->children.push_back(deep_copy(*args.children[1]));
        return cast;
    }
    // #2297 (#2300 T4) — `__builtin_offsetof(type, member-designator)`
    // ([support.types.layout]/1, the builtin `<cstddef>`'s `offsetof`
    // expands to): an integral constant of type `std::size_t`, folded
    // here from THE layout engine (`semantics::ast_offsetof` describes the
    // class to `CXXABI::layout`, as the IR's lowering does) and nowhere
    // else — its operands are a type and a member designator, not
    // expressions, so there is no call to lower. A designator the
    // description cannot place (a class whose layout is unknown, a
    // bit-field, a member of a virtual base, a dependent operand) is left
    // unfolded: the call then lowers to a loud "call target unresolved"
    // Placeholder, never to a guessed offset.
    if (name == "__builtin_offsetof" && args.children.size() == 2
        && args.children[0] && args.children[1]) {
        const Scope* sc = enclosing_scope ? enclosing_scope : &st.root();
        std::string ill_formed;
        const std::int64_t off = semantics::ast_offsetof(
            *args.children[0], *args.children[1], st, sc, &ill_formed);
        if (off < 0 && !ill_formed.empty() && diagnostics) {
            // An ill-formed designator (a bit-field, a path through a
            // reference member — review N2): reported once, and the call
            // is replaced so a later pass does not report it again (the
            // program is rejected at the next segment gate).
            DiagnosticLocation loc;
            loc.line = static_cast<std::uint32_t>(call.start_loc.line);
            loc.column = static_cast<std::uint32_t>(call.start_loc.column);
            diagnostics->error(loc, ill_formed);
            NodePtr lit = make_int_lit(0, call);
            semantics::stamp_int_literal_kind(*lit, st.target_info().size_type);
            return lit;
        }
        if (off < 0) return nullptr;
        NodePtr lit = make_int_lit(off, call);
        semantics::stamp_int_literal_kind(*lit, st.target_info().size_type);
        return lit;
    }
    // `__builtin_addressof(x)` — bypass any user-defined `operator&`.
    // We rewrite the call to `UnaryOp(&, deep_copy(x))` stamped
    // `is_builtin_addressof` (#2714): a plain unary `&` dispatches to a
    // user-declared `operator&` ([over.match.oper]/3), and the stamp is
    // what keeps the resolver, the lowerer's target binding and type
    // inference on the built-in address-of for this node.
    if (name == "__builtin_addressof" && !args.children.empty()
        && args.children[0]) {
        auto u = std::make_unique<Node>();
        u->kind = NodeKind::UnaryOp;
        u->punct_id = PunctuatorId::Amp;
        u->is_builtin_addressof = true;
        u->start_loc = call.start_loc;
        u->end_loc = call.end_loc;
        u->children.push_back(deep_copy(*args.children[0]));
        return u;
    }
    // `__builtin_constant_p(x)` never evaluates `x`. A constant is one; what else can be one where
    // constants are evaluated, `n` of a `constexpr` function, is left to the function of that name
    // (gnu_builtins.cpp), and what changes something or calls something is none.
    if (name == "__builtin_constant_p" && args.children.size() == 1 && args.children[0]) {
        const Node& arg = *ast_helpers::peel_parens(args.children[0].get());
        if (arg.kind == NodeKind::StringLit || arg.kind == NodeKind::FloatLit
            || try_fold_constant(arg, st, enclosing_scope, /*enumerators=*/true)) return make_int_lit(1, call);
        return in_final_fold() && has_side_effect(arg) ? make_int_lit(0, call) : nullptr;
    }
    // `__builtin_unreachable()` / `__builtin_trap()` are NOT folded
    // here: they are compiler-builtin FUNCTIONS (scope_builder.cpp's
    // `inject_compiler_builtins`), so the call resolves and lowers to
    // an ordinary IR `Call`, and the backend's by-name intrinsic hook
    // traps loudly when one is actually reached. (An earlier fold to
    // an empty `Block` — a statement node in expression position —
    // lowered to a Placeholder in every TU that includes <utility>.)
    // Source-location intrinsics fire even on empty arg lists.
    if (name == "__builtin_LINE") {
        return make_int_lit(
            static_cast<std::int64_t>(call.start_loc.line), call);
    }
    // #2574 — GCC's floating special values (`<limits>`, `<cmath>`):
    // a literal of the kind the suffix names (`__builtin_nanl("")` is a
    // `long double`, never a `double`), whose value the target's format
    // gives exactly. An infinity is its binary64 value (exact in every
    // format); a NaN carries GCC's builtin spelling as its value's source
    // (`ir::soft_builtin_nan_spelling`), read in the literal's own format
    // by the front end's identity stamp and by the executor, so a
    // signaling NaN stays signaling and a payload string is the payload.
    // Not folded for a type the target lacks (GCC has no such builtin
    // there either: `__builtin_nanq` on aarch64).
    if (const std::optional<semantics::BuiltinFloatSpecial> sp = semantics::builtin_float_special(name)) {
        const target::TargetInfo& ti = st.target_info();
        if (!ti.has_float(sp->kind)) return nullptr;
        NodePtr n = semantics::float_kind_type_node(sp->kind, call);
        n->kind = NodeKind::FloatLit;
        if (sp->what == semantics::BuiltinFloatSpecial::What::Inf) {
            n->float_value = std::numeric_limits<double>::infinity();
            return n;
        }
        // GCC folds only a string LITERAL argument; its bytes are the payload. Any other
        // reaches the function of that name (compiler.cpp, `CPPLET_NAN`) at run time.
        std::string_view payload;
        if (args.children.size() == 1 && args.children[0] && args.children[0]->kind != NodeKind::StringLit
            && (name == "__builtin_nan" || name == "__builtin_nanf" || name == "__builtin_nanl")) return nullptr;
        if (args.children.size() == 1 && args.children[0]
            && args.children[0]->kind == NodeKind::StringLit) {
            payload = args.children[0]->text;
        }
        const bool signaling = sp->what == semantics::BuiltinFloatSpecial::What::SignalingNaN;
        n->set_float_spelling(st.intern(std::string(signaling ? "__builtin_nans(" : "__builtin_nan(")
                                        + std::string(payload) + ")"));
        // the binary64 reading every non-executor consumer uses: the same
        // NaN in binary64, bit for bit (no host conversion quiets it)
        const ir::SoftFloat d = ir::soft_builtin_nan(target::FloatFormat::IEEEDouble,
                                                     payload, signaling);
        const std::uint64_t bits = ir::soft_ieee_bits(d, ir::soft_binary64_params());
        std::memcpy(&n->float_value, &bits, sizeof bits);
        semantics::stamp_float_literal_value(*n, ti);
        return n;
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

    // The scope this call is written in. `scope_for(&call)` alone is
    // useless here — a `CallExpr` introduces no scope, so it answers
    // null for every intrinsic — and the AST carries no parent
    // pointers. `walk` therefore threads the innermost enclosing scope
    // down and hands it in; we still prefer a scope bound directly to
    // the call node if one ever exists (#403).
    //
    // Before that threading the fold ran scope-LESS and leaned entirely
    // on the `resolved_decl` pins `mark_dependent_names` leaves behind.
    // Those cover name arguments, but not the expression inside a
    // `decltype(...)` argument: `infer_type` needs a scope to type
    // anything that isn't a bare pinned `NameRef`, so `using T =
    // decltype(mk());` (a call, `mk` returning a class) inferred
    // nothing and `__is_class(T)` folded a silent wrong `false` while
    // the very same `T` lowered correctly as a declared type.
    Scope* scope = enclosing_scope;
    if (Scope* own = st.scope_for(&call)) scope = own;

    if (args.kind != NodeKind::ArgList || args.children.empty()) {
        return nullptr;
    }
    // Resolve `decltype(expr)` args to their inferred types so all
    // type-shape traits (`__is_const(decltype(x))`, `__is_pointer
    // (decltype(p))`, …) compare against the underlying type rather
    // than the `DecltypeExpr` wrapper.
    //
    // The rewrite is STAGED, not applied in place (#403): every
    // replacement is parked in `pending` and only committed to the
    // caller's AST once we know this call actually folds. The block
    // used to `const_cast` the args slot up front, before the
    // dependent-bail below — a side effect on a no-op path, and one
    // the retry can never undo, because the next fold pass sees a
    // resolved type where the `DecltypeExpr` used to be and has no
    // way to redo the inference. That matters because this pass runs
    // BEFORE `resolve_auto_types`: an operand declared `auto& r = c;`
    // still has a placeholder type slot here, so the eager commit
    // baked `auto&` into the argument and every later pass answered
    // from the placeholder (`__is_same(decltype(r), C&)` → false).
    //
    // `pending` holds (index, replacement); `arg_at` reads the
    // effective argument — the staged node when there is one, the
    // caller's otherwise — so the checks below see what the fold
    // would see without anything having been written yet.
    std::vector<std::pair<std::size_t, NodePtr>> pending;
    auto arg_at = [&args, &pending](std::size_t i) -> const Node* {
        for (const auto& p : pending) {
            if (p.first == i) return p.second.get();
        }
        return args.children[i].get();
    };
    // A type slot that still spells a placeholder (`auto`, `auto&`,
    // `const auto*`) is not an answer — it is the absence of one
    // until `resolve_auto_types` has run. Fold nothing from it; a
    // later `fold_intrinsics` pass retries post-resolution.
    auto contains_placeholder = [](const Node* n) {
        std::vector<const Node*> work;
        if (n) work.push_back(n);
        while (!work.empty()) {
            const Node* cur = work.back();
            work.pop_back();
            if (!cur) continue;
            if (cur->kind == NodeKind::BuiltinType
                && cur->keyword_id == KeywordId::Auto) return true;
            for (const auto& c : cur->children) work.push_back(c.get());
        }
        return false;
    };
    {
        // Helper: follow `using A = B;` / `typedef B A;` chains until
        // we land on a non-alias type. Used to expose a buried
        // `DecltypeExpr` (e.g. `using ptrdiff_t = decltype(...)`) so
        // the resolver can fold it. Borrowed pointer into the AST.
        auto walk_aliases = [](const Node* t) -> const Node* {
            for (int depth = 0; t && depth < 16; ++depth) {
                // #954 — shared with the other two walks in this file.
                // This one used to probe `resolved_decl` only, so a
                // member alias of a class TEMPLATE
                // (`Box<int>::size_type`) never peeled and its
                // `decltype(sizeof(0))` was never exposed to the
                // resolver below — leaving the integral traits to
                // answer on the un-peeled name.
                const Declaration* d = type_node_decl(t);
                if (!d || !d->ast_node) return t;
                const Node& an = *d->ast_node;
                const Node* target = nullptr;
                if (an.kind == NodeKind::UsingAliasDecl
                    && an.children.size() >= 2) {
                    target = an.children[1].get();
                } else if (an.kind == NodeKind::TypedefDecl
                            && !an.children.empty()) {
                    target = an.children[0].get();
                }
                if (!target) return t;
                t = target;
            }
            return t;
        };
        for (std::size_t ai = 0; ai < args.children.size(); ++ai) {
            if (!args.children[ai]) continue;
            // The staged view of this argument: `a` starts as the
            // caller's node and moves to the replacement as soon as
            // one is built, so the two rewrite steps below chain the
            // way they did when they wrote through the AST.
            const Node* a = args.children[ai].get();
            // `conditional_t<(f(4) > 3), int, char>` read from the primary template, because only the backend knows
            // the value: the second wave of the driver answers.
            const auto waits_for_a_value = [&] { return semantics::calls_in_a_template_argument(*args.children[ai]); };
            // `using Y = conditional_t<(f(4) < 0), int*, A>;`: the declaration has the call.
            if (semantics::type_hangs_on_a_call(*a, st)) return nullptr;
            // #2755 — no answer YET for a `decltype` of a member named
            // through its class, wherever it sits in the argument
            // (`decltype(p.v)`, `decltype(p.v)*`, `Box<decltype(p.v)>`,
            // `decltype(p.v + 1)`, an alias of one): before
            // `instantiate_all` a class-template specialisation has no
            // members to find, and the same argument answers from the
            // instance one pass later. Abandon the whole fold, as the
            // placeholder rule below does.
            if (!t_final_fold
                && holds_unanswered_member_decltype(*a, st, scope)) {
                return nullptr;
            }
            // Park a replacement without touching the caller's AST.
            auto stage = [&pending, &a, ai](NodePtr repl) {
                for (auto& p : pending) {
                    if (p.first == ai) { p.second = std::move(repl);
                                          a = p.second.get(); return; }
                }
                pending.emplace_back(ai, std::move(repl));
                a = pending.back().second.get();
            };
            // First, normalise NameRef / QualifiedName arguments that
            // chain through `using` aliases down to a `DecltypeExpr`.
            // Without this step `is_signed<ptrdiff_t>` (where
            // `ptrdiff_t = decltype(...)`) never reaches the
            // decltype resolver because the top-level arg is the
            // alias, not the decltype.
            if (a->kind == NodeKind::NameRef
                || a->kind == NodeKind::QualifiedName) {
                // `using I = iterator_t<V>;`, where the alias template is a `decltype`, and `using P = remove_cvref_t<Q>;`
                // with `using Q = decltype(x);`: an alias template names an alias again.
                const long guesses = undecided_alias_pick_count();
                NodePtr reduced;
                const Node* named = a;
                for (int hop = 0; hop < 16 && named; ++hop) {
                    if (named->kind == NodeKind::NameRef || named->kind == NodeKind::QualifiedName) {
                        const Node* const peeled = walk_aliases(named);
                        if (peeled == named) break;
                        named = peeled;
                    } else if (named->kind == NodeKind::TemplateId && template_id_names_alias_template(*named)
                               && !contains_dependent_node(*named)) {
                        reduced = try_reduce_alias_template_id(*named, st);
                        named = reduced.get();
                    } else {
                        break;
                    }
                }
                if (named && named != a && named->kind == NodeKind::DecltypeExpr) {
                    if (undecided_alias_pick_count() != guesses && (!t_final_fold || waits_for_a_value())) return nullptr;
                    stage(deep_copy(*named));
                }
            }
            // #2729 — a member of a template-id over a `decltype`
            // (`Rc<decltype(y)>::type`) names the type its
            // specialisation picks, and the traits below compare it
            // STRUCTURALLY: left as written it reads as unequal to
            // everything (a silent `false` for `const auto y = u;`).
            // Reduce it the way its registry key is reduced; while the
            // operand is still an `auto` local the pick cannot be made
            // (the matcher reads a declared type), so the whole fold
            // waits for `resolve_auto_types` like a top-level
            // `decltype` of a placeholder does below.
            if (a->kind != NodeKind::DecltypeExpr) {
                std::function<bool(const Node&, bool&)> scan =
                    [&](const Node& n, bool& placeholder) -> bool {
                    bool found = false;
                    if (n.kind == NodeKind::DecltypeExpr) {
                        found = true;
                        const Declaration* d = decltype_named_variable(n);
                        if (d && (type_contains_auto_anchor(
                                      *d->ast_node->children[0])
                                  // #2760 — `B b(3);` before
                                  // `apply_ctad`: the slot is the class
                                  // template's name, the same
                                  // not-yet-a-type as `auto`.
                                  || type_is_pending_ctad_name(
                                         *d->ast_node->children[0]))) {
                            placeholder = true;
                        }
                    }
                    // `using X = decltype((b));` (#2797), and `using X = typename Un<decltype(v)>::type;` in a block.
                    const Declaration* alias = n.resolved_decl;
                    const Node* target = alias && alias->ast_node && !alias->is_template
                        ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
                    const Scope* const home = target ? alias->owning_scope : nullptr;
                    const bool in_block = home && (home->kind == ScopeKind::Block || home->kind == ScopeKind::Function);
                    if (target && (in_block || target->kind == NodeKind::DecltypeExpr)) {
                        bool pending = false;
                        scan(*target, pending);
                        if (pending) placeholder = found = true;
                    }
                    for (const auto& c : n.children) {
                        if (c && scan(*c, placeholder)) found = true;
                    }
                    return found;
                };
                bool placeholder = false;
                if (scan(*a, placeholder)) {
                    if (placeholder) return nullptr;
                    NodePtr r = a->kind == NodeKind::QualifiedName
                        ? reduce_member_alias_for_key(*a, st) : nullptr;
                    if (r) stage(std::move(r));
                }
            }
            // #2968 — an alias-template id in a TYPE operand
            // (`__is_array(remove_cvref_t<int(&)[2]>)`, what a concept
            // atom over `is_array_v<remove_cvref_t<R>>` substitutes to)
            // names the type it reduces to ([temp.alias]/2). The traits
            // below peel a NAMED alias but read an alias-template id as
            // a class template-id no lookup finds — a silent `false`,
            // which a constraint read as "satisfied" once negated. The
            // pipeline reduced such ids before folding an instance
            // body; a constraint atom folds the substituted tree as it
            // stands. The ONE reducer for an inferred type, so anything
            // it cannot reduce stays byte-identical. A DEPENDENT operand
            // is left to the bail below: its reduction could pick a
            // specialisation before the arguments are known.
            const std::function<bool(const Node&)> any_dependent =
                [&any_dependent](const Node& n) {
                if (n.is_dependent) return true;
                for (const auto& c : n.children) {
                    if (c && any_dependent(*c)) return true;
                }
                return false;
            };
            if (a->kind != NodeKind::DecltypeExpr
                && operand_type_spells_alias_template(*a)
                && !any_dependent(*a)) {
                const long guesses = undecided_alias_pick_count();
                NodePtr r = deep_copy(*a);
                reduce_inferred_alias_ids(r, st);
                if (undecided_alias_pick_count() != guesses && waits_for_a_value()) return nullptr;
                stage(std::move(r));
            }
            // #3050 — an alias template whose type-id is a member of a
            // class template-id (`make_signed_t<T> = typename
            // make_signed<T>::type`) reduces to that member's spelling,
            // `make_signed<wchar_t>::type`, a name no pin answers (the
            // resolver pins WRITTEN names only): the traits read it as a
            // class name and folded a silent `false`. Reduce the member
            // the way its registry key is reduced (the spelling `is_same`
            // compares), as #2729 does for a member over a `decltype`.
            if (a->kind == NodeKind::QualifiedName && !a->children.empty()
                && a->children.back() && !a->children.back()->resolved_decl
                && !any_dependent(*a)) {
                // A specialization picked before its constraint has an answer is a guess: a later pass answers.
                const long guesses = undecided_alias_pick_count();
                NodePtr m = reduce_member_alias_for_key(*a, st);
                if (undecided_alias_pick_count() != guesses && (!t_final_fold || waits_for_a_value())) return nullptr;
                if (m) stage(std::move(m));
            }
            // `const F` and `const decltype(f)` for a function or a reference have no cv.
            if ((a->kind == NodeKind::QualifiedType || a->kind == NodeKind::NameRef
                 || a->kind == NodeKind::QualifiedName) && !any_dependent(*a))
                if (NodePtr r = collapsed_reference_argument(*a, st, scope)) stage(std::move(r));
            if (a->kind != NodeKind::DecltypeExpr) continue;
            if (a->children.empty() || !a->children[0]) continue;
            // w118 (#2136, #1052) — the ONE answer to "what type does
            // this `decltype` denote": deduce_decltype.cpp `infer_decltype_type`
            // (#1203), the authority the registry key, the spec picker
            // and the IR type already ask. The private copy this
            // replaces typed the operand with its own rules — the call
            // inside an unevaluated operand only at the OUTERMOST level
            // (`decltype(std::declval<S>().f(1))` had no receiver type:
            // `std::is_same<R1, int>::value` read a silent false), the
            // reference only for the parenthesised form
            // (`decltype(*p)` read `int` where the declaration denotes
            // `int&`, [dcl.type.decltype]/1.3) — so a trait could
            // disagree with the key and the IR about one spelling. The
            // authority types the operand as unevaluated (its calls
            // through the one unevaluated ranker), applies the value
            // category rule, and reduces the alias spellings an
            // inferred type carries (#818 / #1428 — `std::move`'s
            // `remove_reference_t<int&>&&` is `int&&` here as in a key).
            const long guesses = undecided_alias_pick_count();
            NodePtr ty = infer_decltype_type(*a, st, scope);
            // `decltype(ranges::begin(v))`: the call of an object, whose function is an instance.
            if (!ty && st.instance_registry()) ty = infer_decltype_type(*a, st, scope, st.instance_registry());
            // w118 r2 (#2136) — the authority reduces only the alias
            // spellings a key needs (alias-template ids, `Tpl<A>::m`);
            // a trait reads the TYPE, so every member-alias spelling an
            // inferred type still carries is reduced here, as this fold
            // did before it asked the authority (#818 / #1428 —
            // `vt(V2{})` for `typename T::value_type vt(T)` answers
            // `V2::value_type`, a member alias of a plain class the
            // class traits must see through).
            if (ty) reduce_inferred_alias_ids(ty, st);
            // `Info<C>::elem` whose `conditional_t<is_vec(), long long, double>` has no value yet.
            if (ty && registry && undecided_alias_pick_count() != guesses && (!t_final_fold || waits_for_a_value())) return nullptr;
            // An answer that is not yet a value (deduce.h
            // `decltype_answer_not_yet_a_value`): an EARLY answer that
            // still names a member nothing has looked up (`Out::In`
            // substituted from a template's `typename T::In` return
            // while the call is unpinned — the traits below resolve
            // classes by their pins, scope-less, and would read "no
            // class" as `false`), or NO answer for a type-dependent
            // operand in a pattern (the traits would read the raw
            // `DecltypeExpr` the same way). Abandon the whole fold,
            // exactly as the placeholder rule below does; a later pass
            // retries once resolve_overloads has pinned the call, or
            // the substituted instance is folded.
            if (decltype_answer_not_yet_a_value(*a, ty.get())) {
                return nullptr;
            }
            if (!ty) {
                // The operand's declared type is still a placeholder —
                // `auto x = …`, `auto& r = …`, `const auto* p = …`.
                // This pass runs before `resolve_auto_types`, so there
                // is no answer to give yet: abandon the whole fold
                // (staged rewrites included) and let a later
                // `fold_intrinsics` pass retry once the placeholder is
                // resolved. Committing it was the bug — the trait then
                // classified the raw `DecltypeExpr` as "not a class" (a
                // wrong `false`), and an `auto&` baked into the
                // caller's AST kept every later pass answering from the
                // placeholder. The authority declines a placeholder
                // (no answer); the operand's own type says which.
                const Node* inner = a->children[0].get();
                while (inner->kind == NodeKind::ParenExpr
                       && !inner->children.empty() && inner->children[0]) {
                    inner = inner->children[0].get();
                }
                // #2717 — no answer YET for an unpinned operator that an
                // operator function could still answer (`decltype(w[0])`
                // with `W<int>` not yet instantiated, so the ranker sees
                // no `operator[]`):
                // the same early state as an unpinned call by name,
                // which `decltype_answer_not_yet_a_value` declines.
                // Committing it compared the raw `DecltypeExpr`
                // structurally — `std::is_same_v<decltype(vec[0]),
                // int&>` read `false`. Abandon; a later pass answers
                // from the pin.
                if (!t_final_fold
                    && has_unpinned_operator_call(*inner, st, scope)) {
                    return nullptr;
                }
                NodePtr raw = infer_unevaluated_type(*inner, st, scope);
                if (!raw && inner->kind == NodeKind::NameRef
                    && inner->resolved_decl) {
                    const Declaration& d = *inner->resolved_decl;
                    // #2586 — a structured binding is declared by its
                    // StructuredBindingDecl, whose slot is the `auto` /
                    // `auto&` the declaration wrote: until
                    // `resolve_auto_types` types the binding it is the
                    // same placeholder as `auto x = …`, never an answer
                    // (`__is_same(decltype(c), const S)` committed a
                    // false over the raw operand).
                    if (d.ast_node
                        && (d.ast_node->kind == NodeKind::VarDecl
                            || d.ast_node->kind == NodeKind::ParamDecl
                            || d.ast_node->kind == NodeKind::FieldDecl
                            || d.ast_node->kind
                                   == NodeKind::StructuredBindingDecl)
                        && !d.ast_node->children.empty()
                        && d.ast_node->children[0]) {
                        raw = deep_copy(*d.ast_node->children[0]);
                    }
                }
                if (raw && contains_placeholder(raw.get())) return nullptr;
                // `decltype(ranges::begin(v))` read through an alias template, before the function that
                // the object calls is made.
                if (!raw && !t_final_fold && registry) return nullptr;
                continue;
            }
            stage(std::move(ty));
        }
    }
    // Bail on any dependent argument — the intrinsic will be re-tried
    // post-substitution. `is_dependent` is pinned on the dependent
    // NameRef but doesn't auto-propagate to enclosing
    // `QualifiedType` / `PointerType` / `ReferenceType` /
    // `ArrayType` / `TemplateId` wrappers, so a wrapped dependent
    // arg (`const volatile T*`, `Tmpl<T>`, …) reaches the intrinsic
    // looking concrete. Walk the arg sub-tree so wrappers don't
    // unmask a dependent inner type.
    auto contains_dependent = [](const Node* n) {
        std::vector<const Node*> work;
        if (n) work.push_back(n);
        while (!work.empty()) {
            const Node* cur = work.back();
            work.pop_back();
            if (!cur) continue;
            if (cur->is_dependent) return true;
            for (const auto& c : cur->children) work.push_back(c.get());
        }
        return false;
    };
    for (std::size_t ai = 0; ai < args.children.size(); ++ai) {
        // Read through `arg_at`: the dependence question is about the
        // arguments this fold would actually use, and the staged
        // `decltype` rewrites are still uncommitted at this point.
        if (contains_dependent(arg_at(ai))) return nullptr;
    }
    // #3016 — a member of a class-template specialisation whose instance
    // does not exist yet (`G<long>::E` before instantiate_all) names
    // nothing any reader below can see: `classify` resolved it to no
    // declaration and `__is_enum(G<long>::E)` folded `false` for good.
    // Wait, as #2898 made the convertible and constructible folds wait
    // (`qualified_name_head_unmaterialized`); the post-instantiate folds
    // answer once the head is materialised, so a member the instance
    // does not hold cannot defer forever.
    std::function<bool(const Node&)> names_unmaterialized_member =
        [&](const Node& t) -> bool {
        if (t.kind == NodeKind::QualifiedName) {
            return qualified_name_head_unmaterialized(t, st, scope);
        }
        for (const auto& c : t.children) {
            if (c && names_unmaterialized_member(*c)) return true;
        }
        return false;
    };
    for (std::size_t ai = 0; ai < args.children.size(); ++ai) {
        const Node* a = arg_at(ai);
        if (a && names_unmaterialized_member(*a)) return nullptr;
        // `diff_t<I>` with `using I = decltype(v.begin());` before the call has a type.
        if (a && !t_final_fold && (a->kind == NodeKind::TemplateId || a->kind == NodeKind::QualifiedName)
            && has_untyped_decltype(*a, st, scope)) return nullptr;
        // `Cnt<int>::type` with `using type = conditional_t<(n > 3), double, int>;` before `n` is folded.
        if (a && !t_final_fold && registry && names_unfolded_argument(*a, st, 0)) return nullptr;
    }

    // Past every early bail — commit the staged `decltype` rewrites
    // to the caller's AST. const_cast because the caller owns the
    // tree and the fold-time tree is the canonical home for these
    // resolved arguments; doing it HERE rather than at the rewrite
    // keeps the no-op paths above side-effect free (#403).
    if (!pending.empty()) {
        auto& mutable_args = const_cast<Node&>(args);
        for (auto& p : pending) {
            mutable_args.children[p.first] = std::move(p.second);
        }
        pending.clear();
    }

    // Structural type-shape predicates ([meta.unary.cat]).
    // These look at the *top-level* arg shape (peeling cv only where
    // the standard says so). Used by the `_v` aliases in
    // <type_traits> so they can fold without going through the
    // class-template specialisation picker.
    // Peel one hop through a `using` type alias when the trait
    // argument is a NameRef / QualifiedName whose `resolved_decl`
    // names a `TypeAlias`. cpplet's substitute preserves the
    // pinned Declaration on the substituted clone, so a
    // `using mptr = int S::*;` argument arrives here as
    // NameRef(mptr) with `resolved_decl.kind == TypeAlias`.
    // Follow it to the alias's AST target so downstream shape
    // checks (`MemberPointerType`, `PointerType`, …) see the
    // underlying type. Iterates until a non-alias kind shows up.
    //
    // When a hop lands on an alias-template id (`using CC =
    // AddC<int>;` with `template <class T> using AddC = const T;`)
    // the alias body is reduced with the instantiator's own
    // reducer so the chain can continue into `const int` (#401).
    // The reduction allocates, so the fresh nodes are parked in
    // `peel_owned` — the peel hands out raw pointers into them and
    // they must outlive this fold.
    std::vector<NodePtr> peel_owned;
    auto peel_type_alias = [&st, &peel_owned,
                             local_aliases](const Node* t) -> const Node* {
        for (int depth = 0; t && depth < 16; ++depth) {
            const Declaration* d = type_node_decl(t);   // #954
            // `conditional_t<…>`, which `I::d` has been replaced by.
            if (t->kind == NodeKind::TemplateId && template_id_names_alias_template(*t)
                && !contains_dependent_node(*t)) {
                NodePtr reduced = try_reduce_alias_template_id(*t, st);
                if (!reduced) return t;
                peel_owned.push_back(std::move(reduced));
                t = peel_owned.back().get();
                continue;
            }
            // `I::d` with `using I = V<int>::It;`, a member that no lookup has bound yet.
            if (!d && t->kind == NodeKind::QualifiedName && !contains_dependent_node(*t)) {
                if (NodePtr member = reduce_member_alias_for_key(*t, st)) {
                    peel_owned.push_back(std::move(member));
                    t = peel_owned.back().get();
                    continue;
                }
            }
            if (!d || !d->ast_node) return t;
            // cpplet registers `using A = …;` aliases under
            // `DeclKind::Type` (alongside class types). Both kinds
            // can carry a `UsingAliasDecl` / `TypedefDecl`
            // ast_node, which is what we want to peel through —
            // class declarations point at `ClassDecl` and bail
            // here. `TypeAlias` is the placeholder we'd reach if
            // future versions reclassified using-aliases under
            // their own kind.
            const Node& an = *d->ast_node;
            const Node* target = nullptr;
            if (an.kind == NodeKind::UsingAliasDecl
                && an.children.size() >= 2) {
                target = an.children[1].get();
            } else if (an.kind == NodeKind::TypedefDecl
                        && !an.children.empty()) {
                target = an.children[0].get();
            }
            // A block-scope alias's Declaration belongs to the
            // GENERIC body even when we are folding an instance copy,
            // so its target is still the pre-substitution type. The
            // walk's own record of the aliases it passed carries the
            // node from THIS tree — prefer it (#578).
            if (d->owning_scope
                && (d->owning_scope->kind == ScopeKind::Block
                     || d->owning_scope->kind == ScopeKind::Function)) {
                if (const Node* local = find_local_alias(local_aliases,
                                                          d->name)) {
                    target = local;
                }
            }
            if (!target) return t;
            // `O<int>::A` pinned to the template's own `A`: the member of
            // the instance, or of `template<> struct O<int>`, is what it names.
            const Declaration* of = d->owning_scope && d->owning_scope->kind == ScopeKind::Class
                ? d->owning_scope->owning_decl : nullptr;
            if (t->kind == NodeKind::QualifiedName
                && (contains_dependent_node(*target) || (of && of->template_decl_node))) {
                if (NodePtr member = reduce_member_alias_for_key(*t, st)) {
                    peel_owned.push_back(std::move(member));
                    t = peel_owned.back().get();
                    continue;
                }
            }
            if (target->kind == NodeKind::TemplateId) {
                // Null when the id doesn't head an alias template
                // (`using A = H<int>;` names a class template) —
                // then the TemplateId itself IS the peeled type.
                if (NodePtr reduced =
                        try_reduce_alias_template_id(*target, st)) {
                    peel_owned.push_back(std::move(reduced));
                    target = peel_owned.back().get();
                }
            }
            t = target;
        }
        return t;
    };
    // #2521 — the type an argument DENOTES, as a fresh tree: every
    // alias name in it, at any depth under its declarator and
    // template-argument structure (`D`, `D&&`, `const D&`, `Box<D>`),
    // is replaced by what `peel_type_alias` reads through it. The
    // constructibility / assignability probes are handed a type, and
    // they hop an alias by its PIN, which on a block-scope alias of an
    // instance body is the GENERIC declaration (#578): `using D =
    // decay_t<T>; is_nothrow_move_constructible<D>` in a function
    // template reached `__is_nothrow_constructible(D, D&&)` with `D`
    // read as `decay_t<T>`, an unmaterialised dependent id, and the
    // fold never decided. The peel prefers the walk's own record of
    // the instance's alias and reduces an alias-template target
    // (`using G = dec_t<double&>`) to the type it names, the shape the
    // pin hop leaves as an id no class lookup finds. A name the peel
    // does not move is kept as written, children included, and a
    // `decltype` operand is an expression, never a type to rewrite.
    // An alias whose peel is still DEPENDENT is kept as written too:
    // in a generic body (the uninstantiated `using D = dec_t<T>;`, or
    // an alias-template id the reducer could only answer with its
    // primary) the dependence the bail above never saw through the
    // alias must not become a written `T` a probe answers for every
    // instance — the probes see exactly what they saw before.
    std::function<void(NodePtr&, int)> expand_alias_names =
        [&](NodePtr& slot, int depth) {
        if (!slot || depth > 16) return;
        if (slot->kind == NodeKind::DecltypeExpr) return;
        if (slot->kind == NodeKind::NameRef
            || slot->kind == NodeKind::QualifiedName) {
            const Node* peeled = peel_type_alias(slot.get());
            if (peeled && peeled != slot.get()
                && !contains_dependent(peeled)) {
                slot = deep_copy(*peeled);
                expand_alias_names(slot, depth + 1);
            }
            return;
        }
        // A TemplateId's HEAD names a template, not a type: peeling an
        // alias template's head through its declaration read the
        // pattern's target and grafted the arguments onto it
        // (`always_s<T>&&` with `template<class T> using always_s = S;`
        // became `S<T>&&`). Only the arguments are walked; the id
        // itself is reduced by the probes' own alias-template reducer
        // (`reduce_inferred_alias_ids`) once its arguments are types.
        std::size_t first = slot->kind == NodeKind::TemplateId ? 1 : 0;
        for (std::size_t i = first; i < slot->children.size(); ++i) {
            expand_alias_names(slot->children[i], depth + 1);
        }
    };
    const auto denoted_type = [&expand_alias_names, &st](const Node& a) {
        NodePtr t = deep_copy(a);
        expand_alias_names(t, 0);
        // `ref_t<I>&&` is what the alias template denotes, collapsed when
        // that is a reference ([dcl.ref]/6).
        while (t->kind == NodeKind::ReferenceType && t->children.size() == 1 && t->children[0]) {
            if (t->children[0]->kind == NodeKind::TemplateId
                || t->children[0]->kind == NodeKind::DecltypeExpr) {
                reduce_inferred_alias_ids(t->children[0], st);
            }
            if (!t->children[0] || t->children[0]->kind != NodeKind::ReferenceType) break;
            if (t->punct_id == PunctuatorId::Amp) t->children[0]->punct_id = PunctuatorId::Amp;
            NodePtr referent = std::move(t->children[0]);
            t = std::move(referent);
        }
        // `const R&` over an alias `R` of a reference: the cv is ignored ([dcl.ref]/1).
        if (NodePtr collapsed = collapsed_reference_argument(*t, st)) return collapsed;
        return t;
    };

    // An alias NameRef is not itself `is_dependent`, so the bail
    // above lets `__is_const(type)` through inside an
    // uninstantiated `template <class T> struct Box { using type =
    // T; };` — and peeling then answers on the alias's DEPENDENT
    // target, baking a wrong constant into the generic body that
    // every instance inherits. Re-run the same bail on the peeled
    // form so the trait stays unfolded until the post-instantiate
    // pass sees the substituted target (#401).
    //
    // Two restrictions, each paid for by a regression:
    //
    // (a) CLASS-MEMBER and function-body-local aliases only — a name
    //     whose declaration can be re-read per instance. A member
    //     alias NameRef re-pins to the instance's own declaration; a
    //     block-scope `using loc = T;` does NOT (it keeps pointing at
    //     the generic declaration), which is why the peel consults
    //     `local_aliases` for that case. Both therefore reach the
    //     substituted target in the post-instantiate fold, so the bail
    //     defers the answer instead of losing it (#578). Without the
    //     block-scope half the trait answered on the pre-substitution
    //     shape and baked the wrong constant into every instance.
    //
    // (b) The peel must land on a NAKED dependent name — the
    //     `using type = T;` shape, where the alias contributes no
    //     structure of its own and the answer is entirely unknown
    //     until T is substituted. When the peeled target still
    //     carries structure (`using pointer = T*;`, `using ctype =
    //     const T;`) the top-level shape the trait asks about is
    //     already decided, dependent leaf or not, so folding it
    //     early is both safe and load-bearing: std/deque routes its
    //     insert overloads through `is_integral<pointer>`, and
    //     deferring that one flipped the dispatch (regressed
    //     tests/std/deque/insert_cross_container_range.in).
    const auto is_member_alias_over_dependent = [&](const Node* a) {
        if (!a) return false;
        const Declaration* d = a->resolved_decl;
        if (!d && a->kind == NodeKind::QualifiedName
            && !a->children.empty() && a->children.back()) {
            d = a->children.back()->resolved_decl;
        }
        if (!d || !d->owning_scope) return false;
        const ScopeKind sk = d->owning_scope->kind;
        const bool recoverable =
            sk == ScopeKind::Class
            || ((sk == ScopeKind::Block || sk == ScopeKind::Function)
                 // Only a shape the peel can re-read per instance: a
                 // block-scope name the walk actually recorded. A
                 // `typedef` (or an alias the walk never passed) has no
                 // per-instance node here, so deferring it would lose
                 // the answer for good.
                 && find_local_alias(local_aliases, d->name));
        if (!recoverable) return false;
        const Node* peeled = peel_type_alias(a);
        return peeled && peeled != a
               && peeled->kind == NodeKind::NameRef
               && peeled->is_dependent;
    };
    for (const auto& a : args.children) {
        if (is_member_alias_over_dependent(a.get())) return nullptr;
    }

    auto strip_cv = [&peel_type_alias](const Node* t) -> const Node* {
        while (t) {
            t = peel_type_alias(t);
            if (t && t->kind == NodeKind::QualifiedType
                && !t->children.empty()
                && (t->keyword_id == KeywordId::Const
                     || t->keyword_id == KeywordId::Volatile)) {
                t = t->children[0].get();
            } else {
                break;
            }
        }
        return t;
    };
    // The class-shape traits go through `strip_cv` for the same reason
    // the cv/reference ones do: `classify` resolves the argument name to
    // its Declaration, and an alias resolves to its own
    // `UsingAliasDecl` / `TypedefDecl` — never a `ClassDecl` — so every
    // one of them folded a silent wrong constant for an aliased
    // argument (`using PA = P;` made `__is_class(PA)` false and, worse,
    // `__is_trivial(PA)` true via the `None` arm) (#403). Peeling also
    // strips the cv the standard says these traits ignore, so
    // `using CP = const P;` classifies as the class it names.
    auto classify_arg0 = [&] {
        const Node* t = strip_cv(args.children[0].get());
        return t ? classify(*t, st, scope) : ClassFlavour{};
    };
    // For the traits that ask for a complete class: the specialization or the instance the argument
    // names, not the primary template. `awaits_class` where it, or a base of it, is not made yet.
    bool awaits_class = false;
    auto classify_made_arg0 = [&] {
        const Node* t = strip_cv(args.children[0].get());
        return t ? classify_made(*t, st, scope, &awaits_class) : ClassFlavour{};
    };
    const auto made_class_answers = [&](bool answer) {
        return awaits_class && !t_final_fold ? NodePtr() : make_bool_lit(answer, call);
    };
    auto is_builtin_kw = [](const Node* t, KeywordId k) {
        return t && t->kind == NodeKind::BuiltinType && t->keyword_id == k;
    };
    // The cv/reference traits match the argument's raw node shape, so
    // an alias (`using CI = const int;`) has to be peeled first or the
    // NameRef never looks like a QualifiedType/ReferenceType (#454).
    // Only the alias is peeled — cv-qualifiers stay, they *are* what
    // these traits report on.
    const auto peeled_arg = [&peel_type_alias](const Node& a) {
        return peel_type_alias(a.children[0].get());
    };
    // `T[N]` in a trait-intrinsic argument position parses as
    // `SubscriptExpr(NameRef T, IntegerLit N)` because the parser
    // can't tell the array-type shape from `arr[i]` index access.
    // Yields the element node when the receiver names a type, else
    // null (a real subscript expression).
    const auto subscript_array_element = [](const Node* t) -> const Node* {
        if (!t || t->kind != NodeKind::SubscriptExpr
            || t->children.size() != 2 || !t->children[0]) {
            return nullptr;
        }
        const Node* base = t->children[0].get();
        // `S[2][3]` names a type when `S[2]` does.
        const Node* named = base;
        while (named->kind == NodeKind::SubscriptExpr && named->children.size() == 2
               && named->children[0]) named = named->children[0].get();
        // BuiltinType base — `int[3]` — always a type form.
        if (named->kind == NodeKind::BuiltinType) return base;
        const Declaration* d = named->resolved_decl;
        if (!d && named->kind == NodeKind::QualifiedName
            && !named->children.empty()
            && named->children.back()) {
            d = named->children.back()->resolved_decl;
        }
        if (d && (d->kind == DeclKind::Type
                   || d->kind == DeclKind::TypeAlias)) {
            return base;
        }
        return nullptr;
    };
    // [basic.type.qualifier]/3: an array type is cv-qualified when its
    // ELEMENT type is, and `const int[3]` parses here as
    // `ArrayType(QualifiedType const (BuiltinType int), 3)` — the
    // qualifier sits on the element, never on top. So the cv traits
    // descend through every array level (peeling an alias at each one)
    // before looking for the QualifiedType (#252).
    const auto peel_array_levels =
        [&peel_type_alias, &subscript_array_element](const Node* t) {
        while (t) {
            const Node* elem = nullptr;
            if (t->kind == NodeKind::ArrayType && !t->children.empty()) {
                elem = t->children[0].get();
            } else {
                elem = subscript_array_element(t);
            }
            if (!elem) break;
            t = peel_type_alias(elem);
        }
        return t;
    };
    // #2965 — the top-level cv-qualifiers of a type are a SET
    // ([basic.type.qualifier]/1): `const volatile int` and `volatile
    // const int` are one type, which the tree spells as TWO nested
    // QualifiedType layers in written order, and an alias may supply
    // either layer (`volatile CI` with `using CI = const int;`). So the
    // whole chain is read — every layer alias-peeled and, for an array,
    // descended to its element (#252) — never just the outermost layer,
    // which made `__is_volatile(const volatile int)` false. A chain
    // that bottoms out in a reference names that reference: cv applied
    // to a reference through an alias is ignored ([dcl.ref]/1), and a
    // reference is never `const` / `volatile`. Nor is a function type
    // ([dcl.fct]/7).
    const auto top_level_cv_has = [&peel_type_alias, &peel_array_levels](
                                      const Node* t, KeywordId kw) {
        bool found = false;
        for (int depth = 0; t && depth < 16; ++depth) {
            t = peel_array_levels(peel_type_alias(t));
            if (!t || t->kind != NodeKind::QualifiedType
                || t->children.empty()) {
                break;
            }
            if (t->keyword_id == kw) found = true;
            t = t->children[0].get();
        }
        return found && !(t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::FunctionType));
    };
    if (name == "__is_const") {
        // [meta.unary.cat] / [meta.unary.prop]: const at top level
        // (after stripping a leading reference per the standard's
        // `is_const<T&>` is false rule — top-level `const` only).
        return make_bool_lit(
            top_level_cv_has(args.children[0].get(), KeywordId::Const), call);
    }
    if (name == "__is_volatile") {
        return make_bool_lit(
            top_level_cv_has(args.children[0].get(), KeywordId::Volatile),
            call);
    }
    if (name == "__is_pointer") {
        const Node* t = strip_cv(args.children[0].get());
        bool is_p = t && t->kind == NodeKind::PointerType;
        return make_bool_lit(is_p, call);
    }
    if (name == "__is_lvalue_reference") {
        const Node* a0 = peeled_arg(args);
        bool is_lref = a0 && a0->kind == NodeKind::ReferenceType
                        && a0->punct_id == PunctuatorId::Amp;
        return make_bool_lit(is_lref, call);
    }
    if (name == "__is_rvalue_reference") {
        const Node* a0 = peeled_arg(args);
        bool is_rref = a0 && a0->kind == NodeKind::ReferenceType
                        && a0->punct_id == PunctuatorId::LogicalAnd;
        return make_bool_lit(is_rref, call);
    }
    if (name == "__is_reference") {
        const Node* a0 = peeled_arg(args);
        bool is_ref = a0 && a0->kind == NodeKind::ReferenceType;
        return make_bool_lit(is_ref, call);
    }
    if (name == "__is_array") {
        const Node* t = strip_cv(args.children[0].get());
        bool is_a = t
            && (t->kind == NodeKind::ArrayType
                 || subscript_array_element(t) != nullptr);
        return make_bool_lit(is_a, call);
    }
    if (name == "__is_function") {
        // Function-type (not pointer-to-function). After cv-strip,
        // expect a bare FunctionType node.
        const Node* t = strip_cv(args.children[0].get());
        bool is_f = t && t->kind == NodeKind::FunctionType;
        return make_bool_lit(is_f, call);
    }
    if (name == "__is_void") {
        const Node* t = strip_cv(args.children[0].get());
        bool is_v = is_builtin_kw(t, KeywordId::Void);
        return make_bool_lit(is_v, call);
    }
    if (name == "__is_null_pointer") {
        const Node* t = strip_cv(args.children[0].get());
        bool is_np = is_builtin_kw(t, KeywordId::Nullptr);
        return make_bool_lit(is_np, call);
    }
    // [meta.unary.comp] — `is_signed_v<T> = is_arithmetic_v<T> &&
    // T(-1) < T(0)`. An integer kind (the ONE mapping, builtin_kinds.h)
    // is signed when the TARGET says so (T2, #2300): plain `char` and
    // `wchar_t` are implementation-defined, both signed on x86 — the
    // table that stood here answered `wchar_t` unsigned. `bool` is an
    // unsigned kind. `float` / `double` (and `long double`) are signed.
    // Everything else returns 0 (not arithmetic).
    auto signedness_of = [&](const Node* t, bool* out_is_arithmetic) -> int {
        if (out_is_arithmetic) *out_is_arithmetic = false;
        if (!t || t->kind != NodeKind::BuiltinType) return 0;
        if (const std::optional<target::IntKind> k = semantics::int_kind_of(*t)) {
            if (out_is_arithmetic) *out_is_arithmetic = true;
            return semantics::int_is_signed(*k, st.target_info()) ? +1 : -1;
        }
        if (semantics::is_floating_type_keyword(t->keyword_id)) {
            if (out_is_arithmetic) *out_is_arithmetic = true;
            return +1;
        }
        return 0;
    };
    // `__is_integral(B)` with a local `using B = decltype(h.v);` in the body of an instance whose names are not bound yet: a later
    // pass answers. (`__is_same` asks below, where the two are not written alike.)
    if (!t_final_fold && name.substr(0, 5) == "__is_" && name != "__is_same"
        && std::any_of(args.children.begin(), args.children.end(), [&](const NodePtr& t) {
               const Node* const named = t ? strip_cv(t.get()) : nullptr;
               return named && named->kind == NodeKind::NameRef && !named->resolved_decl && !named->text.empty(); })) return nullptr;
    if (name == "__is_signed") {
        const Node* t = strip_cv(args.children[0].get());
        bool is_arith = false;
        int sg = signedness_of(t, &is_arith);
        return make_bool_lit(is_arith && sg > 0, call);
    }
    if (name == "__is_unsigned") {
        const Node* t = strip_cv(args.children[0].get());
        bool is_arith = false;
        int sg = signedness_of(t, &is_arith);
        return make_bool_lit(is_arith && sg < 0, call);
    }
    if (name == "__is_same" && args.children.size() == 2
        && args.children[0] && args.children[1]) {
        // Structural equality — same shape, same payload. Matches
        // the standard `std::is_same<T, U>::value` predicate; the
        // intrinsic lets the std header collapse the trait without
        // a partial-specialisation picker.
        //
        // `decltype(expr)` arguments need to resolve to the
        // expression's static type before comparison — otherwise
        // `is_same_v<decltype(i), decltype(j)>` where both `i`
        // and `j` are `int` would fail because the AST nodes
        // differ textually. Fold each side through `infer_type`
        // when it's a `DecltypeExpr`; fall back to the raw subtree
        // when inference can't decide.
        // Recurse one or more levels of `decltype(name)` so a
        // local declared as `decltype(other) j = …` resolves to
        // the same canonical type as `other`.
        std::function<NodePtr(const Node&)> resolve_decltype;
        resolve_decltype = [&](const Node& arg) -> NodePtr {
            if (arg.kind != NodeKind::DecltypeExpr
                || arg.children.empty()
                || !arg.children[0]) {
                return nullptr;
            }
            auto is_unresolved_auto = [](const Node* n) {
                return n && n->kind == NodeKind::BuiltinType
                    && n->keyword_id == KeywordId::Auto;
            };
            auto canonicalise = [&](NodePtr ty) -> NodePtr {
                if (!ty) return nullptr;
                if (ty->kind == NodeKind::DecltypeExpr) {
                    if (NodePtr inner = resolve_decltype(*ty)) return inner;
                }
                return ty;
            };
            // Peel `auto` placeholders: `fold_intrinsics` runs before
            // `resolve_auto_types`, so for a `NameRef` pointing at an
            // `auto`-declared local the declared-type slot still says
            // `auto`. Reach into the VarDecl's initializer expression
            // and infer its type instead.
            auto peel_auto = [&](NodePtr ty, const Node& src) -> NodePtr {
                if (!is_unresolved_auto(ty.get())) return ty;
                if (src.kind != NodeKind::NameRef
                    || !src.resolved_decl) return ty;
                const Declaration& d = *src.resolved_decl;
                if (!d.ast_node) return ty;
                const Node& an = *d.ast_node;
                if (an.kind != NodeKind::VarDecl
                    || an.children.size() < 3
                    || !an.children[2]) {
                    return ty;
                }
                if (NodePtr inferred =
                        infer_type(*an.children[2], st, nullptr)) {
                    return inferred;
                }
                return ty;
            };
            if (NodePtr ty = infer_type(*arg.children[0], st, nullptr)) {
                ty = peel_auto(std::move(ty), *arg.children[0]);
                return canonicalise(std::move(ty));
            }
            const Node& inner = *arg.children[0];
            if (inner.kind == NodeKind::NameRef && inner.resolved_decl) {
                const Declaration& d = *inner.resolved_decl;
                if (d.ast_node) {
                    const Node& an = *d.ast_node;
                    if ((an.kind == NodeKind::VarDecl
                          || an.kind == NodeKind::ParamDecl
                          || an.kind == NodeKind::FieldDecl)
                        && !an.children.empty()) {
                        NodePtr ty = deep_copy(*an.children[0]);
                        ty = peel_auto(std::move(ty), inner);
                        return canonicalise(std::move(ty));
                    }
                }
            }
            return nullptr;
        };
        // `decltype(&f<int>)` before `f` is resolved: a later pass answers.
        const auto unidentified = [](const Node& t) {
            if (t.kind != NodeKind::DecltypeExpr || t.children.empty() || !t.children[0])
                return false;
            const Node* e = t.children[0].get();
            while ((e->kind == NodeKind::ParenExpr
                    || (e->kind == NodeKind::UnaryOp && e->punct_id == PunctuatorId::Amp))
                   && e->children.size() == 1 && e->children[0])
                e = e->children[0].get();
            if (e->kind != NodeKind::TemplateId || e->resolved_decl || e->children.empty()
                || !e->children[0])
                return false;
            const Node& head = *e->children[0];
            return !head.resolved_decl
                && (head.kind != NodeKind::QualifiedName || head.children.empty()
                    || !head.children.back() || !head.children.back()->resolved_decl);
        };
        if (unidentified(*args.children[0]) || unidentified(*args.children[1])) return nullptr;
        NodePtr la = resolve_decltype(*args.children[0]);
        NodePtr ra = resolve_decltype(*args.children[1]);
        const Node* lhs = la ? la.get() : args.children[0].get();
        const Node* rhs = ra ? ra.get() : args.children[1].get();
        // Peel `using`/`typedef` aliases on both sides so
        // `is_same_v<typedef int* IntPtr, int*>` compares the
        // underlying types. Skips `class`-shaped Type declarations —
        // peel_type_alias bails on those.
        lhs = peel_type_alias(lhs);
        rhs = peel_type_alias(rhs);
        // An alias of an instance not made yet still reads the template's
        // own `Box<N>`: a later pass answers.
        if (contains_dependent_node(*lhs) || contains_dependent_node(*rhs)) return nullptr;
        // Builtin-integer canonicalisation: `int` and `signed int`
        // are the same type per [basic.fundamental] but cpplet's
        // `types_equal` compares `type_modifiers` strictly. Force
        // the redundant `Signed` bit off for the canonical
        // signed-integer case so the trait matches the standard.
        auto canon = [](Node& n) {
            if (n.kind != NodeKind::BuiltinType) return;
            switch (n.keyword_id) {
                case KeywordId::Int:
                case KeywordId::Short:
                case KeywordId::Long:
                    if ((n.type_modifiers & kTypeModUnsigned) == 0) {
                        n.type_modifiers &= ~kTypeModSigned;
                    }
                    break;
                default:
                    break;
            }
        };
        NodePtr la_copy, ra_copy;
        if (lhs->kind == NodeKind::BuiltinType) {
            la_copy = deep_copy(*lhs);
            canon(*la_copy);
            lhs = la_copy.get();
        }
        if (rhs->kind == NodeKind::BuiltinType) {
            ra_copy = deep_copy(*rhs);
            canon(*ra_copy);
            rhs = ra_copy.get();
        }
        // Resolved-decl canonicalisation: QualifiedName / NameRef
        // type references with different spellings (`std::X::Y` vs
        // `X::Y` from inside `namespace X`, or `T` vs `std::T` via
        // `using namespace std`) point at the same Type Decl via
        // `resolved_decl`. `types_equal` does structural text
        // compare and would say they differ; collapse to the leaf
        // Decl before comparing so the trait reports `true` for
        // textually-different-but-same-Decl spellings.
        auto pinned_decl = [](const Node& n) -> const Declaration* {
            if (n.kind == NodeKind::NameRef) return n.resolved_decl;
            if (n.kind == NodeKind::QualifiedName) {
                if (n.resolved_decl) return n.resolved_decl;
                if (!n.children.empty() && n.children.back()) {
                    return n.children.back()->resolved_decl;
                }
            }
            return nullptr;
        };
        const Declaration* ld = pinned_decl(*lhs);
        const Declaration* rd = pinned_decl(*rhs);
        if (ld && rd && ld == rd && ld->kind == DeclKind::Type) {
            return make_bool_lit(true, call);
        }
        // CB-203: TemplateId / nested-TemplateId canonicalisation.
        // `H<mvec<int>>` and `H<mvec<int, int>>` (where `mvec` has
        // `class A = int` as its second parameter's default) name
        // the same type ([temp.arg]/9). Structural compare via
        // `types_equal` would miss this — one side has the default
        // arg appended (via the build_mapping default-fill marker)
        // while the other doesn't.
        //
        // #2128 — both halves of the question now go through the ONE
        // answer for each. The completion is specialize.cpp's
        // `complete_defaulted_template_args` (the partial-spec
        // matcher's and the deducer's completer): the hand-rolled
        // filler that stood here appended a default UNSUBSTITUTED, so
        // `vector<int>` became `vector<int, allocator<T>>` — the
        // primary's own `T` — and never equalled the instance's
        // `vector<int, allocator<int>>`. And "same type" is
        // `same_canonical_type` (overload_types.cpp, #1385) beside the
        // structural compare, so an alias spelling and its target,
        // or one class reached through two paths, are one type here
        // as they are for the ranker.
        NodePtr lhs_c = complete_defaulted_template_args(*lhs, st.target_info());
        NodePtr rhs_c = complete_defaulted_template_args(*rhs, st.target_info());
        const Node& lhs_n = lhs_c ? *lhs_c : *lhs;
        const Node& rhs_n = rhs_c ? *rhs_c : *rhs;
        // Two IDENTICAL trees are one type only when their pins agree or
        // the canonical speller cannot tell them apart
        // (`types_equal_with_identity`, #1454): a class is its
        // declaration, so the `Loc` of `mk<int>()` and of `mk<double>()`,
        // or two functions' local `L`, are two types ([class.local]/1,
        // [basic.def.odr]) — `types_equal` alone compares their spelling.
        if (types_equal_with_identity(lhs_n, rhs_n, st.target_info())
            || same_canonical_type(lhs_n, rhs_n, st.target_info())) {
            return make_bool_lit(true, call);
        }
        if (types_equal_with_identity(*lhs, *rhs, st.target_info()))
            return make_bool_lit(true, call);
        // A type nobody has read yet is no type to tell from another: a later pass answers.
        // So is a local `using B = Box<decltype(h.v)>;` in the body of an instance whose names are not bound yet.
        if (!t_final_fold && (holds_unbound_type_name(*lhs) || holds_unbound_type_name(*rhs))) return nullptr;
        NodePtr l = deep_copy(*lhs), r = deep_copy(*rhs);
        reduce_inferred_alias_ids(l, st);
        reduce_inferred_alias_ids(r, st);
        if (type_is_not_read_yet(l.get(), r.get(), st)) return nullptr;
        if (!t_final_fold && (names_local_type_known_later(*l, st) || names_local_type_known_later(*r, st))) return nullptr;
        // `iter_difference_t<It>` before the class that has the member is made.
        if (!t_final_fold && (read_aliases(l, st) == AliasReading::Waits || read_aliases(r, st) == AliasReading::Waits)) return nullptr;
        if ((constraint_reaches_decltype(*lhs) || constraint_reaches_decltype(*rhs))
            && types_equal_with_identity(*l, *r, st.target_info())) {
            return make_bool_lit(true, call);
        }
        // An argument naming a constant is that constant's value
        // ([temp.type]/1: `K<n>` is `K<3>`); the pass that folds arguments
        // runs after this one.
        if (!names_template_id(*lhs) && !names_template_id(*rhs)) return make_bool_lit(false, call);
        // `using Speed = Div<Length, Time>;` is `Dim<Length::n - Time::n>` before it is `Dim<-2>`.
        NodePtr lv = complete_defaulted_template_args(*l, st.target_info());
        NodePtr rv = complete_defaulted_template_args(*r, st.target_info());
        if (!lv) lv = std::move(l);
        if (!rv) rv = std::move(r);
        semantics::fold_template_arg_constants(*lv, st);
        semantics::fold_template_arg_constants(*rv, st);
        // The values are not asked for before the classes are made: a later pass answers.
        const InstanceRegistry* const made = st.instance_registry();
        const auto has_no_value = [&](const Node& t) { return names_alias_with_arguments(t) || names_unfolded_argument(t, st, 0); };
        if ((!made || !made->root_ast()) && (has_no_value(*lv) || has_no_value(*rv))) return nullptr;
        if (types_equal_with_identity(*lv, *rv, st.target_info()) || same_canonical_type(*lv, *rv, st.target_info()))
            return make_bool_lit(true, call);
        // `array<int, f(4)>` beside `array<int, 4>`: the second wave of the driver answers.
        if (lv->kind == rv->kind && (type_waits_for_a_value(*lv, st.target_info()) || type_waits_for_a_value(*rv, st.target_info())))
            return nullptr;
        return make_bool_lit(false, call);
    }
    if (name == "__is_integral") {
        // [basic.fundamental] integer types: every kind the ONE mapping
        // names (bool, the character types, short, int, long, long long,
        // signed and unsigned).
        const Node* t = strip_cv(args.children[0].get());
        const bool ok = t && semantics::int_kind_of(*t).has_value();
        return make_bool_lit(ok, call);
    }
    if (name == "__is_floating_point") {
        const Node* t = strip_cv(args.children[0].get());
        bool ok = t && t->kind == NodeKind::BuiltinType
                  && semantics::is_floating_type_keyword(t->keyword_id);
        return make_bool_lit(ok, call);
    }
    if (name == "__is_arithmetic") {
        const Node* t = strip_cv(args.children[0].get());
        bool ok = false;
        if (t && t->kind == NodeKind::BuiltinType) {
            switch (t->keyword_id) {
                case KeywordId::Bool:
                case KeywordId::Char:
                case KeywordId::Char8T:
                case KeywordId::Char16T:
                case KeywordId::Char32T:
                case KeywordId::WCharT:
                case KeywordId::Short:
                case KeywordId::Int:
                case KeywordId::Long:
                case KeywordId::Int128:
                    ok = true; break;
                default:
                    ok = semantics::is_floating_type_keyword(t->keyword_id);
                    break;
            }
        }
        return make_bool_lit(ok, call);
    }
    if (name == "__is_member_pointer") {
        const Node* t = strip_cv(args.children[0].get());
        bool ok = t && t->kind == NodeKind::MemberPointerType;
        return make_bool_lit(ok, call);
    }
    // [meta.unary.cat] splits member pointers by what they point AT, so
    // the function-vs-object verdict must inspect the POINTEE, i.e.
    // `MemberPointerType`'s child 0 (child 1 is the owning class) — see
    // ast.h's `MemberPointerType` note. Testing `__is_function` on the
    // member-pointer type itself is always false and was #356.
    // `int (*S::*)()` (member pointer to pointer-to-function) stays an
    // OBJECT pointer because its pointee is a `PointerType`, not a
    // `FunctionType`.
    const auto member_pointee = [&strip_cv](const Node* arg) -> const Node* {
        const Node* t = strip_cv(arg);
        if (!t || t->kind != NodeKind::MemberPointerType
            || t->children.empty()) {
            return nullptr;
        }
        return strip_cv(t->children[0].get());
    };
    if (name == "__is_member_function_pointer") {
        const Node* pointee = member_pointee(args.children[0].get());
        bool ok = pointee && pointee->kind == NodeKind::FunctionType;
        return make_bool_lit(ok, call);
    }
    if (name == "__is_member_object_pointer") {
        const Node* pointee = member_pointee(args.children[0].get());
        bool ok = pointee && pointee->kind != NodeKind::FunctionType;
        return make_bool_lit(ok, call);
    }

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
    // `__enum_values_fit(E, T)` — can the integral type T represent every
    // value of the enumeration E ([dcl.enum]/8: the underlying type's
    // values when it is fixed, else the range of the smallest bit-field
    // holding every enumerator)? [dcl.init.list]/7.4's question for an
    // enumeration source, which std/variant's FUN(T_i) asks (#1978); one
    // predicate, so std/ never re-derives the range. cv and aliases are
    // peeled on both operands. An operand that is provably not an
    // enumeration / not an integral type is diagnosed; one that does not
    // answer YET (an enumeration still being defined, an unpinned name)
    // stays a call, loud at lowering, never a guessed constant.
    if (name == "__enum_values_fit") {
        const auto reject = [&](const std::string& msg) -> NodePtr {
            if (!diagnostics) return nullptr;
            DiagnosticLocation loc;
            loc.line = static_cast<std::uint32_t>(call.start_loc.line);
            loc.column = static_cast<std::uint32_t>(call.start_loc.column);
            diagnostics->error(loc, msg);
            return make_bool_lit(false, call);
        };
        if (args.children.size() != 2 || !args.children[0]
            || !args.children[1]) {
            return reject("'__enum_values_fit' takes two type operands: "
                          "an enumeration and an integral type");
        }
        // A shape that names no class / enum at all, or a name already
        // pinned to something other than an enumeration: provably wrong.
        const auto provably_not_named_type = [](const Node* t) {
            if (!t) return false;
            switch (t->kind) {
                case NodeKind::BuiltinType:
                case NodeKind::PointerType:
                case NodeKind::MemberPointerType:
                case NodeKind::ReferenceType:
                case NodeKind::ArrayType:
                case NodeKind::FunctionType:
                    return true;
                default:
                    return false;
            }
        };
        const Node* e = strip_cv(args.children[0].get());
        const Node* t = strip_cv(args.children[1].get());
        const ClassFlavour ecf = e ? classify(*e, st, scope) : ClassFlavour{};
        if (ecf.kind != ClassFlavour::Enum) {
            if (provably_not_named_type(e)
                || ecf.kind == ClassFlavour::ClassOrStruct
                || ecf.kind == ClassFlavour::Union) {
                return reject("the first operand of '__enum_values_fit' is "
                              "not an enumeration type");
            }
            return nullptr;
        }
        const std::optional<target::IntKind> to =
            t ? resolved_int_kind(*t, st, scope) : std::nullopt;
        if (!to) {
            const ClassFlavour tcf = t ? classify(*t, st, scope) : ClassFlavour{};
            if (provably_not_named_type(t) || tcf.kind != ClassFlavour::None) {
                return reject("the second operand of '__enum_values_fit' is "
                              "not an integral type");
            }
            return nullptr;
        }
        if (!ecf.decl || !ecf.decl->ast_node) return nullptr;
        EnumValuesRefusal why = EnumValuesRefusal::None;
        const std::optional<bool> fits =
            enum_values_fit_resolved(*ecf.decl, *to, st, &why);
        if (!fits) {
            // No answer. On the pipeline's last fold that is final, and
            // the diagnostic names the reason the values did not fold —
            // never "incomplete" for a complete enumeration.
            if (!t_final_fold) return nullptr;
            const Node& ed = *ecf.decl->ast_node;
            const bool inside_own_list =
                ed.start_loc.line != 0
                && (call.start_loc.line > ed.start_loc.line
                    || (call.start_loc.line == ed.start_loc.line
                        && call.start_loc.column >= ed.start_loc.column))
                && (call.start_loc.line < ed.end_loc.line
                    || (call.start_loc.line == ed.end_loc.line
                        && call.start_loc.column <= ed.end_loc.column));
            switch (why) {
                case EnumValuesRefusal::NoIntegralType:
                    return reject("'__enum_values_fit': no integral type can "
                                  "represent all the enumerator values of the "
                                  "enumeration ([dcl.enum]/7)");
                case EnumValuesRefusal::ValuesUnknown:
                    if (inside_own_list) {
                        // An enumeration is incomplete inside its own
                        // enumerator list ([dcl.enum]/6).
                        return reject("'__enum_values_fit' of an incomplete "
                                      "enumeration type");
                    }
                    return reject("'__enum_values_fit': the enumerator values "
                                  "of the enumeration do not fold");
                case EnumValuesRefusal::BaseUnresolved:
                    return reject("'__enum_values_fit': the underlying type of "
                                  "the enumeration does not resolve to an "
                                  "integral type");
                default:
                    return nullptr;
            }
        }
        return make_bool_lit(*fits, call);
    }
    // `__variant_fun_index(T, T_0, ..., T_n-1)` — the index of the
    // alternative std::variant's converting constructor / assignment
    // holds for a forwarding-reference argument deduced as T
    // ([variant.ctor]/14, [variant.assign]/11: overload resolution over
    // the imaginary FUN(T_i), a narrowing T_i not considered), or n when
    // FUN(std::forward<T>(t)) is ill-formed — no FUN is viable, or the
    // best one is ambiguous. One fold per (T, variant) instead of an
    // overload set instantiated as classes, and the "ill-formed" answer
    // is a plain value a constraint can test. Stays a call while a fact
    // it needs does not fold (overload_initialization.cpp `variant_fun_select`).
    if (name == "__variant_fun_index") {
        if (args.children.empty() || !args.children[0]) {
            if (!diagnostics) return nullptr;
            DiagnosticLocation loc;
            loc.line = static_cast<std::uint32_t>(call.start_loc.line);
            loc.column = static_cast<std::uint32_t>(call.start_loc.column);
            diagnostics->error(loc, "'__variant_fun_index' takes a source "
                                    "type and the alternative types");
            return nullptr;
        }
        std::vector<const Node*> alternatives;
        for (std::size_t k = 1; k < args.children.size(); ++k) {
            if (!args.children[k]) return nullptr;
            alternatives.push_back(args.children[k].get());
        }
        const VariantFunSelection sel = variant_fun_select(
            *args.children[0], alternatives, st, scope);
        if (sel.kind == VariantFunSelection::Kind::Undecided) return nullptr;
        const std::size_t index = sel.kind == VariantFunSelection::Kind::Selected
            ? sel.index : alternatives.size();
        NodePtr lit = make_int_lit(static_cast<std::int64_t>(index), call);
        semantics::stamp_int_literal_kind(*lit, st.target_info().size_type);
        return lit;
    }
    if (name == "__is_final") {
        return made_class_answers(classify_made_arg0().is_final);
    }
    if (name == "__is_polymorphic") {
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        if (cf.kind != ClassFlavour::ClassOrStruct
            && cf.kind != ClassFlavour::Union) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(false, call);
        // Polymorphic if the class OR any base declares a virtual member.
        return made_class_answers(any_in_hierarchy(cf.decl, has_virtual_member, st, &awaits_class));
    }
    if (name == "__is_abstract") {
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(false, call);
        // Abstract if a pure-virtual (own or inherited-and-unoverridden)
        // remains.
        return made_class_answers(hierarchy_is_abstract(cf.decl, st, &awaits_class));
    }
    if (name == "__is_empty") {
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(true, call);
        // The ABI engine owns potentially-overlapping empty members,
        // zero-width bit-fields and empty bases, just as for layout.
        if (const auto empty = ast_record_is_empty(*args.children[0], st, scope))
            return make_bool_lit(*empty, call);
        // A template pattern cannot answer for a concrete specialization's
        // member types. Keep the call for the post-instantiation fold.
        if (cf.decl && cf.decl->is_template) return nullptr;
        // Empty: no non-static data members and no virtual functions in
        // the class or any (non-empty) base ([meta.unary.prop]).
        return made_class_answers(!any_in_hierarchy(cf.decl, body_makes_nonempty, st, &awaits_class));
    }
    if (name == "__is_aggregate") {
        // [dcl.init.aggr]/1 — an array is an aggregate whatever its
        // element type is (`is_aggregate<NotAnAggregate[3]>` is still
        // true). `classify` reports every array as `None`, so this arm
        // has to run before the class analysis or arrays answer a
        // wrong `false`.
        const Node* arr = strip_cv(args.children[0].get());
        if (arr && (arr->kind == NodeKind::ArrayType
                     || subscript_array_element(arr) != nullptr)) {
            return make_bool_lit(true, call);
        }
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        // A UNION is an aggregate on the same terms as a class
        // ([dcl.init.aggr]/1 says "an array or a class", and
        // [class.union] makes a union a class). It cannot have bases,
        // so only the body legs apply. Answering `false` here made the
        // well-formed `union U { int a; float b; };` a non-aggregate
        // (#911).
        if (cf.kind != ClassFlavour::ClassOrStruct
            && cf.kind != ClassFlavour::Union) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(true, call);
        // [dcl.init.aggr]/1, all four legs — delegated to the ONE
        // predicate in semantics/aggregate.cpp (#882 step 1), which
        // the lowerer's `ir::Class` stamp shares. The leg-by-leg
        // rationale (direct-only vs hierarchy, the `= default`
        // non-tolerance) lives there.
        if (is_closure_class_decl(*cf.decl->ast_node)) return make_bool_lit(false, call);   // [expr.prim.lambda.closure]/1
        const AggregateVerdict verdict = classify_aggregate(cf.decl);
        const bool own = verdict == AggregateVerdict::Aggregate || verdict == AggregateVerdict::InheritedVirtualFn;
        return made_class_answers(own && !any_in_hierarchy(cf.decl, has_virtual_member, st, &awaits_class));
    }
    if (name == "__is_standard_layout") {
        // [class.prop]/3 — an INDEPENDENT property from triviality, so
        // this no longer shares the `body_blocks_trivial` arm below
        // (#403). A user-provided ctor/dtor leaves the layout alone,
        // while mixed member access, a data-carrying base, a reference
        // member or a non-standard-layout member break it.
        const Node* t = strip_cv(args.children[0].get());
        // A reference is neither a scalar nor a class type, so
        // `is_standard_layout<int&>` is false — but note the shared
        // `strip_cv` peels aliases, not references, so this sees the
        // ReferenceType node.
        if (t && t->kind == NodeKind::ReferenceType) {
            return make_bool_lit(false, call);
        }
        // An array is standard-layout exactly when its element type is.
        // In argument position `T[3]` parses as a SubscriptExpr, so both
        // spellings are peeled here (compare `__is_aggregate` above).
        const Node* elem = nullptr;
        if (t && t->kind == NodeKind::ArrayType && !t->children.empty()) {
            elem = t->children[0].get();
        } else if (t) {
            elem = subscript_array_element(t);
        }
        if (elem) {
            return made_class_answers(type_is_standard_layout(*elem, st, scope, 0, &awaits_class));
        }
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        if (cf.kind != ClassFlavour::ClassOrStruct
            && cf.kind != ClassFlavour::Union) {
            // Scalars, enums, pointers and arrays of them are all
            // standard-layout; an unresolved name lands here too and
            // keeps the trait's permissive one-sidedness.
            return make_bool_lit(true, call);
        }
        return made_class_answers(class_is_standard_layout(cf.decl, st, 0, &awaits_class));
    }
    if (name == "__is_trivially_copyable") {
        const Node* t = strip_cv(args.children[0].get());
        if (!t) return nullptr;
        while (const Node* element = subscript_array_element(t)) t = element;
        const auto answer = type_trivially_copyable(*t, st, scope);
        return answer ? make_bool_lit(*answer, call) : nullptr;
    }
    if (name == "__is_trivial"
        || name == "__is_trivially_destructible") {
        // v1 conservative: trivially-X holds for classes without
        // user-declared ctors / dtors. Built-in types are trivially
        // X by definition, so we report true for them too.
        // [basic.types.general]/9: an array is trivially-X when its element is.
        const NodePtr whole = denoted_type(*args.children[0]);
        const Node* element = whole ? strip_cv(whole.get()) : nullptr;
        bool is_array = false;
        while (element) {
            const Node* inner = element->kind == NodeKind::ArrayType && !element->children.empty()
                ? element->children[0].get() : subscript_array_element(element);
            if (!inner) break;
            is_array = true;
            element = strip_cv(peel_type_alias(inner));
        }
        if (is_array && element) {
            const NodePtr of_element = deep_copy(call);
            of_element->children[1]->children[0] = deep_copy(*element);
            return try_fold_intrinsic_call(*of_element, st, file_name, enclosing_function_name,
                                           registry, diagnostics, enclosing_class, local_aliases,
                                           enclosing_scope);
        }
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        if (cf.kind == ClassFlavour::None
            || cf.kind == ClassFlavour::Enum) {
            // Builtin / pointer / reference / array: all are trivially-X
            // for the purposes most type-traits care about. Enums are
            // scalar types too, but `classify` tags them `Enum` rather
            // than `None`, so they need their own arm here or they fall
            // into the false branch below (#456).
            if (name == "__is_trivial" && cf.kind == ClassFlavour::None) {
                const NodePtr type = denoted_type(*args.children[0]);
                const Node* t = type ? ast_helpers::peel_cv(type.get()) : nullptr;
                if (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::FunctionType
                          || (t->kind == NodeKind::BuiltinType
                              && t->keyword_id == KeywordId::Void)))
                    return make_bool_lit(false, call);
            }
            return make_bool_lit(true, call);
        }
        if (cf.kind != ClassFlavour::ClassOrStruct
            && cf.kind != ClassFlavour::Union) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(true, call);
        // #2910 — a class whose own body declares a CONSTRAINED destructor
        // has several prospective destructors ([class.dtor]/4), and the
        // SELECTED one decides triviality ([class.dtor]/8); the scan below
        // reads every user-provided destructor as non-trivial, the
        // unselected `~X() { … }` beside `~X() requires C<T> = default;`
        // included. The special-member model makes the selection.
        // #3006 — and for EVERY class: /8 also asks every direct base's and
        // class-type member's selected destructor, which the scan never
        // did (it reads base BODIES only: a member's `~U() {}` read
        // trivial, a base's selected `~P() requires … = default` not), and
        // a virtual member function other than the destructor does not
        // make it non-trivial. `copyability_state` selects each
        // subobject's destructor and folds its triviality in (a virtual
        // destructor is not trivial, /8.1); a deleted one is not
        // eligible. A class it cannot see keeps the scan's answer.
        if (name == "__is_trivially_destructible") {
            // The INSTANCE the argument names, as `type_trivially_copyable`
            // reads it: the primary's clause is still dependent.
            const Node* t = strip_cv(args.children[0].get());
            const Declaration* cls = t ? class_decl_for_type(*t, st, scope,
                                                             st.instance_registry())
                                       : nullptr;
            const bool constrained = declares_constrained_destructor(*cf.class_body);
            // A specialisation not instantiated yet answers through its
            // primary: wait, so the request is still in the tree to make
            // the instance (`Box<P<char>>` named only here).
            if ((!cls || cls->is_dependent || cls->is_template) && !t_final_fold
                && t && names_template_specialization(*t)) {
                return nullptr;
            }
            if (cls && !cls->is_dependent && !cls->is_template) {
                const auto state = copyability_state(cls, st, 0);
                // A subobject not instantiated yet leaves the state
                // pending or unknown: wait for a later fold, as
                // `type_trivially_copyable` does; the pipeline's last one
                // answers a pending state, and an unknown one by the scan.
                if ((!state.known || state.pending) && !t_final_fold) return nullptr;
                if (state.known) {
                    const auto& dtor =
                        state.operations[static_cast<std::size_t>(CopyOperation::Dtor)].front();
                    // (The model does not read what a member of a union deletes.)
                    return make_bool_lit(dtor.eligible && dtor.trivial
                        && type_nothrow_destructible(*t, st, scope, 0, false, /*nothrow=*/false) != false, call);
                }
            }
            if (constrained) return nullptr;
        }
        // [class.prop]/2: trivially copyable, and every eligible default constructor
        // trivial, those of the members included.
        if (name == "__is_trivial") {
            const Node* t = strip_cv(args.children[0].get());
            while (const Node* element = t ? subscript_array_element(t) : nullptr) t = element;
            const std::optional<bool> copyable =
                t ? type_trivially_copyable(*t, st, scope) : std::nullopt;
            if (!copyable && !t_final_fold) return nullptr;
            if (copyable) {
                if (!*copyable) return make_bool_lit(false, call);
                const std::optional<bool> constructor = default_ctor_trivial(*t, st, scope);
                if (!constructor && !t_final_fold) return nullptr;
                if (constructor) return make_bool_lit(*constructor, call);
            }
        }
        // Trivially-X is broken by a user ctor/dtor OR a virtual member
        // (vptr) anywhere in the class or its bases. A union is scanned
        // by the same rule — it has no bases, and a union without user-
        // declared ctors/dtors is trivial.
        return make_bool_lit(
            !any_in_hierarchy(cf.decl, body_blocks_trivial, st, nullptr), call);
    }
    if (name == "__is_nothrow_destructible" || name == "__is_destructible") {
        // #2892 — see `type_nothrow_destructible`; #3012 — and
        // `__is_destructible`, the same walk without the noexcept part.
        const bool nothrow = name == "__is_nothrow_destructible";
        if (args.children.empty() || !args.children[0]) {
            return make_bool_lit(false, call);
        }
        const NodePtr target = denoted_type(*args.children[0]);
        if (!target) return nullptr;
        // `T[N]` spelled directly in the argument parses as a subscript.
        if (const Node* element = subscript_array_element(target.get())) {
            const auto answer = type_nothrow_destructible(*element, st, scope, 0, false,
                                                          nothrow);
            return answer ? make_bool_lit(*answer, call) : nullptr;
        }
        const auto answer = type_nothrow_destructible(*target, st, scope, 0, false,
                                                      nothrow);
        return answer ? make_bool_lit(*answer, call) : nullptr;
    }
    if (name == "__has_virtual_destructor") {
        ClassFlavour cf = classify_made_arg0();
        if (awaits_class && !t_final_fold) return nullptr;
        if (cf.kind != ClassFlavour::ClassOrStruct) {
            return make_bool_lit(false, call);
        }
        if (!cf.class_body) return make_bool_lit(false, call);
        // #579 — a HIERARCHY property: once a base declares `virtual
        // ~B()`, every derived class's destructor is virtual too,
        // whether it is user-declared or implicit ([class.dtor]/12).
        // Scanning only the own body answered `false` for
        // `struct VD1 : VD {}` and was self-inconsistent with
        // `body_blocks_trivial`, which reaches the same predicate
        // through `any_in_hierarchy`.
        return made_class_answers(any_in_hierarchy(cf.decl, has_virtual_destructor, st, &awaits_class));
    }
    if (name == "__is_base_of" && args.children.size() >= 2) {
        // [meta.rel] `__is_base_of(B, D)` — true iff B and D are
        // non-union class types and B is the same as D or B is a
        // base of D (access-agnostic). cpplet doesn't model access
        // specifiers, so we mirror the standard's class-vs-union
        // gate but skip the access filter.
        const Node* b = unwrap_type(args.children[0].get());
        const Node* d = unwrap_type(args.children[1].get());
        if (!b || !d) return make_bool_lit(false, call);
        // A template-id names its instance, which may not exist yet.
        bool awaits = false;
        const auto class_named = [&](const Node& t) -> const Declaration* {
            const Declaration* c = resolve_type_name(t, st, nullptr);
            const bool alias = c && c->ast_node
                && ast_helpers::alias_target_of(*c->ast_node);
            if (!alias && (t.kind != NodeKind::TemplateId || (c && !c->is_template))) return c;
            const Scope* const from = enclosing_scope ? enclosing_scope : &st.root();
            // `remove_cv_t<std::nullptr_t>` names no class, and none is made for it.
            const Node* meant = alias ? peel_type_alias_chain(&t, st, from, st.instance_registry()) : nullptr;
            if (meant && meant->kind == NodeKind::DecltypeExpr) meant = type_behind_alias_template(*meant, st);
            if (meant && (meant->kind == NodeKind::BuiltinType || meant->kind == NodeKind::PointerType)) return nullptr;
            const Declaration* inst = class_instance_for_type(t, st, from, st.instance_registry());
            if (!inst || inst->is_template) awaits = true;
            return inst;
        };
        const Declaration* bd = class_named(*b);
        const bool base_awaits = awaits;
        const Declaration* dd = class_named(*d);
        // Before the instance exists its bases are still known when no
        // argument decides them: every version of the template has none, or
        // the only one names them without its parameters.
        if (awaits && !base_awaits && !dd) {
            const Declaration* primary = template_named(*d);
            const auto settled = primary ? bases_whatever_the_arguments(*primary, st)
                                         : UnboundBases::Unknown;
            const bool other_template = b->kind != NodeKind::TemplateId
                || (template_named(*b) && template_named(*b) != primary);
            if (settled == UnboundBases::None && other_template)
                return make_bool_lit(false, call);
            if (settled == UnboundBases::Fixed && other_template) {
                dd = primary;
                awaits = false;
            }
        }
        if (awaits && !t_final_fold) return nullptr;
        if (!bd || !dd) return make_bool_lit(false, call);
        auto is_non_union_class = [](const Declaration* x) {
            if (!x || x->kind != DeclKind::Type || !x->ast_node) return false;
            const Node& an = *x->ast_node;
            if (an.kind != NodeKind::ClassDecl) return false;
            return an.keyword_id != KeywordId::Union;
        };
        if (!is_non_union_class(bd) || !is_non_union_class(dd)) {
            return make_bool_lit(false, call);
        }
        if (bd == dd) return make_bool_lit(true, call);
        if (is_derived_from(dd, bd)) return make_bool_lit(true, call);
        // #2921 / #1960 — `Declaration::bases` records a base written as
        // a template-id as its PRIMARY (CB-211) and one written through
        // a member alias of a specialisation (`Tr<int>::B`) as a null
        // slot, so the walk above cannot reach `B<int>` / `NC`. Walk the
        // CONCRETE base graph too — `concrete_member_bases`, the mapping
        // member lookup and the special-member analysis read (#2902). A
        // null slot spelled through a specialisation not materialised
        // yet, and a primary that stands for an instance, make a "no"
        // wait for a later fold.
        std::vector<const Declaration*> stack{dd};
        std::vector<const Declaration*> seen;
        while (!stack.empty()) {
            const Declaration* cur = stack.back();
            stack.pop_back();
            if (!cur || std::find(seen.begin(), seen.end(), cur) != seen.end()
                || seen.size() > 256) {
                continue;
            }
            seen.push_back(cur);
            for (const Declaration* b : bases_made(*cur, st, &awaits)) {
                if (b == bd) return make_bool_lit(true, call);
                if (b && b != cur) stack.push_back(b);
            }
        }
        if (awaits && !t_final_fold) return nullptr;
        return make_bool_lit(false, call);
    }
    // Constructibility / assignability ([meta.unary.prop]) use the
    // SFINAE-style probe in overload_conversions.cpp: walk the candidate ctor /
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
        if (args.children.empty() || !args.children[0]) {
            return make_bool_lit(false, call);
        }
        // #2521 — the probe reads the types the arguments denote.
        const NodePtr target = denoted_type(*args.children[0]);
        std::vector<NodePtr> owned_args;
        std::vector<const Node*> ctor_args;
        for (std::size_t k = 1; k < args.children.size(); ++k) {
            if (!args.children[k]) continue;
            owned_args.push_back(denoted_type(*args.children[k]));
            ctor_args.push_back(owned_args.back().get());
        }
        // C2 (wave 8) — a reference target bound to a REFERENCE-RELATED
        // operand is decided by [dcl.init.ref]/5 alone, and such a
        // binding is direct: it calls no function, so it is trivial
        // and never throws ([meta.unary.prop]: `is_trivially_` /
        // `is_nothrow_constructible` ask only whether the definition
        // calls a non-trivial / potentially-throwing operation). The
        // probe below reads `T&` as `T`, so `const S&` from `S&` asked
        // whether S's COPY constructor is noexcept. Every other shape
        // (an unrelated operand, bound through a conversion or a
        // temporary) keeps the probe's answer.
        if (ctor_args.size() == 1) {
            if (const auto bound = reference_binds_related(*target,
                    *ctor_args[0], st, enclosing_scope, registry)) {
                return make_bool_lit(*bound, call);
            }
        }
        // `int[2](1, 2)`: an array is an aggregate, so each argument copy-initializes
        // one element and the others are initialized from `{}` ([dcl.init.general]/16.5).
        // No array initializes another, and `T[]` is no complete object type.
        const Node* array = peel_type_alias_global(target.get());
        while (array && array->kind == NodeKind::QualifiedType && !array->children.empty())
            array = peel_type_alias_global(array->children[0].get());
        if (array && array->kind == NodeKind::ArrayType
            && !array->children.empty() && array->children[0]) {
            const Node* bound = array->children.size() > 1 ? array->children[1].get() : nullptr;
            if (!bound) return make_bool_lit(false, call);
            if (bound->kind != NodeKind::IntegerLit) return nullptr;
            const std::size_t length = static_cast<std::size_t>(bound->int_value);
            if (ctor_args.size() > length) return make_bool_lit(false, call);
            const Node& element = *array->children[0];
            const auto holds = [&](std::string_view trait, const Node& a,
                                   const Node* b) -> std::optional<bool> {
                Node probe;
                probe.kind = NodeKind::CallExpr;
                probe.start_loc = call.start_loc;
                probe.end_loc = call.end_loc;
                auto head = std::make_unique<Node>();
                head->kind = NodeKind::NameRef;
                head->text = trait;
                auto list = std::make_unique<Node>();
                list->kind = NodeKind::ArgList;
                list->children.push_back(deep_copy(a));
                if (b) list->children.push_back(deep_copy(*b));
                probe.children.push_back(std::move(head));
                probe.children.push_back(std::move(list));
                const NodePtr v = try_fold_intrinsic_call(
                    probe, st, file_name, enclosing_function_name, registry,
                    diagnostics, enclosing_class, local_aliases, enclosing_scope);
                if (!v || v->kind != NodeKind::BoolLit) return std::nullopt;
                return v->keyword_id == KeywordId::True;
            };
            if (ctor_args.empty()) {
                const auto each = holds(name, element, nullptr);
                return each ? make_bool_lit(*each, call) : nullptr;
            }
            bool known = true;
            for (const Node* a : ctor_args) {
                const auto converts = holds(nothrow ? "__is_nothrow_convertible"
                                                    : "__is_convertible_to", *a, &element);
                const auto trivially = trivial && converts.value_or(true)
                    ? holds("__is_trivially_constructible", element, a) : converts;
                if (converts == false || trivially == false) return make_bool_lit(false, call);
                known = known && converts && trivially;
            }
            if (ctor_args.size() < length) {
                const auto rest = holds("__is_constructible", element, nullptr);
                if (rest == false) return make_bool_lit(false, call);
                known = known && rest;
            }
            return known ? make_bool_lit(true, call) : nullptr;
        }
        bool undecided = false;
        const bool value = can_construct_type(*target, ctor_args, st,
            enclosing_scope, trivial, nothrow, false, &undecided);
        if (!undecided && value && trivial) {
            // The object is destroyed as well ([meta.unary.prop]/9, LWG 2116).
            const std::optional<bool> destructor = dtor_trivial(*target, st, enclosing_scope);
            const std::optional<bool> constructor = ctor_args.empty()
                ? default_ctor_trivial(*target, st, enclosing_scope) : std::optional<bool>(true);
            if (constructor == false || destructor == false) return make_bool_lit(false, call);
            if ((!constructor || !destructor) && !t_final_fold && class_of_elements(*target, st, enclosing_scope))
                return nullptr;
        }
        if (!undecided && value && ctor_args.empty()) {
            bool waits = false;
            // `const int()` is value-initialized ([meta.unary.prop]/9): only a `const` object with no initializer needs
            // a constructor that is user-provided.
            const Node* value_type = peel_type_alias_global(target.get());
            while (value_type && value_type->kind == NodeKind::QualifiedType && !value_type->children.empty())
                value_type = peel_type_alias_global(value_type->children[0].get());
            if (type_lacks_default_init(value_type ? *value_type : *target, st, enclosing_scope, 0, false, false, nullptr, &waits))
                return make_bool_lit(false, call);
            if (waits && !t_final_fold) return nullptr;
        }
        // No object of an abstract class type exists ([class.abstract]/3).
        if (!undecided && value && target->kind != NodeKind::ReferenceType) {
            const ClassFlavour made = classify_made(*target, st, const_cast<Scope*>(enclosing_scope), &awaits_class);
            const bool abstract = made.kind == ClassFlavour::ClassOrStruct && made.class_body
                && hierarchy_is_abstract(made.decl, st, &awaits_class);
            if (awaits_class && !t_final_fold) return nullptr;
            if (abstract) return make_bool_lit(false, call);
        }
        // The variable `T t(args...);` is destroyed too ([meta.unary.prop]/9).
        if (!undecided && value) {
            const std::optional<bool> destroys =
                type_nothrow_destructible(*target, st, enclosing_scope, 0, false, nothrow);
            if (destroys == false) return make_bool_lit(false, call);
            if (!destroys && nothrow && !t_final_fold) return nullptr;
        }
        return undecided ? nullptr : make_bool_lit(value, call);
    }
    // #2872 / #780 — [meta.rel]: whether INVOKE(declval<Fn>(),
    // declval<Args>()...) ([func.require]/1) is well-formed, and (the
    // nothrow form) known not to throw. GCC spells the two traits as
    // these builtins; the answer is made of the parts the language rules
    // name: which function the call reaches (a pointer / reference to
    // function's type, `pick_call_operator_of_type` for an object, the
    // member pointer's class against the first argument) and whether
    // each argument copy-initialises its parameter, which is
    // `__is_convertible_to` / `__is_nothrow_convertible` of the two.
    //
    // `__is_invocable_r(R, Fn, Args...)` and its nothrow form ask
    // INVOKE<R> ([func.require]/2): the same, and the result converts to
    // `R`. They are cpplet's own: std::function's constructor asks the
    // question for every callable, and the library spelling of it
    // (`invoke_result` over the forms) instantiates seven templates each
    // time. "Known not to throw" is proved or denied, never assumed.
    if (name == "__is_invocable" || name == "__is_nothrow_invocable"
        || name == "__is_invocable_r" || name == "__is_nothrow_invocable_r") {
        const bool nothrow = name == "__is_nothrow_invocable"
            || name == "__is_nothrow_invocable_r";
        const bool converts = name == "__is_invocable_r"
            || name == "__is_nothrow_invocable_r";
        if (args.children.empty() || !args.children[0]) return nullptr;
        std::vector<NodePtr> types;
        for (const auto& a : args.children) {
            if (!a) continue;
            types.push_back(denoted_type(*a));
            reduce_inferred_alias_ids(types.back(), st);
            if (!types.back()) return nullptr;
        }
        NodePtr wanted;   // `R`
        if (converts) {
            wanted = std::move(types.front());
            types.erase(types.begin());
            if (types.empty()) return nullptr;
        }
        // The type of the INVOKE expression, set where a form answers Yes;
        // null when it is not known.
        NodePtr result;
        auto ask = [&](const char* trait, const Node& from,
                       const Node* to) -> std::optional<bool> {
            Node probe;
            probe.kind = NodeKind::CallExpr;
            probe.start_loc = call.start_loc;
            probe.end_loc = call.end_loc;
            auto head = std::make_unique<Node>();
            head->kind = NodeKind::NameRef;
            head->text = trait;
            auto list = std::make_unique<Node>();
            list->kind = NodeKind::ArgList;
            list->children.push_back(deep_copy(from));
            if (to) list->children.push_back(deep_copy(*to));
            probe.children.push_back(std::move(head));
            probe.children.push_back(std::move(list));
            const NodePtr v = try_fold_intrinsic_call(
                probe, st, file_name, enclosing_function_name, registry,
                diagnostics, enclosing_class, local_aliases, enclosing_scope);
            if (!v || v->kind != NodeKind::BoolLit) return std::nullopt;
            return v->keyword_id == KeywordId::True;
        };
        auto core_of = [&](const Node* t) -> const Node* {
            t = peel_type_alias_global(t);
            while (t && (t->kind == NodeKind::ReferenceType
                         || t->kind == NodeKind::QualifiedType)
                   && !t->children.empty() && t->children[0]) {
                t = peel_type_alias_global(t->children[0].get());
            }
            return t;
        };
        auto is_reference = [&](const Node& t) {
            const Node* p = peel_type_alias_global(&t);
            return p && p->kind == NodeKind::ReferenceType;
        };
        // Does destroying an object of type `t` count against "known not
        // to throw"? A temporary or a parameter of a class type runs its
        // destructor in the same full-expression ([expr.unary.noexcept],
        // [except.spec]/6).
        // The class is asked under the name it was written with: a peeled
        // alias target (`basic_string<char>` for std::string) is not the
        // completed template-id the instance is filed under. A question
        // without an answer yet makes a "no" wait for a later fold.
        bool waits = false;
        auto destroys_quietly = [&](const Node& t) -> bool {
            const Node* object = &t;
            for (const Node* p = peel_type_alias_global(object);
                 p && (p->kind == NodeKind::ReferenceType
                       || p->kind == NodeKind::QualifiedType)
                 && !p->children.empty() && p->children[0];
                 p = peel_type_alias_global(object)) {
                object = p->children[0].get();
            }
            const auto quiet = ask("__is_nothrow_destructible", *object, nullptr);
            if (!quiet && !t_final_fold) waits = true;
            return quiet.value_or(false);
        };
        // An argument of type `from` initialises a parameter declared
        // `to`: [dcl.fct]/5 adjusts an array or function parameter to a
        // pointer first.
        auto passes = [&](const Node& from, const Node& to) -> Invocable {
            NodePtr adjusted;
            const Node* param = &to;
            const Node* bare = peel_type_alias_global(&to);
            if (bare && (bare->kind == NodeKind::ArrayType
                         || bare->kind == NodeKind::FunctionType)
                && !bare->children.empty() && bare->children[0]) {
                adjusted = std::make_unique<Node>();
                adjusted->kind = NodeKind::PointerType;
                adjusted->children.push_back(
                    deep_copy(bare->kind == NodeKind::ArrayType
                                  ? *bare->children[0] : *bare));
                param = adjusted.get();
            }
            const auto v = ask(nothrow ? "__is_nothrow_convertible"
                                       : "__is_convertible_to",
                               from, param);
            if (!v) return Invocable::Undecided;
            if (!*v) return Invocable::No;
            // The parameter object, or the temporary a reference parameter
            // binds to, is destroyed. The argument is an xvalue unless it
            // is declared `T&`.
            if (nothrow && !destroys_quietly(*param)) {
                if (!is_reference(*param)) return Invocable::No;
                const NodePtr glvalue = std::move(
                    declval_expression(from)->children[0]);
                if (ask("__reference_converts_from_temporary", *param, glvalue.get())
                        .value_or(true)) {
                    return Invocable::No;
                }
            }
            return Invocable::Yes;
        };
        auto passes_ellipsis_quietly = [&](const Node& from) {
            const Node* core = core_of(&from);
            return core && classify(*core, st, scope).kind != ClassFlavour::ClassOrStruct
                && classify(*core, st, scope).kind != ClassFlavour::Union;
        };
        // A call through function type `fn` with the arguments
        // `types[first..]`.
        auto calls = [&](const Node& fn, std::size_t first) -> Invocable {
            if (nothrow && !fn.is_noexcept) return Invocable::No;
            std::vector<const Node*> params;
            bool ellipsis = false;
            if (fn.children.size() >= 2 && fn.children[1]
                && fn.children[1]->kind == NodeKind::ParamList) {
                for (const auto& p : fn.children[1]->children) {
                    if (!p) continue;
                    if (p->kind == NodeKind::VariadicEllipsis) ellipsis = true;
                    if (p->kind == NodeKind::ParamDecl && !p->children.empty()
                        && p->children[0]) {
                        params.push_back(p->children[0].get());
                    }
                }
            }
            // [dcl.fct]/4: a sole unnamed `void` parameter is none.
            if (params.size() == 1) {
                const Node* p = peel_type_alias_global(params[0]);
                if (p && p->kind == NodeKind::BuiltinType
                    && p->keyword_id == KeywordId::Void) {
                    params.clear();
                }
            }
            const std::size_t n = types.size() - first;
            if (n < params.size() || (n > params.size() && !ellipsis)) {
                return Invocable::No;
            }
            Invocable all = Invocable::Yes;
            for (std::size_t i = 0; i < params.size(); ++i) {
                const Invocable v = passes(*types[first + i], *params[i]);
                if (v == Invocable::No) return Invocable::No;
                if (v == Invocable::Undecided) all = v;
            }
            // [expr.call]/12: an argument of the ellipsis is copied.
            for (std::size_t i = params.size(); nothrow && i < n; ++i) {
                if (!passes_ellipsis_quietly(*types[first + i])) return Invocable::No;
            }
            if (!fn.children.empty() && fn.children[0]) {
                result = deep_copy(*fn.children[0]);
            }
            return all;
        };
        auto function_behind = [&](const Node* t) -> const Node* {
            t = peel_type_alias_global(t);
            for (int hops = 0; t && hops < 3; ++hops) {
                if (t->kind == NodeKind::FunctionType) return t;
                if ((t->kind != NodeKind::ReferenceType
                     && t->kind != NodeKind::PointerType
                     && t->kind != NodeKind::QualifiedType)
                    || t->children.empty()) {
                    return nullptr;
                }
                const bool pointer = t->kind == NodeKind::PointerType;
                t = peel_type_alias_global(t->children[0].get());
                if (pointer) {
                    return t && t->kind == NodeKind::FunctionType ? t : nullptr;
                }
            }
            return nullptr;
        };
        // [func.require]/1.1-1.6 — a pointer to member: `t1` is the
        // object, a reference_wrapper of it, or something `*` yields it
        // from.
        auto member = [&](const Node& pm) -> Invocable {
            if (types.size() < 2 || pm.children.size() != 2
                || !pm.children[0] || !pm.children[1]) {
                return Invocable::No;
            }
            const Node* what = peel_type_alias_global(pm.children[0].get());
            if (!what) return Invocable::Undecided;
            const bool function = what->kind == NodeKind::FunctionType;
            if (!function && types.size() != 2) return Invocable::No;
            const Node* t1 = core_of(types[1].get());
            if (!t1) return Invocable::Undecided;
            auto related = [&](const Node& t) -> std::optional<bool> {
                const auto same = ask("__is_same", *pm.children[1], &t);
                if (same && *same) return same;
                return ask("__is_base_of", *pm.children[1], &t);
            };
            // The type and value category of the object expression.
            NodePtr object;
            const auto direct = related(*t1);
            if (!direct) return Invocable::Undecided;
            const Node* wrapped = nullptr;
            if (t1->kind == NodeKind::TemplateId && t1->children.size() == 2
                && t1->children[0]) {
                const Node* head = t1->children[0].get();
                const Declaration* d = head->resolved_decl;
                if (head->kind == NodeKind::QualifiedName
                    && !head->children.empty() && head->children.back()) {
                    head = head->children.back().get();
                    if (!d) d = head->resolved_decl;
                }
                const Scope* ns = d ? d->owning_scope : nullptr;
                while (ns && ns->kind != ScopeKind::Namespace) ns = ns->parent;
                if (head->text == "reference_wrapper" && ns
                    && namespace_scope_name(*ns) == "std") {
                    const Node* targ = t1->children[1].get();
                    if (targ && targ->kind == NodeKind::TemplateArgList) {
                        targ = targ->children.empty()
                            ? nullptr : targ->children[0].get();
                    }
                    wrapped = targ;
                }
            }
            auto lvalue_of = [](const Node& t) {
                auto ref = std::make_unique<Node>();
                ref->kind = NodeKind::ReferenceType;
                ref->punct_id = PunctuatorId::Amp;
                ref->children.push_back(deep_copy(t));
                return ref;
            };
            if (*direct) {
                object = deep_copy(*types[1]);
            } else if (wrapped) {
                object = lvalue_of(*wrapped);
            } else if (t1->kind == NodeKind::PointerType
                       && !t1->children.empty() && t1->children[0]) {
                object = lvalue_of(*t1->children[0]);
            } else {
                if (t1->kind != NodeKind::NameRef
                    && t1->kind != NodeKind::QualifiedName
                    && t1->kind != NodeKind::TemplateId) {
                    return Invocable::No;
                }
                const CallOperatorPick star = pick_call_operator_of_type(
                    *types[1], {}, st, scope, "operator*");
                if (star.kind == CallOperatorPick::Undecided) return Invocable::Undecided;
                if (star.kind == CallOperatorPick::Winner && nothrow
                    && !star.nothrow) {
                    return star.nothrow_undecided ? Invocable::Undecided : Invocable::No;
                }
                Node deref;
                deref.kind = NodeKind::UnaryOp;
                deref.punct_id = PunctuatorId::Star;
                deref.children.push_back(declval_expression(*types[1]));
                object = infer_unevaluated_type(deref, st, scope);
                if (object) reduce_inferred_alias_ids(object, st);
                if (!object) return Invocable::No;
                if (nothrow && !is_reference(*object) && !destroys_quietly(*object)) {
                    return Invocable::No;
                }
            }
            const Node* ref = peel_type_alias_global(object.get());
            const bool lvalue = ref && ref->kind == NodeKind::ReferenceType
                && ref->punct_id == PunctuatorId::Amp;
            unsigned cv = 0;
            for (const Node* t = ref; t; ) {
                if (t->kind == NodeKind::QualifiedType) {
                    if (t->keyword_id == KeywordId::Const) cv |= 1u;
                    if (t->keyword_id == KeywordId::Volatile) cv |= 2u;
                } else if (t->kind != NodeKind::ReferenceType) {
                    break;
                }
                t = t->children.empty() ? nullptr
                    : peel_type_alias_global(t->children[0].get());
            }
            const Node* object_core = core_of(object.get());
            const Declaration* oc = object_core
                ? class_decl_for_type(*object_core, st, scope, st.instance_registry())
                : nullptr;
            const Declaration* mc = class_decl_for_type(
                *pm.children[1], st, scope, st.instance_registry());
            if (!object_core) return Invocable::Undecided;
            const auto base = related(*object_core);
            if (!base) return Invocable::Undecided;
            if (!*base) return Invocable::No;
            // [expr.mptr.oper]/3 — an accessible, unambiguous base.
            if (oc && mc && oc != mc && !derived_to_base_convertible(oc, mc)) {
                return Invocable::No;
            }
            if (!function) {
                // [expr.mptr.oper]/6: the member's type with the object's
                // cv, in the object's value category; a member of
                // reference type is an lvalue of its referent.
                if (what->kind == NodeKind::ReferenceType) {
                    result = deep_copy(*what);
                    result->punct_id = PunctuatorId::Amp;
                } else {
                    NodePtr member_type = deep_copy(*what);
                    for (const auto& [bit, key] :
                         {std::pair{2u, KeywordId::Volatile}, std::pair{1u, KeywordId::Const}}) {
                        if (!(cv & bit)) continue;
                        auto qualified = std::make_unique<Node>();
                        qualified->kind = NodeKind::QualifiedType;
                        qualified->keyword_id = key;
                        qualified->children.push_back(std::move(member_type));
                        member_type = std::move(qualified);
                    }
                    result = std::make_unique<Node>();
                    result->kind = NodeKind::ReferenceType;
                    result->punct_id = lvalue ? PunctuatorId::Amp
                                              : PunctuatorId::LogicalAnd;
                    result->children.push_back(std::move(member_type));
                }
                return Invocable::Yes;
            }
            // [expr.mptr.oper]/5-6, [dcl.fct]/6 — the object's cv and
            // category against the member function type's qualifiers.
            if ((cv & 1u) && what->keyword_id != KeywordId::Const) return Invocable::No;
            if ((cv & 2u) && !what->is_volatile_method) return Invocable::No;
            if (what->punct_id == PunctuatorId::LogicalAnd && lvalue) return Invocable::No;
            if (what->punct_id == PunctuatorId::Amp && !lvalue
                && (what->keyword_id != KeywordId::Const
                    || what->is_volatile_method)) {
                return Invocable::No;
            }
            return calls(*what, 2);
        };
        auto invoke = [&]() -> Invocable {
            if (const Node* fn = function_behind(types[0].get())) {
                // `declval<int(int) const>()` is ill-formed: no reference to
                // a function type with a qualifier ([dcl.fct]/6).
                if (fn->keyword_id == KeywordId::Const || fn->is_volatile_method
                    || fn->punct_id == PunctuatorId::Amp
                    || fn->punct_id == PunctuatorId::LogicalAnd) {
                    return Invocable::No;
                }
                return calls(*fn, 1);
            }
            const Node* object = core_of(types[0].get());
            if (!object) return Invocable::Undecided;
            if (object->kind == NodeKind::MemberPointerType) return member(*object);
            if (object->kind != NodeKind::NameRef
                && object->kind != NodeKind::QualifiedName
                && object->kind != NodeKind::TemplateId) {
                return Invocable::No;
            }
            const ClassFlavour cf = classify(*object, st, scope);
            if (cf.kind == ClassFlavour::Enum) return Invocable::No;
            std::vector<const Node*> given;
            for (std::size_t i = 1; i < types.size(); ++i) {
                given.push_back(types[i].get());
            }
            CallOperatorPick pick =
                pick_call_operator_of_type(*types[0], given, st, scope);
            if (pick.kind == CallOperatorPick::Undecided) return Invocable::Undecided;
            if (pick.kind == CallOperatorPick::None && !t_final_fold) {
                // The conversion functions and the constructors of a class
                // that is not made yet are not seen: "no" waits
                // (`reference_wrapper<int>` to `int&`, `int` to `optional<int>`).
                const auto made = [&](const Node* type) {
                    const Node* const core = core_of(type);
                    if (!core || tree_has_dependent_name_ref(*core)) return;
                    const ClassFlavour of = classify_made(*core, st, scope, &waits);
                    if (of.decl)
                        any_in_hierarchy(of.decl, [](const Node&) { return false; }, st, &waits);
                };
                for (const Node* g : given) made(g);
                if (cf.decl && cf.decl->introduced_scope) {
                    if (const auto* ops = cf.decl->introduced_scope->find_direct("operator()")) {
                        for (const Declaration* d : *ops) {
                            if (!d || d->is_template || !d->ast_node) continue;
                            for (const auto& c : d->ast_node->children) {
                                if (!c || c->kind != NodeKind::ParamList) continue;
                                for (const auto& p : c->children)
                                    if (p && p->kind == NodeKind::ParamDecl && !p->children.empty()) made(p->children[0].get());
                            }
                        }
                    }
                }
            }
            if (pick.kind != CallOperatorPick::Winner) {
                // [over.call.object]/2 — a surrogate call function: the
                // conversion function runs, then the function it returns
                // is called. Which of two viable ones is better is not
                // ranked, so the nothrow form asks all of them.
                Invocable best = Invocable::No;
                std::size_t viable = 0;
                for (const CallOperatorPick::Conversion& to : pick.conversions) {
                    const Node* fn = to.is_template ? nullptr
                                                    : function_behind(to.type.get());
                    if (!fn) continue;
                    const Invocable v = calls(*fn, 1);
                    if (v == Invocable::No) {
                        if (nothrow) return v;
                        continue;
                    }
                    if (nothrow && !to.nothrow) return Invocable::No;
                    if (v == Invocable::Yes) ++viable;
                    if (v == Invocable::Undecided || best == Invocable::No) best = v;
                }
                if (viable > 1) result = nullptr;
                return best;
            }
            Invocable all = Invocable::Yes;
            for (std::size_t i = 0; i < given.size(); ++i) {
                if (!pick.params[i]) {
                    // An ellipsis, or a parameter type that could not be
                    // spelled: the pick found it viable.
                    if (nothrow && !passes_ellipsis_quietly(*given[i])) {
                        return Invocable::No;
                    }
                    continue;
                }
                const Invocable v = passes(*given[i], *pick.params[i]);
                if (v == Invocable::No) return Invocable::No;
                if (v == Invocable::Undecided) all = v;
            }
            if (nothrow) {
                if (!pick.nothrow) {
                    return pick.nothrow_undecided ? Invocable::Undecided : Invocable::No;
                }
                if (pick.object_param
                    && passes(*types[0], *pick.object_param) != Invocable::Yes) {
                    return Invocable::No;
                }
            }
            result = std::move(pick.result);
            if (!result && (nothrow || converts)) {
                Node expr;
                expr.kind = NodeKind::CallExpr;
                expr.start_loc = call.start_loc;
                expr.end_loc = call.end_loc;
                expr.children.push_back(declval_expression(*types[0]));
                auto list = std::make_unique<Node>();
                list->kind = NodeKind::ArgList;
                for (const Node* g : given) list->children.push_back(declval_expression(*g));
                expr.children.push_back(std::move(list));
                result = infer_unevaluated_type(expr, st, scope);
            }
            if (result) reduce_inferred_alias_ids(result, st);
            return all;
        };
        Invocable v = invoke();
        if (v == Invocable::No && waits) return nullptr;
        if (v != Invocable::No && (nothrow || converts)) {
            if (!result) return nullptr;
            const Node* bare = peel_type_alias_global(result.get());
            while (bare && bare->kind == NodeKind::QualifiedType
                   && !bare->children.empty()) {
                bare = peel_type_alias_global(bare->children[0].get());
            }
            const bool is_void = bare && bare->kind == NodeKind::BuiltinType
                && bare->keyword_id == KeywordId::Void;
            // The result object of a prvalue call is destroyed.
            if (nothrow && !is_void && !is_reference(*result)
                && !destroys_quietly(*result)) {
                return waits ? nullptr : make_bool_lit(false, call);
            }
            const Node* to = wanted ? peel_type_alias_global(wanted.get()) : nullptr;
            while (to && to->kind == NodeKind::QualifiedType && !to->children.empty()) {
                to = peel_type_alias_global(to->children[0].get());
            }
            const bool discarded = to && to->kind == NodeKind::BuiltinType
                && to->keyword_id == KeywordId::Void;
            if (converts && !discarded) {
                if (is_void) return make_bool_lit(false, call);
                // [func.require]/2: implicitly converted to `R`, never
                // bound to a temporary. A prvalue of `R`'s own class
                // initialises it directly ([dcl.init.general]/16.6.1),
                // and only its destructor is asked.
                std::optional<bool> ok;
                if (is_reference(*wanted)) {
                    ok = ask("__reference_converts_from_temporary", *wanted,
                             result.get());
                    if (ok) ok = !*ok;
                } else {
                    ok = ask("__is_destructible", *wanted, nullptr);
                }
                if (ok && *ok) {
                    const bool same = !is_reference(*result) && to && bare
                        && ask("__is_same", *bare, to).value_or(false);
                    if (!same) {
                        ok = ask(nothrow ? "__is_nothrow_convertible"
                                         : "__is_convertible_to", *result, wanted.get());
                    }
                    if (nothrow && ok && *ok && !is_reference(*wanted)) {
                        ok = destroys_quietly(*wanted);
                    }
                }
                if (ok && !*ok) return waits ? nullptr : make_bool_lit(false, call);
                if (!ok) v = Invocable::Undecided;
            }
        }
        return v == Invocable::Undecided ? nullptr : make_bool_lit(v == Invocable::Yes, call);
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
        bool undecided = false;
        // #2521 — the probe reads the types the arguments denote.
        const NodePtr target = denoted_type(*args.children[0]);
        const NodePtr source = denoted_type(*args.children[1]);
        const bool value = can_assign_type(*target, *source, st,
            enclosing_scope, trivial, nothrow,
            t_final_fold ? nullptr : &undecided);
        return undecided ? nullptr : make_bool_lit(value, call);
    }
    if (name == "__has_unique_object_representations") {
        // [meta.unary.prop]/10: trivially copyable, and two objects with
        // the same value have the same bytes (#914).
        // An array answers as its element ([meta.unary.prop]/10).
        const Node* operand = strip_cv(args.children[0].get());
        if (!operand) return nullptr;
        while (const Node* element = subscript_array_element(operand)) operand = element;
        const NodePtr type = denoted_type(*operand);
        if (!type) return nullptr;
        const auto copyable = type_trivially_copyable(*type, st, scope);
        if (!copyable) return nullptr;
        if (!*copyable) return make_bool_lit(false, call);
        const auto unique = ast_has_no_padding_bits(*type, st, scope);
        return unique ? make_bool_lit(*unique, call) : nullptr;
    }
    // [meta.unary.prop] C++23 reference-binding traits. True when
    // initialising the reference `T` from a `U` operand binds it to a
    // materialised temporary — the shape `static_assert(!...)` guards
    // against, so an unconditional `true` (what this used to answer)
    // reports every well-behaved binding as dangling.
    //
    // The model: `T` must be a reference; a non-const lvalue reference
    // never binds to a temporary at all; a prvalue operand (`U` not a
    // reference) always materialises one; a glvalue operand binds
    // directly when the referenced types are identical or the operand
    // derives from the referenced type, and through a converted
    // temporary otherwise. `__reference_converts_from_temporary`
    // differs only in direct- vs copy-initialisation, which we don't
    // distinguish.
    if ((name == "__reference_constructs_from_temporary"
         || name == "__reference_converts_from_temporary")
        && args.children.size() >= 2) {
        // The types the arguments DENOTE: `invoke_result_t<F>` is the
        // reference (or not) its alias reduces to.
        NodePtr to_type = denoted_type(*args.children[0]);
        NodePtr from_type = denoted_type(*args.children[1]);
        reduce_inferred_alias_ids(to_type, st);
        reduce_inferred_alias_ids(from_type, st);
        if (!to_type || !from_type) return nullptr;
        // A name that denotes no type yet says nothing about being a
        // reference.
        auto unread = [&](const Node* n) {
            const Node* core = unwrap_type(peel_type_alias(n));
            if (!core) return true;
            if (core->kind == NodeKind::DecltypeExpr) return true;
            if (core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
                && core->kind != NodeKind::TemplateId) {
                return false;
            }
            return classify(*core, st, scope).kind == ClassFlavour::None;
        };
        if (unread(to_type.get()) || unread(from_type.get())) return nullptr;
        const Node* t = peel_type_alias(to_type.get());
        if (!t || t->kind != NodeKind::ReferenceType || t->children.empty()) {
            return make_bool_lit(false, call);
        }
        const bool rvalue_ref = (t->punct_id == PunctuatorId::LogicalAnd);
        const Node* refd_q = peel_type_alias(t->children[0].get());
        const bool const_ref = refd_q
            && refd_q->kind == NodeKind::QualifiedType
            && refd_q->keyword_id == KeywordId::Const;
        if (!rvalue_ref && !const_ref) return make_bool_lit(false, call);
        const Node* refd = unwrap_type(refd_q);
        const Node* u = peel_type_alias(from_type.get());
        const bool u_is_glvalue = u
            && u->kind == NodeKind::ReferenceType
            && !u->children.empty();
        // Is `T`'s referent reference-compatible with a glvalue whose type
        // is written `other` ([dcl.init.ref]/4: "pointer to other"
        // converts to "pointer to referent"), so that it binds directly?
        // Similar pointer types are (`int*` and `const int* const`,
        // CWG 2352). Null where the two spellings prove neither answer:
        // "binds to a temporary" makes a program ill-formed, so it is
        // claimed only for types read and told apart.
        auto compatible = [&](const Node* other_q) -> std::optional<bool> {
            const Node* other = other_q
                ? unwrap_type(peel_type_alias(other_q)) : nullptr;
            if (!refd || !other) return std::nullopt;
            auto class_of = [&](const Node& n) {
                const Declaration* d = class_decl_for_type(
                    n, st, scope, st.instance_registry());
                return d ? d : resolve_type_name(n, st, nullptr);
            };
            auto derives = [&](auto& self, const Declaration* c,
                               const Declaration* base, int depth) -> bool {
                if (!c || depth > 32) return false;
                if (c == base) return true;
                for (const Declaration* next :
                     concrete_member_bases(c, st, st.instance_registry())) {
                    if (self(self, next, base, depth + 1)) return true;
                }
                return false;
            };
            const Node* a = refd;
            const Node* b = other;
            for (int level = 0; level < 16; ++level) {
                if (types_equal(*a, *b)
                    || same_canonical_type(*a, *b, st.target_info())) {
                    break;
                }
                if (a->kind == NodeKind::BuiltinType && b->kind == NodeKind::BuiltinType) {
                    const bool same = a->keyword_id == b->keyword_id
                        && builtin_identity_modifiers(a->keyword_id, a->type_modifiers)
                            == builtin_identity_modifiers(b->keyword_id, b->type_modifiers);
                    if (!same) return false;
                    break;
                }
                const bool a_pointer = a->kind == NodeKind::PointerType;
                const bool b_pointer = b->kind == NodeKind::PointerType;
                if (a_pointer && b_pointer && !a->children.empty()
                    && !b->children.empty()) {
                    a = unwrap_type(peel_type_alias(a->children[0].get()));
                    b = unwrap_type(peel_type_alias(b->children[0].get()));
                    if (!a || !b) return std::nullopt;
                    continue;
                }
                const Declaration* ac = classify(*a, st, scope).decl;
                const Declaration* bc = classify(*b, st, scope).decl;
                if (ac && bc) {
                    const Declaration* ad = class_of(*a);
                    const Declaration* bd = class_of(*b);
                    if (!ad || !bd) return std::nullopt;
                    if (ad == bd) break;
                    // Derived to base is a conversion of the outermost
                    // level alone.
                    if (!level && derives(derives, bd, ad, 0)) break;
                    // Two specialisations of one template not told apart
                    // by their declarations.
                    if (ac == bc && (ad->template_decl_node || bd->template_decl_node)) {
                        return std::nullopt;
                    }
                    return false;
                }
                // Two arrays or member pointers: their bounds, classes and
                // cv are the qualification conversion's to compare.
                if (a->kind == b->kind
                    && (a->kind == NodeKind::ArrayType
                        || a->kind == NodeKind::MemberPointerType)) {
                    break;
                }
                // Two kinds of type are never reference-related.
                auto read = [](const Node& n, const Declaration* cls) {
                    return cls || n.kind == NodeKind::BuiltinType
                        || n.kind == NodeKind::PointerType
                        || n.kind == NodeKind::ArrayType
                        || n.kind == NodeKind::MemberPointerType
                        || n.kind == NodeKind::FunctionType;
                };
                if (a->kind != b->kind && read(*a, ac) && read(*b, bc)) return false;
                return std::nullopt;
            }
            // One bottom type: the cv of every level decides.
            const QualConv qc = qualification_convertible(other_q, refd_q, st);
            return qc != QualConv::No;
        };
        // [dcl.init.ref]/5.1.2, /5.3.2: a conversion function of `U`, a
        // class or a reference to one, to a reference-compatible lvalue
        // (or xvalue, for `T&&`) binds `T` to what it returns —
        // reference_wrapper<int> to `const int&`.
        const Node* u_object = u_is_glvalue ? peel_type_alias(u->children[0].get()) : u;
        if (refd && u_object
            && classify(*u_object, st, scope).kind == ClassFlavour::ClassOrStruct) {
            // No member has an empty name: the pick lists the conversion
            // functions.
            const CallOperatorPick pick =
                pick_call_operator_of_type(*from_type, {}, st, scope, "");
            if (pick.kind == CallOperatorPick::Undecided && !t_final_fold) {
                return nullptr;
            }
            for (const CallOperatorPick::Conversion& c : pick.conversions) {
                const Node* r = peel_type_alias(c.type.get());
                if (!r || r->kind != NodeKind::ReferenceType || r->children.empty()
                    || (rvalue_ref && r->punct_id != PunctuatorId::LogicalAnd)) {
                    continue;
                }
                // `template<class X> operator X&()` deduces the referent.
                if (c.is_template || compatible(r->children[0].get()).value_or(true)) {
                    return make_bool_lit(false, call);
                }
            }
        }
        if (!u_is_glvalue) return make_bool_lit(true, call);
        return make_bool_lit(!compatible(u->children[0].get()).value_or(true), call);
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
    if ((name == "__is_convertible_to" || name == "__is_convertible"
         || name == "__is_nothrow_convertible")
        && args.children.size() >= 2) {
        // #2923 — [meta.rel] `is_nothrow_convertible`: convertible AND
        // the conversion is known not to throw. Every built-in leg below
        // (arithmetic, pointer, a reference bound directly) calls no
        // function; the three legs that call one — a class copy /
        // move constructor, a converting constructor, a conversion
        // function — ask that function's exception specification.
        const bool nothrow = name == "__is_nothrow_convertible";
        // The function a user-defined leg selected: its exception
        // specification decides the nothrow question. Undecided (a
        // condition still dependent) leaves the call unfolded.
        auto selected_nothrow = [&](bool value,
                                    const Declaration* selected) -> NodePtr {
            if (!value || !nothrow) return make_bool_lit(value, call);
            if (!selected || !selected->ast_node) return nullptr;
            bool undecided = false;
            const bool ok = call_is_nothrow(*selected->ast_node, 1, st,
                selected->owning_scope, &undecided);
            return undecided ? nullptr : make_bool_lit(ok, call);
        };
        // v1 simplification: same-type or derived→base. Conversion
        // ranks (`is_convertible` in full) plug in via the overload
        // engine; for the type_traits caller's purposes this covers
        // the common cases.
        //
        // Pointer-to-pointer convertibility — `T*` → `U*` is true
        // when T and U are the same class or T is derived from U.
        // The cv-qualifiers on the pointee don't matter for the
        // standard subset we model ([conv.qual] allows added cv on
        // the conversion). `derived_from` exercises this shape via
        // `__is_convertible_to(const volatile Derived*, const
        // volatile Base*)`. Peel the qualifier wrappers + a single
        // pointer level on each side before falling back to the
        // class-Declaration path. Type-alias / typename-member peel
        // first so post-substitute `typename T::allocator_type`
        // shapes reduce to the underlying type.
        // #2521 — the types the arguments denote (a block-scope alias of
        // an instance body read from the instance, at any depth).
        NodePtr normalized_from = denoted_type(*args.children[0]);
        NodePtr normalized_to = denoted_type(*args.children[1]);
        reduce_inferred_alias_ids(normalized_from, st);
        reduce_inferred_alias_ids(normalized_to, st);
        if (type_is_not_read_yet(normalized_from.get(), normalized_to.get(), st)) return nullptr;
        const Node* from = peel_type_alias_global(normalized_from.get());
        from = peel_type_alias_global(unwrap_type(from));
        const Node* to = peel_type_alias_global(normalized_to.get());
        to = peel_type_alias_global(unwrap_type(to));
        // cv-qualifier mask of a (possibly alias-spelled) type node —
        // `const volatile int` nests two QualifiedType layers.
        const unsigned kCvConst = 1u, kCvVolatile = 2u;
        auto cv_mask = [&](const Node* t) {
            unsigned m = 0;
            for (int d = 0; t && d < 8; ++d) {
                t = peel_type_alias_global(t);
                if (!t || t->kind != NodeKind::QualifiedType
                    || t->children.empty()) {
                    break;
                }
                if (t->keyword_id == KeywordId::Const) m |= kCvConst;
                if (t->keyword_id == KeywordId::Volatile) m |= kCvVolatile;
                t = t->children[0].get();
            }
            return m;
        };
        // #1939 — [meta.rel]/5: `is_convertible<From, To>` is true iff
        // `To test() { return declval<From>(); }` is well-formed, so
        // the SOURCE is an expression — an lvalue for `From = T&`, an
        // xvalue otherwise — never a type to be matched structurally.
        //   * `void`: only `void` → `void` ([meta.rel]/5's own carve-out).
        //   * From a reference, To not: the lvalue-to-rvalue conversion
        //     / copy-initialisation from the referent, so the referent
        //     is the source type of everything below.
        //   * To a reference, From not: the source is an xvalue, which
        //     never binds a non-const lvalue reference
        //     ([dcl.init.ref]/5.2) nor a `const volatile T&`; it binds
        //     `const T&` / `T&&` directly (a derived → base or an
        //     identity) or to a temporary materialised from a
        //     conversion to `T` ([dcl.init.ref]/5.4.2) — the same
        //     question asked of the referent.
        // The source EXPRESSION's value category and constness, read
        // off `From` as written before any peel: `T&` is an lvalue,
        // `T` / `T&&` an xvalue; `const` on the (referred-to) type.
        // The class legs below choose constructors / conversion
        // functions FOR that expression.
        const Node* const from_written =
            peel_type_alias_global(normalized_from.get());
        const Node* const to_written =
            peel_type_alias_global(normalized_to.get());
        bool src_lvalue = false, src_const = false;
        if (from_written) {
            const Node* fw = unwrap_type(from_written);
            if (fw && fw->kind == NodeKind::ReferenceType
                && !fw->children.empty() && fw->children[0]) {
                src_lvalue = fw->punct_id != PunctuatorId::LogicalAnd;
                src_const = (cv_mask(fw->children[0].get()) & kCvConst) != 0;
            } else {
                src_const = (cv_mask(from_written) & kCvConst) != 0;
            }
        }
        // `T&&` takes no `const T` ([dcl.init.ref]/5.4.4).
        if (from_written && to_written
            && reference_binds_related(*to_written, *from_written, st, scope, st.instance_registry()) == false)
            return make_bool_lit(false, call);
        // `int (&)(int)` and `int (*)(int)` take a function that is `noexcept`, too. No function is called for it, so what
        // can be constructed converts.
        const auto names_function = [&](const Node* t) {
            for (const NodeKind around : {NodeKind::ReferenceType, NodeKind::PointerType}) {
                t = peel_type_alias_global(unwrap_type(t));
                if (t && t->kind == around && !t->children.empty()) t = t->children[0].get();
            }
            t = peel_type_alias_global(unwrap_type(t));
            return t && t->kind == NodeKind::FunctionType;
        };
        if (from_written && to_written && names_function(from_written) && names_function(to_written))
            return make_bool_lit(can_construct_type(*to_written, {from_written}, st, scope), call);
        // To was a reference and From was not: whatever `to` names
        // below is BOUND, never copy-initialised by a constructor.
        bool to_ref_single = false;
        // A base written as a template-id whose instance is not filed yet
        // is still its primary: "no conversion function" waits for a
        // later fold, bounded by the last one.
        auto base_awaits_instance = [&](const Declaration* cls) {
            bool waits = false;
            std::vector<const Declaration*> classes;
            if (!t_final_fold) collect_hierarchy(cls, st, &waits, classes);
            return waits;
        };
        // A non-const lvalue reference To: only an lvalue binds it
        // directly -- from a CLASS source also the lvalue a conversion
        // function returns ([dcl.init.ref]/5.1.2).
        auto class_lvalue_ref_bind = [&](const Node* f, const Node* t_ref) {
            const Node* tq = t_ref && !t_ref->children.empty()
                ? t_ref->children[0].get() : nullptr;
            const Node* fu = f ? peel_type_alias_global(unwrap_type(peel_type_alias_global(f))) : nullptr;
            if (!tq || !fu) return make_bool_lit(false, call);
            // A specialisation (`reference_wrapper<int>`) is its INSTANCE:
            // the primary's `operator T&` names no type yet.
            const Declaration* fcls =
                class_decl_for_type(*fu, st, scope, st.instance_registry());
            if (!fcls) fcls = resolve_type_name(*fu, st, nullptr);
            if (!fcls && fu->kind == NodeKind::TemplateId) return NodePtr();
            if (!fcls || fcls->kind != DeclKind::Type || !fcls->ast_node
                || fcls->ast_node->kind != NodeKind::ClassDecl) {
                return make_bool_lit(false, call);
            }
            const Declaration* selected = nullptr;
            bool undecided = false;
            const bool value = user_conversion_exists(*fu, fcls, *tq, nullptr, st, scope,
                                          src_lvalue, src_const,
                                          /*to_lvalue_ref=*/true,
                                          /*allow_explicit=*/false, &selected,
                                          false, nullptr, nullptr, nullptr, &undecided);
            if (undecided || (!value && base_awaits_instance(fcls))) return NodePtr();
            // Checked in a context unrelated to both types ([meta.rel]/5).
            if (value && selected && !using_declaration_makes_public(*fcls, *selected)
                && (selected->access == Declaration::Access::Private
                    || selected->access == Declaration::Access::Protected)) {
                return make_bool_lit(false, call);
            }
            return selected_nothrow(value, selected);
        };
        if (from && to) {
            auto is_void = [](const Node* t) {
                return t->kind == NodeKind::BuiltinType
                    && t->keyword_id == KeywordId::Void;
            };
            if (is_void(from) || is_void(to)) {
                return make_bool_lit(is_void(from) && is_void(to), call);
            }
            // A reference to an array is bound to the array itself ([dcl.init.ref]/4: with a qualification conversion of
            // the pointers), or to none.
            const auto array = [&](const Node* t) {
                if (t->kind == NodeKind::ReferenceType && !t->children.empty() && t->children[0])
                    t = peel_type_alias_global(unwrap_type(peel_type_alias_global(t->children[0].get())));
                return t && t->kind == NodeKind::ArrayType; };
            if (to->kind == NodeKind::ReferenceType && array(to)) {
                bool undecided = false;
                const bool binds = can_construct_type(*to_written, {from_written}, st, scope, false, false, /*copy_init=*/true,
                                                      &undecided);
                if (!undecided && (array(from) || !binds)) return make_bool_lit(binds, call);
            }
            if (from->kind == NodeKind::ReferenceType
                && to->kind != NodeKind::ReferenceType
                && !from->children.empty() && from->children[0]) {
                from = peel_type_alias_global(unwrap_type(peel_type_alias_global(
                    from->children[0].get())));
            } else if (to->kind == NodeKind::ReferenceType
                       && from->kind != NodeKind::ReferenceType
                       && !to->children.empty() && to->children[0]) {
                const bool to_rvalue =
                    to->punct_id == PunctuatorId::LogicalAnd;
                const Node* tq = to->children[0].get();
                if (!to_rvalue && cv_mask(tq) != kCvConst) {
                    return class_lvalue_ref_bind(from, to);
                }
                to = peel_type_alias_global(unwrap_type(peel_type_alias_global(tq)));
                to_ref_single = true;
            }
        }
        // Reference-to-reference binding — `X&` → `Y&` follows the same
        // identity / derived→base rule as the pointer case
        // ([dcl.init.ref]/5), so peel one reference level off both
        // sides and reuse the class analysis below. Two answers are
        // carried past the peel (#1939, [dcl.init.ref]/5):
        // `ref_direct_ok` — a REFERENCE-RELATED pair (identity or
        // derived → base) binds directly only if the value category
        // and cv direction allow it; `ref_temp_ok` — an UNRELATED pair
        // binds a temporary materialised from a conversion of the
        // source to the referent (5.4.2), which a `const T&` (not
        // volatile) or a `T&&` destination accepts: `int&` → `long&`
        // is false, `int&` → `const long&` / `long&&` true.
        bool ref_peeled = false;
        bool ref_direct_ok = false, ref_temp_ok = false;
        if (from && to
            && from->kind == NodeKind::ReferenceType
            && to->kind == NodeKind::ReferenceType
            && !from->children.empty() && !to->children.empty()) {
            const bool from_rvalue = from->punct_id == PunctuatorId::LogicalAnd;
            const bool to_rvalue = to->punct_id == PunctuatorId::LogicalAnd;
            const Node* fq = from->children[0].get();
            const Node* tq = to->children[0].get();
            const unsigned fcv = cv_mask(fq), tcv = cv_mask(tq);
            // An lvalue never binds to an rvalue reference; an rvalue
            // binds to an lvalue reference only when it is `const`;
            // and the destination must be at least as cv-qualified as
            // the source ([dcl.init.ref]/5).
            ref_direct_ok = !(!from_rvalue && to_rvalue)
                            && !(from_rvalue && !to_rvalue
                                 && !(tcv & kCvConst))
                            && !(fcv & ~tcv);
            ref_temp_ok = to_rvalue || tcv == kCvConst;
            if (!ref_direct_ok && !ref_temp_ok) {
                // Only the lvalue a conversion function returns is left:
                // `const reference_wrapper<int>&` to `int&`.
                return class_lvalue_ref_bind(
                    unwrap_type(peel_type_alias_global(fq)), to);
            }
            auto peeled_kind = [&](const Node* q) {
                const Node* x = peel_type_alias_global(
                    unwrap_type(peel_type_alias_global(q)));
                return x ? x->kind : NodeKind::Root;
            };
            // Two pointer referents: similar ones are reference-related,
            // and bind directly or not at all.
            if (peeled_kind(fq) == NodeKind::PointerType
                && peeled_kind(tq) == NodeKind::PointerType) {
                const QualConv qc = qualification_convertible(fq, tq, st);
                if (qc == QualConv::Yes) return make_bool_lit(ref_direct_ok, call);
                if (qc == QualConv::No && !ref_temp_ok) return make_bool_lit(false, call);
            }
            from = peel_type_alias_global(unwrap_type(peel_type_alias_global(fq)));
            to = peel_type_alias_global(unwrap_type(peel_type_alias_global(tq)));
            ref_peeled = true;
        }
        // #1939 — a function / array TYPE is never a return type, so
        // `To` of that shape is never reached ([meta.rel]/5); a function
        // `From` converts only to a pointer to the same function type
        // ([conv.func]); `std::nullptr_t` converts to every pointer
        // ([conv.ptr]/1) and, in copy-initialisation, to nothing else
        // but itself.
        NodePtr decayed;
        const auto pointer_type_to = [&](const Node& type) {
            auto pointer = std::make_unique<Node>();
            pointer->kind = NodeKind::PointerType;
            pointer->start_loc = call.start_loc;
            pointer->end_loc = call.end_loc;
            pointer->children.push_back(deep_copy(type));
            return pointer;
        };
        if (from && to && !ref_peeled) {
            if (to->kind == NodeKind::FunctionType
                || to->kind == NodeKind::ArrayType) {
                return make_bool_lit(false, call);
            }
            if (from->kind == NodeKind::FunctionType) {
                if (to->kind == NodeKind::PointerType && !to->children.empty()) {
                    const Node* tp = unwrap_type(peel_type_alias_global(to->children[0].get()));
                    return make_bool_lit(tp && types_equal(*from, *tp), call);
                }
                // `bool` is made of the pointer ([conv.bool]). (The constructor of a class may take the function itself.)
                if (to->kind == NodeKind::BuiltinType) {
                    decayed = pointer_type_to(*from);
                    from = decayed.get();
                }
            } else if (from->kind == NodeKind::ArrayType && to->kind == NodeKind::BuiltinType && !from->children.empty()) {
                decayed = pointer_type_to(*from->children[0]);
                from = decayed.get();
            }
            const bool from_nullptr_t =
                (from->kind == NodeKind::DecltypeExpr
                 && !from->children.empty() && from->children[0]
                 && from->children[0]->kind == NodeKind::NullPtrLit)
                || (from->kind == NodeKind::BuiltinType
                    && from->keyword_id == KeywordId::Nullptr);
            if (from_nullptr_t
                && (to->kind == NodeKind::PointerType
                    || to->kind == NodeKind::MemberPointerType)) {
                return make_bool_lit(true, call);
            }
            if (from->kind == NodeKind::MemberPointerType && to->kind == NodeKind::MemberPointerType) {   // [conv.mem]
                const bool converts = can_construct_type(*to, {from}, st, scope, false, false, /*copy_init=*/true,
                                                         &awaits_class);
                return awaits_class && !t_final_fold ? nullptr : make_bool_lit(converts, call);
            }
            // An ABSTRACT class is never a return type ([class.abstract]/3),
            // so a by-value abstract To is never reached.
            if (!to_ref_single && to_written
                && to_written->kind != NodeKind::ReferenceType) {
                const ClassFlavour tcf = classify_made(*to, st, scope, &awaits_class);
                const bool abstract = tcf.kind == ClassFlavour::ClassOrStruct && tcf.class_body
                    && hierarchy_is_abstract(tcf.decl, st, &awaits_class);
                if (awaits_class && !t_final_fold) return nullptr;
                if (abstract) return make_bool_lit(false, call);
            }
        }
        bool ptr_peeled = false;
        unsigned from_pointee_cv = 0, to_pointee_cv = 0;
        const Node* from_pointee_written = nullptr;
        const Node* to_pointee_written = nullptr;
        // An array `From` decays ([conv.array]): its element is the
        // pointee a pointer `To` is compared against.
        if (from && to
            && (from->kind == NodeKind::PointerType
                || (from->kind == NodeKind::ArrayType && !ref_peeled))
            && to->kind == NodeKind::PointerType
            && !from->children.empty() && !to->children.empty()) {
            from_pointee_written = from->children[0].get();
            to_pointee_written = to->children[0].get();
            from_pointee_cv = cv_mask(from->children[0].get());
            to_pointee_cv = cv_mask(to->children[0].get());
            from = unwrap_type(from->children[0].get());
            to = unwrap_type(to->children[0].get());
            ptr_peeled = true;
        }
        if (!from || !to) return make_bool_lit(false, call);
        // #1939 — [conv.qual]: a pointer conversion never DROPS a
        // pointee cv-qualifier (`const int*` → `int*` is ill-formed),
        // whichever arm below decides the pointee relation.
        if (ptr_peeled && (from_pointee_cv & ~to_pointee_cv)) {
            return make_bool_lit(false, call);
        }
        // #2966 — a pointee that is itself a pointer, member pointer or
        // array: the whole [conv.qual] chain decides (`int(*)[]` →
        // `const int(*)[]`, `int**` → `const int* const*`). A pointer
        // REFERENCE pair (both peeled) keeps its own arms below.
        if (ptr_peeled && !ref_peeled && from_pointee_written
            && to_pointee_written) {
            const QualConv qc = qualification_convertible(
                from_pointee_written, to_pointee_written, st);
            if (qc != QualConv::Unknown) {
                return make_bool_lit(qc == QualConv::Yes, call);
            }
        }
        // One type, spelled twice (a specialisation the class lookup
        // below cannot resolve, `string&` → `string`).
        // A CLASS copy-initialised BY VALUE from its own type goes
        // through the copy / move constructor chosen for the source
        // expression -- the same ctor pick `is_constructible` makes
        // (`probe_construct`), deleted candidates included: an lvalue
        // of a move-only class (`unique_ptr<int>&` -> `unique_ptr<int>`)
        // does not convert ([dcl.init]/17.6.2).
        const bool by_value_class_init = !ref_peeled && !ptr_peeled
            && !to_ref_single && to_written
            && to_written->kind != NodeKind::ReferenceType;
        auto class_shaped = [](const Node* t) {
            return t->kind == NodeKind::NameRef
                || t->kind == NodeKind::QualifiedName
                || t->kind == NodeKind::TemplateId;
        };
        auto same_class_by_value = [&]() {
            // The source as WRITTEN but alias-peeled: `using R = T&;`
            // names an lvalue source, which the ctor pick reads off the
            // reference shape of the node it is handed.
            std::vector<const Node*> one{
                from_written ? from_written : args.children[0].get()};
            // A subobject not materialised yet waits for a later fold
            // (#2902), bounded by the last one.
            bool undecided = false;
            // `__is_nothrow_convertible` asks the same pick whether the
            // selected copy / move constructor is non-throwing.
            const bool value = can_construct_type(*to_written, one, st, nullptr,
                                      /*require_trivial=*/false,
                                      /*require_nothrow=*/nothrow,
                                      /*copy_init=*/true,
                                      t_final_fold ? nullptr : &undecided);
            return undecided ? std::optional<bool>() : std::optional<bool>(value);
        };
        if (types_equal(*from, *to) || same_canonical_type(*from, *to, st.target_info())) {
            if (by_value_class_init && class_shaped(to)) {
                const ClassFlavour tcf = classify(*to, st, scope);
                if (tcf.kind != ClassFlavour::Enum) {
                    const std::optional<bool> value = same_class_by_value();
                    return value ? make_bool_lit(*value, call) : nullptr;
                }
            }
            return make_bool_lit(!ref_peeled || ref_direct_ok, call);
        }
        // [conv.ptr]/2 — a pointer to any object type converts to
        // `void*` / `const void*`, provided the destination pointee is
        // at least as cv-qualified ([conv.qual]). Checked after the
        // pointee peel, so `to` here is the destination pointee.
        // Function pointers are excluded: `void(*)()` → `void*` needs
        // a reinterpret_cast.
        if (ptr_peeled
            && !(from_pointee_cv & ~to_pointee_cv)
            && to->kind == NodeKind::BuiltinType
            && to->keyword_id == KeywordId::Void
            && from->kind != NodeKind::FunctionType) {
            return make_bool_lit(true, call);
        }
        auto conversion_class = [&](const Node& type) {
            const Declaration* d = class_decl_for_type(type, st, scope, st.instance_registry());
            return d ? d : resolve_type_name(type, st, scope);
        };
        const Declaration* fd = conversion_class(*from);
        const Declaration* td = conversion_class(*to);
        // A concrete class-template argument may not have been materialized
        // in this pipeline pass yet. Its absent constructor set is unknown.
        if ((from->kind == NodeKind::TemplateId && !fd)
            || (to->kind == NodeKind::TemplateId && !td)) return nullptr;
        // (#2898's wait for a member of a specialisation, `G<long>::E`,
        // is the general #3016 bail above.)
        auto user_conversion = [&]() -> NodePtr {
            bool undecided = false;
            if (fd && !td && !ptr_peeled && closure_converts_to(*from, from_written ? *from_written : *args.children[0],
                                                                *fd, *to, st, scope, &undecided)) return make_bool_lit(true, call);
            if (undecided) return nullptr;
            const Declaration* selected = nullptr;
            NodePtr result;
            bool value = user_conversion_exists(*from, fd, *to, td, st, scope,
                src_lvalue, src_const, false, false, &selected, false, nullptr, &result, nullptr,
                &undecided);
            // `int&&` does not bind the lvalue that `operator int&()` returns ([dcl.init.ref]/5.4.4).
            if (value && !undecided && !td && result && result->kind == NodeKind::ReferenceType
                && result->punct_id == PunctuatorId::Amp && to_written && to_written->kind == NodeKind::ReferenceType
                && to_written->punct_id == PunctuatorId::LogicalAnd && !result->children.empty()) {
                const Node* const returned = peel_type_alias_global(unwrap_type(peel_type_alias_global(result->children[0].get())));
                if (returned && same_canonical_type(*returned, *to, st.target_info())) value = false;
            }
            if (value && !undecided && fd && td && result && selected) {
                const Declaration* ctor = nullptr;
                switch (converting_ctor_rival(*selected, *from, *fd, *td, st, scope,
                                              src_lvalue, src_const, &ctor)) {
                case ConstructorRival::Ambiguous: value = false; break;
                case ConstructorRival::Better: selected = ctor; break;
                case ConstructorRival::None:
                    // [dcl.init]/17.6.3 — a returned reference is then
                    // copied or moved into the object; a reference has to
                    // bind to what is returned ([dcl.init.ref]/5.4), or to
                    // what a constructor template makes of the source.
                    if (to_written && ((to_written->kind == NodeKind::ReferenceType && !has_constructor_template(*td, st))
                                       || (by_value_class_init && result->kind == NodeKind::ReferenceType))) {
                        const std::vector<const Node*> one{result.get()};
                        value = can_construct_type(*to_written, one, st, nullptr,
                                                   /*require_trivial=*/false,
                                                   /*require_nothrow=*/false,
                                                   /*copy_init=*/false,
                                                   t_final_fold ? nullptr : &undecided);
                    }
                    break;
                }
            }
            // The parameter of the constructor is initialized from the source: `To(T)` copies it.
            if (value && !undecided && by_value_class_init && td && td->ast_node
                && td->ast_node->kind == NodeKind::ClassDecl) {
                bool waits = false;
                const std::vector<const Node*> one{from_written ? from_written : args.children[0].get()};
                if (!can_construct_type(*to_written, one, st, nullptr, false, false, /*copy_init=*/true,
                                        t_final_fold ? nullptr : &waits) && !waits) value = false;
            }
            // #2959 — [meta.rel]/5: `To test() { return declval<From>(); }`
            // is checked in a context unrelated to both types, so a
            // selected non-public converting constructor (an inherited one
            // carries its base constructor's access, #2927) is refused.
            if (value && selected && !(fd && using_declaration_makes_public(*fd, *selected))
                && (selected->access == Declaration::Access::Private
                    || selected->access == Declaration::Access::Protected)) {
                value = false;
            }
            if (!value && !undecided && fd && base_awaits_instance(fd)) undecided = true;
            // The `noexcept` of a constructor template can rest on its own
            // parameters: the specialization that is selected says it.
            if (value && !undecided && nothrow && td && selected && selected->is_template
                && selected->owning_scope && selected->owning_scope->owning_decl == td) {
                const std::vector<const Node*> one{from_written};
                value = can_construct_type(*to_written, one, st, scope, /*require_trivial=*/false,
                                           /*require_nothrow=*/true, /*copy_init=*/true, &undecided);
                return undecided ? nullptr : make_bool_lit(value, call);
            }
            return undecided ? nullptr : selected_nothrow(value, selected);
        };
        if (!fd || !td) {
            // CB-150 — built-in arithmetic conversions are mutually
            // convertible per [conv.arith] / [conv.fpint] /
            // [conv.bool]: every arithmetic type implicitly converts
            // to every other arithmetic type. Recognise the common
            // arithmetic keywords on both sides and return true.
            // `void` is intentionally NOT in this set — `is_convertible<T,
            // void>` is only true for `void` → `void` (handled
            // separately below).
            auto is_arith_kw = [](KeywordId k) {
                switch (k) {
                    case KeywordId::Bool:
                    case KeywordId::Char:
                    case KeywordId::Char8T:
                    case KeywordId::Char16T:
                    case KeywordId::Char32T:
                    case KeywordId::WCharT:
                    case KeywordId::Short:
                    case KeywordId::Int:
                    case KeywordId::Long:
                    case KeywordId::Signed:
                    case KeywordId::Unsigned:
                    case KeywordId::Float:
                    case KeywordId::Double:
                    case KeywordId::Float16:
                    case KeywordId::Float32:
                    case KeywordId::Float64:
                    case KeywordId::Float128:
                    case KeywordId::GnuFloat128:
                    case KeywordId::Int128:
                    case KeywordId::BFloat16:
                        return true;
                    default:
                        return false;
                }
            };
            if (from->kind == NodeKind::BuiltinType
                && to->kind == NodeKind::BuiltinType) {
                if (from->keyword_id == to->keyword_id
                    && builtin_identity_modifiers(from->keyword_id,
                                                  from->type_modifiers)
                           == builtin_identity_modifiers(
                                  to->keyword_id, to->type_modifiers)) {
                    return make_bool_lit(!ref_peeled || ref_direct_ok, call);
                }
                // No conversion between POINTEES (#1939): `int*` →
                // `long*` is no conversion at all; a peeled reference
                // pair of distinct arithmetic types binds a temporary
                // or nothing (see `ref_temp_ok`).
                if (ptr_peeled) return make_bool_lit(false, call);
                if (ref_peeled && !ref_temp_ok) return make_bool_lit(false, call);
                if (from->keyword_id == to->keyword_id) {
                    return make_bool_lit(true, call);
                }
                if (is_arith_kw(from->keyword_id)
                    && is_arith_kw(to->keyword_id)) {
                    return make_bool_lit(true, call);
                }
                return make_bool_lit(false, call);
            }
            if (ptr_peeled) return make_bool_lit(false, call);
            if (ref_peeled && !ref_temp_ok) {
                return class_lvalue_ref_bind(from, to_written);
            }
            // #1939 — [conv.bool]: a pointer, also one to a member, converts to `bool`.
            if ((from->kind == NodeKind::PointerType || from->kind == NodeKind::MemberPointerType)
                && to->kind == NodeKind::BuiltinType
                && to->keyword_id == KeywordId::Bool) {
                return make_bool_lit(true, call);
            }
            // [conv.prom]/4, [conv.integral]/1, [conv.fpint]/2: an
            // UNSCOPED enumeration converts to every arithmetic type;
            // a scoped one to none ([dcl.enum]/10).
            if (to->kind == NodeKind::BuiltinType && is_arith_kw(to->keyword_id)) {
                const ClassFlavour fcf = classify(*from, st, scope);
                if (fcf.kind == ClassFlavour::Enum) {
                    return make_bool_lit(!fcf.scoped_enum, call);
                }
            }
            // The user-defined leg: a class on either side.
            return user_conversion();
        }
        if (fd == td) {
            if (by_value_class_init && fd->kind == DeclKind::Type
                && fd->ast_node
                && fd->ast_node->kind == NodeKind::ClassDecl) {
                const std::optional<bool> value = same_class_by_value();
                return value ? make_bool_lit(*value, call) : nullptr;
            }
            return make_bool_lit(!ref_peeled || ref_direct_ok, call);
        }
        // Derived→base needs more than "is a base": the subobject must
        // be accessible and unambiguous, or there is no conversion at
        // all ([conv.ptr]/3, [dcl.init.ref]/5). `std::is_convertible`
        // is the guard `std::derived_from` and the container/iterator
        // constraints lean on, so a private or diamond-duplicated base
        // answering `true` here made those concepts accept types no
        // conversion exists for (#403).
        if (derived_to_base_convertible(fd, td)
            || concrete_base_convertible(fd, td, st)) {
            // By value, the slice is a copy-initialisation of the base
            // from the ORIGINAL source expression — the base's copy /
            // move constructor pick decides (a deleted or explicit
            // winner makes it ill-formed); through a pointer or a
            // reference no constructor runs.
            if (by_value_class_init && td->kind == DeclKind::Type
                && td->ast_node
                && td->ast_node->kind == NodeKind::ClassDecl) {
                const std::optional<bool> value = same_class_by_value();
                return value ? make_bool_lit(*value, call) : nullptr;
            }
            return make_bool_lit(!ref_peeled || ref_direct_ok, call);
        }
        // A base that is NOT accessible and unambiguous: the base's
        // own copy constructor takes the source only through that same
        // conversion. By value another constructor may be the better one,
        // `template <class T> Any(const T&)` (#3450); a reference is bound
        // to the base or to nothing ([dcl.init.ref]/5).
        if (is_derived_from(fd, td)
            || concrete_base_relation(fd, td, st) != BaseRelation::None) {
            if (by_value_class_init && constructor_may_take_derived(*td, *fd, st)) {
                const std::optional<bool> value = same_class_by_value();
                return value ? make_bool_lit(*value, call) : nullptr;
            }
            return make_bool_lit(false, call);
        }
        // #1939 — two DIFFERENT classes: a converting constructor of To
        // or a conversion function of From. Through a pointer pair only
        // the base relation above converts; through a reference pair
        // only a destination that binds a temporary accepts one.
        if (ptr_peeled) return base_awaits_instance(fd) ? nullptr : make_bool_lit(false, call);
        if (ref_peeled && !ref_temp_ok) {
            return class_lvalue_ref_bind(from, to_written);
        }
        return user_conversion();
    }

    return nullptr;
}

namespace {

// ---- Source-location intrinsics inside a default argument ----------
//
// `__builtin_LINE/FILE/FUNCTION` fold to the location of the call that
// spells them. A default argument, though, is evaluated at every CALL
// of the enclosing function ([dcl.fct.default]/9), so folding one where
// the default is *written* reports the declaration's location — which
// is how `std::source_location::current()` (whose whole implementation
// is three such defaults) reported a line inside <source_location> for
// every caller.
//
// The fix has two halves, both below:
//   * `walk` leaves these three intrinsics unfolded inside a
//     ParamDecl's default-init slot — the surviving call is the
//     "evaluate me at the call site" marker;
//   * before descending into a CallExpr, `materialize_location_defaults`
//     copies the defaults that call omitted into its own ArgList,
//     re-stamped with the call site's location, so the copy folds
//     against the caller.
//
// A materialised default can itself be a call whose *own* defaults are
// the location-sensitive ones (`f(loc = current())` spells no intrinsic
// — they live in `current`'s ParamDecls), which is why the predicate
// below looks through a default's callees and why re-stamping rewrites
// the whole copied subtree.
bool is_source_location_intrinsic(const Node& call) {
    if (call.kind != NodeKind::CallExpr || call.children.empty()) return false;
    const Node* callee = call.children[0].get();
    if (!callee || callee->kind != NodeKind::NameRef) return false;
    return callee->text == "__builtin_LINE"
        || callee->text == "__builtin_FILE"
        || callee->text == "__builtin_FUNCTION";
}

const Node* param_list_of(const Node& fn_ast) {
    for (const auto& c : fn_ast.children) {
        if (c && c->kind == NodeKind::ParamList) return c.get();
    }
    return nullptr;
}

// A ParamDecl's default-init slot (`children[2]`), or null when the
// parameter has no default.
const Node* param_default_init(const Node& pd) {
    if (pd.kind != NodeKind::ParamDecl || pd.children.size() < 3) return nullptr;
    return pd.children[2].get();
}

bool default_needs_call_site(const Node& expr, int depth);

// Does the callee of `call` carry a default that must be evaluated at
// the call site? Reached through `resolved_decl`, so an unresolved call
// answers "no" and keeps today's behaviour.
bool callee_defaults_need_call_site(const Node& call, int depth) {
    const Declaration* d = call.resolved_decl;
    if (!d || !d->ast_node) return false;
    const Node* pl = param_list_of(*d->ast_node);
    if (!pl) return false;
    for (const auto& c : pl->children) {
        if (!c) continue;
        const Node* init = param_default_init(*c);
        if (init && default_needs_call_site(*init, depth + 1)) return true;
    }
    return false;
}

// `depth` bounds the look-through chain — it also breaks the cycle a
// self-referential default (`f(int = g())` / `g(int = f())`) would form.
bool default_needs_call_site(const Node& expr, int depth) {
    if (depth > 4) return false;
    if (expr.kind == NodeKind::CallExpr) {
        if (is_source_location_intrinsic(expr)) return true;
        if (callee_defaults_need_call_site(expr, depth)) return true;
    }
    for (const auto& c : expr.children) {
        if (c && default_needs_call_site(*c, depth)) return true;
    }
    return false;
}

bool subtree_contains(const Node& root, const Node* target) {
    if (&root == target) return true;
    for (const auto& c : root.children) {
        if (c && subtree_contains(*c, target)) return true;
    }
    return false;
}

// Refuse to copy a default whose names bind back into the callee's
// own ParamList — a lambda spelled in a default argument
// (`f(int l = []{ int k = 1; return k; }())`) resolves its inner names
// to declarations under that ParamList, and the copy would leave them
// pointing at the original. Such calls keep the lowerer's fill, which
// evaluates the default inside the callee's own frame.
bool references_own_params(const Node& expr, const Node& param_list) {
    if (expr.kind == NodeKind::NameRef && expr.resolved_decl
        && expr.resolved_decl->ast_node
        && subtree_contains(param_list, expr.resolved_decl->ast_node)) {
        return true;
    }
    for (const auto& c : expr.children) {
        if (c && references_own_params(*c, param_list)) return true;
    }
    return false;
}

void restamp_locations(Node& n, const Node& site) {
    n.start_loc = site.start_loc;
    n.end_loc = site.end_loc;
    for (auto& c : n.children) {
        if (c) restamp_locations(*c, site);
    }
}

// Append the omitted trailing default arguments to `call`'s own ArgList
// when one of them is location-sensitive. Ordinary defaults are left to
// the lowerer (which fills them from the callee's ParamDecls); copying
// them here only happens as the positional filler in front of the
// location-sensitive one.
void materialize_location_defaults(Node& call) {
    if (call.kind != NodeKind::CallExpr || call.children.size() < 2) return;
    const Declaration* d = call.resolved_decl;
    if (!d || !d->ast_node || !call.children[1]) return;
    Node& args = *call.children[1];
    if (args.kind != NodeKind::ArgList) return;
    const Node* pl = param_list_of(*d->ast_node);
    if (!pl) return;
    std::vector<const Node*> params;
    for (const auto& c : pl->children) {
        if (c && c->kind == NodeKind::ParamDecl) params.push_back(c.get());
    }
    const std::size_t supplied = args.children.size();
    if (supplied >= params.size()) return;
    bool needs = false;
    for (std::size_t k = supplied; k < params.size(); ++k) {
        const Node* init = param_default_init(*params[k]);
        // Not a defaulted tail: this call's arity is somebody else's
        // problem (varargs, a mis-pinned overload) — stay out of it.
        if (!init) return;
        if (references_own_params(*init, *pl)) return;
        if (default_needs_call_site(*init, 0)) needs = true;
    }
    if (!needs) return;
    for (std::size_t k = supplied; k < params.size(); ++k) {
        NodePtr copy = deep_copy(*param_default_init(*params[k]));
        restamp_locations(*copy, call);
        args.children.push_back(std::move(copy));
    }
}

// Turn the folded call `call` into its fold result WITHOUT freeing it.
// The call node can be the root of a subtree that something outside
// the tree points at by raw `Node*` — the Declaration's constraint root
// was a cached pointer to the trailing requires-clause's FIRST CHILD,
// and in a class-
// template INSTANCE (`int only() requires std::is_pointer_v<T>` in
// `S<int>`) that child is exactly the `__is_pointer(int)` call this
// pass folds. Replacing the parent's slot freed it while
// the cached root still pointed at it, and `pick_best` read the
// freed node on the next member-call resolution (a heap-use-after-free
// only ASan showed). `associated_constraints()` now reads the root out of its
// clause on every call, so that holder no longer needs the address —
// but the fold still keeps it, so no other raw holder of a folded call
// can dangle: the payload and children of `rep` move into `call`,
// the way `settle_rel_chain` (resolver.cpp) rewrites a node every
// holder can keep. A fresh serial says it is a new node to every
// `NodeKey`-keyed map, exactly as the freed-and-reallocated node did.
void overwrite_with_fold(Node& call, NodePtr rep) {
    copy_node_payload(call, *rep, CopyResolvedDecl::Yes);
    call.children = std::move(rep->children);
    call.serial = node_next_serial();
}

// Recursively walk `node`, folding each CallExpr child where the
// callee names an intrinsic. The fold rewrites the CallExpr node IN
// PLACE (`overwrite_with_fold`), so its address survives and the
// caller does NOT receive a new node. Children of the replacement are
// NOT re-walked (the result is a literal anyway). `enclosing_fn` carries the
// FuncDef name we're currently inside (or empty at namespace scope)
// so `__builtin_FUNCTION()` folds to the right text.
//
// `fold_in_defaults` folds the source-location intrinsics at their
// declaration site instead of deferring them to the call site. The
// pipeline's LAST fold turns it on as a backstop, so a default that
// never reached a resolved call site still lowers to a literal rather
// than an unlowerable `__builtin_LINE()` call. `deferred` (optional)
// is set when the walk actually left one unfolded — the backstop walk
// is skipped entirely for the usual TU that spells none.
void walk(Node& node, SymbolTable& st,
          std::string_view file_name,
          std::string_view enclosing_fn,
          const Node* enclosing_class,
          InstanceRegistry* registry,
          Diagnostics* diagnostics,
          bool fold_in_defaults,
          bool* deferred = nullptr,
          bool in_default_arg = false,
          const std::vector<LocalTypeAlias>* local_aliases = nullptr,
          Scope* enclosing_scope = nullptr) {
    // Innermost scope seen on the way down, handed to
    // `try_fold_intrinsic_call` so the fold can look names up the way
    // the source spells them. Only scope-introducing nodes (FuncDef,
    // Block, ClassDecl, NamespaceDecl, …) have one bound; every other
    // node forwards its parent's (#403).
    const RequirementParameters requirement(node);
    Scope* here_scope = enclosing_scope;
    if (Scope* own = st.scope_for(&node)) here_scope = own;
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
    // Track the enclosing ClassDecl so Tier 14's `is_accessible
    // (^^X::priv, current())` knows when the fold is firing from
    // inside X's body — in which case private members ARE
    // accessible. Outside any class (`enclosing_class` null), the
    // fold falls back to the public-only filter.
    const Node* here_class = enclosing_class;
    if (node.kind == NodeKind::ClassDecl) {
        here_class = &node;
    }
    // Block-scope `using X = …;` declarations passed so far, extended
    // in declaration order as the loop below walks them. `extended`
    // owns the copy only for a Block that actually declares one; every
    // other node just forwards the incoming list (#578).
    std::vector<LocalTypeAlias> extended;
    const std::vector<LocalTypeAlias>* here_aliases = local_aliases;
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        Node* child = node.children[i].get();
        if (!child) continue;
        // A ParamDecl's third slot is its default initializer; every
        // node under it inherits the "don't fold my location yet"
        // context.
        const bool child_in_default =
            in_default_arg || (node.kind == NodeKind::ParamDecl && i == 2);
        // `__underlying_type<E>` naming a concrete enumeration → its
        // underlying type (fold_constants.h `underlying_type_for`);
        // a dependent argument is left for the instance walk.
        if (const Node* arg = underlying_type_intrinsic_arg(*child)) {
            if (NodePtr u = underlying_type_for(*arg, st.target_info(), &st)) {
                node.children[i] = std::move(u);
                continue;
            }
        }
        // `__make_integer_seq<Tmpl, T, N>` — rewrites the TemplateId
        // into `Tmpl<T, 0, 1, …, N-1>`. The instantiation machinery
        // then picks up `Tmpl<…>` as a normal template-id with
        // concrete args. N must be a concrete IntegerLit (post
        // `fold_template_arg_constants`); dependent N is left
        // untouched and re-tried after substitution.
        const auto is_integer_seq = [](const Node& n) {
            return n.kind == NodeKind::TemplateId && n.children.size() >= 2 && n.children[0]
                && n.children[0]->kind == NodeKind::NameRef && n.children[0]->text == "__make_integer_seq";
        };
        // `make_index_sequence<std::tuple_size_v<decltype(t)>>{}`: the type of `t` is known since the last round.
        if (registry && st.tu_root() && child->kind == NodeKind::TemplateId
            && !(is_integer_seq(*child) && !child->children[1]->children.empty()
                 && child->children[1]->children.back()->kind == NodeKind::IntegerLit)) {
            instantiate_internal::expand_integer_seq(node.children[i], st, st.tu_root());
            child = node.children[i].get();
        }
        if (is_integer_seq(*child)) {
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
                const std::int64_t requested = args.children[2]->int_value;
                // The expansion materialises one IntegerLit per element,
                // so N is an allocation request from the source text. A
                // negative N is ill-formed ([intseq.make] takes a
                // non-negative N) and an absurd N used to be honoured
                // until the process was OOM-killed, which reads as a
                // compiler crash rather than a program error (#403).
                // Diagnose both, then recover by expanding the empty
                // sequence: `diagnostics_.has_errors()` already stops
                // the driver before execution, and leaving a non-
                // `__make_integer_seq` node behind keeps the later
                // fold_intrinsics rounds from re-reporting it.
                const std::int64_t kMaxSeqLength = 1 << 20;
                std::int64_t count = requested;
                if (requested < 0 || requested > kMaxSeqLength) {
                    if (diagnostics) {
                        DiagnosticLocation loc;
                        loc.line = static_cast<std::uint32_t>(
                            child->start_loc.line);
                        loc.column = static_cast<std::uint32_t>(
                            child->start_loc.column);
                        diagnostics->error(
                            loc,
                            "__make_integer_seq length "
                            + std::to_string(requested)
                            + " is out of range (must be between 0 and "
                            + std::to_string(kMaxSeqLength) + ")");
                    }
                    count = 0;
                }
                auto rep = std::make_unique<Node>();
                rep->kind = NodeKind::TemplateId;
                rep->start_loc = child->start_loc;
                rep->end_loc = child->end_loc;
                auto name = std::make_unique<Node>();
                name->kind = NodeKind::NameRef;
                name->text = tmpl_name;
                name->start_loc = child->start_loc;
                // Carry the template-template arg's binding: the
                // fresh head must stay resolvable from ANY scope
                // (the rewrite runs post-resolver; an unpinned bare
                // `integer_sequence` can't be looked up from the
                // user's call-site scope, which broke exact
                // TID-vs-TID ranking of the rewritten type — #352).
                name->resolved_decl = args.children[0]->resolved_decl;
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
            // Pull in the callee's location-sensitive defaults BEFORE
            // recursing, so the copies fold as part of this same walk
            // (and, being stamped with this call site, fold to the
            // caller's line / file / function).
            materialize_location_defaults(*child);
            // Post-order for CallExpr: recurse into the args first
            // so nested intrinsic calls (`is_variable(at(^^Foo,
            // 0))`) fold their innermost layer before we try the
            // outer. Pre-order misses this — the outer fold runs
            // with the inner still in raw CallExpr shape and bails.
            walk(*child, st, file_name, here_fn, here_class,
                  registry, diagnostics, fold_in_defaults, deferred,
                  child_in_default, here_aliases, here_scope);
            if (child_in_default && !fold_in_defaults
                && is_source_location_intrinsic(*child)) {
                if (deferred) *deferred = true;
                continue;
            }
            if (auto folded = try_fold_intrinsic_call(*child, st,
                                                      file_name, here_fn,
                                                      registry, diagnostics,
                                                      here_class,
                                                      here_aliases,
                                                      here_scope)) {
                overwrite_with_fold(*child, std::move(folded));
            }
            continue;
        }
        walk(*child, st, file_name, here_fn, here_class,
              registry, diagnostics, fold_in_defaults, deferred,
              child_in_default, here_aliases, here_scope);
        // Record a block-scope alias once its own target is walked (the
        // walk may put another node there: `using U = __underlying_type(E);`):
        // C++ requires the declaration to precede every use, so appending
        // in walk order keeps an inner `using` from shadowing an outer
        // one for the statements above it. `UsingAliasDecl` spells
        // (name, target); `TypedefDecl` spells (target, name).
        if (node.kind == NodeKind::Block
            && (child->kind == NodeKind::UsingAliasDecl
                 || child->kind == NodeKind::TypedefDecl)
            && child->children.size() >= 2
            && child->children[0] && child->children[1]) {
            const bool is_using = child->kind == NodeKind::UsingAliasDecl;
            const Node* name_n = child->children[is_using ? 0 : 1].get();
            const Node* target_n = child->children[is_using ? 1 : 0].get();
            if (name_n->kind == NodeKind::NameRef) {
                if (extended.empty() && here_aliases) extended = *here_aliases;
                extended.push_back({name_n->text, target_n});
                here_aliases = &extended;
            }
        }
    }
}

// The registry half of every fold: each non-pruned instance tree at
// index >= `from`. ONE loop for the pipeline's whole-registry passes
// (`from == 0`) and the late-instantiation funnel's tail (#2124).
// Index-based on purpose: a fold that materialises (the
// `std::meta::substitute` bridge) appends entries this walk must see.
void fold_registry_entries(SymbolTable& st, std::string_view file_name,
                           InstanceRegistry& registry,
                           Diagnostics* diagnostics, std::size_t from,
                           bool fold_in_defaults, bool* deferred) {
    const auto& entries = registry.entries();
    // The instances are written, the declarations of the root are not.
    const FoldMapWindow fold_maps(st, "fold_intrinsics");
    for (std::size_t i = from; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        if (!entry || entry->pruned || !entry->tree) continue;
        walk(*entry->tree, st, file_name, {}, nullptr, &registry,
             diagnostics, fold_in_defaults, deferred);
    }
}

}  // namespace

void fold_intrinsics_in_registry_tail(SymbolTable& st,
                                      std::string_view file_name,
                                      InstanceRegistry& registry,
                                      Diagnostics* diagnostics,
                                      std::size_t from, bool final_pass) {
    FinalFoldScope final_fold(final_pass);
    bool deferred = false;
    fold_registry_entries(st, file_name, registry, diagnostics, from,
                          /*fold_in_defaults=*/false, &deferred);
    if (final_pass && deferred) {
        fold_registry_entries(st, file_name, registry, diagnostics, from,
                              /*fold_in_defaults=*/true, nullptr);
    }
}

void fold_intrinsics(Node& root, SymbolTable& st,
                     std::string_view file_name,
                     InstanceRegistry* registry,
                     Diagnostics* diagnostics,
                     bool final_pass) {
    FinalFoldScope final_fold(final_pass);
    // A `reduce_member_alias_args(root, st)` used to run here so the
    // alias-shaped TYPE args of intrinsic calls and template-arg lists
    // (`__is_convertible_to(T, common_reference_t<T, U>)`, fresh from a
    // var-template/concept inline) reduced before the peels below read
    // them structurally (#494).
    // C-5 (instance-aliases.md §4): this pre-reduction was RETIRED on
    // measurement — the A9 recipe, one site at a time, 0 diffs on the
    // 1567-file unit+probe capture and 0 on the 373-file std capture
    // (`CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`), and
    // `[key-stat]` unmoved on the three probes. The ONE surviving
    // caller is the `reduce_member_alias_args` STEP in
    // `Compiler::run_pipeline` (compiler.cpp), which by itself
    // reproduces every capture byte for byte; without it four
    // `static_assert`s of tests/unit/tree_interp/
    // {member_alias_as_template_arg,partial_spec_alias_pack_identity}
    // fail (#494's shape), so the STEP stays.
    bool deferred = false;
    walk(root, st, file_name, {}, nullptr, registry, diagnostics,
         /*fold_in_defaults=*/false, &deferred);
    // Materialised template instances live off-tree in the registry;
    // their bodies need the same fold so calls like `__is_integral(T)`
    // — which bailed at the pre-instantiate pass because T was
    // dependent — get rewritten now that the substitution has
    // replaced T with a concrete type.
    if (registry) {
        fold_registry_entries(st, file_name, *registry, diagnostics, 0,
                              /*fold_in_defaults=*/false, &deferred);
    }
    // Backstop, last pass only: a location-sensitive default that no
    // resolved call site materialised (an uncalled function, a call the
    // resolver never pinned) folds at its declaration site rather than
    // reaching the lowerer as a bare `__builtin_LINE()` call. Runs after
    // the deferring walk above so it can only ever see leftovers.
    if (final_pass && deferred) {
        walk(root, st, file_name, {}, nullptr, registry, diagnostics,
             /*fold_in_defaults=*/true);
        if (registry) {
            fold_registry_entries(st, file_name, *registry, diagnostics, 0,
                                  /*fold_in_defaults=*/true, nullptr);
        }
    }
}

namespace {
// --- #2300 T4 review B1: the facts the ABI's layout POD rule reads ------
//
// The rule itself — which of these make a class "non-POD for the purpose
// of layout" — is the C++ ABI's (target/itanium_cxx_abi.cpp
// `itanium_pod_for_layout`: the rule g++ and clang implement); this only
// states what the class DECLARES. Before the review the rule lived here
// as arm64 Darwin's C++11-POD reading (standard-layout && trivial,
// verified against Apple clang), which is not Itanium's on Linux: a class
// with a base or with only private members is standard-layout and
// trivial, but not POD for layout there, so g++ and clang lend its tail
// padding to a derived class.

// The class's own name, as its constructors and a copy parameter spell
// it — the head of `S` / `S<int>` — or empty.
std::string_view layout_class_head(const Declaration* d) {
    if (!d || !d->ast_node || d->ast_node->children.empty()) return {};
    const Node* n = d->ast_node->children[0].get();
    if (n && n->kind == NodeKind::TemplateId && !n->children.empty()) {
        n = n->children[0].get();
    }
    if (!n || n->kind != NodeKind::NameRef) return {};
    std::string_view t = n->text;
    const std::size_t lt = t.find('<');
    return lt == std::string_view::npos ? t : t.substr(0, lt);
}

// The ParamList of a ctor / function node, or null.
const Node* layout_param_list(const Node& fn) {
    for (const auto& c : fn.children) {
        if (c && c->kind == NodeKind::ParamList) return c.get();
    }
    return nullptr;
}

// A COPY assignment's parameter ([class.copy.assign]/1): exactly one
// parameter whose type, through cv and an LVALUE reference, names the
// class itself — `X`, `X&`, `const X&`; `X&&` is the move assignment.
bool layout_param_is_copy_of_self(const Node* params, std::string_view head) {
    if (!params || head.empty() || params->children.size() != 1) {
        return false;
    }
    const Node* pd = params->children[0].get();
    if (!pd || pd->kind != NodeKind::ParamDecl || pd->children.empty()) {
        return false;
    }
    const Node* t = pd->children[0].get();
    for (int k = 0; t && k < 4; ++k) {
        if (t->kind == NodeKind::ReferenceType
            && t->punct_id == PunctuatorId::LogicalAnd) {
            return false;
        }
        if ((t->kind == NodeKind::ReferenceType
             || t->kind == NodeKind::QualifiedType)
            && !t->children.empty()) {
            t = t->children[0].get();
        } else {
            break;
        }
    }
    if (t && t->kind == NodeKind::TemplateId && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->kind != NodeKind::NameRef) return false;
    std::string_view nm = t->text;
    const std::size_t lt = nm.find('<');
    if (lt != std::string_view::npos) nm = nm.substr(0, lt);
    return nm == head;
}

// A data member's declared type is a reference, through cv and pinned
// aliases (`using R = int&; R r;`).
bool member_type_is_reference(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::ReferenceType) return true;
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        const Node* a = value_category::alias_hop_through_pin(t);
        if (!a) return false;
        t = a;
    }
    return false;
}

bool is_anonymous_member_decl(const Node& m) {
    return m.kind == NodeKind::ClassDecl && !m.children.empty()
           && m.children.front()
           && m.children.front()->kind == NodeKind::ClassBody;
}

// `closure`: the class is a closure type, whose data members lower_lambdas
// synthesised from the captures — an init-capture's initialiser lands as
// a default member initializer there, which is no fact of the closure's
// declaration (g++ lays `[a = 1, c = (char)2]` out as it lays `[a, c]`:
// POD; review N-c).
void collect_decl_facts(const Node& body, KeywordId access,
                        std::string_view head, target::ClassDeclFacts& f,
                        int depth, bool closure) {
    if (depth > 16) return;
    for (const auto& c : body.children) {
        if (!c) continue;
        if (c->kind == NodeKind::AccessSpec) {
            if (c->keyword_id == KeywordId::Public
                || c->keyword_id == KeywordId::Private
                || c->keyword_id == KeywordId::Protected) {
                access = c->keyword_id;
            }
            continue;
        }
        if (const Node* dm = ast_helpers::nonstatic_data_member(c.get())) {
            if (access != KeywordId::Public) f.nonpublic_data_member = true;
            if (!dm->children.empty()
                && member_type_is_reference(dm->children[0].get())) {
                f.reference_member = true;
            }
            const std::size_t init_idx =
                dm->kind == NodeKind::BitFieldDecl ? 3 : 2;
            if (dm->children.size() > init_idx && dm->children[init_idx]
                && !closure) {
                f.default_member_initializer = true;
            }
            continue;
        }
        const Node* m = peel_member(c.get());
        if (!m) continue;
        if (is_anonymous_member_decl(*m)) {
            // [class.union.anon]: its members are members of the class,
            // in the section the anonymous member is declared in.
            collect_decl_facts(*m->children.front(), access, head, f,
                               depth + 1, closure);
            continue;
        }
        if (m->kind == NodeKind::TemplateDecl) {
            // A constructor TEMPLATE is a user-declared constructor; an
            // `operator=` template is never a copy assignment.
            const Node* t = m->children.empty()
                                ? nullptr : peel_member(m->children.back().get());
            if (t && is_ctor_node(*t)) f.user_declared_ctor = true;
            continue;
        }
        const bool user_provided = !m->is_defaulted && !m->is_deleted;
        if (is_ctor_node(*m)) {
            f.user_declared_ctor = true;
            continue;
        }
        if (is_dtor_node(*m)) {
            if (user_provided) f.user_provided_dtor = true;
            continue;
        }
        if ((m->kind == NodeKind::FuncDecl || m->kind == NodeKind::FuncDef)
            && user_provided) {
            const Node* op = nullptr;
            for (const auto& k : m->children) {
                if (k && k->kind == NodeKind::OperatorName) {
                    op = k.get();
                    break;
                }
            }
            if (op && op->punct_id == PunctuatorId::Assign
                && layout_param_is_copy_of_self(layout_param_list(*m), head)) {
                f.user_provided_copy_assign = true;
            }
        }
    }
}
}  // namespace

target::ClassDeclFacts class_decl_facts(const Declaration* d, SymbolTable& st) {
    (void)st;
    target::ClassDeclFacts f;
    const Node* body = d ? class_body_of(d) : nullptr;
    if (!body) return f;
    const bool closure = d->ast_node && is_closure_class_decl(*d->ast_node);
    collect_decl_facts(*body, default_member_access(*body), layout_class_head(d),
                       f, 0, closure);
    return f;
}

std::optional<MovingTemplate> moving_template(const Declaration* cls, bool assign, bool is_const, SymbolTable& st) {
    if (!cls) return std::nullopt;
    const CopyabilityState state = copyability_state(cls, st, 0);
    if (!state.known) return std::nullopt;
    return moving_template_of(*cls, state, assign, is_const ? 1u : 0u, st);
}

ImplicitAssignmentSignatures implicit_assignment_signatures(const Declaration* cls, SymbolTable& st) {
    ImplicitAssignmentSignatures result;
    if (!cls || cls->is_template || cls->is_dependent) return result;
    const auto state = copyability_state(cls, st, 0);
    if (!state.known) return result;
    const auto index = [](CopyOperation op) { return static_cast<std::size_t>(op); };
    const auto& copy = state.operations[index(CopyOperation::CopyAssign)].front();
    bool suppress_move = false;
    for (const auto& overloads : state.operations)
        for (const auto& op : overloads) suppress_move |= op.declared;
    result.shape_known = true;
    result.copy_present = !copy.declared;
    result.copy_const = (copy.parameter_cv & 1u) != 0;
    result.move_suppressed = suppress_move;
    if (!state.assignment_proof_known) return result;   // the shape alone (#2839)
    result.known = true;
    result.copy_deleted = !copy.eligible;
    const auto& move = state.operations[index(CopyOperation::MoveAssign)].front();
    result.move_present = !suppress_move && move.eligible;
    return result;
}

AssignmentOperatorFacts assignment_operator_facts(const Declaration* cls, SymbolTable& st) {
    AssignmentOperatorFacts result;
    if (!cls || cls->is_template || cls->is_dependent) return result;
    const auto state = copyability_state(cls, st, 0);
    result.pending = state.pending && !t_final_fold;
    if (!state.known) return result;
    const auto index = [](CopyOperation op) { return static_cast<std::size_t>(op); };
    const auto& copies = state.operations[index(CopyOperation::CopyAssign)];
    const auto& moves = state.operations[index(CopyOperation::MoveAssign)];
    if (copies.empty() || moves.empty()) return result;
    result.known = true;
    const auto& copy = copies.front();
    result.implicit_copy_declared = !copy.declared;
    result.implicit_copy_const = (copy.parameter_cv & 1u) != 0;
    result.implicit_copy_deleted = !copy.declared && !copy.eligible;
    const auto& move = moves.front();
    result.implicit_move_usable = !move.declared && move.eligible;
    for (const auto& op : copies) {
        if (op.declared && op.viable && op.defaulted && !op.eligible) result.defaulted_copy_deleted = true;
        if (op.viable && op.defaulted && !op.trivial) result.copy_trivial = false;
    }
    for (const auto& op : moves) {
        if (op.declared && op.viable && op.defaulted && !op.eligible) result.defaulted_move_deleted = true;
        if (op.viable && op.defaulted && !op.trivial) result.move_trivial = false;
    }
    return result;
}

ConstructorFacts constructor_facts(const Declaration* cls, SymbolTable& st) {
    ConstructorFacts result;
    if (!cls || cls->is_template || cls->is_dependent) return result;
    const auto state = copyability_state(cls, st, 0);
    result.pending = state.pending && !t_final_fold;
    if (!state.known) return result;
    const auto index = [](CopyOperation op) { return static_cast<std::size_t>(op); };
    const auto& copies = state.operations[index(CopyOperation::CopyCtor)];
    const auto& moves = state.operations[index(CopyOperation::MoveCtor)];
    if (copies.empty() || moves.empty()) return result;
    result.known = true;
    const auto& copy = copies.front();
    result.implicit_copy_declared = !copy.declared;
    result.implicit_copy_const = (copy.parameter_cv & 1u) != 0;
    result.implicit_copy_deleted = !copy.declared && !copy.eligible;
    const auto& move = moves.front();
    result.implicit_move_usable = !move.declared && move.eligible;
    for (const auto& op : copies) {
        if (op.declared && op.viable && op.defaulted && !op.eligible) result.defaulted_copy_deleted = true;
        if (op.viable && op.defaulted && !op.trivial) result.copy_trivial = false;
    }
    for (const auto& op : moves) {
        if (op.declared && op.viable && op.defaulted && !op.eligible) result.defaulted_move_deleted = true;
        if (op.viable && op.defaulted && !op.trivial) result.move_trivial = false;
    }
    return result;
}

DestructorFacts destructor_facts(const Declaration* cls, SymbolTable& st) {
    DestructorFacts result;
    const Node* const body = class_body_of(cls);
    if (!body || cls->is_template || cls->is_dependent) return result;
    const std::optional<bool> callable = class_nothrow_destructible(cls, st, 0, KeywordId::Public, false, cls);
    if (!callable) return result;
    result.known = true;
    result.deleted = !*callable;
    KeywordId access = default_member_access(*body);
    std::size_t declared = 0;
    for (const auto& child : body->children) {
        if (child && child->kind == NodeKind::AccessSpec) access = child->keyword_id;
        const Node* const fn = child ? peel_member(child.get()) : nullptr;
        if (!fn || !is_dtor_node(*fn)) continue;
        result.access = access;
        result.declared_deleted = fn->is_deleted;
        ++declared;
    }
    // Which of several prospective ones it is ([class.dtor]/4) is not asked here.
    if (declared > 1) result.access = KeywordId::Public;
    return result;
}

}  // namespace semantics
