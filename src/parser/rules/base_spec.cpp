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
        const Node* head_kw = peek(p, back, -1);
        if (!head_kw || head_kw->kind != NodeKind::TokenKw) return {};
        if (head_kw->keyword_id != KeywordId::Class
            && head_kw->keyword_id != KeywordId::Struct) return {};
        // Head name is usually `NameRef Foo`; for class-template
        // specialisations the head is a `TemplateId(Foo, args)` —
        // accept both shapes.
        if (!head_name) return {};
        if (head_name->kind != NodeKind::NameRef
            && head_name->kind != NodeKind::TemplateId) return {};

        // Walk forward parsing comma-separated `[virtual]? [access]? base-name`
        // entries (either ordering of virtual/access is accepted per C++).
        // Stop at the first child that doesn't fit (typically the `{`
        // opening the ClassBody, which by this point has already folded
        // into a ClassBody node).
        std::vector<NodePtr> bases;
        std::size_t cur = i + 1;
        while (true) {
            KeywordId access = KeywordId::Invalid;
            bool is_virtual = false;
            // Accept up to two qualifier keywords in either order.
            for (int slot = 0; slot < 2; ++slot) {
                const Node* kw = peek(p, cur);
                if (!kw || kw->kind != NodeKind::TokenKw) break;
                if (kw->keyword_id == KeywordId::Virtual && !is_virtual) {
                    is_virtual = true;
                    ++cur;
                    continue;
                }
                if (access == KeywordId::Invalid
                    && (kw->keyword_id == KeywordId::Public
                        || kw->keyword_id == KeywordId::Private
                        || kw->keyword_id == KeywordId::Protected)) {
                    access = kw->keyword_id;
                    ++cur;
                    continue;
                }
                break;
            }
            const Node* base = peek(p, cur);
            if (!base || (base->kind != NodeKind::NameRef
                          && base->kind != NodeKind::QualifiedName
                          // `: integral_constant<size_t, 2>` — the
                          // base class is itself a TemplateId.
                          && base->kind != NodeKind::TemplateId)) {
                if (bases.empty()) return {};
                // Trailing comma or malformed shape — bail.
                return {};
            }
            // If the base is still a bare `NameRef` / `QualifiedName`
            // and the next sibling is `<`, the template-id-typed
            // rule hasn't folded the trailing `<args>` yet (often
            // because the inner args still need a sibling rule to
            // ripen — e.g. a CallExpr argument). Defer so the
            // BaseSpec captures the full `Tmpl<args>` form on the
            // next pass instead of swallowing the bare name.
            if ((base->kind == NodeKind::NameRef
                  || base->kind == NodeKind::QualifiedName)
                && is_punct(peek(p, cur, 1), PunctuatorId::Less)) {
                return {};
            }
            auto entry = fresh(NodeKind::BaseSpec, *colon, *base);
            entry->keyword_id = access;
            entry->int_value = is_virtual ? 1 : 0;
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
