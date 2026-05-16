#include "semantics/derive_comparison_ops.h"

#include "parser/ast.h"

#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

bool is_spaceship_decl(const Node& n) {
    if (n.kind != NodeKind::FuncDecl && n.kind != NodeKind::FuncDef) return false;
    if (!n.is_defaulted) return false;
    if (n.children.size() < 2) return false;
    const Node& name = *n.children[1];
    return name.kind == NodeKind::OperatorName
        && name.punct_id == PunctuatorId::Spaceship;
}

// --- Builders for synthesised body AST -----------------------------------

NodePtr make_bool_lit(bool v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BoolLit;
    n->keyword_id = v ? KeywordId::True : KeywordId::False;
    n->int_value = v ? 1 : 0;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::NameRef;
    n->text = text;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_this_expr(const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::ThisExpr;
    n->keyword_id = KeywordId::This;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// `obj.field` (PunctuatorId::Dot) or `obj->field` (PunctuatorId::Arrow).
NodePtr make_member_access(NodePtr obj, std::string_view field,
                           PunctuatorId access_kind, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::MemberAccess;
    n->punct_id = access_kind;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(obj));
    n->children.push_back(make_name_ref(field, src));
    return n;
}

NodePtr make_binary_op(PunctuatorId op, NodePtr lhs, NodePtr rhs,
                       const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BinaryOp;
    n->punct_id = op;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(lhs));
    n->children.push_back(std::move(rhs));
    return n;
}

NodePtr make_return(NodePtr expr, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::ReturnStmt;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    if (expr) n->children.push_back(std::move(expr));
    return n;
}

NodePtr make_if_return(NodePtr cond, bool ret_val, const Node& src) {
    auto then_blk = std::make_unique<Node>();
    then_blk->kind = NodeKind::Block;
    then_blk->start_loc = src.start_loc;
    then_blk->end_loc = src.end_loc;
    then_blk->children.push_back(make_return(make_bool_lit(ret_val, src), src));

    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IfStmt;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->children.push_back(std::move(cond));
    n->children.push_back(std::move(then_blk));
    return n;
}

// `this->field` for the synthesised method body.
NodePtr this_dot(std::string_view field, const Node& src) {
    return make_member_access(make_this_expr(src), field,
                              PunctuatorId::Arrow, src);
}

// `__rhs.field`.
NodePtr rhs_dot(std::string_view field, const Node& src) {
    return make_member_access(make_name_ref("__rhs", src), field,
                              PunctuatorId::Dot, src);
}

// Build a `Block` body for the relational operator `op` over the
// given field-name list (in declaration order). Uses the
// if-return cascade from [class.spaceship]: for each member, if the
// strict-less holds in one direction we return true/false, else we
// keep walking; falling off the end means "neither strictly less".
NodePtr build_relational_body(PunctuatorId op,
                              const std::vector<std::string_view>& fields,
                              const Node& src) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;

    // Map the requested op onto a "strict-less" comparator pair:
    //   <   : a < b  → true,  b < a → false, else → false.
    //   <=  : a < b  → true,  b < a → false, else → true.
    //   >   : b < a  → true,  a < b → false, else → false.
    //   >=  : b < a  → true,  a < b → false, else → true.
    auto less_chain = [&](bool swap_operands, bool tail_value) {
        for (auto field : fields) {
            // First check: a < b (or b < a if swapped) → return true.
            NodePtr lhs = swap_operands ? rhs_dot(field, src)
                                         : this_dot(field, src);
            NodePtr rhs = swap_operands ? this_dot(field, src)
                                         : rhs_dot(field, src);
            blk->children.push_back(make_if_return(
                make_binary_op(PunctuatorId::Less,
                                std::move(lhs), std::move(rhs), src),
                true, src));
            // Second: the other direction → return false. If neither
            // strictly-less, fall through to the next field.
            NodePtr lhs2 = swap_operands ? this_dot(field, src)
                                          : rhs_dot(field, src);
            NodePtr rhs2 = swap_operands ? rhs_dot(field, src)
                                          : this_dot(field, src);
            blk->children.push_back(make_if_return(
                make_binary_op(PunctuatorId::Less,
                                std::move(lhs2), std::move(rhs2), src),
                false, src));
        }
        blk->children.push_back(make_return(
            make_bool_lit(tail_value, src), src));
    };

    switch (op) {
        case PunctuatorId::Less:        less_chain(false, false); break;
        case PunctuatorId::LessEqual:   less_chain(false, true);  break;
        case PunctuatorId::Greater:     less_chain(true,  false); break;
        case PunctuatorId::GreaterEqual:less_chain(true,  true);  break;
        default: break;
    }
    return blk;
}

// `==` / `!=` chain: pairwise compare each field; mismatch flips the
// running answer. Bodies built with explicit if-returns to avoid
// short-circuit IR shapes we can't always lower (`&&` chains of
// custom-typed operands aren't a regression risk this way).
NodePtr build_equality_body(bool is_eq,
                            const std::vector<std::string_view>& fields,
                            const Node& src) {
    auto blk = std::make_unique<Node>();
    blk->kind = NodeKind::Block;
    blk->start_loc = src.start_loc;
    blk->end_loc = src.end_loc;
    for (auto field : fields) {
        NodePtr cmp = make_binary_op(PunctuatorId::NotEqual,
                                      this_dot(field, src),
                                      rhs_dot(field, src), src);
        blk->children.push_back(make_if_return(std::move(cmp),
                                                /*ret_val=*/!is_eq, src));
    }
    blk->children.push_back(make_return(
        make_bool_lit(is_eq, src), src));
    return blk;
}

