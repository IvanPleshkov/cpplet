#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/rules/cond_decl.h"

using namespace rules;

namespace {

// `if (cond) then-stmt [else stmt]` → IfStmt. The condition is a
// `ParenExpr` after `paren-expr` lifts the surrounding ParenGroup.
class IfStmtRule : public Rule {
public:
    std::string_view name() const override { return "if-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::If; }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup
            || k == NodeKind::TokenKw       // `if constexpr (...)`
            || k == NodeKind::TokenPunct;   // `if !consteval { … }`
    }
    // Peek window: `[!]? [constexpr]? cond then [else stmt]` — 6 slots.
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* cond = peek(p, i, 1);
        if (!is_kw(k, KeywordId::If)) return {};
        if (!cond) return {};

        // C++23 P1938 — `if consteval { … } [else { … }]` and its
        // negated spelling `if !consteval { … }`. There is no
        // condition to parse: the branch depends on whether the
        // enclosing evaluation is a constant evaluation, which only
        // the IR/interpreter knows. Fold to an IfStmt tagged
        // `keyword_id = Consteval` whose condition child is the
        // literal the RUNTIME answer would be (`false` for
        // `if consteval`, `true` for `if !consteval`) — every
        // consumer that doesn't know about the tag then still sees a
        // well-formed IfStmt with the correct runtime meaning, and
        // `lower_if` swaps in the real compile-time predicate.
        {
            std::size_t cs_off = 1;
            bool negated = false;
            if (is_punct(cond, PunctuatorId::LogicalNot)) {
                negated = true;
                cs_off = 2;
                cond = peek(p, i, 2);
            }
            if (is_kw(cond, KeywordId::Consteval)) {
                return fold_if_consteval(p, i, cs_off, negated);
            }
            cond = peek(p, i, 1);
        }
        // `if constexpr (cond) …` (C++17). Tag the resulting IfStmt
        // via `keyword_id = Constexpr` so the constexpr eval pass
        // can find it and drop the dead branch after substitution.
        std::size_t cond_off = 1;
        bool is_constexpr = false;
        if (is_kw(cond, KeywordId::Constexpr)) {
            is_constexpr = true;
            cond = peek(p, i, 2);
            if (!cond) return {};
            cond_off = 2;
        }

        // C++17 init-statement form: `if (init-stmt; cond) …`. After
        // the inner `;` triggers var-decl / expr-stmt on the
        // init-stmt and binary-op folds the condition, the ParenGroup
        // holds exactly [init-stmt, cond-expr]. Same shape for switch.
        //
        // Condition-with-declaration form: `if (T name = expr) …`. The
        // inner `T name = expr` has no `;`, so param-list grabs it as
        // a single-param ParamList. We recognise that shape and
        // rebuild a synthetic VarDecl to sit in the cond slot.
        const Node* init_stmt = nullptr;
        const Node* cond_expr = nullptr;
        bool cond_is_var_decl = false;
        // `if (init-stmt; T name = expr)` — both forms at once (#2833,
        // cond_decl.h). Ahead of the expression-condition branch, which
        // would read the declaration's `BinaryOp(=)` as the condition
        // and give up on the bare type before it.
        InitThenCondDecl init_decl;
        bool init_then_cond_decl = false;
        if (cond->kind == NodeKind::ParenExpr
            && cond->children.size() == 1) {
            cond_expr = cond->children[0].get();
        } else if (match_init_then_cond_decl(*cond, init_decl)) {
            init_then_cond_decl = true;
        } else if (cond->kind == NodeKind::ParenGroup
                    && cond->children.size() >= 2
                    && is_expr_kind(cond->children.back()->kind)) {
            for (std::size_t j = 0; j + 1 < cond->children.size(); ++j) {
                const Node* statement = cond->children[j].get();
                if (!is_header_stmt(statement)) return {};
                while (statement->kind == NodeKind::DeclModifierList
                       && !statement->children.empty())
                    statement = statement->children.back().get();
                if (statement->declaration_continues
                    != (j + 2 < cond->children.size())) return {};
            }
            init_stmt = cond->children[0].get();
            cond_expr = cond->children.back().get();
        } else if (cond->kind == NodeKind::ParenGroup
                    && cond->children.size() == 1
                    && cond->children[0]->kind == NodeKind::ParamList
                    && cond->children[0]->children.size() == 1
                    && cond->children[0]->children[0]->kind
                         == NodeKind::ParamDecl) {
            cond_is_var_decl = true;
        } else {
            return {};
        }
        (void)init_stmt;
        (void)cond_expr;

        // Optional `[[likely]]` / `[[unlikely]]` attribute between
        // the condition and the then-branch (C++20). Absorbed
        // silently — we don't model branch-prediction hints.
        // Walk alive offsets. Pre-fold removed the tombstones from
        // paren-group / bracket-group / block firings that the
        // original raw-peek arithmetic implicitly depended on.
        std::size_t then_idx = index_alive_offset(p, i, cond_off + 1);
        if (then_idx == static_cast<std::size_t>(-1)) return {};
        while (peek(p, then_idx)
               && peek(p, then_idx)->kind == NodeKind::AttributeList) {
            const std::size_t nxt = index_alive_offset(p, then_idx, 1);
            if (nxt == static_cast<std::size_t>(-1)) return {};
            then_idx = nxt;
        }
        const Node* then_s = peek(p, then_idx);
        if (!is_substatement(then_s)) return {};

