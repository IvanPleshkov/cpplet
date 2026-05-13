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
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return {};
        const Node* t = peek(p, i);
        const Node* n = peek(p, i + 1);
        const Node* pg = peek(p, i + 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!n || (n->kind != NodeKind::NameRef
                   && n->kind != NodeKind::QualifiedName
                   && n->kind != NodeKind::OperatorName)) return {};
        if (!is_func_param_paren(pg)) return {};

        std::size_t after_pg = i + 3;
        bool is_const = false;
        if (is_kw(peek(p, after_pg), KeywordId::Const)) {
            is_const = true;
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
        // Pure-virtual marker `= 0` between `)` and `;`.
        if (is_punct(peek(p, after_pg), PunctuatorId::Assign)
            && peek(p, after_pg + 1)
            && peek(p, after_pg + 1)->kind == NodeKind::IntegerLit
            && peek(p, after_pg + 1)->int_value == 0) {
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
        if (pg->children.empty()) {
            rep->children.push_back(fresh(NodeKind::ParamList, *pg, *pg));
        } else {
            rep->children.push_back(std::move(p.children[i + 2]->children[0]));
        }
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_func_decl_rule() { return std::make_unique<FuncDeclRule>(); }
