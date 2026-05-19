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

// Find the closure's `operator()` FuncDef inside the ClassBody. The
// operator may be wrapped by a `TemplateDecl` (C++20 explicit-tparams
// lambdas) and/or a `DeclModifierList` (`static` call-operator from
// C++23 P1169). Returns null when the shape is unexpected.
Node* find_operator_def(Node& classbody) {
    for (auto& c : classbody.children) {
        if (!c) continue;
        Node* candidate = c.get();
        if (candidate->kind == NodeKind::DeclModifierList
            && !candidate->children.empty()) {
            candidate = candidate->children.back().get();
        }
        if (candidate && candidate->kind == NodeKind::TemplateDecl
            && !candidate->children.empty()) {
            candidate = candidate->children.back().get();
        }
        if (candidate && candidate->kind == NodeKind::FuncDef) {
            return candidate;
        }
    }
    return nullptr;
}

// Rewrite the closure's `operator()` body to route outer-member
// references through the captured `this` pointer. After this pass:
//
//   member             → this->__this->member       (NameRef rewrite)
//   this               → this->__this                (ThisExpr rewrite)
//   this->member       → this->__this->member        (MemberAccess inner)
//
// Where `this` is the closure's implicit receiver and `__this` is the
// synth field holding the outer class' `this` pointer. Nested
// LambdaExpr aren't descended — they carry their own capture rules.
struct BodyRewriter {
    const Scope* outer_class_scope;
    std::string_view this_field_name;  // usually "__this"

    bool is_outer_member(std::string_view name) const {
        if (!outer_class_scope) return false;
        const auto* hit = outer_class_scope->find_direct(name);
        if (!hit) return false;
        for (const Declaration* d : *hit) {
            if (d->kind == DeclKind::Variable
                || d->kind == DeclKind::Function) {
                return true;
            }
        }
        return false;
    }

    // Build `this->__this` — a MemberAccess(ThisExpr, NameRef __this)
    // node carrying the same source location as `loc_src`. The inner
    // ThisExpr means the closure's `this`; the resulting expression
    // dereferences `__this` (a pointer field) to give the outer this.
    NodePtr make_this_to_outer(const Node& loc_src) {
        auto this_expr = std::make_unique<Node>();
        this_expr->kind = NodeKind::ThisExpr;
        this_expr->start_loc = loc_src.start_loc;
        this_expr->end_loc = loc_src.end_loc;
        auto field = std::make_unique<Node>();
        field->kind = NodeKind::NameRef;
        field->text = this_field_name;
        field->start_loc = loc_src.start_loc;
        field->end_loc = loc_src.end_loc;
        auto ma = std::make_unique<Node>();
        ma->kind = NodeKind::MemberAccess;
        ma->punct_id = PunctuatorId::Arrow;
        ma->start_loc = loc_src.start_loc;
        ma->end_loc = loc_src.end_loc;
        ma->children.push_back(std::move(this_expr));
        ma->children.push_back(std::move(field));
        return ma;
    }

    void rewrite(NodePtr& node) {
        if (!node) return;
        // Don't descend into nested LambdaExpr — that lambda has its
        // own capture machinery and any rewrites here would
        // double-substitute its body when the inner closure's body
        // gets visited.
        if (node->kind == NodeKind::LambdaExpr) return;
        // Class declarations inside the body (rare) — leave alone.
        if (node->kind == NodeKind::ClassDecl) return;

        // `this` → `this->__this` (still a pointer; nothing else
        // changes about its use).
        if (node->kind == NodeKind::ThisExpr) {
            node = make_this_to_outer(*node);
            return;
        }
        // NameRef matching an outer-class member → `this->__this->name`.
        if (node->kind == NodeKind::NameRef
            && is_outer_member(node->text)) {
            auto name_copy = std::make_unique<Node>();
            name_copy->kind = NodeKind::NameRef;
            name_copy->text = node->text;
            name_copy->start_loc = node->start_loc;
            name_copy->end_loc = node->end_loc;
            auto outer_this = make_this_to_outer(*node);
            auto ma = std::make_unique<Node>();
            ma->kind = NodeKind::MemberAccess;
            ma->punct_id = PunctuatorId::Arrow;
            ma->start_loc = node->start_loc;
            ma->end_loc = node->end_loc;
            ma->children.push_back(std::move(outer_this));
            ma->children.push_back(std::move(name_copy));
            node = std::move(ma);
            return;
        }
        // QualifiedName: skip rewrites — explicit `OtherCls::member`
        // doesn't go through this-capture.
        if (node->kind == NodeKind::QualifiedName) return;
        // MemberAccess: only rewrite the receiver (children[0]).
        // The NameRef at children[1] is the *field name* — a member-
        // name is never a stand-alone reference and must stay a bare
        // NameRef so member lookup can read it. `this->v` becomes
        // `(this->__this)->v` via receiver-only rewrite.
        if (node->kind == NodeKind::MemberAccess) {
            if (!node->children.empty()) {
                rewrite(node->children[0]);
            }
            return;
        }
        for (auto& c : node->children) rewrite(c);
    }
};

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

    // Track whether `[this]` is in the capture list — only then is
    // body rewriting necessary, and the inner `__this` field exists.
    bool has_this_cap = false;
    const Scope* outer_class_scope = nullptr;
    for (const auto& cap_ptr : caps.children) {
        if (cap_ptr->keyword_id == KeywordId::This) {
            has_this_cap = true;
            const Scope* cls = enclosing;
            while (cls && cls->kind != ScopeKind::Class) cls = cls->parent;
            outer_class_scope = cls;
            break;
        }
    }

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

    // `[this]`-capture: rewrite the operator() body so outer-class
    // member references and `this` route through the `__this` field.
    // The closure's `this` is a pointer to itself; outer-class members
    // must be reached via `this->__this->member`. Without this pass,
    // the body's `v` (where `v` is an enclosing-class member) doesn't
    // resolve, and `this->v` looks up `v` on the closure (where it
    // doesn't exist).
    if (has_this_cap && outer_class_scope) {
        if (Node* op_def = find_operator_def(classbody)) {
            if (op_def->children.size() >= 4 && op_def->children.back()) {
                BodyRewriter rw{outer_class_scope, "__this"};
                rw.rewrite(op_def->children.back());
            }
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
