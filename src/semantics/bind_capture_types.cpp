#include "semantics/bind_capture_types.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

namespace {

bool is_auto_builtin(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// Look up `name` in the scope chain rooted at `from`, returning the
// first hit that owns a usable type slot. Used to find the outer
// variable behind a capture so we can splice its type into the
// closure-class field.
const Node* outer_type_for_name(std::string_view name, Scope* from,
                                  SymbolTable& st) {
    LookupRequest req;
    req.path = {name};
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Variable) continue;
        if (d->synthesized_type) return d->synthesized_type.get();
        if (d->ast_node
            && (d->ast_node->kind == NodeKind::VarDecl
                 || d->ast_node->kind == NodeKind::ParamDecl
                 || d->ast_node->kind == NodeKind::FieldDecl)
            && !d->ast_node->children.empty()) {
            return d->ast_node->children[0].get();
        }
    }
    return nullptr;
}

// Locate the synthesised closure class for a LambdaExpr by its
// stashed name. Searches Root's children — lower_lambdas hoists every
// synth class to file scope.
Node* find_closure_class(Node& root, std::string_view name) {
    for (auto& c : root.children) {
        if (c->kind != NodeKind::ClassDecl) continue;
        if (c->children.empty()) continue;
        if (c->children[0]->kind != NodeKind::NameRef) continue;
        if (c->children[0]->text == name) return c.get();
    }
    return nullptr;
}

// Replace the `auto` anchor inside a field's type slot with a deep
// copy of `outer_type`. Returns true on success. Mirrors the auto-
// anchor walker in resolve_auto.cpp but specialised for the two
// shapes we synth: bare `BuiltinType auto` (plain capture) or
// `ReferenceType(BuiltinType auto)` (by-ref capture).
bool splice_capture_type(Node& field_type, const Node& outer_type) {
    if (is_auto_builtin(field_type)) {
        return false;   // caller swaps in `outer_type` directly
    }
    if (field_type.kind == NodeKind::ReferenceType
        && !field_type.children.empty()
        && is_auto_builtin(*field_type.children[0])) {
        field_type.children[0] = deep_copy(outer_type);
        return true;
    }
    return false;
}

void resolve_for_lambda(Node& le, Node& root, Scope* enclosing,
                         SymbolTable& st) {
    if (le.text.empty()) return;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return;
    const Node& caps = *le.children[0];

    Node* closure = find_closure_class(root, le.text);
    if (!closure || closure->children.size() < 2) return;
    Node& classbody = *closure->children[1];
    if (classbody.kind != NodeKind::ClassBody) return;

    // Iterate capture / field pairs in registration order. We laid
    // them out parallel in `lower_lambdas` (one field per capture
    // entry, including `this`-capture), so the i-th VarDecl field
    // in the ClassBody matches the i-th capture.
    std::size_t field_idx = 0;
    for (const auto& cap_ptr : caps.children) {
        const Node& cap = *cap_ptr;
        // Find the next VarDecl-shaped field; skip past any non-
        // VarDecl children (the operator() FuncDef sits at the end).
        while (field_idx < classbody.children.size()
               && classbody.children[field_idx]->kind != NodeKind::VarDecl) {
            ++field_idx;
        }
        if (field_idx >= classbody.children.size()) break;
        Node& field = *classbody.children[field_idx];
        ++field_idx;
        // `[this]` capture: resolve the `__this` field's type to a
        // pointer to the closest enclosing Class scope (when one
        // exists). Synthesises `EnclosingClass* __this;`.
        if (cap.keyword_id == KeywordId::This) {
            const Scope* cls = enclosing;
            while (cls && cls->kind != ScopeKind::Class) cls = cls->parent;
            if (!cls || !cls->ast_node) continue;
            const Node& cls_ast = *cls->ast_node;
            if (cls_ast.kind != NodeKind::ClassDecl
                || cls_ast.children.empty()) continue;
            const Node& cls_name = *cls_ast.children[0];
            if (cls_name.kind != NodeKind::NameRef) continue;
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = cls_name.text;
            name->start_loc = field.start_loc;
            name->end_loc = field.end_loc;
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = field.start_loc;
            ptr->end_loc = field.end_loc;
            ptr->children.push_back(std::move(name));
            field.children[0] = std::move(ptr);
            continue;
        }
        if (cap.children.empty()) continue;
        // Init-captures keep their initializer — let M5 resolve auto.
        if (cap.children.size() >= 2) continue;
        // Plain capture: look up the captured name in the enclosing
        // scope and splice its type into the field.
        const Node& cap_name = *cap.children[0];
        if (cap_name.kind != NodeKind::NameRef) continue;
        const Node* outer_t = outer_type_for_name(cap_name.text,
                                                   enclosing, st);
        if (!outer_t) continue;
        Node& field_type = *field.children[0];
        if (is_auto_builtin(field_type)) {
            field.children[0] = deep_copy(*outer_t);
        } else {
            splice_capture_type(field_type, *outer_t);
        }
    }
}

void walk(Node& n, Node& root, Scope* current, SymbolTable& st) {
    if (n.kind == NodeKind::LambdaExpr) {
        resolve_for_lambda(n, root, current, st);
    }
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, root, child_scope, st);
    }
}

}  // namespace

void bind_capture_types(SymbolTable& st, Node& root) {
    walk(root, root, &st.root(), st);
}
