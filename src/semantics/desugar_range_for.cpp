#include "semantics/desugar_range_for.h"

#include "parser/ast.h"
#include "semantics/symbol_table.h"

#include <string>

namespace {

int range_for_counter = 0;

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

NodePtr make_block(const Node& src) {
    return make_node(NodeKind::Block, src);
}

NodePtr make_member_access(NodePtr receiver, std::string_view member,
                             const Node& src) {
    auto n = make_node(NodeKind::MemberAccess, src);
    n->punct_id = PunctuatorId::Dot;
    n->children.push_back(std::move(receiver));
    n->children.push_back(make_name_ref(member, src));
    return n;
}

NodePtr make_call(NodePtr callee, const Node& src) {
    auto n = make_node(NodeKind::CallExpr, src);
    n->children.push_back(std::move(callee));
    auto args = make_node(NodeKind::ArgList, src);
    n->children.push_back(std::move(args));
    return n;
}

NodePtr make_expr_stmt(NodePtr expr, const Node& src) {
    auto n = make_node(NodeKind::ExprStmt, src);
    n->children.push_back(std::move(expr));
    return n;
}

NodePtr make_var_decl(NodePtr type, std::string_view name,
                        NodePtr init, const Node& src) {
    auto n = make_node(NodeKind::VarDecl, src);
    n->children.push_back(std::move(type));
    n->children.push_back(make_name_ref(name, src));
    if (init) n->children.push_back(std::move(init));
    return n;
}

NodePtr make_auto_type(const Node& src) {
    auto n = make_node(NodeKind::BuiltinType, src);
    n->keyword_id = KeywordId::Auto;
    return n;
}

// `auto&` — the range-for `__range` binding should be a
// reference per [stmt.ranged] so modifications to elements
// through iterators flow through to the user's container.
// Pre-CB-126, this didn't matter because `auto __range = m;`
// did a bit-copy that left internal pointers aliasing the
// source; after CB-126, the lowerer actually dispatches the
// user's copy ctor (which for `list` deep-copies the nodes),
// so `__range` ends up independent from `m` and per-element
// mutations are silently lost. Switching `__range`'s
// declaration to `auto&` makes the desugaring bind a
// reference instead, matching the standard's semantics.
NodePtr make_auto_ref_type(const Node& src) {
    auto inner = make_node(NodeKind::BuiltinType, src);
    inner->keyword_id = KeywordId::Auto;
    auto ref = make_node(NodeKind::ReferenceType, src);
    ref->punct_id = PunctuatorId::Amp;
    ref->children.push_back(std::move(inner));
    return ref;
}

// Build `(begin_name != end_name)` as a BinaryOp.
NodePtr make_neq(std::string_view a, std::string_view b, const Node& src) {
    auto n = make_node(NodeKind::BinaryOp, src);
    n->punct_id = PunctuatorId::NotEqual;
    n->children.push_back(make_name_ref(a, src));
    n->children.push_back(make_name_ref(b, src));
    return n;
}

// `*name` as UnaryOp(Star, NameRef).
NodePtr make_deref(std::string_view name, const Node& src) {
    auto n = make_node(NodeKind::UnaryOp, src);
    n->punct_id = PunctuatorId::Star;
    n->children.push_back(make_name_ref(name, src));
    return n;
}

// `++name` as UnaryOp(PlusPlus, NameRef).
NodePtr make_pre_inc(std::string_view name, const Node& src) {
    auto n = make_node(NodeKind::UnaryOp, src);
    n->punct_id = PunctuatorId::PlusPlus;
    n->children.push_back(make_name_ref(name, src));
    return n;
}

// Desugar a single RangeForStmt into the canonical Block. RangeForStmt
// children layout (per parser): (Type, NameRef, range-Expr, body).
NodePtr desugar(SymbolTable& st, Node& rf) {
    if (rf.children.size() < 4) return nullptr;
    int k = ++range_for_counter;
    std::string_view range_name = st.intern("__range_" + std::to_string(k));
    std::string_view it_name    = st.intern("__it_"    + std::to_string(k));
    std::string_view end_name   = st.intern("__end_"   + std::to_string(k));

    NodePtr decl_type = std::move(rf.children[0]);
    NodePtr decl_name = std::move(rf.children[1]);
    NodePtr range_expr = std::move(rf.children[2]);
    NodePtr body = std::move(rf.children[3]);

    auto out = make_block(rf);

    // auto& __range_K = <range_expr>;
    out->children.push_back(make_var_decl(make_auto_ref_type(rf),
                                            range_name,
                                            std::move(range_expr), rf));

    // auto __it_K = __range_K.begin();
    out->children.push_back(make_var_decl(
        make_auto_type(rf), it_name,
        make_call(make_member_access(make_name_ref(range_name, rf),
                                       "begin", rf), rf),
        rf));

    // auto __end_K = __range_K.end();
    out->children.push_back(make_var_decl(
        make_auto_type(rf), end_name,
        make_call(make_member_access(make_name_ref(range_name, rf),
                                       "end", rf), rf),
        rf));

    // while (__it_K != __end_K) { T x = *__it_K; body; ++__it_K; }
    auto while_body = make_block(rf);
    // Element binding: T x = *__it_K;
    if (decl_type) {
        while_body->children.push_back(make_var_decl(std::move(decl_type),
            (decl_name && decl_name->kind == NodeKind::NameRef)
                ? decl_name->text : std::string_view{},
            make_deref(it_name, rf), rf));
    }
    // body — splice as-is (Block stays a Block).
    if (body) while_body->children.push_back(std::move(body));
    // ++__it_K;
    while_body->children.push_back(make_expr_stmt(
        make_pre_inc(it_name, rf), rf));

    auto while_stmt = make_node(NodeKind::WhileStmt, rf);
    while_stmt->children.push_back(make_neq(it_name, end_name, rf));
    while_stmt->children.push_back(std::move(while_body));
    out->children.push_back(std::move(while_stmt));

    return out;
}

void walk(SymbolTable& st, Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            // Descend selectively into the function body so nested
            // range-for inside a function body still fires, but the
            // surrounding wrapper's own children (param lists, etc.)
            // aren't visited.
            for (auto& c : n.children) {
                if (c) walk(st, *c);
            }
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        Node& c = *n.children[i];
        if (c.kind == NodeKind::RangeForStmt) {
            NodePtr rep = desugar(st, c);
            if (rep) {
                n.children[i] = std::move(rep);
                // Re-process the freshly emitted Block — it can have
                // nested range-fors inside the body.
                --i;
                continue;
            }
        }
        walk(st, c);
    }
}

}  // namespace

void desugar_range_for_loops(SymbolTable& st, Node& root) {
    range_for_counter = 0;
    walk(st, root);
}
