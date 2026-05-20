#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[ParenGroup{single BuiltinType}, Expr]` → `CastExpr(Type, Expr)`.
// Unambiguous: a `BuiltinType` like `int` can't also be a value.
class CastBuiltinRule : public Rule {
public:
    std::string_view name() const override { return "cast-builtin"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* rhs = peek(p, i, 1);
        if (!lhs || lhs->kind != NodeKind::ParenGroup) return {};
        if (lhs->children.size() != 1) return {};
        if (lhs->children[0]->kind != NodeKind::BuiltinType) return {};
        // `auto` is never a valid cast destination — leaves room for
        // `decltype(auto)` to form via decltype-expr instead of being
        // mis-claimed as a `(auto) operand` cast.
        if (lhs->children[0]->keyword_id == KeywordId::Auto) return {};
        if (!rhs || !is_expr_kind(rhs->kind)) return {};
        // `sizeof (T) <op> ...` / `alignof (T) <op> ...` — the
        // ParenGroup belongs to the sizeof/alignof operand, not a
        // C-style cast. Defer so the sizeof rule claims `(T)` as
        // its argument first. Without this guard, `sizeof(int) + 1`
        // got eaten as `sizeof((int)+1)` (cast applied to `+1`),
        // which then failed in IR with "sizeof: type unresolved"
        // because the cast result isn't a recognised type.
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (is_kw(before, KeywordId::Sizeof)
                || is_kw(before, KeywordId::Alignof)) {
                return {};
            }
        }
        // Postfix binds tighter than C-style cast — `(int)x.y()`
        // means `(int)(x.y())`, not `((int)x).y()`. When the slot
        // after `rhs` is a postfix operator (`.`, `->`, `(`, `[`,
        // `++`, `--`), defer so member-access / func-call /
        // subscript / postfix-inc/dec can fold rhs first; cast-
        // builtin will fire on the next pass with the postfix-chain
        // result in rhs.
        const Node* after = peek(p, i, 2);
        if (after && after->kind == NodeKind::TokenPunct) {
            switch (after->punct_id) {
                case PunctuatorId::Dot:
                case PunctuatorId::Arrow:
                case PunctuatorId::PlusPlus:
                case PunctuatorId::MinusMinus:
                    return {};
                default:
                    break;
            }
        }
        // `rhs` followed by an already-formed ParenGroup /
        // ParenExpr / BracketGroup (call / subscript) — same
        // precedence rule. ParenExpr appears when an earlier pass
        // lifted the `(args)` ParenGroup into an expression before
        // cast-builtin re-scanned; without it `(int)inc(10)` slips
        // through on the second pass.
        if (after && (after->kind == NodeKind::ParenGroup
                       || after->kind == NodeKind::ParenExpr
                       || after->kind == NodeKind::BracketGroup)) {
            return {};
        }

        auto rep = fresh(NodeKind::CastExpr, *lhs, *rhs);
        rep->children.push_back(std::move(p.children[i]->children[0]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_cast_builtin_rule() { return std::make_unique<CastBuiltinRule>(); }
