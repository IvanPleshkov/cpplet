#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Keyword(const), Type]` → `QualifiedType(const, T)`. Prefix-const
// only; suffix `T const` is deferred. Fires above pointer-type /
// reference-type so they see the wrapped type as a Type.
class QualifiedTypeConstRule : public Rule {
public:
    std::string_view name() const override { return "qualified-type-const"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* t = peek(p, i + 1);
        if (!is_kw(k, KeywordId::Const)) return {};
        if (!t || !is_type_kind(t->kind)) return {};
        auto rep = fresh(NodeKind::QualifiedType, *k, *t);
        rep->keyword_id = KeywordId::Const;
        rep->children.push_back(std::move(p.children[i + 1]));
        return {2, std::move(rep)};
    }
};

}  // namespace

RulePtr make_qualified_type_const_rule() {
    return std::make_unique<QualifiedTypeConstRule>();
}
