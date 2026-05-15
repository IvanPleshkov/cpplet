#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[decltype, ParenGroup{Expr}] / [decltype, ParenExpr]` → DecltypeExpr.
// DecltypeExpr is a Type-shape node (is_type_kind) so it works in
// return-type, parameter-type, and trailing-return positions.
class DecltypeExprRule : public Rule {
public:
    std::string_view name() const override { return "decltype-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Decltype; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        const Node* arg = peek_alive_offset(p, i, 1);
        if (!is_kw(kw, KeywordId::Decltype)) return {};
        if (!arg) return {};

        // Accept three operand shapes:
        //   ParenExpr{Expr}                 → ordinary `decltype(e)`.
        //   ParenGroup{Expr}                → ditto, paren-expr hasn't fired
        //                                     yet for this raw form.
        //   ParenGroup{BuiltinType auto}    → C++14 `decltype(auto)` — the
        //                                     placeholder type. The auto
        //                                     becomes a child of DecltypeExpr
        //                                     and resolve_auto inflates it.
        bool ok = false;
        if (arg->kind == NodeKind::ParenExpr && !arg->children.empty()) {
            ok = true;
        } else if (arg->kind == NodeKind::ParenGroup
                    && arg->children.size() == 1) {
            const Node& only = *arg->children[0];
            if (is_expr_kind(only.kind)
                || (only.kind == NodeKind::BuiltinType
                     && only.keyword_id == KeywordId::Auto)) {
                ok = true;
            }
        }
        if (!ok) return {};

        auto rep = fresh(NodeKind::DecltypeExpr, *kw, *arg);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_decltype_expr_rule() { return std::make_unique<DecltypeExprRule>(); }
