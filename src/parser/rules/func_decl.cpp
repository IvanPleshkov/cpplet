#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, Name, ParenGroup, [const]?, ;]` → FuncDecl. Forward
// declaration without a body — valid at file/namespace scope and as a
// member-function declaration inside a class. The Name may be a
// `NameRef` (ordinary form) or a `QualifiedName` (out-of-line member
// forward-decl). The optional `const` qualifier is meaningful for
// class methods; we accept it everywhere and let semantics enforce.
class FuncDeclRule : public Rule {
public:
    std::string_view name() const override { return "func-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef || k == NodeKind::QualifiedName || k == NodeKind::OperatorName || k == NodeKind::TemplateId; }
    // Position 2 is `(params)` — accepts ParenGroup (raw) or
    // ParenExpr (single-folded). is_func_param_paren in apply also
    // accepts a few ParamList wrappers but those resolve back to a
    // ParenGroup-shaped slot at i+2.
    bool accepts_third_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr;
    }
    // Trailing slots after the param ParenGroup: optional cv-/ref-
    // qualifiers, noexcept, override/final, attributes, throw-spec,
    // `= 0`/`= default`/`= delete`, terminating `;`. Cap at 12 to
    // mark the rule bounded — enables scan_pos advancement +
    // dirty-window propagation so we don't re-scan the whole block
    // on every fixpoint pass.
    std::size_t lookforward() const override { return 12; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* n = peek(p, i, 1);
        const Node* pg = peek(p, i, 2);
        if (!t || !is_type_kind(t->kind)) return {};
        // The name slot also accepts a TemplateId for explicit
        // function-template specialisation declarations.
        if (!n || (n->kind != NodeKind::NameRef
                   && n->kind != NodeKind::QualifiedName
                   && n->kind != NodeKind::OperatorName
                   && n->kind != NodeKind::TemplateId)) return {};
        if (!is_func_param_paren(pg)) return {};

        // Cursor walks alive children only (tombstone-safe). All
        // raw-index arithmetic that used to be `after_pg + N` now goes
        // through index_alive_offset / the 3-arg peek.
        auto advance = [&](std::size_t cur) -> std::size_t {
            return index_alive_offset(p, cur, 1);
        };
        std::size_t after_pg = index_alive_offset(p, i, 3);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        bool is_const = false;
        if (is_kw(p.children[after_pg].get(), KeywordId::Const)) {
            is_const = true;
            after_pg = advance(after_pg);
            if (after_pg == static_cast<std::size_t>(-1)) return {};
        }
        bool spec_noexcept = false;
        after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        bool fn_is_final = false;
        while (true) {
            const Node* t2 = p.children[after_pg].get();
            if (t2 && t2->kind == NodeKind::NameRef
                && (t2->text == "override" || t2->text == "final")) {
                if (t2->text == "final") fn_is_final = true;
                after_pg = advance(after_pg);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
                continue;
            }
            break;
        }
        std::size_t trailing_ret_idx = SIZE_MAX;
        if (is_punct(p.children[after_pg].get(), PunctuatorId::Arrow)) {
            const Node* trail = peek(p, after_pg, 1);
            if (trail && is_type_kind(trail->kind)) {
                trailing_ret_idx = index_alive_offset(p, after_pg, 1);
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
            }
        }
        bool is_defaulted = false;
        bool is_pure_virtual = false;
        if (is_punct(p.children[after_pg].get(), PunctuatorId::Assign)) {
            const Node* rhs = peek(p, after_pg, 1);
            if (rhs && rhs->kind == NodeKind::IntegerLit && rhs->int_value == 0) {
                is_pure_virtual = true;
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
            } else if (is_kw(rhs, KeywordId::Default)
                       || is_kw(rhs, KeywordId::Delete)) {
                if (rhs->keyword_id == KeywordId::Default) is_defaulted = true;
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
            }
        }
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_expr_idx = SIZE_MAX;
        if (is_kw(p.children[after_pg].get(), KeywordId::Requires)) {
            const Node* e = peek(p, after_pg, 1);
            if (!e || !is_expr_kind(e->kind)) return {};
            req_kw_idx = after_pg;
            req_expr_idx = index_alive_offset(p, after_pg, 1);
            after_pg = index_alive_offset(p, after_pg, 2);
            if (after_pg == static_cast<std::size_t>(-1)) return {};
        }
        const Node* term = p.children[after_pg].get();
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::FuncDecl, *t, *term);
        if (is_const) rep->keyword_id = KeywordId::Const;
        if (is_defaulted) rep->is_defaulted = true;
        rep->is_noexcept = spec_noexcept;
        rep->is_final = fn_is_final;
        rep->is_pure_virtual = is_pure_virtual;
        if (trailing_ret_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[trailing_ret_idx]));
        } else {
            rep->children.push_back(std::move(p.children[i]));
        }
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(take_param_list_from(*p.children[index_alive_offset(p, i, 2)]));
        if (req_expr_idx != SIZE_MAX) {
            const Node& kw_n = *peek(p, req_kw_idx);
            const Node& expr_n = *peek(p, req_expr_idx);
            auto rc = fresh(NodeKind::RequiresClause, kw_n, expr_n);
            rc->children.push_back(std::move(p.children[req_expr_idx]));
            rep->children.push_back(std::move(rc));
        }
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_func_decl_rule() { return std::make_unique<FuncDeclRule>(); }
