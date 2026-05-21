#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// A type spec that is unambiguously a *type* — built only from
// BuiltinType / QualifiedType / PointerType / ArrayType. No NameRef
// anywhere, so it can't collide with the expression interpretation
// of `(name)(args)`. Used to keep cast-builtin's wide-paren-form
// safe: `(void*)v`, `(const char*)"x"`, `(int*)p` all qualify;
// `(MyClass*)p` does NOT (it still needs cast-unary-ambig / named
// cast handling).
bool is_pure_builtin_type_spec(const Node& n) {
    if (n.kind == NodeKind::BuiltinType) return true;
    if (n.kind == NodeKind::QualifiedType
        || n.kind == NodeKind::PointerType
        || n.kind == NodeKind::ArrayType) {
        for (const auto& c : n.children) {
            if (!c) continue;
            // Skip non-type children (array size IntegerLit etc.).
            if (c->kind == NodeKind::IntegerLit) continue;
            if (!is_pure_builtin_type_spec(*c)) return false;
        }
        return true;
    }
    return false;
}

// `[ParenGroup{single BuiltinType-only type spec}, Expr]`
//   → `CastExpr(Type, Expr)`.
// Unambiguous: a built-in-only type spec like `int`, `void*`,
// `const char*` can't also be a value.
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
        if (!lhs->children[0]) return {};
        if (!is_pure_builtin_type_spec(*lhs->children[0])) return {};
        // `auto` is never a valid cast destination — leaves room for
        // `decltype(auto)` to form via decltype-expr instead of being
        // mis-claimed as a `(auto) operand` cast.
        if (lhs->children[0]->kind == NodeKind::BuiltinType
            && lhs->children[0]->keyword_id == KeywordId::Auto) return {};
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
