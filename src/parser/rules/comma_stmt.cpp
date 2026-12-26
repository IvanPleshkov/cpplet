#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// Is the `T::type(x)` at `i` the first piece of a statement opened by a
// `typename`? Its callee has a nested-name-specifier, so the name after the
// type of `typename T::type f(x), g;` does not qualify.
bool follows_statement_typename(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::Block
        || !is_kw(peek(p, i, -1), KeywordId::Typename)) return false;
    const Node* before = i > 1 ? peek(p, i, -2) : nullptr;
    if (before && !is_stmt_kind(before->kind)) return false;
    const Node* call = peek(p, i);
    if (call->kind == NodeKind::BinaryOp && call->punct_id == PunctuatorId::Assign
        && call->children.size() == 2) call = call->children[0].get();
    if (!call || call->kind != NodeKind::CallExpr || call->children.empty()
        || !call->children[0]) return false;
    const Node* callee = call->children[0].get();
    if (callee->kind == NodeKind::TemplateId && !callee->children.empty()) {
        callee = callee->children[0].get();
    }
    return callee && callee->kind == NodeKind::QualifiedName;
}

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
        // Exception (#3295): `typename T::type(x), y;` — the keyword opens
        // the statement, whose commas list declarators or operands; the
        // scope builder reads the declaration
        // (`reread_typename_call_as_declaration`).
        // Exception (#2751): a label's statement — `L: x = 1, x += 41;`.
        // The `:` of `L :` is no statement either, and the same
        // stranding followed; `closes_label_head` (rule_helpers.h) is
        // the shared predicate.
        // An attribute belongs to the statement: `[[likely]] f(1), g();`.
        const long before = i > 0 ? before_attributes(p, i, -1) : -1;
        const bool operand_of_return =
            i > 0 && opens_full_expression(p, i, -1);
        if (i > 0 && !operand_of_return) {
            const Node* prev = peek(p, i, before);
            if (prev && !is_stmt_kind(prev->kind)
                && !opens_braceless_body(p, i, before)
                && !follows_statement_typename(p, i)
                && !closes_label_head(p, i, before)) return {};
        }

        // Operand positions, as RAW indices of the live siblings at
        // alive offsets 0, 2, 4, … from `i`. One forward cursor walks the
        // list: `peek(p, i, d)` re-walks from `i` on every call, which
        // made this scan quadratic per attempt over a long comma list
        // (an initializer table's Block). Same siblings, same answer —
        // a move-out below leaves `kind_at` untouched, exactly as
        // `index_alive_offset` saw it.
        const std::size_t n = p.children.size();
        auto next_alive = [&p, n](std::size_t pos) {
            do { ++pos; } while (pos < n && p.children.kind_at(pos) >= kNodeKindSlots);
            return pos;
        };
        auto node_at = [&p, n](std::size_t pos) -> const Node* {
            return pos < n ? p.children[pos].get() : nullptr;
        };
        std::vector<std::size_t> at{i};
        std::size_t pos = next_alive(i);
        while (is_punct(node_at(pos), PunctuatorId::Comma)) {
            const std::size_t epos = next_alive(pos);
            const Node* e = node_at(epos);
            if (!e || !is_expr_kind(e->kind)) return {};
            at.push_back(epos);
            pos = next_alive(epos);
        }
        if (at.size() < 2) return {};
        const Node* semi = node_at(pos);
        if (!is_punct(semi, PunctuatorId::Semicolon)) return {};

        auto comma = fresh(NodeKind::CommaExpr, *first, *p.children[at.back()]);
        for (std::size_t raw : at) {
            comma->children.push_back(std::move(p.children[raw]));
        }
        // The `return` / `co_return` leg: the semicolon was only a shape
        // check — it belongs to the return statement, which folds next.
        if (operand_of_return) {
            return {at.back() + 1 - i, std::move(comma), {}, {}};
        }
        auto stmt = fresh(NodeKind::ExprStmt, *comma, *semi);
        stmt->children.push_back(std::move(comma));
        return {pos + 1 - i, std::move(stmt), {}, {}};
    }
};

}  // namespace

RulePtr make_comma_stmt_rule() { return std::make_unique<CommaStmtRule>(); }
