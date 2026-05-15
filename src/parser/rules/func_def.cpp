#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, Name, ParenGroup, [const]?, Block]` → FuncDef. Name may be
// `NameRef` (ordinary) or `QualifiedName` (out-of-line member
// definition). Optional trailing `const` is the member-function
// qualifier; encoded on the FuncDef via `keyword_id == Const`.
class FuncDefRule : public Rule {
public:
    std::string_view name() const override { return "func-def"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef || k == NodeKind::QualifiedName || k == NodeKind::OperatorName || k == NodeKind::TemplateId; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return {};
        const Node* t = peek(p, i);
        const Node* n = peek(p, i + 1);
        const Node* pg = peek(p, i + 2);
        if (!t || !is_type_kind(t->kind)) return {};
        // The name slot also accepts a TemplateId for explicit
        // function-template specialisations (`template<> int f<int>(...)`).
        if (!n || (n->kind != NodeKind::NameRef
                   && n->kind != NodeKind::QualifiedName
                   && n->kind != NodeKind::OperatorName
                   && n->kind != NodeKind::TemplateId)) return {};
        if (!is_func_param_paren(pg)) return {};

        std::size_t after_pg = i + 3;
        bool is_const = false;
        if (is_kw(peek(p, after_pg), KeywordId::Const)) {
            is_const = true;
            ++after_pg;
        }
        // Trailing `noexcept` / `noexcept(expr)`. Absorbed. The
        // operator-form may have already folded into a NoexceptExpr.
        if (is_kw(peek(p, after_pg), KeywordId::Noexcept)) {
            ++after_pg;
            const Node* maybe_paren = peek(p, after_pg);
            if (maybe_paren && (maybe_paren->kind == NodeKind::ParenGroup
                                 || maybe_paren->kind == NodeKind::ParenExpr)) {
                ++after_pg;
            }
        } else if (peek(p, after_pg)
                    && peek(p, after_pg)->kind == NodeKind::NoexceptExpr) {
            ++after_pg;
        }
        // Trailing contextual `override` / `final` (parsed as NameRef).
        while (true) {
            const Node* t2 = peek(p, after_pg);
            if (t2 && t2->kind == NodeKind::NameRef
                && (t2->text == "override" || t2->text == "final")) {
                ++after_pg;
                continue;
            }
            break;
        }
        // Trailing return type: `-> Type`. Replaces the declared
        // return-type slot (which the user normally wrote as `auto`).
        std::size_t trailing_ret_idx = SIZE_MAX;
        if (is_punct(peek(p, after_pg), PunctuatorId::Arrow)) {
            const Node* trail = peek(p, after_pg + 1);
            if (trail && is_type_kind(trail->kind)) {
                trailing_ret_idx = after_pg + 1;
                after_pg += 2;
            }
        }
        // C++20 trailing `requires <Expr>` clause sits between the
        // declarator and the body. Absorbed positionally; the
        // wrapping TemplateDecl + scope-builder enforce semantic
        // validity (only meaningful for templated functions).
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_expr_idx = SIZE_MAX;
        if (is_kw(peek(p, after_pg), KeywordId::Requires)) {
            const Node* e = peek(p, after_pg + 1);
            if (!e || !is_expr_kind(e->kind)) return {};
            req_kw_idx = after_pg;
            req_expr_idx = after_pg + 1;
            after_pg += 2;
        }
        const Node* b = peek(p, after_pg);
        // Body is normally a Block, but a function-try-block puts a
        // `try { … } catch (…) { … }` directly in the body slot.
        if (!b || (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt)) return {};

        auto rep = fresh(NodeKind::FuncDef, *t, *b);
        if (is_const) rep->keyword_id = KeywordId::Const;
        if (trailing_ret_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[trailing_ret_idx]));
        } else {
            rep->children.push_back(std::move(p.children[i]));
        }
        rep->children.push_back(std::move(p.children[i + 1]));
        rep->children.push_back(take_param_list_from(*p.children[i + 2]));
        rep->children.push_back(std::move(p.children[after_pg]));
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

RulePtr make_func_def_rule() { return std::make_unique<FuncDefRule>(); }
