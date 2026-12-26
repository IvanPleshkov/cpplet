#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[static_cast | dynamic_cast | const_cast | reinterpret_cast,
//   <, Type, >, ParenGroup-or-ParenExpr]` → `NamedCast`. Unambiguous
// because the cast keyword can't appear as an Expr — the `<` is
// always the template-arg open here, never a comparison.
//
// The arg wrapper may arrive as a `ParenGroup{single Expr}` (before
// `paren-expr` runs at this level) or as a `ParenExpr` (after). We
// accept both and extract the inner Expr. A `ParenGroup{ArgList}` is a
// comma expression, `static_cast<T>(a, b)`: no call can take it, and
// `comma-expr` leaves it alone among the arguments of an outer call.
class NamedCastRule : public Rule {
public:
    std::string_view name() const override { return "named-cast"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId k) const override {
        return k == KeywordId::StaticCast
            || k == KeywordId::DynamicCast
            || k == KeywordId::ConstCast
            || k == KeywordId::ReinterpretCast;
    }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        const Node* lt = peek(p, i, 1);
        const Node* type = peek(p, i, 2);
        const Node* gt = peek(p, i, 3);
        const Node* arg_wrap = peek(p, i, 4);
        if (!kw || kw->kind != NodeKind::TokenKw) return {};
        if (kw->keyword_id != KeywordId::StaticCast
            && kw->keyword_id != KeywordId::DynamicCast
            && kw->keyword_id != KeywordId::ConstCast
            && kw->keyword_id != KeywordId::ReinterpretCast) return {};
        if (!is_punct(lt, PunctuatorId::Less)) return {};
        if (!type || !is_type_kind(type->kind)) return {};
        if (!is_punct(gt, PunctuatorId::Greater)) return {};
        if (!arg_wrap) return {};

        // Extract the single Expr from either ParenExpr or
        // ParenGroup{single Expr}.
        bool ok = false;
        if (arg_wrap->kind == NodeKind::ParenExpr
            && arg_wrap->children.size() == 1) {
            ok = true;
        } else if (arg_wrap->kind == NodeKind::ParenGroup
                   && arg_wrap->children.size() == 1
                   && is_expr_kind(arg_wrap->children[0]->kind)) {
            ok = true;
        }
        NodePtr comma;
        if (!ok && arg_wrap->kind == NodeKind::ParenGroup && arg_wrap->children.size() == 1
            && arg_wrap->children[0]->kind == NodeKind::ArgList && arg_wrap->children[0]->children.size() > 1) {
            Node& list = *p.children[index_alive_offset(p, i, 4)]->children[0];
            for (const auto& c : list.children)
                if (!c || !is_expr_kind(c->kind)) return {};
            comma = fresh(NodeKind::CommaExpr, list, list);
            comma->children = std::move(list.children);
            ok = true;
        }
        if (!ok) return {};

        auto rep = fresh(NodeKind::NamedCast, *kw, *arg_wrap);
        rep->keyword_id = kw->keyword_id;
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        rep->children.push_back(comma ? std::move(comma)
                                      : std::move(p.children[index_alive_offset(p, i, 4)]->children[0]));
        return {index_alive_offset(p, i, 4) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_named_cast_rule() { return std::make_unique<NamedCastRule>(); }
