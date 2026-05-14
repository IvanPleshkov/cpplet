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
public:
    std::string_view name() const override { return "sizeof"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* wrap = peek(p, i + 1);
        if (!k || k->kind != NodeKind::TokenKw) return {};
        if (k->keyword_id != KeywordId::Sizeof
            && k->keyword_id != KeywordId::Alignof) return {};
        if (!wrap) return {};

        if (wrap->kind == NodeKind::ParenExpr) {
            auto rep = fresh(NodeKind::SizeofExpr, *k, *wrap);
            rep->keyword_id = k->keyword_id;
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
            return {2, std::move(rep)};
        }
        if (wrap->kind == NodeKind::ParenGroup
            && wrap->children.size() == 1) {
            const Node& inner = *wrap->children[0];
            if (is_type_kind(inner.kind) && inner.kind != NodeKind::NameRef) {
                auto rep = fresh(NodeKind::SizeofType, *k, *wrap);
                rep->keyword_id = k->keyword_id;
                rep->children.push_back(std::move(p.children[i + 1]->children[0]));
                return {2, std::move(rep)};
            }
        }
        return {};
    }
};

}  // namespace

RulePtr make_sizeof_rule() { return std::make_unique<SizeofRule>(); }
