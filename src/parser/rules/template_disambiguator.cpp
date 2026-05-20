#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `T::template X<args>` — the `template` keyword between a nested-
// name-specifier (`::`) and a templated member name is a parse-time
// disambiguator. cpplet's TemplateId rule is already structural
// (no phase-1 lookup of the head's templatedness required), so the
// keyword has no semantic effect — we just need to remove it from
// the parse stream so qualified-name composition continues
// uninterrupted.
//
// Restricted to the post-`::` slot. The same `template` keyword
// also appears at the head of `template-decl` / `template-for` and
// inside reflection splicers; those rules accept their own first
// keyword, so the contextual gate keeps us out of their way.
class TemplateDisambiguatorRule : public Rule {
public:
    std::string_view name() const override {
        return "template-disambiguator";
    }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TokenKw;
    }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Template;
    }
    std::size_t lookforward() const override { return 1; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Template)) return {};
        if (i == 0) return {};
        const Node* prev = peek(p, i, -1);
        if (!is_punct(prev, PunctuatorId::ScopeResolution)
            && !is_punct(prev, PunctuatorId::Dot)
            && !is_punct(prev, PunctuatorId::Arrow)) {
            return {};
        }
        // Make sure something follows — otherwise we'd be stripping
        // a stray `template` at end-of-stream. The follow-slot may
        // be a NameRef (about to fold into a TemplateId once the
        // `<...>` lands), a TemplateId (already folded), or a
        // QualifiedName whose head is a TemplateId (`rebind<U>::other`
        // already folded). Don't restrict beyond presence — the
        // qualified-name / member-access fold downstream filters by
        // shape.
        const Node* next = peek(p, i, 1);
        if (!next) return {};
        // Replace the 1-slot `[template]` window with nothing —
        // express this by returning the next sibling unchanged
        // wrapped via `consumed=1, replacement=nullptr`-equivalent.
        // The rule API doesn't support empty replacement, so we
        // return the next node and consume two slots, effectively
        // dropping the `template` keyword in place.
        const std::size_t kw_idx = index_alive_offset(p, i, 0);
        const std::size_t next_idx = index_alive_offset(p, i, 1);
        auto next_owned = std::move(p.children[next_idx]);
        return {next_idx - kw_idx + 1, std::move(next_owned)};
    }
};

}  // namespace

RulePtr make_template_disambiguator_rule() {
    return std::make_unique<TemplateDisambiguatorRule>();
}
