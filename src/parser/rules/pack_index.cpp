#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef, Ellipsis, BracketGroup[Expr]]` → `PackIndex(NameRef, Expr)`.
//
// C++26 pack indexing ([temp.variadic], P2662) — `pack...[N]`
// selects the `N`-th element of a parameter pack at instantiation
// time, both in type positions (`Ts...[0]`) and expression
// positions (`args...[0]`). The result kind is determined by the
// pack's element kind during substitution; at parse time we
// produce a single PackIndex node and let the substitute /
// constexpr-fold passes resolve the rest.
//
// Sits BEFORE `pack-expansion` in the rule ordering so the
// `[NameRef, Ellipsis]` slot doesn't get folded into a
// `PackExpansion` first (PackExpansion accepts a non-terminator
// `[` in its right-context check would otherwise reject — but
// rule ordering keeps the precedence explicit). Left as a NameRef
// pack reference because that's how packs are spelled at the use
// site; the substitute pass keys on the NameRef's `text` against
// the active `SubstitutionPackMap`.
class PackIndexRule : public Rule {
public:
    std::string_view name() const override { return "pack-index"; }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::TokenPunct;
    }
    bool accepts_second_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::Ellipsis;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* pack = peek(p, i);
        const Node* ell = peek(p, i, 1);
        const Node* brk = peek(p, i, 2);
        if (!pack || !ell || !brk) return {};
        if (!is_punct(ell, PunctuatorId::Ellipsis)) return {};
        // Only NameRef pack references are recognised here. A
        // qualified-name pack (`std::Ts...[0]`) would need a
        // wider rule; reflect packs aren't supported in this rule
        // either.
        if (pack->kind != NodeKind::NameRef) return {};
        if (brk->kind != NodeKind::BracketGroup) return {};
        // The bracket must enclose exactly one expression — the
        // index. Multi-children or empty brackets aren't valid
        // pack-index syntax. `BracketGroup` from the lexer carries
        // its inner content as children; subscript and array-type
        // forms both share this shape.
        if (brk->children.size() != 1 || !brk->children[0]) return {};
        const Node& idx = *brk->children[0];
        if (!is_expr_kind(idx.kind)) return {};

        auto rep = fresh(NodeKind::PackIndex, *pack, *brk);
        // Children: [NameRef pack, Expr index]
        rep->children.push_back(std::move(p.children[i]));
        // The index Expr is owned by the BracketGroup; clone it
        // so the BracketGroup's children stay intact (the rule
        // engine treats the source children as logically replaced
        // by the returned subtree, but other passes may still
        // walk the original buffer).
        rep->children.push_back(deep_copy(idx));
        const std::size_t consumed =
            index_alive_offset(p, i, 2) + 1 - i;
        return {consumed, std::move(rep)};
    }
};

}  // namespace

RulePtr make_pack_index_rule() {
    return std::make_unique<PackIndexRule>();
}
