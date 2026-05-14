#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Expr . NameRef` or `Expr -> NameRef` → MemberAccess. Tighter
// binding than any binary op, so this rule sits above `binary-op` in
// priority.
class MemberAccessRule : public Rule {
public:
    std::string_view name() const override { return "member-access"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* obj = peek(p, i);
        const Node* op = peek(p, i + 1);
        const Node* member = peek(p, i + 2);
        if (!obj || !is_expr_kind(obj->kind)) return {};
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::Dot
            && op->punct_id != PunctuatorId::Arrow) return {};
        if (!member || member->kind != NodeKind::NameRef) return {};
        // Guard against eating a function-call argument tail.
        // For chains like `a.foo(5).bar()`, after `(5)` has folded to
        // a `ParenExpr`, we get `[…, MemberAccess(a, foo), ParenExpr(5),
        // ., bar, …]`. Without this check, member-access greedily
        // folds `[ParenExpr, ., bar]` before `func-call` can match
        // `[MemberAccess, ParenExpr]`. Defer when `obj` is a
        // `ParenExpr` whose preceding sibling is itself an Expr —
        // that's the call-arg-tail shape.
        if (obj->kind == NodeKind::ParenExpr && i > 0) {
            const Node* prev = peek(p, i - 1);
            if (prev && is_expr_kind(prev->kind)) return {};
        }

        auto rep = fresh(NodeKind::MemberAccess, *obj, *member);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[i + 2]));
        return {3, std::move(rep)};
    }
};

}  // namespace

RulePtr make_member_access_rule() { return std::make_unique<MemberAccessRule>(); }
