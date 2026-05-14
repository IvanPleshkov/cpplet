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
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::ClassBody) return {};
        if (!at_member_decl_start(p, i)) return {};
        const Node* n = peek(p, i);
        const Node* pg = peek(p, i + 1);
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};

        // Optional `= default` / `= delete` between `)` and `;` for
        // defaulted / deleted constructors.
        std::size_t after_pg = i + 2;
        if (is_punct(peek(p, after_pg), PunctuatorId::Assign)) {
            const Node* rhs = peek(p, after_pg + 1);
            if (is_kw(rhs, KeywordId::Default)
                || is_kw(rhs, KeywordId::Delete)) {
                after_pg += 2;
            }
        }
        const Node* term = peek(p, after_pg);
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::CtorDecl, *n, *term);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(take_param_list_from(*p.children[i + 1]));
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ctor_decl_rule() { return std::make_unique<CtorDeclRule>(); }
