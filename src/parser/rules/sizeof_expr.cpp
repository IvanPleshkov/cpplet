#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `sizeof <wrap>` where `<wrap>` is either a `ParenExpr` (parenthesised
// expression — produces `SizeofExpr`) or a `ParenGroup` whose single
// child is a non-NameRef type (produces `SizeofType`).
//
// The NameRef-inside-parens case is genuinely ambiguous (`sizeof(T)`
// vs `sizeof(name)`); we go with the Expr interpretation because
// paren-expr lifts `(name)` to a ParenExpr before this rule runs.
// `sizeof T::U` and `sizeof(T)` for user types T need step-9 lookup.
class SizeofRule : public Rule {
public:
    std::string_view name() const override { return "sizeof"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* wrap = peek(p, i + 1);
        if (!is_kw(k, KeywordId::Sizeof)) return {};
        if (!wrap) return {};

        if (wrap->kind == NodeKind::ParenExpr) {
            auto rep = fresh(NodeKind::SizeofExpr, *k, *wrap);
            // ParenExpr holds exactly one Expr child.
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
            return {2, std::move(rep)};
        }
        if (wrap->kind == NodeKind::ParenGroup
            && wrap->children.size() == 1) {
            const Node& inner = *wrap->children[0];
            // Type-only branch: a Type that's NOT a bare NameRef (a
            // bare NameRef would have been lifted to ParenExpr by
            // paren-expr).
            if (is_type_kind(inner.kind) && inner.kind != NodeKind::NameRef) {
                auto rep = fresh(NodeKind::SizeofType, *k, *wrap);
                rep->children.push_back(std::move(p.children[i + 1]->children[0]));
                return {2, std::move(rep)};
            }
        }
        return {};
    }
};

}  // namespace

RulePtr make_sizeof_rule() { return std::make_unique<SizeofRule>(); }
