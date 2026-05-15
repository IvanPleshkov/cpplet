#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[:, [access]? BaseName (, [access]? BaseName)*]` directly after a
// `class/struct NameRef [final]?` head → BaseSpec (single) or
// BaseSpecList (multi-base). Each base becomes a BaseSpec node whose
// `keyword_id` holds the access keyword (Invalid = unspecified) and
// whose single child is the base name (NameRef / QualifiedName).
class BaseSpecRule : public Rule {
public:
    std::string_view name() const override { return "base-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i < 2) return {};
        const Node* colon = peek(p, i);
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        // Look back over an optional contextual `final` between the
        // class-name and the `:`.
        std::size_t back = i - 1;
        const Node* maybe_final = peek(p, back);
        if (maybe_final && maybe_final->kind == NodeKind::NameRef
            && maybe_final->text == "final" && back > 0) {
            --back;
        }
        const Node* head_name = peek(p, back);
        if (back == 0) return {};
        const Node* head_kw = peek(p, back - 1);
        if (!head_kw || head_kw->kind != NodeKind::TokenKw) return {};
        if (head_kw->keyword_id != KeywordId::Class
            && head_kw->keyword_id != KeywordId::Struct) return {};
        if (!head_name || head_name->kind != NodeKind::NameRef) return {};

        // Walk forward parsing comma-separated `[access]? base-name`
        // entries. Stop at the first child that doesn't fit (typically
        // the `{` opening the ClassBody, which by this point has
        // already folded into a ClassBody node).
        std::vector<NodePtr> bases;
        std::size_t cur = i + 1;
        while (true) {
            KeywordId access = KeywordId::Invalid;
            const Node* maybe_access = peek(p, cur);
            if (maybe_access && maybe_access->kind == NodeKind::TokenKw
                && (maybe_access->keyword_id == KeywordId::Public
                    || maybe_access->keyword_id == KeywordId::Private
                    || maybe_access->keyword_id == KeywordId::Protected)) {
                access = maybe_access->keyword_id;
                ++cur;
            }
            const Node* base = peek(p, cur);
            if (!base || (base->kind != NodeKind::NameRef
                          && base->kind != NodeKind::QualifiedName)) {
                if (bases.empty()) return {};
                // Trailing comma or malformed shape — bail.
                return {};
            }
            auto entry = fresh(NodeKind::BaseSpec, *colon, *base);
            entry->keyword_id = access;
            entry->children.push_back(std::move(p.children[cur]));
            bases.push_back(std::move(entry));
            ++cur;
            // Optional comma → continue; otherwise stop.
            if (is_punct(peek(p, cur), PunctuatorId::Comma)) {
                ++cur;
                continue;
            }
            break;
        }

        std::size_t consumed = cur - i;
        if (bases.size() == 1) {
            return {consumed, std::move(bases.front())};
        }
        auto list = fresh(NodeKind::BaseSpecList, *colon, *bases.back());
        for (auto& b : bases) list->children.push_back(std::move(b));
        return {consumed, std::move(list)};
    }
};

}  // namespace

RulePtr make_base_spec_rule() { return std::make_unique<BaseSpecRule>(); }
