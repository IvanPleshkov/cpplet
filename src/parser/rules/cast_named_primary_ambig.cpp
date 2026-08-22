#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// A C-style cast to a *typedef-name* immediately applied to a primary
// expression: `(size_t)5`, `(MyAlias)x`, `(std::size_t)n`. Without
// name lookup the parser can't tell whether the NameRef inside the
// parens is a type (→ a cast of the following operand) or a value
// (→ a parenthesised value, which makes the juxtaposition ill-formed).
// `cast-builtin` only fires for keyword-spelled builtin types and
// `cast-unary-ambig` only covers the `(name) * x` / `(name) & x`
// shape, so a parenthesised NameRef followed by a *non-operator*
// primary slipped through to `paren-expr`, which lifted `(name)` into
// a ParenExpr and stranded the operand (splitting `{p, (size_t)5}`
// into three init elements, tripping CB-143/165 std repros).
//
// Both readings survive as an `Ambiguous`; the resolver
// (try_resolve_cast_ambig) collapses to the cast when the name
// resolves to a type and to the bare ParenExpr otherwise.
//
// Priority: must fire BEFORE `paren-expr`.
class CastNamedPrimaryAmbigRule : public Rule {
public:
    std::string_view name() const override {
        return "cast-named-primary-ambig";
    }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 2; }

    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* rhs = peek(p, i, 1);
        if (!lhs || lhs->kind != NodeKind::ParenGroup) return {};
        if (lhs->children.size() != 1 || !lhs->children[0]) return {};
        const NodeKind ik = lhs->children[0]->kind;
        if (ik != NodeKind::NameRef
            && ik != NodeKind::QualifiedName
            && ik != NodeKind::TemplateId) return {};
        if (!rhs || !is_expr_kind(rhs->kind)) return {};

        // `(a)(b)` is genuinely call-vs-cast ambiguous (a might be a
        // callable value); leave a parenthesised operand to func-call /
        // named-cast handling. Braced operands aren't cast operands.
        if (rhs->kind == NodeKind::ParenExpr
            || rhs->kind == NodeKind::InitList
            || rhs->kind == NodeKind::DesignatedInit) {
            return {};
        }

        // CB-192 — defer when `rhs` is followed by a member-access
        // punctuator (`.` / `->`). The cast operand under
        // [expr.cast] is a unary-expression, and `a.b` / `a->b` is
        // a postfix-expression (= a unary-expression) — the cast
        // should bind to the WHOLE `id.v`, not just `id`. Without
        // this guard the rule eagerly forms `(size_t)id` and the
        // trailing `.v` ends up wrapped as
        // `MemberAccess(Ambiguous(CastExpr…), v)` whose left side
        // is a non-class CastExpr result → "member-access on non-
        // class type" placeholder. Same logic applies to subscript
        // (`[`) but `cast-named-primary-ambig` doesn't reach those
        // shapes (rhs is already folded to a SubscriptExpr by the
        // time we run).
        const Node* after_rhs = peek(p, i, 2);
        if (after_rhs && after_rhs->kind == NodeKind::TokenPunct
            && (after_rhs->punct_id == PunctuatorId::Dot
                 || after_rhs->punct_id == PunctuatorId::Arrow)) {
            return {};
        }
        // CB-202: same precedence concern for call / subscript /
        // (paren-grouped operand). `(T)foo(x)` means cast applied
        // to the whole call `foo(x)` — defer so func-call /
        // subscript folds rhs first; cast-named-primary-ambig
        // will fire on the next pass with the postfix-chain
        // result in rhs. Mirrors cast-builtin's analogous
        // postfix-binds-tighter guard.
        if (after_rhs && (after_rhs->kind == NodeKind::ParenGroup
                           || after_rhs->kind == NodeKind::ParenExpr
                           || after_rhs->kind == NodeKind::BracketGroup)) {
            return {};
        }

        // Allowlist the token immediately before the ParenGroup. A
        // C-cast `(T)primary` legitimately follows: nothing (start of
        // an expression / arg-list / statement), an operator or
        // separator punctuator, or a unary-expression-prefix keyword.
        // Everything else defers: a preceding folded expression means
        // the ParenGroup is that callee's argument list, a closing
        // bracket may be a template / named-cast `>`, and a leading
        // statement/type keyword (if/while/for/switch/new/decltype/
        // sizeof/...) owns its parens as a condition/operand — none of
        // which must be swallowed as a cast.
        if (i > 0 && !before_allows_cast(peek(p, i, -1))) return {};

        const Node& inner = *lhs->children[0];

        // Alt 1 — cast: CastExpr(NAME, operand).
        auto cast = fresh(NodeKind::CastExpr, *lhs, *rhs);
        cast->children.push_back(deep_copy(inner));
        cast->children.push_back(deep_copy(*rhs));

        // Alt 2 — value: ParenExpr(NAME). When `inner` is a value the
        // trailing primary has no valid expression reading, so this
        // branch is only ever chosen for ill-formed code; it keeps the
        // resolver's cast-vs-value machinery satisfied.
        auto paren = fresh(NodeKind::ParenExpr, *lhs, *lhs);
        paren->children.push_back(deep_copy(inner));

        auto rep = fresh(NodeKind::Ambiguous, *lhs, *rhs);
        rep->children.push_back(std::move(cast));
        rep->children.push_back(std::move(paren));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }

private:
    static bool before_allows_cast(const Node* before) {
        if (!before) return true;
        if (before->kind == NodeKind::TokenPunct) {
            switch (before->punct_id) {
                case PunctuatorId::RightParen:
                case PunctuatorId::RightBracket:
                case PunctuatorId::RightBrace:
                case PunctuatorId::Greater:
                    return false;
                default:
                    return true;
            }
        }
        if (before->kind == NodeKind::TokenKw) {
            switch (before->keyword_id) {
                case KeywordId::Return:
                case KeywordId::Throw:
                case KeywordId::Delete:
                case KeywordId::CoReturn:
                case KeywordId::CoYield:
                case KeywordId::CoAwait:
                    return true;
                default:
                    return false;
            }
        }
        // A still-UNFOLDED ParenGroup is not a folded expression, so it
        // is never a callee whose argument list this could be: the one
        // shape that puts a bare ParenGroup immediately before
        // `(Name) operand` is an enclosing C-style cast — `(int)(T)x`,
        // `(int)(MyAlias)x` — plus the statement forms whose parens the
        // owning keyword already claimed (`if (c) (T)x;`). Deferring
        // here let paren-expr lift `(T)` into a ParenExpr, after which
        // cast-builtin swallowed it as the OUTER cast's operand and the
        // real operand was stranded as a separate statement
        // (`(int)(T)x` → `CastExpr(int, ParenExpr(T))` + `ExprStmt(x)`,
        // reaching the lowerer as a Placeholder). The cast operand in
        // [expr.cast] is itself a cast-expression, so the inner cast has
        // to fold first. #832 / #669 follow-on.
        if (before->kind == NodeKind::ParenGroup) return true;
        // A preceding folded node (NameRef, BuiltinType, …) → the
        // ParenGroup is its argument list / not a cast position.
        return false;
    }
};

}  // namespace

RulePtr make_cast_named_primary_ambig_rule() {
    return std::make_unique<CastNamedPrimaryAmbigRule>();
}
