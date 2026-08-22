#include "semantics/resolve_auto.h"

#include "parser/ast.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <utility>

namespace {

bool is_auto_builtin(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// `decltype(auto)` shape: DecltypeExpr whose single child is bare auto.
// Preserves value category per [dcl.spec.auto.deduct]/5.2 —
// `is_lvalue_expr` below classifies the initializer so the inferred
// type can be wrapped in a `ReferenceType` when init is an lvalue.
bool is_decltype_auto(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        && n.children.size() == 1
        && is_auto_builtin(*n.children[0]);
}

// Conservative AST-shape lvalue classification — covers the common
// shapes that drive `decltype(auto)` deduction. Anything not on the
// list is treated as a prvalue (so the inferred type is taken as-is
// without a reference wrap). Function-call expressions are prvalues
// unless overload resolution annotated them with a reference return
// type, which `infer_type` already surfaces.
bool is_lvalue_expr(const Node& e) {
    switch (e.kind) {
        case NodeKind::NameRef:
        case NodeKind::SubscriptExpr:
        case NodeKind::ThisExpr:
            return true;
        case NodeKind::UnaryOp:
            // `*p` yields an lvalue. Prefix `++` / `--` too —
            // postfix returns a prvalue.
            if (e.punct_id == PunctuatorId::Star) return true;
            if (e.punct_id == PunctuatorId::PlusPlus
                || e.punct_id == PunctuatorId::MinusMinus) {
                return true;
            }
            return false;
        case NodeKind::ParenExpr:
            return !e.children.empty() && is_lvalue_expr(*e.children[0]);
        case NodeKind::MemberAccess:
            // `obj.field` / `ptr->field` — lvalue when the field
            // resolves to a data member.
            return true;
        default:
            return false;
    }
}

// [dcl.type.decltype]/1: an UNPARENTHESIZED id-expression or class
// member access names an entity, so `decltype` yields that entity's
// declared type — no reference wrap even though the expression is an
// lvalue. Every other lvalue operand yields `T&`.
//
// BOTH `decltype(auto)` legs go through this (#818). The var-decl leg
// used to skip it and wrap a bare NameRef too, so
// `decltype(auto) d = ci;` deduced `const int&` where the standard
// says `const int` — and the reference was not a cosmetic difference:
// `decltype(auto) e = mi; e = 9;` wrote through to `mi`, which is the
// opposite of what the declaration means. Reproducing the
// initializer's declared type EXACTLY is the entire difference from
// plain `auto`, so the two legs must not disagree about it.
bool decltype_names_an_entity(const Node& e) {
    return e.kind == NodeKind::NameRef
        || e.kind == NodeKind::QualifiedName
        || e.kind == NodeKind::MemberAccess;
}

// True iff the `auto`-anchor wrapper chain contains a
// `ReferenceType`, i.e. the user wrote `auto&` / `auto&&` /
// `const auto&` etc. — anything where the wrapper supplies the
// reference binding. Used to decide which deduction-decay strength
// applies before splicing.
bool wrapper_chain_has_reference(const Node& t) {
    if (t.kind == NodeKind::ReferenceType) return true;
    if (t.kind == NodeKind::QualifiedType
        && !t.children.empty()) {
        return wrapper_chain_has_reference(*t.children[0]);
    }
    return false;
}

// Strip exactly one top-level `ReferenceType` wrapper from a type.
// Used when splicing into an `auto&` / `const auto&` anchor: the
// wrapper supplies the reference, so the deduced T should be the
// referent (cv preserved per the reference-binding rules).
NodePtr strip_top_reference(NodePtr t) {
    if (t && t->kind == NodeKind::ReferenceType
        && t->children.size() == 1) {
        return std::move(t->children[0]);
    }
    return t;
}

// Apply [dcl.spec.auto.deduct]/(5.1) deduction rules to a freshly-
// inferred initializer type when the user wrote bare `auto` (no
// reference / cv-qualifier wrappers around it). Strip top-level
// references, strip top-level cv, decay arrays to pointers, decay
// functions to function-pointers. `decltype(auto)` and wrapper
// variants (`auto&` / `const auto` / `const auto&`) bypass this —
// the wrapper itself supplies the binding/qualification.
NodePtr decay_auto_inference(NodePtr t) {
    if (!t) return t;
    // Reference → referent.
    if (t->kind == NodeKind::ReferenceType
        && t->children.size() == 1) {
        return decay_auto_inference(std::move(t->children[0]));
    }
    // CV qualifier → unqualified.
    if (t->kind == NodeKind::QualifiedType
        && t->children.size() == 1) {
        return decay_auto_inference(std::move(t->children[0]));
    }
    // Array T[N] → T*.
    if (t->kind == NodeKind::ArrayType
        && !t->children.empty()) {
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = t->start_loc;
        ptr->end_loc = t->end_loc;
        ptr->children.push_back(decay_auto_inference(
            std::move(t->children[0])));
        return ptr;
    }
    // Function R(Args) → pointer-to-function R(*)(Args).
    if (t->kind == NodeKind::FunctionType) {
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = t->start_loc;
        ptr->end_loc = t->end_loc;
        ptr->children.push_back(std::move(t));
        return ptr;
    }
    return t;
}

// Detect whether `t` contains an `auto`-anchor — i.e. is either bare
// `BuiltinType auto`, `decltype(auto)`, or a chain of `ReferenceType`
// / `QualifiedType` / `PointerType` wrappers ending in one of those.
// Enables resolving the qualifier variants (`auto&`, `const auto`,
// `const auto&`), the pointer variant `auto*`, and the C++14
// `decltype(auto)` placeholder.
bool contains_auto_anchor(const Node& t) {
    if (is_auto_builtin(t)) return true;
    if (is_decltype_auto(t)) return true;
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType) {
        if (!t.children.empty()) {
            return contains_auto_anchor(*t.children[0]);
        }
    }
    return false;
}

// Replace the `BuiltinType auto` anchor inside a wrapper chain with
// `inferred`. The wrapper chain (`auto&`, `const auto`, `const
// auto&`, `auto*`) stays intact so the variable keeps the user-
// written reference / cv-qualifier / pointer shape. Returns true
// when a replacement happened. Caller handles the bare-auto case
// (no wrappers) by swapping `inferred` into the parent's slot
// directly. For `auto*`, the caller is responsible for peeling one
// pointer level off the inferred initializer type (so that
// `auto* p = new T(...)` deduces `auto = T`, not `auto = T*`).
bool splice_auto_anchor(Node& t, NodePtr inferred) {
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType) {
        if (t.children.empty()) return false;
        if (is_auto_builtin(*t.children[0])
            || is_decltype_auto(*t.children[0])) {
            t.children[0] = std::move(inferred);
            return true;
        }
        return splice_auto_anchor(*t.children[0], std::move(inferred));
    }
    return false;
}

