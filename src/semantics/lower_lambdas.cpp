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

// Take the LambdaExpr's children apart:
//   children[0] = CaptureList (we ignore for Tier 2 — captures
//                  promoted to members is a future tier).
//   children[1] = ParamList.
//   children[2] = optional explicit return type (Type-kind node).
//   children.back() = body (Block or TryStmt).
//
// `ret_type_idx` is set to SIZE_MAX when the lambda had no explicit
// return type — we synthesise `auto` so M5's resolve_auto picks up
// the body's return.
struct LambdaParts {
    Node* param_list = nullptr;
    Node* body = nullptr;
    Node* explicit_ret = nullptr;
};

LambdaParts inspect_lambda(Node& le) {
    LambdaParts out;
    if (le.children.size() < 3) return out;
    out.param_list = le.children[1].get();
    // Body is always the last child. Anything between the ParamList
    // and the body (at index 2 if children.size() >= 4) is the
    // explicit return type.
    out.body = le.children.back().get();
    if (le.children.size() >= 4) {
        out.explicit_ret = le.children[2].get();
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
    if (cap.keyword_id == KeywordId::This) return nullptr;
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

NodePtr build_closure_class(Node& le, std::string_view class_name,
                              SymbolTable& st) {
    LambdaParts parts = inspect_lambda(le);
    if (!parts.param_list || !parts.body) return nullptr;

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
    fd->children.push_back(deep_copy(*parts.param_list));
    fd->children.push_back(deep_copy(*parts.body));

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
    // C++23 `static` call operator (P1169): wrap the FuncDef in a
    // DeclModifierList carrying the `static` keyword so scope-builder
    // registers `operator()` as a static member function.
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
        mod_list->children.push_back(std::move(fd));
        body->children.push_back(std::move(mod_list));
    } else {
        body->children.push_back(std::move(fd));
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

void walk(Node& n, SymbolTable& st, int& next_id,
           std::vector<NodePtr>& synth_classes) {
    if (n.kind == NodeKind::LambdaExpr && n.text.empty()) {
        std::string raw = "__lambda_" + std::to_string(next_id++);
        std::string_view name = st.intern(raw);
        if (NodePtr cd = build_closure_class(n, name, st)) {
            // Tag the LambdaExpr with the synth class name so
            // infer_type can recover it via `n.text`.
            n.text = name;
            synth_classes.push_back(std::move(cd));
        }
    }
    for (auto& c : n.children) {
        if (c) walk(*c, st, next_id, synth_classes);
    }
}

}  // namespace

void lower_lambdas(SymbolTable& st, Node& root) {
    int next_id = 0;
    std::vector<NodePtr> synth_classes;
    walk(root, st, next_id, synth_classes);
    // Hoist all synth'd closure classes to the front of Root so they
    // dominate every later use. (Order within the prefix doesn't
    // matter — they're all independent types.)
    if (synth_classes.empty()) return;
    auto& kids = root.children;
    kids.insert(kids.begin(),
                 std::make_move_iterator(synth_classes.begin()),
                 std::make_move_iterator(synth_classes.end()));
}
