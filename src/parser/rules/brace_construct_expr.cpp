#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Type { e0, e1, … }` in expression position → `CallExpr(Type,
// InitList(e0, e1, …))`. The block rule has already wrapped the
// braces as a `Block`; this rule fires once the `Type` slot is a
// recognised type-shape node (TemplateId, NameRef, BuiltinType, …)
// and the trailing `Block` looks like a comma-separated expression
// list (or contains `DesignatedInit` entries for aggregate init).
//
// The result is `CallExpr(Type, InitList)` rather than a regular
// `CallExpr(Type, ArgList)` because lowering needs to distinguish:
// `T(args)` invokes a constructor / functional-cast, while `T{args}`
// uses brace-init semantics (aggregate / `initializer_list` ctor).
// The downstream `lower_call_expr` routes a `CallExpr` whose second
// child is an `InitList` through the class-construction path.
//
// Disambiguation against `T name {init}` (var-decl brace-init):
// that shape has a NameRef between the type and the block, so the
// previous sibling here would be a NameRef rather than the type.
// `init-list` handles the var-decl case independently.
class BraceConstructExprRule : public Rule {
public:
    std::string_view name() const override { return "brace-construct-expr"; }
    bool accepts_first_kind(NodeKind k) const override {
        return is_type_kind(k);
    }
    std::size_t lookforward() const override { return 0; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* type_node = peek(p, i);
        const Node* blk = peek(p, i, 1);
        if (!type_node || !is_type_kind(type_node->kind)) return {};
        if (!blk || blk->kind != NodeKind::Block) return {};

        // Fire only in expression-position parents. Var-decl bodies,
        // class bodies, root, and namespace bodies have their own
        // declaration shapes that overlap with `Type { ... }`
        // (`enum X { … }`, `struct X { … }`, …) — leave those alone.
        if (p.kind != NodeKind::ParenGroup
            && p.kind != NodeKind::BracketGroup
            && p.kind != NodeKind::ArgList
            && p.kind != NodeKind::Block) {
            return {};
        }

        // The previous sibling must put us in expression position.
        // For ParenGroup / BracketGroup / ArgList that's automatic
        // when the type sits at position 0, otherwise the previous
        // must be a `,` (arg separator). For Block (function body)
        // the type must follow `=` / `,` / `return` / `(` / `{` /
        // statement-terminating `;` — anything else (e.g. `enum`,
        // `class`, `struct`, `union` keywords) would mis-classify a
        // declaration as a brace-init prvalue.
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (!prev) return {};
            const bool ok_prev =
                is_punct(prev, PunctuatorId::Semicolon)
                || is_punct(prev, PunctuatorId::Assign)
                || is_punct(prev, PunctuatorId::Comma)
                || is_punct(prev, PunctuatorId::LeftBrace)
                || is_punct(prev, PunctuatorId::LeftParen)
                || is_kw(prev, KeywordId::Return)
                || is_kw(prev, KeywordId::Case);
            if (!ok_prev) return {};
        }

        // Validate the Block's children — comma-separated Expr-shape
        // nodes, with optional `DesignatedInit` for aggregate `.x =
        // value` forms. Nested Blocks count as valid aggregate
        // elements (later folded to InitList on a re-pass).
        for (const auto& c : blk->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            if (!c) continue;
            if (!is_expr_kind(c->kind)
                && c->kind != NodeKind::Block) return {};
        }

        // Build the InitList from the Block's children. The Type and
        // the Block may live at non-adjacent physical indices in the
        // parent — earlier rules can leave tombstone slots between
        // them — so use `index_alive_offset` and let `consumed` span
        // the full physical range so the driver erases every slot.
        const std::size_t type_idx = index_alive_offset(p, i, 0);
        const std::size_t blk_idx = index_alive_offset(p, i, 1);
        auto init_list = fresh(NodeKind::InitList, *blk, *blk);
        for (auto& c : p.children[blk_idx]->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            init_list->children.push_back(std::move(c));
        }

        // Build the CallExpr wrapper.
        auto type_owned = std::move(p.children[type_idx]);
        auto rep = fresh(NodeKind::CallExpr, *type_owned, *blk);
        rep->children.push_back(std::move(type_owned));
        rep->children.push_back(std::move(init_list));
        return {blk_idx - type_idx + 1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_brace_construct_expr_rule() {
    return std::make_unique<BraceConstructExprRule>();
}
