#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `sizeof <wrap>` / `alignof <wrap>` where `<wrap>` is either a
// `ParenExpr` (parenthesised expression — produces `SizeofExpr`) or
// a `ParenGroup` whose single child is a non-NameRef type (produces
// `SizeofType`). The resulting node's `keyword_id` carries Sizeof
// vs Alignof so downstream consumers can distinguish.
class SizeofRule : public Rule {
    bool unary_;
public:
    explicit SizeofRule(bool unary = false) : unary_(unary) {}
    std::string_view name() const override { return unary_ ? "sizeof-unary" : "sizeof"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId k) const override {
        return k == KeywordId::Sizeof || k == KeywordId::Alignof;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* wrap = peek(p, i, 1);
        if (!k || k->kind != NodeKind::TokenKw) return {};
        if (k->keyword_id != KeywordId::Sizeof
            && k->keyword_id != KeywordId::Alignof) return {};
        if (!wrap) return {};

        // `sizeof...(pack)` — variadic-template pack size. Shape:
        // `[sizeof, ..., (paren-wrap NameRef)]`. The trailing wrap
        // may be ParenExpr (after paren-expr lifted the NameRef) or
        // a still-raw ParenGroup with a single NameRef child.
        if (k->keyword_id == KeywordId::Sizeof
            && is_punct(wrap, PunctuatorId::Ellipsis)) {
            const Node* wrap2 = peek(p, i, 2);
            if (!wrap2) return {};
            const Node* name = nullptr;
            if (wrap2->kind == NodeKind::ParenExpr
                && !wrap2->children.empty()
                && wrap2->children[0]->kind == NodeKind::NameRef) {
                name = wrap2->children[0].get();
            } else if (wrap2->kind == NodeKind::ParenGroup
                        && wrap2->children.size() == 1
                        && wrap2->children[0]->kind == NodeKind::NameRef) {
                name = wrap2->children[0].get();
            }
            if (!name) return {};
            auto rep = fresh(NodeKind::SizeofPack, *k, *wrap2);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]->children[0]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }

        if (wrap->kind == NodeKind::ParenExpr) {
            auto rep = fresh(NodeKind::SizeofExpr, *k, *wrap);
            rep->keyword_id = k->keyword_id;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if (wrap->kind == NodeKind::ParenGroup
            && wrap->children.size() == 1) {
            const Node& inner = *wrap->children[0];
            if (is_type_kind(inner.kind) && inner.kind != NodeKind::NameRef) {
                auto rep = fresh(NodeKind::SizeofType, *k, *wrap);
                rep->keyword_id = k->keyword_id;
                rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
            // `sizeof(NameRef)` — the standard treats the parens as
            // unambiguously closing the sizeof argument regardless of
            // whether the name denotes a type or a value (both
            // interpretations agree on "size of the named entity's
            // type"). Claim the ParenGroup here before
            // `cast-unary-ambig` can fold a trailing `*` / `&` into a
            // C-style cast ambiguity (which collapses
            // `sizeof(T) * 8` into `sizeof((T) * 8)` with an unfoldable
            // operand at lower time).
            if (inner.kind == NodeKind::NameRef) {
                auto rep = fresh(NodeKind::SizeofExpr, *k, *wrap);
                rep->keyword_id = k->keyword_id;
                rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
        }
        // `sizeof <unary-operand>` without parens — `sizeof x`,
        // `sizeof *p`, etc. Only allowed for `sizeof`, not `alignof`
        // per the standard. This rule runs after postfix/unary composition;
        // the early parenthesized rule must not claim a bare primary.
        if (unary_ && k->keyword_id == KeywordId::Sizeof
            && is_expr_kind(wrap->kind)) {
            auto rep = fresh(NodeKind::SizeofExpr, *k, *wrap);
            rep->keyword_id = k->keyword_id;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_sizeof_rule() { return std::make_unique<SizeofRule>(); }
RulePtr make_sizeof_unary_rule() { return std::make_unique<SizeofRule>(true); }
