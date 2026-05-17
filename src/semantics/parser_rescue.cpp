#include "semantics/parser_rescue.h"

#include "parser/ast.h"

namespace semantics {

namespace {

bool is_semicolon(const Node* n) {
    return n && n->kind == NodeKind::TokenPunct
        && n->punct_id == PunctuatorId::Semicolon;
}

bool is_assign(const Node* n) {
    return n && n->kind == NodeKind::TokenPunct
        && n->punct_id == PunctuatorId::Assign;
}

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

bool is_container_kind(NodeKind k) {
    return k == NodeKind::Root
        || k == NodeKind::Block
        || k == NodeKind::NamespaceBody
        || k == NodeKind::ClassBody
        || k == NodeKind::ParenGroup
        || k == NodeKind::ArgList;
}

// Build a fresh `ArgList` from a ParenExpr (single child) or an
// empty ParenGroup. Returns null when `wrap` isn't one of those.
NodePtr arg_list_from_paren(Node* wrap) {
    if (!wrap) return nullptr;
    if (wrap->kind == NodeKind::ParenExpr) {
        auto al = make_node(NodeKind::ArgList, *wrap);
        if (!wrap->children.empty()) {
            al->children.push_back(std::move(wrap->children[0]));
        }
        return al;
    }
    if (wrap->kind == NodeKind::ParenGroup && wrap->children.empty()) {
        return make_node(NodeKind::ArgList, *wrap);
    }
    return nullptr;
}

// Detect a CallExpr-shaped orphan at position i. Shapes:
//
//   `TemplateId, ParenExpr/empty-ParenGroup`              — pre-expr-stmt
//   `TemplateId, ExprStmt(ParenExpr/empty-ParenGroup)`    — post-expr-stmt
//
// For shape 1 we produce `[CallExpr(TemplateId, ArgList)]`.
// For shape 2 we produce `[ExprStmt(CallExpr(TemplateId,
// ArgList))]` — the trailing `;` was already absorbed by the
// expr-stmt wrap and we keep it there.
//
// Returns true iff the children list was rewritten (so the
// caller should NOT advance `i`).
bool try_fold_call_pair(std::vector<NodePtr>& children, std::size_t i) {
    if (i + 1 >= children.size()) return false;
    Node* callee = children[i].get();
    Node* tail = children[i + 1].get();
    if (!callee || !tail) return false;
    if (callee->kind != NodeKind::TemplateId) return false;

    // Shape 1: TemplateId + raw ParenExpr / ParenGroup
    if (auto args = arg_list_from_paren(tail)) {
        auto call = make_node(NodeKind::CallExpr, *callee);
        call->children.push_back(std::move(children[i]));
        call->children.push_back(std::move(args));
        children[i] = std::move(call);
        children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return true;
    }

    // Shape 2: TemplateId + ExprStmt(ParenExpr/ParenGroup)
    if (tail->kind == NodeKind::ExprStmt
        && tail->children.size() == 1
        && tail->children[0]) {
        if (auto args = arg_list_from_paren(tail->children[0].get())) {
            auto call = make_node(NodeKind::CallExpr, *callee);
            call->children.push_back(std::move(children[i]));
            call->children.push_back(std::move(args));
            auto stmt = make_node(NodeKind::ExprStmt, *tail);
            stmt->children.push_back(std::move(call));
            children[i] = std::move(stmt);
            children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
            return true;
        }
    }
    return false;
}

// Detect a ReturnStmt orphan: `[return-keyword, TemplateId,
// ExprStmt(ParenExpr/ParenGroup)]` → `[ReturnStmt(CallExpr(...))]`.
// Same shape as Shape 2 above but with a leading `return` token.
bool try_fold_return_call(std::vector<NodePtr>& children, std::size_t i) {
    if (i + 2 >= children.size()) return false;
    Node* ret_kw = children[i].get();
    Node* callee = children[i + 1].get();
    Node* tail = children[i + 2].get();
    if (!ret_kw || ret_kw->kind != NodeKind::TokenKw
        || ret_kw->keyword_id != KeywordId::Return) return false;
    if (!callee || callee->kind != NodeKind::TemplateId) return false;
    if (!tail || tail->kind != NodeKind::ExprStmt
        || tail->children.size() != 1 || !tail->children[0]) return false;
    NodePtr args = arg_list_from_paren(tail->children[0].get());
    if (!args) return false;

    auto call = make_node(NodeKind::CallExpr, *callee);
    call->children.push_back(std::move(children[i + 1]));
    call->children.push_back(std::move(args));
    auto ret = make_node(NodeKind::ReturnStmt, *ret_kw);
    ret->end_loc = tail->end_loc;
    ret->children.push_back(std::move(call));
    children[i] = std::move(ret);
    children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                   children.begin() + static_cast<std::ptrdiff_t>(i + 3));
    return true;
}

// Detect a VarDecl-shaped orphan at position i. The shapes we
// rescue:
//
//   `TemplateId NameRef ;`             — pre-expr-stmt
//   `TemplateId ExprStmt(NameRef)`     — post-expr-stmt (the
//                                         common shape we hit
//                                         because expr-stmt fired
//                                         on the `NameRef ;` pair
//                                         while the parser-driver
//                                         restart-skip kept
//                                         template-id-typed's
//                                         firing from waking
//                                         var-decl)
//   `TemplateId NameRef = Expr ;`      — with-init form
//   `TemplateId ExprStmt(BinaryOp(=, NameRef, Expr))` — post-
//                                         expr-stmt with-init
bool try_fold_var_decl(std::vector<NodePtr>& children, std::size_t i) {
    if (i + 1 >= children.size()) return false;
    Node* t = children[i].get();
    Node* second = children[i + 1].get();
    if (!t || !second) return false;
    if (t->kind != NodeKind::TemplateId) return false;

    // Shape (a): `TemplateId NameRef ;`
    if (second->kind == NodeKind::NameRef && i + 2 < children.size()) {
        Node* third = children[i + 2].get();
        if (is_semicolon(third)) {
            auto vd = make_node(NodeKind::VarDecl, *t);
            vd->end_loc = third->end_loc;
            vd->children.push_back(std::move(children[i]));
            vd->children.push_back(std::move(children[i + 1]));
            children[i] = std::move(vd);
            children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                           children.begin() + static_cast<std::ptrdiff_t>(i + 3));
            return true;
        }
        // Shape (c): `TemplateId NameRef = Expr ;`
        if (is_assign(third) && i + 4 < children.size()) {
            Node* init = children[i + 3].get();
            Node* semi = children[i + 4].get();
            if (init && is_semicolon(semi)) {
                auto vd = make_node(NodeKind::VarDecl, *t);
                vd->end_loc = semi->end_loc;
                vd->children.push_back(std::move(children[i]));
                vd->children.push_back(std::move(children[i + 1]));
                vd->children.push_back(std::move(children[i + 3]));
                children[i] = std::move(vd);
                children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                               children.begin() + static_cast<std::ptrdiff_t>(i + 5));
                return true;
            }
        }
    }

    // Shape (b): `TemplateId ExprStmt(NameRef)`
    if (second->kind == NodeKind::ExprStmt
        && second->children.size() == 1
        && second->children[0]
        && second->children[0]->kind == NodeKind::NameRef) {
        auto vd = make_node(NodeKind::VarDecl, *t);
        vd->end_loc = second->end_loc;
        vd->children.push_back(std::move(children[i]));
        vd->children.push_back(std::move(second->children[0]));
        children[i] = std::move(vd);
        children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return true;
    }

    // Shape (d): `TemplateId ExprStmt(BinaryOp(=, NameRef, Expr))`
    if (second->kind == NodeKind::ExprStmt
        && second->children.size() == 1
        && second->children[0]
        && second->children[0]->kind == NodeKind::BinaryOp
        && second->children[0]->punct_id == PunctuatorId::Assign
        && second->children[0]->children.size() == 2
        && second->children[0]->children[0]
        && second->children[0]->children[0]->kind == NodeKind::NameRef) {
        auto vd = make_node(NodeKind::VarDecl, *t);
        vd->end_loc = second->end_loc;
        vd->children.push_back(std::move(children[i]));
        vd->children.push_back(std::move(second->children[0]->children[0]));
        vd->children.push_back(std::move(second->children[0]->children[1]));
        children[i] = std::move(vd);
        children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return true;
    }

    return false;
}

void walk(Node& node) {
    // Rewrite orphan patterns at this container's level before
    // descending — once we fold, the children list shrinks and we
    // re-process the same index. Recursion happens after the
    // container is fully cleaned.
    if (is_container_kind(node.kind)) {
        auto& children = node.children.raw();
        for (std::size_t i = 0; i < children.size(); ) {
            if (try_fold_return_call(children, i)) {
                node.children.refresh_kind(i);
                continue;
            }
            if (try_fold_var_decl(children, i)) {
                node.children.refresh_kind(i);
                continue;
            }
            if (try_fold_call_pair(children, i)) {
                node.children.refresh_kind(i);
                continue;
            }
            ++i;
        }
    }
    for (auto& c : node.children) {
        if (c) walk(*c);
    }
}

}  // namespace

void parser_rescue(Node& root) {
    walk(root);
}

}  // namespace semantics
