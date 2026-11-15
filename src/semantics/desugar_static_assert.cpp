#include "semantics/desugar_static_assert.h"

#include "parser/ast.h"

#include <memory>
#include <string_view>
#include <utility>

namespace {

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = make_node(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

// `(m).<member>()`
NodePtr member_call(NodePtr m, std::string_view member, const Node& src) {
    auto access = make_node(NodeKind::MemberAccess, src);
    access->punct_id = PunctuatorId::Dot;
    access->children.push_back(std::move(m));
    access->children.push_back(make_name_ref(member, src));
    auto call = make_node(NodeKind::CallExpr, src);
    call->children.push_back(std::move(access));
    call->children.push_back(make_node(NodeKind::ArgList, src));
    return call;
}

void walk(Node& n) {
    if (n.kind == NodeKind::StaticAssertDecl && n.children.size() >= 2
        && n.children[1] && n.children[1]->kind != NodeKind::StringLit) {
        const Node& src = *n.children[1];
        NodePtr data = member_call(deep_copy(src), "data", src);
        NodePtr size = member_call(std::move(n.children[1]), "size", *data);
        auto args = make_node(NodeKind::ArgList, *data);
        args->children.push_back(std::move(data));
        args->children.push_back(std::move(size));
        auto call = make_node(NodeKind::CallExpr, *args);
        call->children.push_back(make_name_ref("__cpplet_static_assert_message", *args));
        call->children.push_back(std::move(args));
        n.children[1] = std::move(call);
        return;
    }
    for (NodePtr& c : n.children)
        if (c) walk(*c);
}

}  // namespace

void desugar_static_assert_messages(Node& root) { walk(root); }
