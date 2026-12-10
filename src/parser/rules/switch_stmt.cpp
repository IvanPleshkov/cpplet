#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/rules/cond_decl.h"

using namespace rules;

namespace {

// `[switch, ParenExpr, Block]` → SwitchStmt. The body is a plain
// Block; `case`/`default` labels live inside it as ordinary children
// (a flat layout — no nesting per case).
//
// A BRACELESS body (`switch (c) v = 9;`, `switch (c) case 1: v = 9;`)
// is legal too ([stmt.switch]/2 takes any statement) and folds to the
// same shape: the run is wrapped in a synthetic Block, which is both
// the substatement's own scope ([stmt.pre]/2) and the one body shape
// `Lowerer::lower_switch` accepts (#1016).
class SwitchStmtRule : public Rule {
public:
    std::string_view name() const override { return "switch-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Switch; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* cond = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Switch)) return {};
        if (!cond) return {};

        // C++17 init-statement: `switch (init-stmt; cond) { … }`.
        // Mirrors the if-stmt branch.
        const bool init_form = (cond->kind == NodeKind::ParenGroup
            && cond->children.size() == 2
            && is_header_stmt(cond->children[0].get())
            && is_expr_kind(cond->children[1]->kind));
        const bool plain_form = (cond->kind == NodeKind::ParenExpr
            && cond->children.size() == 1);
        // Condition-with-declaration: `switch (T name = expr) { … }`
        // ([stmt.switch]/2). The inner `T name = expr` carries no `;`,
        // so param-list claims it as a single-param ParamList — the
        // exact shape if-stmt already recognises. Without this branch
        // the whole statement never folded: `switch`, the ParenGroup
        // and the body stayed raw siblings, and `name` was declared in
        // no scope at all (#820).
        const bool decl_form = (cond->kind == NodeKind::ParenGroup
            && cond->children.size() == 1
            && cond->children[0]
            && cond->children[0]->kind == NodeKind::ParamList
            && cond->children[0]->children.size() == 1
            && cond->children[0]->children[0]
            && cond->children[0]->children[0]->kind == NodeKind::ParamDecl);
        // `switch (init-stmt; T name = expr)` — both forms at once
        // (#2833, cond_decl.h).
        InitThenCondDecl init_decl;
        const bool init_then_decl_form = !init_form && !plain_form
            && !decl_form && match_init_then_cond_decl(*cond, init_decl);
        if (!init_form && !plain_form && !decl_form && !init_then_decl_form)
            return {};

        // Optional `[[…]]` attribute between the condition and the
        // body (C++20 attributed-statement). Absorbed silently.
        // Alive offsets, not raw arithmetic: a tombstone left by the
        // paren-group / block firing that produced the header would
        // otherwise hide the body until the next compaction (the same
        // upgrade `if-stmt` already carries).
        std::size_t body_idx = index_alive_offset(p, i, 2);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            const std::size_t nxt = index_alive_offset(p, body_idx, 1);
            if (nxt == static_cast<std::size_t>(-1)) return {};
            body_idx = nxt;
        }
        const Node* body = peek(p, body_idx);
        if (!body) return {};

        // `body_end` is the slot of the LAST node the body occupies.
        // Braced: the Block itself. Braceless: the `case`/`default`
        // labels are FLAT siblings here (see the class comment), so
        // the body is a run of labels followed by exactly ONE
        // statement — a trailing label alone is an unfinished shape,
        // and folding it would leave the labelled statement OUTSIDE
        // the switch, where it would run unconditionally.
        const bool braced = (body->kind == NodeKind::Block);
        std::size_t body_end = body_idx;
        if (!braced) {
            while (peek(p, body_end)
                   && (peek(p, body_end)->kind == NodeKind::CaseLabel
                       || peek(p, body_end)->kind == NodeKind::DefaultLabel)) {
                const std::size_t nxt = index_alive_offset(p, body_end, 1);
                if (nxt == static_cast<std::size_t>(-1)) return {};
                body_end = nxt;
            }
            const Node* last = peek(p, body_end);
            if (!is_substatement(last)) return {};
        }

        auto rep = fresh(NodeKind::SwitchStmt, *k, *peek(p, body_end));
        Node* init_decl_group = nullptr;
        if (init_then_decl_form) {
            init_decl_group = p.children[index_alive_offset(p, i, 1)].get();
            rep->children.push_back(
                take_init_then_cond_decl(*init_decl_group, init_decl));
        } else if (init_form) {
            rep->children.push_back(take_init_statement(std::move(p.children[index_alive_offset(p, i, 1)]->children[0])));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[1]));
        } else if (decl_form) {
            // Rebuild VarDecl(Type, Name, [Init]) from the ParamDecl
            // and stand it in the condition slot — the same synthetic
            // VarDecl if-stmt builds, so scope-building and lowering
            // see one shape for all three header forms.
            auto& pd = *cond->children[0]->children[0];
            auto vd = fresh(NodeKind::VarDecl, pd, pd);
            for (auto& c : pd.children) {
                vd->children.push_back(std::move(c));
            }
            rep->children.push_back(std::move(vd));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        }
        if (braced) {
            rep->children.push_back(std::move(p.children[body_idx]));
        } else {
            auto blk = fresh(NodeKind::Block, *body, *peek(p, body_end));
            for (std::size_t s = body_idx; s <= body_end; ++s) {
                if (p.children[s]) blk->children.push_back(std::move(p.children[s]));
            }
            rep->children.push_back(std::move(blk));
        }
        if (init_decl_group) {
            // [stmt.switch]/3: `{ init-statement switch (condition) … }`.
            return {body_end + 1 - i,
                    wrap_init_then_cond_decl(*init_decl_group, init_decl,
                                             std::move(rep))};
        }
        return {body_end + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_switch_stmt_rule() { return std::make_unique<SwitchStmtRule>(); }