// Build a `ParamList` that mirrors the source `<=>`'s param shape
// but injects (or replaces) the parameter name with `__rhs` so the
// synthesised body can refer to it as a regular NameRef.
NodePtr build_rhs_param_list(const Node& source_paramlist,
                             const Node& src) {
    auto pl = std::make_unique<Node>();
    pl->kind = NodeKind::ParamList;
    pl->start_loc = src.start_loc;
    pl->end_loc = src.end_loc;
    // Use the source's single parameter as a template. Copy its type
    // and force the trailing name slot to be `__rhs`.
    if (!source_paramlist.children.empty()
        && source_paramlist.children[0]
        && source_paramlist.children[0]->kind == NodeKind::ParamDecl
        && !source_paramlist.children[0]->children.empty()) {
        const Node& src_pd = *source_paramlist.children[0];
        auto pd = std::make_unique<Node>();
        pd->kind = NodeKind::ParamDecl;
        pd->start_loc = src.start_loc;
        pd->end_loc = src.end_loc;
        pd->children.push_back(deep_copy(*src_pd.children[0]));   // type
        pd->children.push_back(make_name_ref("__rhs", src));      // name
        pl->children.push_back(std::move(pd));
    }
    return pl;
}

// Generate a `FuncDef` for one synthesised comparison operator. The
// body comes from the op-specific builders above; the param list is
// rewritten so the body can address the right-hand side via the
// stable name `__rhs`.
NodePtr synth_comparison_def(const Node& source, PunctuatorId op,
                             const std::vector<std::string_view>& fields) {
    auto rep = std::make_unique<Node>();
    rep->kind = NodeKind::FuncDef;
    rep->start_loc = source.start_loc;
    rep->end_loc = source.end_loc;
    rep->keyword_id = source.keyword_id;     // const-qualifier passthrough.
    rep->is_defaulted = false;

    auto ret = std::make_unique<Node>();
    ret->kind = NodeKind::BuiltinType;
    ret->keyword_id = KeywordId::Bool;
    ret->start_loc = source.start_loc;
    ret->end_loc = source.end_loc;
    rep->children.push_back(std::move(ret));

    auto name = std::make_unique<Node>();
    name->kind = NodeKind::OperatorName;
    name->punct_id = op;
    name->start_loc = source.start_loc;
    name->end_loc = source.end_loc;
    rep->children.push_back(std::move(name));

    if (source.children.size() >= 3 && source.children[2]) {
        rep->children.push_back(build_rhs_param_list(
            *source.children[2], source));
    } else {
        auto pl = std::make_unique<Node>();
        pl->kind = NodeKind::ParamList;
        pl->start_loc = source.start_loc;
        pl->end_loc = source.end_loc;
        rep->children.push_back(std::move(pl));
    }

    NodePtr body;
    switch (op) {
        case PunctuatorId::Less:
        case PunctuatorId::LessEqual:
        case PunctuatorId::Greater:
        case PunctuatorId::GreaterEqual:
            body = build_relational_body(op, fields, source);
            break;
        case PunctuatorId::Equal:
            body = build_equality_body(true, fields, source);
            break;
        case PunctuatorId::NotEqual:
            body = build_equality_body(false, fields, source);
            break;
        default:
            body = std::make_unique<Node>();
            body->kind = NodeKind::Block;
            body->start_loc = source.start_loc;
            body->end_loc = source.end_loc;
            break;
    }
    rep->children.push_back(std::move(body));
    return rep;
}

// Collect data-member field names from a ClassBody, in declaration
// order. Only own VarDecl children with a NameRef name slot count.
// Class-typed members are included by name; recursive comparison
// would invoke the member's own `<` / `==`.
std::vector<std::string_view> collect_field_names(const Node& body) {
    std::vector<std::string_view> out;
    for (const auto& c : body.children) {
        if (!c) continue;
        if (c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[1]) continue;
        if (c->children[1]->kind != NodeKind::NameRef) continue;
        out.push_back(c->children[1]->text);
    }
    return out;
}

void process_class_body(Node& body) {
    std::vector<std::size_t> spaceship_positions;
    for (std::size_t k = 0; k < body.children.size(); ++k) {
        const Node* c = body.children[k].get();
        if (c && is_spaceship_decl(*c)) {
            spaceship_positions.push_back(k);
        }
    }
    if (spaceship_positions.empty()) return;

    const std::vector<std::string_view> fields = collect_field_names(body);

    // Six derived operators per [class.spaceship]/3. Order chosen to
    // give the symbol-table dump a deterministic layout when each
    // synth shares its source loc.
    static constexpr std::array<PunctuatorId, 6> kOps = {
        PunctuatorId::Less,
        PunctuatorId::LessEqual,
        PunctuatorId::Greater,
        PunctuatorId::GreaterEqual,
        PunctuatorId::Equal,
        PunctuatorId::NotEqual,
    };

    for (auto it = spaceship_positions.rbegin();
         it != spaceship_positions.rend(); ++it) {
        const std::size_t pos = *it;
        const Node& src = *body.children[pos];
        for (std::size_t i = 0; i < kOps.size(); ++i) {
            NodePtr synth = synth_comparison_def(src, kOps[i], fields);
            synth->start_loc.column += i + 1;
            body.children.insert(body.children.begin() + pos + 1 + i,
                                 std::move(synth));
        }
    }
}

void walk(Node& n) {
    if (n.kind == NodeKind::ClassBody) {
        process_class_body(n);
    }
    for (auto& c : n.children) {
        if (c) walk(*c);
    }
}

}  // namespace

void derive_comparison_ops(Node& root) {
    walk(root);
}
