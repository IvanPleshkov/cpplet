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
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Class
            || kid == KeywordId::Struct
            || kid == KeywordId::Union;
    }
    // `class [final]? Name [[attr]]? [: bases]? { body } [decls] ;`
    // — bound the lookforward so the dispatcher can scan_pos-track.
    // Realistic max chain through bases/attrs is well under 32.
    std::size_t lookforward() const override { return 32; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!k || k->kind != NodeKind::TokenKw) return {};
        if (k->keyword_id != KeywordId::Class
            && k->keyword_id != KeywordId::Struct
            && k->keyword_id != KeywordId::Union) return {};

        std::size_t name_idx = SIZE_MAX;
        std::size_t body_idx = index_alive_offset(p, i, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        // Optional `[[ … ]]` attribute between the class-key and the
        // class name (`class [[deprecated]] Foo { … };`). Skip past
        // it; the attribute is discarded for parse-only support.
        while (body_idx != static_cast<std::size_t>(-1)
               && p.children[body_idx]->kind == NodeKind::AttributeList) {
            body_idx = index_alive_offset(p, body_idx, 1);
        }
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        const Node* maybe_name = p.children[body_idx].get();
        if (maybe_name && (maybe_name->kind == NodeKind::NameRef
                            || maybe_name->kind == NodeKind::TemplateId)) {
            name_idx = body_idx;
            body_idx = index_alive_offset(p, body_idx, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return {};
        }

        if (name_idx != SIZE_MAX) {
            const Node* maybe_semi = p.children[body_idx].get();
            if (is_punct(maybe_semi, PunctuatorId::Semicolon)) {
                auto rep = fresh(NodeKind::ClassDecl, *k, *maybe_semi);
                rep->keyword_id = k->keyword_id;
                rep->children.push_back(std::move(p.children[name_idx]));
                return {body_idx + 1 - i, std::move(rep)};
            }
        }

        bool class_is_final = false;
        if (name_idx != SIZE_MAX) {
            const Node* maybe_final = p.children[body_idx].get();
            if (maybe_final && maybe_final->kind == NodeKind::NameRef
                && maybe_final->text == "final") {
                class_is_final = true;
                body_idx = index_alive_offset(p, body_idx, 1);
                if (body_idx == static_cast<std::size_t>(-1)) return {};
            }
        }
        std::size_t base_idx = SIZE_MAX;
        const Node* maybe_base = p.children[body_idx].get();
        if (maybe_base && (maybe_base->kind == NodeKind::BaseSpec
                            || maybe_base->kind == NodeKind::BaseSpecList)) {
            base_idx = body_idx;
            body_idx = index_alive_offset(p, body_idx, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return {};
        }
        const Node* b = p.children[body_idx].get();
        const std::size_t s_idx = index_alive_offset(p, body_idx, 1);
        const Node* s = (s_idx == static_cast<std::size_t>(-1))
                          ? nullptr : p.children[s_idx].get();
        if (!b || b->kind != NodeKind::ClassBody) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::ClassDecl, *k, *s);
        rep->keyword_id = k->keyword_id;
        rep->is_final = class_is_final;
        if (name_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[name_idx]));
        }
        if (base_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[base_idx]));
        }
        rep->children.push_back(std::move(p.children[body_idx]));   // ClassBody
        return {s_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_class_decl_rule() { return std::make_unique<ClassDeclRule>(); }
