#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// `Expr , Expr [, Expr]* ;` in a Block → ExprStmt(CommaExpr(...)).
//
// The comma operator in DISCARDED-VALUE position: `a = 1, b = 2;`.
// `comma-expr` only ever sees a parenthesised comma list (an
// `ArgList` inside a `ParenGroup`); at statement level there are no
// parentheses, so nothing folded the commas and `expr-stmt` grabbed
// the LAST operand alone — leaving `a = 1` and the `,` loose in the
// Block, which lower to a Placeholder statement (#274).
//
// The dangerous look-alike is a multi-declarator declaration
// (`int a = 1, b = 2;`, `MyType x, y;`), whose comma is a separator,
// not an operator. Two things keep us off it: `multi-decl` / `var-decl`
// are registered ahead of this rule, and the statement-boundary guard
// below refuses to start anywhere except right after a completed
// statement — a declaration's leading type spec is an expr- or
// type-shaped sibling, never a statement, so the shape never matches.
class CommaStmtRule : public Rule {
public:
    std::string_view name() const override { return "comma-stmt"; }
    // Block = ordinary statement context. ParenGroup = a for-header's
    // init/cond slots, which also end in `;` — same shape, same rule
    // (`for (i = 0, j = 10; …)`). A call's argument ParenGroup has no
    // `;` in it, so it can never match.
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Block || k == NodeKind::ParenGroup;
    }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::Comma;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* first = peek(p, i);
        if (!first || !is_expr_kind(first->kind)) return {};
        if (!is_punct(peek(p, i, 1), PunctuatorId::Comma)) return {};
        // Statement boundary: the previous live sibling must be a
        // finished statement (or nothing at all). Anything else means
        // we are looking at the tail of a declaration or of a
        // not-yet-folded construct that owns these commas.
        // Exception (#1075): a control-flow HEAD is not a statement,
        // but the comma expression right after it IS its braceless
        // body — `if (a) (b), (x);`, `if (a) b = 5, x = 6;`,
        // `… else (y) = 7, (z) = 8;`. Without this the guard defers
        // forever: `expr-stmt` then takes the LAST operand alone and
        // the keyword strands as a bare `TokenKw` (Placeholder, trap).
        // `opens_braceless_body` is the shared predicate (rule_helpers.h)
        // over the shared keyword table — no second copy of the walk.
        // Exception (#1085): `return` / `co_return` take a full
        // `expression`, so `return p, q;` is a comma expression in the
        // return's OPERAND — not a statement of its own. Same stranding
        // as above (the keyword is no statement either), but a
        // different handshake: we must hand `return-stmt` an EXPRESSION
        // and leave the `;` for it, so this leg folds a bare `CommaExpr`
        // and stops before the semicolon. `throw` / `co_yield` /
        // `delete` / `co_await` are deliberately NOT in the helper's
        // table — their operand is narrower than `expression`, so their
        // top-level comma is not theirs to take.
        const bool operand_of_return =
            i > 0 && opens_full_expression(p, i, -1);
        if (i > 0 && !operand_of_return) {
            const Node* prev = peek(p, i, -1);
            if (prev && !is_stmt_kind(prev->kind)
                && !opens_braceless_body(p, i, -1)) return {};
        }

        // Operand offsets, as live-sibling deltas from `i`.
        std::vector<long> at{0};
        long d = 1;
        while (is_punct(peek(p, i, d), PunctuatorId::Comma)) {
            const Node* e = peek(p, i, d + 1);
            if (!e || !is_expr_kind(e->kind)) return {};
            at.push_back(d + 1);
            d += 2;
        }
        if (at.size() < 2) return {};
        const Node* semi = peek(p, i, d);
        if (!is_punct(semi, PunctuatorId::Semicolon)) return {};

        auto comma = fresh(NodeKind::CommaExpr, *first, *peek(p, i, at.back()));
        for (long off : at) {
            comma->children.push_back(std::move(p.children[index_alive_offset(p, i, off)]));
        }
        // The `return` / `co_return` leg: the semicolon was only a shape
        // check — it belongs to the return statement, which folds next.
        if (operand_of_return) {
            return {index_alive_offset(p, i, at.back()) + 1 - i, std::move(comma), {}, {}};
        }
        auto stmt = fresh(NodeKind::ExprStmt, *comma, *semi);
        stmt->children.push_back(std::move(comma));
        return {index_alive_offset(p, i, d) + 1 - i, std::move(stmt), {}, {}};
    }
};

}  // namespace

RulePtr make_comma_stmt_rule() { return std::make_unique<CommaStmtRule>(); }