        std::size_t after_then = index_alive_offset(p, then_idx, 1);
        const Node* maybe_else =
            (after_then == static_cast<std::size_t>(-1)) ? nullptr
                                                          : peek(p, after_then);
        std::size_t else_idx = SIZE_MAX;
        if (is_kw(maybe_else, KeywordId::Else)) {
            std::size_t else_body = index_alive_offset(p, after_then, 1);
            if (else_body == static_cast<std::size_t>(-1)) return {};
            while (peek(p, else_body)
                   && peek(p, else_body)->kind == NodeKind::AttributeList) {
                const std::size_t nxt = index_alive_offset(p, else_body, 1);
                if (nxt == static_cast<std::size_t>(-1)) return {};
                else_body = nxt;
            }
            const Node* else_s = peek(p, else_body);
            if (!is_substatement(else_s)) return {};
            else_idx = else_body;
        }

        const std::size_t end_idx = (else_idx == SIZE_MAX)
            ? then_idx : else_idx;
        auto rep = fresh(NodeKind::IfStmt, *k, *peek(p, end_idx));
        if (is_constexpr) rep->keyword_id = KeywordId::Constexpr;
        // ParenExpr → single child = cond_expr at index 0.
        // ParenGroup init form → child 0 = init-stmt, child 1 = cond.
        const std::size_t cond_idx = index_alive_offset(p, i, cond_off);
        if (init_then_cond_decl) {
            // [stmt.if]/4: `{ init-statement if (condition) … }`.
            Node& group = *p.children[cond_idx];
            rep->children.push_back(take_init_then_cond_decl(group, init_decl));
            rep->children.push_back(take_substatement(std::move(p.children[then_idx])));
            if (else_idx != SIZE_MAX) {
                rep->children.push_back(take_substatement(std::move(p.children[else_idx])));
            }
            return {end_idx + 1 - i,
                    wrap_init_then_cond_decl(group, init_decl, std::move(rep))};
        }
        if (cond_is_var_decl) {
            // Rebuild VarDecl(Type, Name, [Init]) from the ParamDecl
            // and stand it in the cond slot.
            auto& pd = *cond->children[0]->children[0];
            auto vd = fresh(NodeKind::VarDecl, pd, pd);
            for (auto& c : pd.children) {
                vd->children.push_back(std::move(c));
            }
            rep->children.push_back(std::move(vd));
        } else if (cond->kind == NodeKind::ParenGroup) {
            auto& hc = p.children[cond_idx]->children;
            if (hc.size() == 2) {
                rep->children.push_back(take_init_statement(std::move(hc[0])));
            } else {
                auto init = fresh(NodeKind::Block, *hc[0], *hc[hc.size() - 2]);
                for (std::size_t j = 0; j + 1 < hc.size(); ++j)
                    init->children.push_back(std::move(hc[j]));
                rep->children.push_back(std::move(init));
            }
            rep->children.push_back(std::move(hc.back()));
        } else {
            rep->children.push_back(std::move(p.children[cond_idx]->children[0]));
        }
        rep->children.push_back(take_substatement(std::move(p.children[then_idx])));
        if (else_idx != SIZE_MAX) {
            rep->children.push_back(take_substatement(std::move(p.children[else_idx])));
        }
        return {end_idx + 1 - i, std::move(rep)};
    }

private:
    // `if [!] consteval <block> [else <stmt>]`. `cs_off` is the alive
    // offset of the `consteval` keyword relative to `if`.
    RuleResult fold_if_consteval(Node& p, std::size_t i,
                                  std::size_t cs_off, bool negated) const {
        const Node* k = peek(p, i);
        const std::size_t then_idx = index_alive_offset(p, i, cs_off + 1);
        if (then_idx == static_cast<std::size_t>(-1)) return {};
        const Node* then_s = peek(p, then_idx);
        // [stmt.pre] — the compound-statement is mandatory in both
        // spellings, so anything that isn't a Block means the shape
        // is still unfolded; wait for the next pass.
        if (!then_s || then_s->kind != NodeKind::Block) return {};

        std::size_t else_idx = SIZE_MAX;
        const std::size_t after_then = index_alive_offset(p, then_idx, 1);
        if (after_then != static_cast<std::size_t>(-1)
            && is_kw(peek(p, after_then), KeywordId::Else)) {
            const std::size_t else_body = index_alive_offset(p, after_then, 1);
            if (else_body == static_cast<std::size_t>(-1)) return {};
            const Node* else_s = peek(p, else_body);
            if (!is_substatement(else_s)) return {};
            else_idx = else_body;
        }

        const std::size_t end_idx =
            (else_idx == SIZE_MAX) ? then_idx : else_idx;
        auto rep = fresh(NodeKind::IfStmt, *k, *peek(p, end_idx));
        rep->keyword_id = KeywordId::Consteval;
        auto cond = fresh(NodeKind::BoolLit, *k, *k);
        cond->keyword_id = negated ? KeywordId::True : KeywordId::False;
        rep->children.push_back(std::move(cond));
        rep->children.push_back(take_substatement(std::move(p.children[then_idx])));
        if (else_idx != SIZE_MAX) {
            rep->children.push_back(take_substatement(std::move(p.children[else_idx])));
        }
        return {end_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_if_stmt_rule() { return std::make_unique<IfStmtRule>(); }
