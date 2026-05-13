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
        const Node* term = peek(p, i + 2);
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::CtorDecl, *n, *term);
        rep->children.push_back(std::move(p.children[i]));
        if (pg->children.empty()) {
            rep->children.push_back(fresh(NodeKind::ParamList, *pg, *pg));
        } else {
            rep->children.push_back(std::move(p.children[i + 1]->children[0]));
        }
        return {3, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ctor_decl_rule() { return std::make_unique<CtorDeclRule>(); }
