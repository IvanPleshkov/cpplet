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
        if (!cond || cond->kind != NodeKind::ParenExpr) return {};
        if (cond->children.size() != 1) return {};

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
        rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        rep->children.push_back(std::move(p.children[then_idx]));
        if (else_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[else_idx]));
        }
        return {end_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_if_stmt_rule() { return std::make_unique<IfStmtRule>(); }
