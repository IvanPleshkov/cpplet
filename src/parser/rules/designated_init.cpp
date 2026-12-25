#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Dot, NameRef, =, Expr]` → `DesignatedInit(NameRef, Expr)`.
// C++20 designated-initializer entry inside a brace-enclosed
// initialiser list (`Point p = {.x = 1, .y = 2};`).
//
// Fires inside a `Block` (the not-yet-classified InitList) or an
// already-built `InitList`. The leading `.` is unambiguous in those
// contexts — there's no expression that legally starts with a bare
// `.` outside of member access, and member access always has an
// Expr to the LEFT of the dot, while a designator is the first entry
// or stands behind a `,`: `r.k = 6, r.j = 3;` in a block holds none.
//
// Must run BEFORE `binary-op` so the `=` between the field name
// and the value isn't claimed as a BinaryOp(=).
class DesignatedInitRule : public Rule {
public:
    std::string_view name() const override { return "designated-init"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Dot; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Block || k == NodeKind::InitList;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* dot = peek(p, i);
        const Node* name = peek(p, i, 1);
        const Node* eq = peek(p, i, 2);
        const Node* init = peek(p, i, 3);
        if (!is_punct(dot, PunctuatorId::Dot)) return {};
        if (const Node* before = i > 0 ? peek(p, i, -1) : nullptr;
            before && !is_punct(before, PunctuatorId::Comma)) return {};
        if (!name || name->kind != NodeKind::NameRef) return {};
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        if (!init || !is_expr_kind(init->kind)) return {};

        // Right-context guard: comma or end-of-parent (the closing
        // `}` was already stripped by Block formation).
        const Node* term = peek(p, i, 4);
        if (term && !is_punct(term, PunctuatorId::Comma)) return {};

        auto rep = fresh(NodeKind::DesignatedInit, *dot, *init);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
        return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_designated_init_rule() {
    return std::make_unique<DesignatedInitRule>();
}
