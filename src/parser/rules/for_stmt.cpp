#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[for, ParenGroup{header}, body]` → ForStmt(init, cond, iter, body).
// The header ParenGroup may contain empty slots: an empty init/cond
// slot shows up as a bare `;` TokenPunct (no Expr to its left, so
// expr-stmt never fired); a populated slot is the corresponding
// VarDecl/ExprStmt that consumed its own `;`. The iter slot, if
// present, is a bare Expr after the second separator. Missing slots
// are recorded as `EmptyStmt` nodes so downstream code can rely on
// always seeing four children.
class ForStmtRule : public Rule {
public:
    std::string_view name() const override { return "for-stmt"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Block) return {};
        const Node* k = peek(p, i);
        Node* pg_node = nullptr;
        if (i + 1 < p.children.size()) pg_node = p.children[i + 1].get();
        if (!is_kw(k, KeywordId::For)) return {};
        if (!pg_node || pg_node->kind != NodeKind::ParenGroup) return {};

        // Optional `[[likely]]` / `[[unlikely]]` attribute between the
        // header and the body. Absorbed silently.
        std::size_t body_idx = i + 2;
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            ++body_idx;
        }
        const Node* body = peek(p, body_idx);
        if (!body || !is_stmt_kind(body->kind)) return {};
        const std::size_t consume = body_idx + 1 - i;

        auto& hc = pg_node->children;
        // Range-based for: `[Type, NameRef, :, Expr]` inside the header.
        if (hc.size() == 4
            && is_type_kind(hc[0]->kind)
            && hc[1]->kind == NodeKind::NameRef
            && is_punct(hc[2].get(), PunctuatorId::Colon)
            && is_expr_kind(hc[3]->kind)) {
            auto rep = fresh(NodeKind::RangeForStmt, *k, *body);
            rep->children.push_back(std::move(hc[0]));
            rep->children.push_back(std::move(hc[1]));
            rep->children.push_back(std::move(hc[3]));
            rep->children.push_back(std::move(p.children[body_idx]));
            return {consume, std::move(rep)};
        }
        // Walk the header, consuming up to two separators. Each child
        // is either a bare `;` (empty slot) or a fully-formed
        // VarDecl/ExprStmt (populated slot whose trailing `;` was
        // already consumed by that rule). The iter slot (third) is a
        // bare Expr, or missing entirely.
        std::size_t idx = 0;
        std::size_t slot_indices[2] = {SIZE_MAX, SIZE_MAX};
        for (int slot = 0; slot < 2; ++slot) {
            if (idx >= hc.size()) return {};
            Node* c = hc[idx].get();
            if (is_punct(c, PunctuatorId::Semicolon)) {
                // empty slot
                ++idx;
            } else if (c->kind == NodeKind::VarDecl
                       || c->kind == NodeKind::ExprStmt) {
                slot_indices[slot] = idx;
                ++idx;
            } else {
                return {};
            }
        }
        std::size_t iter_idx = SIZE_MAX;
        if (idx == hc.size()) {
            // empty iter
        } else if (idx == hc.size() - 1 && is_expr_kind(hc[idx]->kind)) {
            iter_idx = idx;
            ++idx;
        } else {
            return {};
        }

        auto take_or_empty = [&](std::size_t which) -> NodePtr {
            if (which == SIZE_MAX) return fresh(NodeKind::EmptyStmt, *pg_node, *pg_node);
            return std::move(hc[which]);
        };

        auto rep = fresh(NodeKind::ForStmt, *k, *body);
        rep->children.push_back(take_or_empty(slot_indices[0]));
        rep->children.push_back(take_or_empty(slot_indices[1]));
        if (iter_idx == SIZE_MAX) {
            rep->children.push_back(fresh(NodeKind::EmptyStmt, *pg_node, *pg_node));
        } else {
            rep->children.push_back(std::move(hc[iter_idx]));
        }
        rep->children.push_back(std::move(p.children[body_idx]));
        return {consume, std::move(rep)};
    }
};

}  // namespace

RulePtr make_for_stmt_rule() { return std::make_unique<ForStmtRule>(); }
