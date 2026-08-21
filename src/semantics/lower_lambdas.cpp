#include "semantics/lower_lambdas.h"

#include "parser/ast.h"
#include "semantics/symbol_table.h"

#include <string>
#include <utility>
#include <vector>

namespace {

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::NameRef;
    n->text = text;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_operator_call_name(const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::OperatorName;
    n->punct_id = PunctuatorId::LeftParen;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_auto_type(const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BuiltinType;
    n->keyword_id = KeywordId::Auto;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// Take the LambdaExpr's children apart. After all parser additions
// the layout is:
//   children[0]            = CaptureList
//   [optional] tparam slot = TemplateParamList (C++20 `[]<typename T>`)
//   next                   = ParamList
//   [optional]             = explicit return type (Type-kind node)
//   children.back()        = body (Block or TryStmt)
struct LambdaParts {
    Node* param_list = nullptr;
    Node* body = nullptr;
    Node* explicit_ret = nullptr;
    Node* tparams = nullptr;
};

LambdaParts inspect_lambda(Node& le) {
    LambdaParts out;
    if (le.children.size() < 3) return out;
    std::size_t idx = 1;
    if (le.children[idx]->kind == NodeKind::TemplateParamList) {
        out.tparams = le.children[idx].get();
        ++idx;
    }
    if (idx >= le.children.size()) return out;
    out.param_list = le.children[idx].get();
    ++idx;
    out.body = le.children.back().get();
    // Anything between the ParamList and the body is the explicit
    // return type (Type-shape node).
    if (idx + 1 < le.children.size()) {
        out.explicit_ret = le.children[idx].get();
    }
    return out;
}

// Build a closure-class capture field for one Capture node.
// Layout matches a VarDecl: (Type, Name [, Init]).
//
//   plain `[x]`              → (auto, x)                 — type filled
//                                                          post-build_scopes
//   by-ref `[&x]`            → (ReferenceType(auto), x)  — type filled
//                                                          post-build_scopes
//   init `[v = expr]`        → (auto, v, expr)           — M5 resolves auto
//   by-ref init `[&v = ex]`  → (ReferenceType(auto), v, ex)
//   `[this]`                 → skipped (this-capture lives implicitly)
NodePtr build_capture_field(const Node& cap, std::string_view /*class_name*/) {
    // `[this]` capture: synth a placeholder member named `__this`
    // with `auto` type. The bind-capture-types pass resolves it to
    // a pointer to the enclosing class. Body references to `this`
    // are NOT rewritten — the rewrite would require redirecting
    // every `this`-expr inside the lambda's body to `this->__this`,
    // which we defer (parse-only model). The synth member is
    // useful for AST fidelity / future expansion.
    if (cap.keyword_id == KeywordId::This) {
        auto type_node = std::make_unique<Node>();
        type_node->kind = NodeKind::BuiltinType;
        type_node->keyword_id = KeywordId::Auto;
        type_node->start_loc = cap.start_loc;
        type_node->end_loc = cap.end_loc;
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = "__this";
        name->start_loc = cap.start_loc;
        name->end_loc = cap.end_loc;
        auto vd = std::make_unique<Node>();
        vd->kind = NodeKind::VarDecl;
        vd->start_loc = cap.start_loc;
        vd->end_loc = cap.end_loc;
        vd->children.push_back(std::move(type_node));
        vd->children.push_back(std::move(name));
        return vd;
    }
    if (cap.children.empty()) return nullptr;
    const Node& name_n = *cap.children[0];
    if (name_n.kind != NodeKind::NameRef) return nullptr;

    auto type_node = std::make_unique<Node>();
    type_node->kind = NodeKind::BuiltinType;
    type_node->keyword_id = KeywordId::Auto;
    type_node->start_loc = cap.start_loc;
    type_node->end_loc = cap.end_loc;

    NodePtr type_slot;
    if (cap.is_pack) {
        // by-ref capture — wrap the auto in a ReferenceType so the
        // post-resolution pass can splice the inferred outer-type
        // inside while keeping the surrounding `&`.
        auto rt = std::make_unique<Node>();
        rt->kind = NodeKind::ReferenceType;
        rt->start_loc = cap.start_loc;
        rt->end_loc = cap.end_loc;
        rt->children.push_back(std::move(type_node));
        type_slot = std::move(rt);
    } else {
        type_slot = std::move(type_node);
    }

    auto vd = std::make_unique<Node>();
    vd->kind = NodeKind::VarDecl;
    vd->start_loc = cap.start_loc;
    vd->end_loc = cap.end_loc;
    vd->children.push_back(std::move(type_slot));
    vd->children.push_back(deep_copy(name_n));
    if (cap.children.size() >= 2) {
        // init-capture — copy the init expression. M5 will resolve
        // the auto from this initialiser.
        vd->children.push_back(deep_copy(*cap.children[1]));
    }
    return vd;
}

// Replace the `auto` anchor inside `type` (a wrapper chain ending in
// BuiltinType auto) with a deep copy of a NameRef of `class_name`,
// preserving the surrounding `ReferenceType` / `QualifiedType`
// layers. Used to lower an explicit-object-parameter's deduced type
// (`this auto&& self` → `closure_class&& self`).
bool splice_closure_into_auto(Node& type, std::string_view class_name,
                                const Node& src) {
    if (type.kind == NodeKind::BuiltinType
        && type.keyword_id == KeywordId::Auto) {
        return false;   // caller handles bare-auto replacement
    }
    if (type.kind == NodeKind::ReferenceType
        || type.kind == NodeKind::QualifiedType) {
        if (type.children.empty()) return false;
        if (type.children[0]->kind == NodeKind::BuiltinType
            && type.children[0]->keyword_id == KeywordId::Auto) {
            type.children[0] = make_name_ref(class_name, src);
            return true;
        }
        return splice_closure_into_auto(*type.children[0], class_name, src);
    }
    return false;
}

NodePtr build_closure_class(Node& le, std::string_view class_name,
                              SymbolTable& st) {
    LambdaParts parts = inspect_lambda(le);
    if (!parts.param_list || !parts.body) return nullptr;

    // C++23 P0847 deducing-this on a lambda: the first param may be
    // an explicit object parameter (`this auto&& self`). Strip it
    // from the synth `operator()`'s ParamList — the lambda call
    // dispatch never passes an explicit arg for it — and prepend a
    // synth `self` VarDecl to the body so references like `self(…)`
    // inside the lambda resolve to a closure-class instance and
    // can recurse through the callable-object path. The `auto`
    // anchor in the declared type is replaced with the closure
    // class so `self` has a concrete type from the start.
    NodePtr cloned_params = deep_copy(*parts.param_list);
    NodePtr self_decl;
    if (cloned_params->kind == NodeKind::ParamList
        && !cloned_params->children.empty()
        && cloned_params->children.front()->kind == NodeKind::ParamDecl
        && cloned_params->children.front()->keyword_id == KeywordId::This) {
        NodePtr this_pd = std::move(cloned_params->children.front());
        cloned_params->children.erase(cloned_params->children.begin());
        if (this_pd->children.size() >= 2) {
            // Build a VarDecl: (type-with-closure-class, name [, init]).
            // The type slot's `auto` anchor is replaced; a non-auto
            // declared type (`this Foo& self`) stays as written.
            Node& type_slot = *this_pd->children[0];
            if (type_slot.kind == NodeKind::BuiltinType
                && type_slot.keyword_id == KeywordId::Auto) {
                this_pd->children[0] = make_name_ref(class_name, le);
            } else {
                splice_closure_into_auto(type_slot, class_name, le);
            }
            this_pd->kind = NodeKind::VarDecl;
            this_pd->keyword_id = KeywordId::Invalid;
            self_decl = std::move(this_pd);
        }
    }

    // operator() FuncDef: (return-type, OperatorName, ParamList, Body).
    auto fd = std::make_unique<Node>();
    fd->kind = NodeKind::FuncDef;
    fd->start_loc = le.start_loc;
    fd->end_loc = le.end_loc;
    if (parts.explicit_ret) {
        fd->children.push_back(deep_copy(*parts.explicit_ret));
    } else {
        fd->children.push_back(make_auto_type(le));
    }
    fd->children.push_back(make_operator_call_name(le));
    fd->children.push_back(std::move(cloned_params));
    NodePtr op_body = deep_copy(*parts.body);
    if (self_decl && op_body->kind == NodeKind::Block) {
        // Inject `self` at the head of the body block so it lives in
        // the body's scope and is visible to every statement.
        op_body->children.insert(op_body->children.begin(),
                                  std::move(self_decl));
    }
    fd->children.push_back(std::move(op_body));

    // ClassBody — capture fields first so the body's lookup of a
    // captured name finds the member before the param-list (params
    // shadow captures, matching the standard).
    auto body = std::make_unique<Node>();
    body->kind = NodeKind::ClassBody;
    body->keyword_id = KeywordId::Struct;
    body->start_loc = le.start_loc;
    body->end_loc = le.end_loc;
    if (!le.children.empty()
        && le.children[0]->kind == NodeKind::CaptureList) {
        for (const auto& cap_ptr : le.children[0]->children) {
            if (NodePtr field = build_capture_field(*cap_ptr, class_name)) {
                body->children.push_back(std::move(field));
            }
        }
    }
    // C++20 explicit template-parameter list on a lambda
    // (`[]<typename T>(…){}`) — wrap the synth `operator()` in a
    // TemplateDecl so the existing template machinery handles
    // deduction at the call site. The original LambdaExpr's
    // TemplateParamList is deep-copied so the AST stays consistent.
    NodePtr op_node = std::move(fd);
    if (parts.tparams) {
        auto td = std::make_unique<Node>();
        td->kind = NodeKind::TemplateDecl;
        td->start_loc = le.start_loc;
        td->end_loc = le.end_loc;
        td->children.push_back(deep_copy(*parts.tparams));
        td->children.push_back(std::move(op_node));
        op_node = std::move(td);
    }
    // C++23 `static` call operator (P1169): wrap (the possibly-
    // template-wrapped) operator() in a DeclModifierList carrying
    // `static` so scope-builder registers it as a static member.
    if (le.keyword_id == KeywordId::Static) {
        auto mod_list = std::make_unique<Node>();
        mod_list->kind = NodeKind::DeclModifierList;
        mod_list->start_loc = le.start_loc;
        mod_list->end_loc = le.end_loc;
        auto kw = std::make_unique<Node>();
        kw->kind = NodeKind::TokenKw;
        kw->keyword_id = KeywordId::Static;
        kw->start_loc = le.start_loc;
        kw->end_loc = le.end_loc;
        mod_list->children.push_back(std::move(kw));
        mod_list->children.push_back(std::move(op_node));
        body->children.push_back(std::move(mod_list));
    } else {
        body->children.push_back(std::move(op_node));
    }

    // ClassDecl with synthesised name.
    auto cd = std::make_unique<Node>();
    cd->kind = NodeKind::ClassDecl;
    cd->keyword_id = KeywordId::Struct;
    cd->start_loc = le.start_loc;
    cd->end_loc = le.end_loc;
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = class_name;
    name->start_loc = le.start_loc;
    name->end_loc = le.end_loc;
    cd->children.push_back(std::move(name));
    cd->children.push_back(std::move(body));
    (void)st;
    return cd;
}

void walk(Node& n, SymbolTable& st, int& next_id, Node* current_ns,
           std::vector<std::pair<Node*, NodePtr>>& synth_classes) {
    // Track the innermost enclosing NamespaceDecl: the closure class
    // is parked there rather than at Root, so the deep-copied body's
    // unqualified references to the namespace's own names (aliases
    // like `TypePtr`, enum types, sibling classes) stay resolvable
    // from the closure's scope chain. Hoisting to Root severed that
    // chain and every such name inside a namespaced lambda silently
    // failed to infer (#729's append signature: `msg.append(p, n)`
    // args never typed, callsite never pinned).
    Node* ns = (n.kind == NodeKind::NamespaceDecl) ? &n : current_ns;
    // Process children first so nested LambdaExprs get their synth
    // class tag (`n.text`) BEFORE we deep-copy this node's body. The
    // outer lambda's `build_closure_class` deep-copies its body into
    // the closure's `operator()`; if the inner LambdaExpr inside that
    // body still had an empty text at copy-time, the deep-copy lands
    // un-tagged and `lower_expr(LambdaExpr)` later trips on it.
    for (auto& c : n.children) {
        if (c) walk(*c, st, next_id, ns, synth_classes);
    }
    if (n.kind == NodeKind::LambdaExpr && n.text.empty()) {
        std::string raw = "__lambda_" + std::to_string(next_id++);
        std::string_view name = st.intern(raw);
        if (NodePtr cd = build_closure_class(n, name, st)) {
            // Tag the LambdaExpr with the synth class name so
            // infer_type can recover it via `n.text`.
            n.text = name;
            synth_classes.emplace_back(ns, std::move(cd));
        }
    }
}

}  // namespace

void lower_lambdas(SymbolTable& st, Node& root) {
    int next_id = 0;
    std::vector<std::pair<Node*, NodePtr>> synth_classes;
    walk(root, st, next_id, /*current_ns=*/nullptr, synth_classes);
    // Hoist each synth'd closure class to the front of its innermost
    // enclosing namespace (Root when there is none) so it dominates
    // every later use while keeping the namespace's names visible
    // from the closure body. (Order within a prefix doesn't matter —
    // the closures are independent types.)
    if (synth_classes.empty()) return;
    // Iterate in REVERSE: each closure is inserted at the FRONT of
    // its target, so reverse iteration reconstructs the collection
    // order — the nested-default-capture expansion pass relies on
    // outermost-first order among the hoisted classes.
    for (auto it = synth_classes.rbegin(); it != synth_classes.rend();
         ++it) {
        auto& [ns, cd] = *it;
        if (!ns) {
            root.children.insert(root.children.begin(), std::move(cd));
            continue;
        }
        // NamespaceDecl wraps its declarations in a NamespaceBody
        // child — the closure goes at the FRONT of that body. A
        // namespace without one (shouldn't happen post-parse) falls
        // back to Root parking.
        Node* body = nullptr;
        for (auto& c : ns->children) {
            if (c && c->kind == NodeKind::NamespaceBody) {
                body = c.get();
                break;
            }
        }
        if (!body) {
            root.children.insert(root.children.begin(), std::move(cd));
            continue;
        }
        body->children.insert(body->children.begin(), std::move(cd));
    }
}