// True iff the auto-anchor sits inside a `PointerType` wrapper
// chain (`auto*` / `const auto*` / `auto* const`). Used to drive
// the [dcl.spec.auto.deduct]/(5.1) "T*" deduction step — strip one
// pointer layer from the initializer type so the auto binds to the
// pointee.
bool wrapper_chain_has_pointer(const Node& t) {
    if (t.kind == NodeKind::PointerType) return true;
    if ((t.kind == NodeKind::ReferenceType
          || t.kind == NodeKind::QualifiedType)
        && !t.children.empty()) {
        return wrapper_chain_has_pointer(*t.children[0]);
    }
    return false;
}

// Walk into a function body for return statements that carry an
// expression. Function-try-block bodies aren't supported here yet.
// Returns up to `limit` return-operand pointers in source order.
void collect_returns(const Node& body, std::vector<const Node*>& out) {
    if (body.kind != NodeKind::Block) return;
    for (const auto& c : body.children) {
        if (c->kind == NodeKind::ReturnStmt && !c->children.empty()) {
            out.push_back(c->children[0].get());
        }
    }
}

// True when the inferred type still mentions a name the
// instantiator has marked dependent (an un-substituted template
// parameter, e.g. `transform_view<vector<int>, F>` inferred from the
// PRIMARY `__transform_closure<F>::operator()`'s return type before
// the picker re-pinned the call to the `<__lambda_19>` instance).
//
// Writing that into the `auto` slot is permanent: the slot stops
// being `auto`, so the later resolve hops — which do have the
// substituted instance — never get to correct it, and the lowerer
// ends up with a type it cannot spell a canonical name for
// (`(Local tv ?)` → "member-call on non-class type"). Leaving the
// `auto` in place costs one more hop and keeps the slot open. #268.
bool mentions_dependent_name(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && mentions_dependent_name(*c)) return true;
    }
    return false;
}

