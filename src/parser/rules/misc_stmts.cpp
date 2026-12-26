#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[goto, NameRef, ;]` → GotoStmt(NameRef).
class GotoStmtRule : public Rule {
public:
    std::string_view name() const override { return "goto-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Goto; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* label = peek(p, i, 1);
        const Node* sc = peek(p, i, 2);
        if (!is_kw(k, KeywordId::Goto)) return {};
        if (!label || label->kind != NodeKind::NameRef) return {};
        if (!is_punct(sc, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::GotoStmt, *k, *sc);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

// `[NameRef, :, Stmt]` inside a Block → LabelStmt(NameRef, Stmt).
// It does not itself test whether `:` is a ternary's or a class-base
// spec's. Inside a Block neither shape competes — `?:` is
// folded into a TernaryExpr long before this fires, and base specs
// don't live in Block. That holds only while every middle operand
// folds before expr-stmt claims the third: a bare `new D` that waited
// for a `;` / `,` / `)` let `D : nullptr;` fold here (#2516, fixed in
// new-expr, which now also stops at the `:`).
//
// `[NameRef, :, ;]` is the same statement with an EMPTY statement for
// a body (`e:;`) — a very common way to write a landing pad right
// before a `}`. There is no rule that folds a lone `;` into a
// statement node, so `is_stmt_kind` used to reject it, the whole
// label stayed unfolded, and the bare `NameRef` left behind in the
// Block was reported as an undeclared identifier while `goto e`
// found no label at all (#565). Fold it here and synthesise the
// `EmptyStmt` body ourselves.
class LabelStmtRule : public Rule {
public:
    std::string_view name() const override { return "label-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* label = peek(p, i);
        const Node* colon = peek(p, i, 1);
        // `x: [[unlikely]] f();` — the attribute belongs to the statement
        // ([stmt.pre]/1); one of a declaration waits for decl-modifier.
        long at = 2;
        while (peek(p, i, at) && peek(p, i, at)->kind == NodeKind::AttributeList) ++at;
        const Node* body = peek(p, i, at);
        if (at > 2 && (!body || !is_stmt_kind(body->kind)
                       || body->kind == NodeKind::VarDecl)) return {};
        if (!label || label->kind != NodeKind::NameRef) return {};
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        // A label needs no statement after it (C++23, [stmt.label]/1): one
        // closing its block, or standing before a declaration other than
        // a plain variable, becomes a label on an empty statement. The
        // declaration stays a child of the Block, where the passes that
        // read the declarations of a block look for it (#838).
        const bool alone = !body || (!is_stmt_kind(body->kind)
            && (is_declaration_statement(*body)
                || body->kind == NodeKind::StructuredBindingDecl));
        if (alone) {
            if (!colon_closes_label(p, index_alive_offset(p, i, 1))) return {};
            auto rep = fresh(NodeKind::LabelStmt, *label, *colon);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(fresh(NodeKind::EmptyStmt, *colon, *colon));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        const bool empty_body = is_punct(body, PunctuatorId::Semicolon);
        if (!empty_body && !is_stmt_kind(body->kind)) return {};
        auto rep = fresh(NodeKind::LabelStmt, *label, *body);
        rep->children.push_back(std::move(p.children[i]));
        if (empty_body) {
            rep->children.push_back(fresh(NodeKind::EmptyStmt, *body, *body));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, at)]));
        }
        return {index_alive_offset(p, i, at) + 1 - i, std::move(rep)};
    }
};

// A LONE `;` inside a Block → EmptyStmt (#574).
//
// Every other statement rule swallows its own terminating `;`, so a
// semicolon that is still sitting in a Block *after* the statement in
// front of it has folded is an empty statement — `{ ; return 0; }` and
// the `case K:;` / `default:;` markers that corpus code writes before a
// closing brace. Without this rule the token survived to lowering and
// died with `statement kind not yet supported: Placeholder`.
//
// The "already folded in front of it" test is what keeps this rule from
// stealing a terminator some other rule is still waiting for: `return 0
// ;` only reaches here once `return 0` is an unfolded fragment, and an
// `IntegerLit` predecessor is rejected. A `Block` in front counts only
// where it is itself a statement, that is behind a finished statement or
// at the beginning (`{ f(); };`): it also stands mid-declaration (`auto
// f = []{ … };`, `enum E { … };`), where the trailing `;` still belongs
// to the enclosing rule.
//
// The BODY position needs its own leg (#654). In `while (a--) ;`,
// `for (…) ;`, `if (a) ; else ;` and `do ; while (c);` the null
// statement follows the loop/if HEAD, not a finished statement, so the
// predecessor test above correctly declines and nothing else folds it —
// expr-stmt then mis-claimed the head's own `ParenExpr` plus the `;` as
// a single ExprStmt and the whole loop reached lowering as a
// Placeholder. `body_position` recognises exactly those left contexts.
class EmptyStmtRule : public Rule {
public:
    std::string_view name() const override { return "empty-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Semicolon; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    std::size_t lookforward() const override { return 1; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* sc = peek(p, i);
        if (!is_punct(sc, PunctuatorId::Semicolon)) return {};
        const Node* prev = peek_prev_alive(p, i);
        if (prev && !finished_statement(p, i, prev) && !body_position(p, i, prev)) {
            return {};
        }
        return {1, fresh(NodeKind::EmptyStmt, *sc, *sc)};
    }

private:
    static bool finished_statement(const Node& p, std::size_t i, const Node* prev) {
        const bool after_block = prev->kind == NodeKind::Block;
        for (long off = -2; prev && prev->kind == NodeKind::Block; --off) prev = peek(p, i, off);
        // A function in front of the block may be the one whose body it is.
        return !prev || is_header_stmt(prev)
            || (is_declaration_statement(*prev) && !(after_block && prev->kind == NodeKind::FuncDecl));
    }

