#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `(class|struct|union) [NameRef] [BaseSpec] ClassBody ;` → ClassDecl.
// The body has already been built as a `ClassBody` directly by
// `rule_block` because it saw the surrounding class head context. By
// the time this rule fires the body's member rules have already
// classified the contents. The NameRef slot is optional to support
// anonymous unions / structs (`union { int a; float b; };`).
class ClassDeclRule : public Rule {
public:
    std::string_view name() const override { return "class-decl"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return {};
        const Node* k = peek(p, i);
        if (!k || k->kind != NodeKind::TokenKw) return {};
        if (k->keyword_id != KeywordId::Class
            && k->keyword_id != KeywordId::Struct
            && k->keyword_id != KeywordId::Union) return {};

        std::size_t name_idx = SIZE_MAX;
        std::size_t body_idx = i + 1;
        // Optional `[[ … ]]` attribute between the class-key and the
        // class name (`class [[deprecated]] Foo { … };`). Skip past
        // it; the attribute is discarded for parse-only support.
        while (peek(p, body_idx)
               && peek(p, body_idx)->kind == NodeKind::AttributeList) {
            ++body_idx;
        }
        const Node* maybe_name = peek(p, body_idx);
        // The name slot is a plain NameRef for ordinary classes /
        // forward decls / anonymous unions; a TemplateId when this is
        // an explicit (or, later, partial) specialization head
        // (`struct Box<int> { … };`).
        if (maybe_name && (maybe_name->kind == NodeKind::NameRef
                            || maybe_name->kind == NodeKind::TemplateId)) {
            name_idx = body_idx;
            ++body_idx;
        }

        // Forward declaration: `class Foo ;` / `struct Foo ;` /
        // `union Foo ;`. No body, no base list. Produces a body-less
        // ClassDecl with just the name child. Friend-class shapes
        // (`friend class Foo ;`) work by having decl-modifier wrap
        // this body-less ClassDecl with the `friend` specifier.
        if (name_idx != SIZE_MAX) {
            const Node* maybe_semi = peek(p, body_idx);
            if (is_punct(maybe_semi, PunctuatorId::Semicolon)) {
                auto rep = fresh(NodeKind::ClassDecl, *k, *maybe_semi);
                rep->keyword_id = k->keyword_id;
                rep->children.push_back(std::move(p.children[name_idx]));
                return {body_idx + 1 - i, std::move(rep)};
            }
        }

        // Optional contextual `final` after the class name
        // (`class Foo final : Base { … };`). Absorbed silently.
        // Only meaningful when there is a name.
        if (name_idx != SIZE_MAX) {
            const Node* maybe_final = peek(p, body_idx);
            if (maybe_final && maybe_final->kind == NodeKind::NameRef
                && maybe_final->text == "final") {
                ++body_idx;
            }
        }
        std::size_t base_idx = SIZE_MAX;
        const Node* maybe_base = peek(p, body_idx);
        if (maybe_base && (maybe_base->kind == NodeKind::BaseSpec
                            || maybe_base->kind == NodeKind::BaseSpecList)) {
            base_idx = body_idx;
            ++body_idx;
        }
        const Node* b = peek(p, body_idx);
        const Node* s = peek(p, body_idx + 1);
        if (!b || b->kind != NodeKind::ClassBody) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::ClassDecl, *k, *s);
        rep->keyword_id = k->keyword_id;
        if (name_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[name_idx]));
        }
        if (base_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[base_idx]));
        }
        rep->children.push_back(std::move(p.children[body_idx]));   // ClassBody
        return {body_idx + 2 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_class_decl_rule() { return std::make_unique<ClassDeclRule>(); }
