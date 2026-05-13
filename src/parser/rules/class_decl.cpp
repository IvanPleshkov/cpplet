#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `(class|struct) NameRef [BaseSpec] ClassBody ;` → ClassDecl. The
// body has already been built as a `ClassBody` directly by
// `rule_block` because it saw the surrounding class head context. By
// the time this rule fires the body's member rules have already
// classified the contents.
class ClassDeclRule : public Rule {
public:
    std::string_view name() const override { return "class-decl"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind)) return {};
        const Node* k = peek(p, i);
        const Node* n = peek(p, i + 1);
        if (!k || k->kind != NodeKind::TokenKw) return {};
        if (k->keyword_id != KeywordId::Class
            && k->keyword_id != KeywordId::Struct) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};

        // Optional BaseSpec slot.
        std::size_t body_idx = i + 2;
        const Node* maybe_base = peek(p, body_idx);
        if (maybe_base && maybe_base->kind == NodeKind::BaseSpec) {
            ++body_idx;
        }
        const Node* b = peek(p, body_idx);
        const Node* s = peek(p, body_idx + 1);
        if (!b || b->kind != NodeKind::ClassBody) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::ClassDecl, *k, *s);
        rep->keyword_id = k->keyword_id;
        rep->children.push_back(std::move(p.children[i + 1]));
        if (body_idx == i + 3) {
            rep->children.push_back(std::move(p.children[i + 2]));  // BaseSpec
        }
        rep->children.push_back(std::move(p.children[body_idx]));   // ClassBody
        return {body_idx + 2 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_class_decl_rule() { return std::make_unique<ClassDeclRule>(); }
