#include "semantics/fold_constants.h"

#include <cstdint>
#include <memory>
#include <utility>

namespace semantics {

namespace {

struct FoldedValue {
    enum Kind { None, Int, Bool };
    Kind kind = None;
    std::int64_t int_val = 0;
    bool bool_val = false;
};

FoldedValue eval(const Node& expr);

FoldedValue eval_binary(const Node& expr, const FoldedValue& l,
                          const FoldedValue& r) {
    if (l.kind == FoldedValue::Int && r.kind == FoldedValue::Int) {
        const std::int64_t li = l.int_val;
        const std::int64_t ri = r.int_val;
        switch (expr.punct_id) {
            case PunctuatorId::Plus:
                return {FoldedValue::Int, li + ri, false};
            case PunctuatorId::Minus:
                return {FoldedValue::Int, li - ri, false};
            case PunctuatorId::Star:
                return {FoldedValue::Int, li * ri, false};
            case PunctuatorId::Slash:
                if (ri == 0) return {};
                return {FoldedValue::Int, li / ri, false};
            case PunctuatorId::Percent:
                if (ri == 0) return {};
                return {FoldedValue::Int, li % ri, false};
            case PunctuatorId::Less:
                return {FoldedValue::Bool, 0, li <  ri};
            case PunctuatorId::LessEqual:
                return {FoldedValue::Bool, 0, li <= ri};
            case PunctuatorId::Greater:
                return {FoldedValue::Bool, 0, li >  ri};
            case PunctuatorId::GreaterEqual:
                return {FoldedValue::Bool, 0, li >= ri};
            case PunctuatorId::Equal:
                return {FoldedValue::Bool, 0, li == ri};
            case PunctuatorId::NotEqual:
                return {FoldedValue::Bool, 0, li != ri};
            case PunctuatorId::Amp:
                return {FoldedValue::Int, li & ri, false};
            case PunctuatorId::Pipe:
                return {FoldedValue::Int, li | ri, false};
            case PunctuatorId::Caret:
                return {FoldedValue::Int, li ^ ri, false};
            case PunctuatorId::LeftShift:
                return {FoldedValue::Int, li << ri, false};
            case PunctuatorId::RightShift:
                return {FoldedValue::Int, li >> ri, false};
            default:
                return {};
        }
    }
    if (l.kind == FoldedValue::Bool && r.kind == FoldedValue::Bool) {
        switch (expr.punct_id) {
            case PunctuatorId::LogicalAnd:
                return {FoldedValue::Bool, 0, l.bool_val && r.bool_val};
            case PunctuatorId::LogicalOr:
                return {FoldedValue::Bool, 0, l.bool_val || r.bool_val};
            case PunctuatorId::Equal:
                return {FoldedValue::Bool, 0, l.bool_val == r.bool_val};
            case PunctuatorId::NotEqual:
                return {FoldedValue::Bool, 0, l.bool_val != r.bool_val};
            default:
                return {};
        }
    }
    return {};
}

FoldedValue eval_unary(const Node& expr, const FoldedValue& o) {
    if (o.kind == FoldedValue::Int) {
        switch (expr.punct_id) {
            case PunctuatorId::Minus:
                return {FoldedValue::Int, -o.int_val, false};
            case PunctuatorId::Tilde:
                return {FoldedValue::Int, ~o.int_val, false};
            case PunctuatorId::LogicalNot:
                return {FoldedValue::Bool, 0, o.int_val == 0};
            default:
                return {};
        }
    }
    if (o.kind == FoldedValue::Bool) {
        switch (expr.punct_id) {
            case PunctuatorId::LogicalNot:
                return {FoldedValue::Bool, 0, !o.bool_val};
            default:
                return {};
        }
    }
    return {};
}

FoldedValue eval(const Node& expr) {
    switch (expr.kind) {
        case NodeKind::IntegerLit:
            return {FoldedValue::Int, expr.int_value, false};
        case NodeKind::BoolLit:
            return {FoldedValue::Bool, 0,
                    expr.keyword_id == KeywordId::True};
        case NodeKind::ParenExpr:
            return expr.children.empty() ? FoldedValue{}
                                          : eval(*expr.children[0]);
        case NodeKind::BinaryOp:
            if (expr.children.size() != 2) return {};
            return eval_binary(expr,
                               eval(*expr.children[0]),
                               eval(*expr.children[1]));
        case NodeKind::UnaryOp:
            if (expr.children.empty()) return {};
            return eval_unary(expr, eval(*expr.children[0]));
        default:
            return {};
    }
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IntegerLit;
    n->int_value = v;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_bool_lit(bool v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BoolLit;
    n->keyword_id = v ? KeywordId::True : KeywordId::False;
    n->int_value = v ? 1 : 0;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

bool is_literal(const Node& n) {
    return n.kind == NodeKind::IntegerLit
        || n.kind == NodeKind::BoolLit;
}

}  // namespace

NodePtr try_fold_constant(const Node& expr) {
    const FoldedValue v = eval(expr);
    if (v.kind == FoldedValue::Int)  return make_int_lit(v.int_val, expr);
    if (v.kind == FoldedValue::Bool) return make_bool_lit(v.bool_val, expr);
    return nullptr;
}

void fold_template_arg_constants(Node& n) {
    if (n.kind == NodeKind::TemplateArgList) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node& arg = *n.children[i];
            if (is_literal(arg)) continue;
            if (auto folded = try_fold_constant(arg)) {
                n.children[i] = std::move(folded);
            }
        }
    }
    for (auto& c : n.children) {
        if (c) fold_template_arg_constants(*c);
    }
}

namespace {

NodePtr make_empty_block(const Node& src) {
    auto b = std::make_unique<Node>();
    b->kind = NodeKind::Block;
    b->start_loc = src.start_loc;
    b->end_loc = src.end_loc;
    return b;
}

// If `slot` is an `if constexpr` whose cond folds to a literal,
// replace it with the chosen branch (or an empty Block when the
// false branch has no `else`). Unfoldable conds leave the IfStmt
// intact for downstream runtime-if lowering.
void rewrite_if_constexpr_child(NodePtr& slot) {
    Node& c = *slot;
    if (c.kind != NodeKind::IfStmt
        || c.keyword_id != KeywordId::Constexpr) return;
    if (c.children.size() < 2) return;
    NodePtr folded = try_fold_constant(*c.children[0]);
    if (!folded) return;
    bool taken = false;
    if (folded->kind == NodeKind::BoolLit) {
        taken = (folded->keyword_id == KeywordId::True);
    } else if (folded->kind == NodeKind::IntegerLit) {
        taken = (folded->int_value != 0);
    }
    if (taken) {
        slot = std::move(c.children[1]);
    } else if (c.children.size() >= 3) {
        slot = std::move(c.children[2]);
    } else {
        slot = make_empty_block(c);
    }
}

}  // namespace

void evaluate_if_constexpr(Node& n) {
    // Rewrite this level's children first — the replacement may
    // itself contain nested constexpr-ifs to recurse into.
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (n.children[i]) rewrite_if_constexpr_child(n.children[i]);
    }
    for (auto& c : n.children) {
        if (c) evaluate_if_constexpr(*c);
    }
}

}  // namespace semantics
