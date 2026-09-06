#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[: <expr> :]` (C++26 reflection splicer) →
// `SpliceExpr(expr)`. The lexer emits `[:` and `:]` as
// `LeftSplice` / `RightSplice` punctuators under -std=c++26.
//
// The inner expression must be a constant-expression of type
// `std::meta::info` per [expr.splice]; at parse time we accept
// any Expr / Type-shape child and let `fold_splicer` enforce the
// real shape at AST-fold time. The splicer's grammatical
// interpretation depends on context — for Tier 6 the parser just
// builds a `SpliceExpr` and the folder reshapes it into a
// NameRef-of-entity (expression context) or a NameRef-of-type
// (Tier 7 type context).
class SpliceExprRule : public Rule {
public:
    std::string_view name() const override { return "splice-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::LeftSplice;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* open = peek(p, i);
        const Node* inner = peek(p, i, 1);
        const Node* close = peek(p, i, 2);
        if (!is_punct(open, PunctuatorId::LeftSplice)) return {};
        if (!inner) return {};
        if (!is_punct(close, PunctuatorId::RightSplice)) return {};
        if (!is_expr_kind(inner->kind) && !is_type_kind(inner->kind)) {
            return {};
        }

        auto rep = fresh(NodeKind::SpliceExpr, *open, *close);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        // Three ALIVE siblings matched (`[:`, expr, `:]`) — `consumed`
        // is a RAW span, so convert (#1209).
        const std::size_t consumed = raw_span(p, i, 3);
        if (!consumed) return {};
        return {consumed, std::move(rep)};
    }
};

// `typename [: r :]` — type-only splicer per [expr.splice].
// `typename` here is just a syntactic hint that the splicer
// occupies a type-id slot; cpplet's downstream passes don't need
// the hint (SpliceExpr is already accepted in both expr and type
// positions via `is_type_kind`/`is_expr_kind`). So this rule
// strips the `typename` keyword and rewrites the pair into the
// inner SpliceExpr in place.
class TypenameSpliceRule : public Rule {
public:
    std::string_view name() const override { return "typename-splice"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId k) const override {
        return k == KeywordId::Typename;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        const Node* spl = peek(p, i, 1);
        if (!is_kw(kw, KeywordId::Typename)) return {};
        if (!spl || spl->kind != NodeKind::SpliceExpr) return {};
        // Replace the `[typename, SpliceExpr]` pair with just the
        // SpliceExpr, mirroring its existing source span.
        // Two ALIVE siblings (`typename`, SpliceExpr) — a tombstone
        // between them (the SpliceExpr fold's own leftovers land right
        // after it, and an earlier firing can leave more) makes the RAW
        // span longer, and a literal 2 would then strand the SpliceExpr
        // slot moved-from but alive (#1209).
        const std::size_t consumed = raw_span(p, i, 2);
        if (!consumed) return {};
        RuleResult result;
        result.consumed = consumed;
        result.replacement = std::move(
            p.children[index_alive_offset(p, i, 1)]);
        return result;
    }
};

// `template [: r :] <args>` — template-name splicer per
// [expr.splice]. The `template` keyword disambiguates the name
// position; downstream `template-id-typed` doesn't need the
// hint (it already accepts SpliceExpr as a head). Strip it the
// same way `typename-splice` does for type position.
class TemplateSpliceRule : public Rule {
public:
    std::string_view name() const override { return "template-splice"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId k) const override {
        return k == KeywordId::Template;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        const Node* spl = peek(p, i, 1);
        if (!is_kw(kw, KeywordId::Template)) return {};
        if (!spl || spl->kind != NodeKind::SpliceExpr) return {};
        // ALIVE -> RAW, as in `typename-splice` above (#1209).
        const std::size_t consumed = raw_span(p, i, 2);
        if (!consumed) return {};
        RuleResult result;
        result.consumed = consumed;
        result.replacement = std::move(
            p.children[index_alive_offset(p, i, 1)]);
        return result;
    }
};

}  // namespace

RulePtr make_splice_expr_rule() {
    return std::make_unique<SpliceExprRule>();
}

RulePtr make_typename_splice_rule() {
    return std::make_unique<TypenameSpliceRule>();
}

RulePtr make_template_splice_rule() {
    return std::make_unique<TemplateSpliceRule>();
}