// #577 — both resolvers report whether they actually deduced
// something, so the CB-200 residual loop can count auto-progress in
// its break condition. Once deduced, the type no longer contains an
// auto anchor, so a re-walk reports false — the count is monotone
// and cannot keep the fixpoint loop alive spuriously. That monotony
// holds ONLY because of the contains_auto_anchor guard on the
// inferred type below: without it, `auto v = g();` with g's own
// `auto` return still undeduced infers to `auto`, the splice swaps
// `auto` for `auto`, and the site "succeeds" again every round —
// the exact self-confirming counter that made the first #577 landing
// non-convergent on big std TUs (night-7).
bool resolve_var_decl(Node& vd, SymbolTable& st, const Scope* scope,
                      const InstanceRegistry* reg) {
    if (vd.children.size() < 3) return false;
    Node& type = *vd.children[0];
    if (!contains_auto_anchor(type)) return false;
    const Node& init = *vd.children[2];
    NodePtr inferred = infer_type(init, st, scope, reg);
    if (!inferred) return false;
    if (mentions_dependent_name(*inferred)) return false;
    // #577 — an inferred type that still contains an `auto` anchor is
    // a non-answer (e.g. the initializer calls a function whose own
    // return type hasn't been deduced yet). Splicing it would swap
    // `auto` for `auto` while reporting progress — the CB-200 loop's
    // break condition counts that as forward motion forever (the
    // night-7 non-convergence). Leave the slot open for a later hop.
    if (contains_auto_anchor(*inferred)) return false;
    // Template-style deduction per [dcl.spec.auto.deduct]:
    //   - bare `auto` / non-reference wrapper (`const auto`): full
    //     decay — strip top-level ref + cv, decay arrays / functions.
    //   - reference wrapper (`auto&`, `const auto&`): strip outer
    //     reference only — the wrapper supplies the binding and cv
    //     of the referent is preserved.
    //   - `decltype(auto)`: preserve value category — wrap the
    //     inferred type in `ReferenceType` when init is an lvalue
    //     (and the inference didn't already produce a reference).
    if (is_decltype_auto(type)) {
        // [dcl.type.decltype]/1, same rule as the return-type leg
        // (#628, #818): a bare id-expression / member access NAMES an
        // entity, so the deduced type is that entity's declared type
        // — `const int` for `decltype(auto) d = ci;`, not `const int&`.
        // Only a non-naming lvalue (`(ci)`, `arr[0]`, `*p`) yields
        // `T&`.
        if (!decltype_names_an_entity(init)
            && is_lvalue_expr(init)
            && inferred->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            // The written `&` spelling, so consumers that read the
            // punctuator back (`value_category::is_lvalue_ref_type`,
            // `types_equal` against a written `T&`) cannot tell a
            // synthesised reference from a declared one.
            ref->punct_id = PunctuatorId::Amp;
            ref->start_loc = inferred->start_loc;
            ref->end_loc = inferred->end_loc;
            ref->children.push_back(std::move(inferred));
            inferred = std::move(ref);
        }
    } else if (wrapper_chain_has_reference(type)) {
        inferred = strip_top_reference(std::move(inferred));
    } else if (wrapper_chain_has_pointer(type)) {
        // `auto* p = …` per [dcl.spec.auto.deduct]/(5.1):
        // deduction proceeds against a `T*` pattern, so we strip
        // one pointer layer from the initializer's inferred type
        // and splice the pointee into the auto slot. The user's
        // `*` (and any surrounding cv) stays on the declaration.
        if (inferred->kind == NodeKind::PointerType
            && !inferred->children.empty()) {
            inferred = std::move(inferred->children[0]);
        } else {
            // Initializer didn't yield a pointer type — leave the
            // declaration un-deduced so downstream lowering surfaces
            // a clean diagnostic instead of an internally-consistent
            // wrong type.
            return false;
        }
    } else {
        inferred = decay_auto_inference(std::move(inferred));
    }
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        vd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
    return true;
}

