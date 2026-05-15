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
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return {};
        const Node* t = peek(p, i);
        const Node* n = peek(p, i + 1);
        const Node* pg = peek(p, i + 2);
        if (!t || !is_type_kind(t->kind)) return {};
        // The name slot also accepts a TemplateId for explicit
        // function-template specialisation declarations.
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
        // Trailing `noexcept` / `noexcept(expr)` specifier — absorbed
        // and discarded; semantics doesn't track exception specs yet.
        // The operator form may have already folded into a NoexceptExpr
        // node; accept either shape.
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
        // Trailing contextual `override` / `final` (the lexer tokenises
        // them as identifiers, so they arrive as NameRefs). Absorbed and
        // discarded; semantics doesn't yet care about them.
        while (true) {
            const Node* t2 = peek(p, after_pg);
            if (t2 && t2->kind == NodeKind::NameRef
                && (t2->text == "override" || t2->text == "final")) {
                ++after_pg;
                continue;
            }
            break;
        }
        // Trailing return type: `-> Type` replaces the declared
        // return-type slot.
        std::size_t trailing_ret_idx = SIZE_MAX;
        if (is_punct(peek(p, after_pg), PunctuatorId::Arrow)) {
            const Node* trail = peek(p, after_pg + 1);
            if (trail && is_type_kind(trail->kind)) {
                trailing_ret_idx = after_pg + 1;
                after_pg += 2;
            }
        }
        // Pure-virtual marker `= 0` between `)` and `;`, or the
        // defaulted / deleted member-function specifiers
        // `= default` / `= delete` (C++11+, used in spaceship,
        // copy ops, etc.). Absorbed and discarded; semantics
        // doesn't track defaulted-vs-user-provided yet.
        if (is_punct(peek(p, after_pg), PunctuatorId::Assign)) {
            const Node* rhs = peek(p, after_pg + 1);
            if (rhs && rhs->kind == NodeKind::IntegerLit
                && rhs->int_value == 0) {
                after_pg += 2;
            } else if (is_kw(rhs, KeywordId::Default)
                       || is_kw(rhs, KeywordId::Delete)) {
                after_pg += 2;
            }
        }
        // C++20 trailing `requires <Expr>` clause — only meaningful
        // when this FuncDecl ultimately sits inside a TemplateDecl,
        // but the parser accepts it positionally and the wrapping
        // template-decl + scope-builder enforce semantic validity.
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_expr_idx = SIZE_MAX;
        if (is_kw(peek(p, after_pg), KeywordId::Requires)) {
            const Node* e = peek(p, after_pg + 1);
            if (!e || !is_expr_kind(e->kind)) return {};
            req_kw_idx = after_pg;
            req_expr_idx = after_pg + 1;
            after_pg += 2;
        }
        const Node* term = peek(p, after_pg);
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::FuncDecl, *t, *term);
        if (is_const) rep->keyword_id = KeywordId::Const;
        if (trailing_ret_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[trailing_ret_idx]));
        } else {
            rep->children.push_back(std::move(p.children[i]));
        }
        rep->children.push_back(std::move(p.children[i + 1]));
        rep->children.push_back(take_param_list_from(*p.children[i + 2]));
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
