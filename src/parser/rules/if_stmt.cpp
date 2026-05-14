#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `if (cond) then-stmt [else stmt]` → IfStmt. The condition is a
// `ParenExpr` after `paren-expr` lifts the surrounding ParenGroup.
class IfStmtRule : public Rule {
public:
    std::string_view name() const override { return "if-stmt"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        const Node* cond = peek(p, i + 1);
        if (!is_kw(k, KeywordId::If)) return {};
        if (!cond) return {};

        // C++17 init-statement form: `if (init-stmt; cond) …`. After
        // the inner `;` triggers var-decl / expr-stmt on the
        // init-stmt and binary-op folds the condition, the ParenGroup
        // holds exactly [init-stmt, cond-expr]. Same shape for switch.
        const Node* init_stmt = nullptr;
        const Node* cond_expr = nullptr;
        if (cond->kind == NodeKind::ParenExpr
            && cond->children.size() == 1) {
            cond_expr = cond->children[0].get();
        } else if (cond->kind == NodeKind::ParenGroup
                    && cond->children.size() == 2
                    && is_stmt_kind(cond->children[0]->kind)
                    && is_expr_kind(cond->children[1]->kind)) {
            init_stmt = cond->children[0].get();
            cond_expr = cond->children[1].get();
        } else {
            return {};
        }
        (void)init_stmt;
        (void)cond_expr;

        // Optional `[[likely]]` / `[[unlikely]]` attribute between
        // the condition and the then-branch (C++20). Absorbed
        // silently — we don't model branch-prediction hints.
        std::size_t then_idx = i + 2;
        while (peek(p, then_idx)
               && peek(p, then_idx)->kind == NodeKind::AttributeList) {
            ++then_idx;
        }
        const Node* then_s = peek(p, then_idx);
        if (!then_s || !is_stmt_kind(then_s->kind)) return {};

        std::size_t after_then = then_idx + 1;
        const Node* maybe_else = peek(p, after_then);
        std::size_t else_idx = SIZE_MAX;
        if (is_kw(maybe_else, KeywordId::Else)) {
            std::size_t else_body = after_then + 1;
            // Same attribute pass before the else-branch.
            while (peek(p, else_body)
                   && peek(p, else_body)->kind == NodeKind::AttributeList) {
                ++else_body;
            }
            const Node* else_s = peek(p, else_body);
            if (else_s && is_stmt_kind(else_s->kind)) {
                else_idx = else_body;
            }
        }

        const std::size_t end_idx = (else_idx == SIZE_MAX)
            ? then_idx : else_idx;
        auto rep = fresh(NodeKind::IfStmt, *k, *peek(p, end_idx));
        // ParenExpr → single child = cond_expr at index 0.
        // ParenGroup init form → child 0 = init-stmt, child 1 = cond.
        const bool has_init = (cond->kind == NodeKind::ParenGroup);
        if (has_init) {
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
            rep->children.push_back(std::move(p.children[i + 1]->children[1]));
        } else {
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        }
        rep->children.push_back(std::move(p.children[then_idx]));
        if (else_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[else_idx]));
        }
        return {end_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_if_stmt_rule() { return std::make_unique<IfStmtRule>(); }