bool resolve_func_def(Node& fd, SymbolTable& st, const Scope* outer_scope,
                      const InstanceRegistry* reg) {
    if (fd.children.size() < 4) return false;
    Node& type = *fd.children[0];
    if (!contains_auto_anchor(type)) return false;
    const Node& body = *fd.children[3];
    std::vector<const Node*> returns;
    collect_returns(body, returns);
    if (returns.empty()) return false;
    const Scope* body_scope = st.scope_for(&body);
    if (!body_scope) body_scope = outer_scope;
    NodePtr inferred = infer_type(*returns.front(), st, body_scope, reg);
    if (!inferred) return false;
    // #577 — same guard as resolve_var_decl: `return g();` where g's
    // own `auto` return isn't deduced yet infers to `auto` — splicing
    // that is a self-confirming no-op that keeps the fixpoint loop
    // reporting progress forever.
    if (contains_auto_anchor(*inferred)) return false;
    // Consistency: every additional return statement must infer to a
    // structurally-equal type. If any disagrees we leave the auto
    // unresolved — that surfaces the conflict in downstream consumers
    // instead of silently picking the first one. The check uses the
    // existing `types_equal` machinery.
    for (std::size_t i = 1; i < returns.size(); ++i) {
        NodePtr other = infer_type(*returns[i], st, body_scope, reg);
        if (!other) return false;
        if (!types_equal(*inferred, *other)) return false;
    }
    // Same decay rule as for var-decl auto.
    if (is_decltype_auto(type)) {
        // `decltype(auto) f() { return (g); }` deduces `int&` —
        // the parenthesized operand is an lvalue, not an entity name,
        // so [dcl.type.decltype]/1 gives `T&`. `return g;` (bare
        // id-expression) stays `int`. #628.
        if (!decltype_names_an_entity(*returns.front())
            && is_lvalue_expr(*returns.front())
            && inferred->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            // Same reason as the var-decl leg (#818): spell the `&`
            // so a synthesised reference reads back like a written one.
            ref->punct_id = PunctuatorId::Amp;
            ref->start_loc = inferred->start_loc;
            ref->end_loc = inferred->end_loc;
            ref->children.push_back(std::move(inferred));
            inferred = std::move(ref);
        }
    } else if (wrapper_chain_has_reference(type)) {
        inferred = strip_top_reference(std::move(inferred));
    } else {
        inferred = decay_auto_inference(std::move(inferred));
    }
    if (is_auto_builtin(type) || is_decltype_auto(type)) {
        fd.children[0] = std::move(inferred);
    } else {
        splice_auto_anchor(type, std::move(inferred));
    }
    return true;
}

// Walk threads the enclosing scope down so VarDecls (which aren't
// scope-bound themselves) can look up names in their containing
// Block / FuncDef / NamespaceDecl scope. Whenever a node carries its
// own scope binding (Block, FuncDef body, ClassDecl, …), that scope
// becomes the enclosing scope for its children.
int walk(Node& n, SymbolTable& st, const Scope* current,
         const InstanceRegistry* reg) {
    int changed = 0;
    if (n.kind == NodeKind::VarDecl) {
        if (resolve_var_decl(n, st, current, reg)) ++changed;
    } else if (n.kind == NodeKind::FuncDef) {
        if (resolve_func_def(n, st, current, reg)) ++changed;
    }
    const Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) changed += walk(*c, st, child_scope, reg);
    }
    return changed;
}

}  // namespace

int resolve_auto_types(SymbolTable& st, Node& root) {
    return walk(root, st, &st.root(), nullptr);
}

int resolve_auto_types_with_instances(SymbolTable& st, Node& root,
                                        InstanceRegistry& registry) {
    int changed = walk(root, st, &st.root(), &registry);
    // Snapshot the size up front — a walk that triggers new
    // instantiation could extend the registry; mirrors
    // `mark_dependent_names_with_instances`.
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        changed += walk(*inst->tree, st, &st.root(), &registry);
    }
    return changed;
}
