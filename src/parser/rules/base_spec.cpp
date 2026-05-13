#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[:, [access]?, BaseName]` directly after a `class/struct NameRef`
// class head → BaseSpec. Single-inheritance only at this step;
// multiple bases (comma-separated) wait for a `BaseSpecList` wrapper.
class BaseSpecRule : public Rule {
public:
    std::string_view name() const override { return "base-spec"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i < 2) return {};
        const Node* colon = peek(p, i);
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        const Node* head_kw = nullptr;
        const Node* head_name = nullptr;
        // Look back over an optional contextual `final` between the
        // class-name and the `:`.
        std::size_t back = i - 1;
        const Node* maybe_final = peek(p, back);
        if (maybe_final && maybe_final->kind == NodeKind::NameRef
            && maybe_final->text == "final" && back > 0) {
            --back;
        }
        head_name = peek(p, back);
        if (back == 0) return {};
        head_kw = peek(p, back - 1);
        if (!head_kw || head_kw->kind != NodeKind::TokenKw) return {};
        if (head_kw->keyword_id != KeywordId::Class
            && head_kw->keyword_id != KeywordId::Struct) return {};
        if (!head_name || head_name->kind != NodeKind::NameRef) return {};

        KeywordId access = KeywordId::Invalid;
        std::size_t base_idx = i + 1;
        const Node* maybe_access = peek(p, base_idx);
        if (maybe_access && maybe_access->kind == NodeKind::TokenKw
            && (maybe_access->keyword_id == KeywordId::Public
                || maybe_access->keyword_id == KeywordId::Private
                || maybe_access->keyword_id == KeywordId::Protected)) {
            access = maybe_access->keyword_id;
            ++base_idx;
        }
        const Node* base = peek(p, base_idx);
        if (!base || (base->kind != NodeKind::NameRef
                      && base->kind != NodeKind::QualifiedName)) return {};

        auto rep = fresh(NodeKind::BaseSpec, *colon, *base);
        rep->keyword_id = access;
        rep->children.push_back(std::move(p.children[base_idx]));
        return {base_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_base_spec_rule() { return std::make_unique<BaseSpecRule>(); }
