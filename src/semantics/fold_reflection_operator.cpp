#include "semantics/fold_reflection_operator.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace semantics {

namespace {

// Resolve a type-id / id-expression / namespace-name operand to its
// Declaration. NameRef and QualifiedName operands typically already
// have `resolved_decl` populated by `mark_dependent_names`; the leaf
// of a QualifiedName is what we want for either case.
const Declaration* resolve_operand(const Node& operand) {
    if (operand.kind == NodeKind::NameRef) {
        return operand.resolved_decl;
    }
    if (operand.kind == NodeKind::QualifiedName
        && !operand.children.empty()) {
        // Prefer the QualifiedName's own resolved_decl (set by the
        // post-substitute QualifiedName re-lookup in
        // `mark_dependent_names`); fall back to the leaf NameRef's.
        if (operand.resolved_decl) return operand.resolved_decl;
        const Node& leaf = *operand.children.back();
        if (leaf.kind == NodeKind::NameRef) return leaf.resolved_decl;
    }
    if (operand.kind == NodeKind::TemplateId
        && !operand.children.empty()) {
        // For `^^Tmpl<args>` the head NameRef carries the primary
        // template's resolved_decl.
        const Node& head = *operand.children[0];
        if (head.kind == NodeKind::NameRef) return head.resolved_decl;
        if (head.kind == NodeKind::QualifiedName
            && !head.children.empty()) {
            if (head.resolved_decl) return head.resolved_decl;
            const Node& leaf = *head.children.back();
            if (leaf.kind == NodeKind::NameRef) return leaf.resolved_decl;
        }
    }
    // Type-shape operands like `BuiltinType int`, `PointerType *`,
    // `ReferenceType &` don't name an entity directly — the type's
    // "identity" lives in the keyword_id / structural shape. Tier 3
    // `name_of` / `type_of` reads the operand subtree directly.
    return nullptr;
}

void walk(Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::ReflectionExpr
        && !n.children.empty()) {
        const Node& operand = *n.children[0];
        if (const Declaration* d = resolve_operand(operand)) {
            n.resolved_decl = d;
        }
        // Register the reflected entity in the per-module
        // reflection registry. The returned id is the runtime
        // payload that `^^X` lowers to (`info{id}`); future
        // metafunctions dispatched at runtime resolve back through
        // `SymbolTable::reflection_lookup(id)`. Builtin-type
        // operands (`^^int`, `^^unsigned long`, …) have no
        // `Declaration*`, so we key them by their structural
        // identity (KeywordId + type_modifiers) into a parallel
        // sub-registry so `^^int == ^^int` is true and
        // `^^int != ^^char` survives runtime comparison.
        if (n.resolved_decl) {
            n.int_value = static_cast<std::int64_t>(
                st.register_reflection(n.resolved_decl));
        } else if (operand.kind == NodeKind::BuiltinType) {
            n.int_value = static_cast<std::int64_t>(
                st.register_builtin_reflection(
                    static_cast<std::uint32_t>(operand.keyword_id),
                    // #1872: `^^int == ^^signed int` — key the
                    // IDENTITY bits, never the written ones.
                    static_cast<std::uint32_t>(builtin_identity_modifiers(
                        operand.keyword_id, operand.type_modifiers))));
        } else {
            // Other Declaration-less operand shapes (`^^::`,
            // unresolved names) keep id 0 — the null-reflection
            // sentinel.
            n.int_value = 0;
        }
        // Don't descend into the operand — type-position children
        // (e.g. `^^int`) and id-expressions look like ordinary
        // syntax to mark_dependent_names, but having them re-walked
        // by downstream passes via this same walker would double-
        // process them. The operand stays as a passive AST child.
        return;
    }
    for (auto& c : n.children) {
        if (c) walk(*c, st);
    }
}

// True iff `n` is `^^operand` — the only inner-splicer shape we
// recognise today. Other shapes (info-typed variables, function
// returns) defer.
bool is_reflection_expr(const Node& n) {
    return n.kind == NodeKind::ReflectionExpr;
}

// Build the replacement node for a splicer of a ReflectionExpr.
// Mostly mirrors the operand's grammatical role:
//   - Builtin type (`^^int`)        → deep-copy of the BuiltinType
//   - NameRef-of-entity (`^^foo`)   → fresh NameRef("foo") with
//                                     resolved_decl pinned
//   - QualifiedName / TemplateId    → deep-copy of the operand
NodePtr build_splice_replacement(const Node& splice,
                                  const Node& refl) {
    if (refl.children.empty()) return nullptr;
    const Node& operand = *refl.children[0];

    auto wrap_loc = [&](NodePtr n) {
        if (n) {
            n->start_loc = splice.start_loc;
            n->end_loc = splice.end_loc;
        }
        return n;
    };

    if (operand.kind == NodeKind::BuiltinType
        || operand.kind == NodeKind::PointerType
        || operand.kind == NodeKind::ReferenceType
        || operand.kind == NodeKind::QualifiedType
        || operand.kind == NodeKind::TemplateId
        || operand.kind == NodeKind::QualifiedName) {
        return wrap_loc(deep_copy(operand));
    }

    if (operand.kind == NodeKind::NameRef) {
        auto out = std::make_unique<Node>();
        out->kind = NodeKind::NameRef;
        out->text = operand.text;
        out->resolved_decl = refl.resolved_decl
            ? refl.resolved_decl : operand.resolved_decl;
        out->start_loc = splice.start_loc;
        out->end_loc = splice.end_loc;
        return out;
    }

    return nullptr;
}

// In-place rewrite of `n` (a SpliceExpr node) to the
// replacement's shape. The walker calls this so the parent's
// child-slot keeps pointing at the same Node object, just with a
// new identity.
void rewrite_in_place(Node& n, NodePtr repl) {
    if (!repl) return;
    NodePtr stash = std::move(repl);
    n.kind = stash->kind;
    n.text = stash->text;
    n.keyword_id = stash->keyword_id;
    n.punct_id = stash->punct_id;
    n.int_value = stash->int_value;
    n.float_value = stash->float_value;
    n.resolved_decl = stash->resolved_decl;
    n.children = std::move(stash->children);
}

void walk_splice(Node& n) {
    for (auto& c : n.children) {
        if (c) walk_splice(*c);
    }
    if (n.kind == NodeKind::SpliceExpr
        && !n.children.empty()
        && is_reflection_expr(*n.children[0])) {
        NodePtr repl = build_splice_replacement(n, *n.children[0]);
        rewrite_in_place(n, std::move(repl));
    }
}

}  // namespace

void fold_reflection_operator(Node& root, SymbolTable& st) {
    walk(root, st);
}

void fold_splicer(Node& root, SymbolTable& /*st*/) {
    walk_splice(root);
}

}  // namespace semantics
