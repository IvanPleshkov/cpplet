#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[typedef, VarDecl(Type, Name)]` → TypedefDecl(Type, Name).
// The VarDecl rule already folds `Type Name ;` into a `VarDecl` even
// after the `typedef` keyword (the `typedef` sits as a sibling). We
// piggy-back on that and just rewrite the resulting pair.
class TypedefDeclRule : public Rule {
public:
    std::string_view name() const override { return "typedef-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Typedef; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* v = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Typedef)) return {};
        if (!v || v->kind != NodeKind::VarDecl) return {};
        if (v->children.size() < 2) return {};

        auto rep = fresh(NodeKind::TypedefDecl, *k, *v);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[1]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_typedef_decl_rule() { return std::make_unique<TypedefDeclRule>(); }