    // True when the `;` at `i` sits in a statement BODY slot, i.e. its
    // left context is a just-folded loop/if head.
    static bool body_position(const Node& p, std::size_t i, const Node* prev) {
        // `do ;` and `else ;` — the keyword is the whole head.
        if (is_kw(prev, KeywordId::Do) || is_kw(prev, KeywordId::Else))
            return true;
        // `if (c) ;` / `while (c) ;` / `switch (c) ;` lift their
        // condition to a ParenExpr; a for-header stays a ParenGroup.
        if (prev->kind != NodeKind::ParenExpr
            && prev->kind != NodeKind::ParenGroup) return false;
        // Hop back over the head's optional parts to the introducing
        // keyword: `[[likely]]` attributes, `if constexpr`'s
        // `constexpr` and `if consteval`. Table and walk are the
        // shared ones (`condition_keyword_before`, rule_helpers.h,
        // #1052 D6) — this was the eighth hand-rolled copy. It is the
        // one caller that needs the offset the walk landed on, for the
        // `do while (c) ;` case below, so the helper hands it back.
        // COUPLING (review of #1055): `body_position` decides the body
        // of every keyword in the shared table — the `switch` below
        // absorbs an ADDED keyword, but REMOVING one from
        // `is_condition_keyword` (unary_prefix's copy once omitted `for`)
        // would silently kill `for (…) ;` here. Keep the table total.
        long back = 0;
        const Node* head = condition_keyword_before(p, i, -2, &back);
        if (!head) return false;
        switch (head->keyword_id) {
            case KeywordId::If:
            case KeywordId::For:
            case KeywordId::Switch:
                return true;
            case KeywordId::While: {
                // `do while (c) ;` — a `while` whose own left neighbour
                // is the live `do` opens the do-statement's BODY, so
                // this `;` is that while's null body and NOT the do's
                // terminator (#663). Deciding it here is what breaks
                // the permanent-refusal cycle: the do can only fold
                // once its body folds, and its body can only fold once
                // this `;` does.
                if (is_kw(peek(p, i, back - 1), KeywordId::Do)) return true;
                // Otherwise `while (c) ;` is a loop with a null body
                // only if this `while` is not the trailer of a
                // do-statement, whose own `;` is the statement
                // terminator. A do-statement that has already folded
                // left no `do` keyword behind, so a live one at this
                // level means do-stmt is still waiting for this
                // semicolon.
                for (std::size_t j = i; j-- > 0; ) {
                    const Node* n = p.children[j].get();
                    if (n && is_kw(n, KeywordId::Do)) return false;
                }
                return true;
            }
            default:
                return false;
        }
    }
};

// `[asm, ParenExpr/ParenGroup{string}, ;]` → AsmStmt(StringLit).
// Body content is recorded for visibility; we don't interpret it.
class AsmStmtRule : public Rule {
public:
    std::string_view name() const override { return "asm-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Asm; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* arg = peek(p, i, 1);
        const Node* sc = peek(p, i, 2);
        if (!is_kw(k, KeywordId::Asm)) return {};
        if (!arg) return {};
        if (!is_punct(sc, PunctuatorId::Semicolon)) return {};
        auto rep = fresh(NodeKind::AsmStmt, *k, *sc);
        // Pull out the string content if present; otherwise just
        // emit an empty AsmStmt.
        if (arg->kind == NodeKind::ParenExpr && !arg->children.empty()) {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        } else if (arg->kind == NodeKind::ParenGroup
                    && arg->children.size() == 1) {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        }
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_goto_stmt_rule()  { return std::make_unique<GotoStmtRule>(); }
RulePtr make_label_stmt_rule() { return std::make_unique<LabelStmtRule>(); }
RulePtr make_asm_stmt_rule()   { return std::make_unique<AsmStmtRule>(); }
RulePtr make_empty_stmt_rule() { return std::make_unique<EmptyStmtRule>(); }
