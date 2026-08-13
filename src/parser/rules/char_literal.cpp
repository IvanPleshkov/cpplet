#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

class CharLiteralRule : public Rule {
public:
    std::string_view name() const override { return "char->literal"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenCharLit; }
    bool is_leaf_conversion() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* c = peek(p, i);
        if (!c || c->kind != NodeKind::TokenCharLit) return {};
        auto rep = fresh(NodeKind::CharLit, *c, *c);
        rep->text = c->text;
        rep->ud_suffix = c->ud_suffix;
        // Carry the source-level encoding prefix (KeywordId::{Char,
        // Char8T, Char16T, Char32T, WCharT}, stashed on the token by
        // `wrap_token_as_node`) through to the CharLit, exactly as the
        // string-literal rule does — the lowering reads it to size the
        // literal's element type, so without it `L'a'` measured 1 byte
        // instead of 4 (#607).
        rep->keyword_id = c->keyword_id;
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_char_literal_rule() { return std::make_unique<CharLiteralRule>(); }
