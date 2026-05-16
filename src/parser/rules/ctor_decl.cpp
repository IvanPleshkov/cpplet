#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef, ParenGroup, ;]` inside ClassBody → CtorDecl. The NameRef
// is the constructor's own name; semantics later validates it matches
// the enclosing class. Two-component (no Type prefix); the left-
// context guard `at_member_decl_start` keeps it from grabbing the
// *name* slot of `Type Name (...)`.
class CtorDeclRule : public Rule {
public:
    std::string_view name() const override { return "ctor-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!at_member_decl_start(p, i)) return {};
        const Node* n = peek(p, i);
        const Node* pg = peek(p, i, 1);
        if (!n || n->kind != NodeKind::NameRef) return {};
        // Most-vexing-parse rescue for `ClassName(Type);` — paren-expr
        // has lifted the single Type-or-NameRef operand into a
        // ParenExpr. Inside a ctor head that's unambiguously a single
        // unnamed param. is_func_param_paren only knows about
        // ParenGroup, so accept ParenExpr(Type) here too.
        bool from_paren_expr = false;
        if (pg && pg->kind == NodeKind::ParenExpr
            && pg->children.size() == 1
            && is_type_kind(pg->children[0]->kind)) {
            from_paren_expr = true;
        } else if (!is_func_param_paren(pg)) {
            return {};
        }

        // Optional `= default` / `= delete` between `)` and `;` for
        // defaulted / deleted constructors. Walk via index_alive_offset
        // so we step over tombstones from prior firings.
        std::size_t after_pg = index_alive_offset(p, i, 2);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        bool spec_noexcept = false;
        after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        if (is_punct(p.children[after_pg].get(), PunctuatorId::Assign)) {
            const Node* rhs = peek(p, after_pg, 1);
            if (is_kw(rhs, KeywordId::Default)
                || is_kw(rhs, KeywordId::Delete)) {
                after_pg = index_alive_offset(p, after_pg, 2);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
            }
        }
        const Node* term = p.children[after_pg].get();
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::CtorDecl, *n, *term);
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(p.children[i]));
        if (from_paren_expr) {
            // Synthesise a single-unnamed-ParamDecl from the lifted
            // Type child.
            auto& pe = *p.children[index_alive_offset(p, i, 1)];
            auto pl = fresh(NodeKind::ParamList, pe, pe);
            auto pd = fresh(NodeKind::ParamDecl,
                              *pe.children[0], *pe.children[0]);
            pd->children.push_back(std::move(pe.children[0]));
            pl->children.push_back(std::move(pd));
            rep->children.push_back(std::move(pl));
        } else {
            rep->children.push_back(
                take_param_list_from(*p.children[index_alive_offset(p, i, 1)]));
        }
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ctor_decl_rule() { return std::make_unique<CtorDeclRule>(); }
