#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `TokenStringLit` → `StringLit`. Pure leaf rule. The decoded content
// is already carried in `text` by `wrap_token_as_node`.
class StringLiteralRule : public Rule {
public:
    std::string_view name() const override { return "string->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenStringLit; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenStringLit) return {};
        auto rep = fresh(NodeKind::StringLit, *c, *c);
        rep->text = c->text;
        rep->ud_suffix = c->ud_suffix;
        // Carry the source-level encoding prefix (stashed as one of
        // KeywordId::{Char, Char8T, Char16T, Char32T, WCharT} on the
        // token) through to the StringLit so `lower_type` and the
        // tree-interp's `StringConst` materialisation pick the right
        // element width — bare `"…"` stays as 1-byte char cells;
        // `L"…"`, `u"…"`, `U"…"` step the cell payload as 4-byte
        // wchar_t / 2-byte char16_t / 4-byte char32_t code units.
        rep->keyword_id = c->keyword_id;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_string_literal_rule() { return std::make_unique<StringLiteralRule>(); }
