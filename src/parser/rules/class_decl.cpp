#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// ============================================================================
// Reusable detection logic
// ============================================================================
//
// PILOT (3/?): keyword-first rule. Shape differs from func-* — class
// declarations start with a `class`/`struct`/`union` keyword followed
// by an optional chain (attributes, name, `final`, base-spec, body,
// `;`). This tests whether extraction works for non-Type-first
// rules; the body uses index_alive_offset extensively but the same
// peek-and-build pattern as func-*.
//
// Pre-fold detects class-head context at lex time so ClassBody is
// already a ClassBody by the time this rule runs — no rename needed.
namespace class_decl_logic {

struct Match {
    NodePtr node;
    std::size_t consumed;
};

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    if (!k || k->kind != NodeKind::TokenKw) return std::nullopt;
    if (k->keyword_id != KeywordId::Class
        && k->keyword_id != KeywordId::Struct
        && k->keyword_id != KeywordId::Union) return std::nullopt;

    std::size_t name_idx = SIZE_MAX;
    std::size_t body_idx = index_alive_offset(p, i, 1);
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    // Optional `[[ … ]]` attribute between the class-key and the
    // class name (`class [[deprecated]] Foo { … };`). Skip past
    // it; the attribute is discarded for parse-only support.
    while (body_idx != static_cast<std::size_t>(-1)
           && p.children[body_idx]->kind == NodeKind::AttributeList) {
        body_idx = index_alive_offset(p, body_idx, 1);
    }
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    const Node* maybe_name = p.children[body_idx].get();
    if (maybe_name && (maybe_name->kind == NodeKind::NameRef
                        || maybe_name->kind == NodeKind::TemplateId)) {
        name_idx = body_idx;
        body_idx = index_alive_offset(p, body_idx, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }

    // Forward declaration `class Foo;` — name followed directly by `;`,
    // no body.
    if (name_idx != SIZE_MAX) {
        const Node* maybe_semi = p.children[body_idx].get();
        if (is_punct(maybe_semi, PunctuatorId::Semicolon)) {
            auto rep = fresh(NodeKind::ClassDecl, *k, *maybe_semi);
            rep->keyword_id = k->keyword_id;
            rep->children.push_back(std::move(p.children[name_idx]));
            return Match{std::move(rep), body_idx + 1 - i};
        }
    }

    bool class_is_final = false;
    if (name_idx != SIZE_MAX) {
        const Node* maybe_final = p.children[body_idx].get();
        if (maybe_final && maybe_final->kind == NodeKind::NameRef
            && maybe_final->text == "final") {
            class_is_final = true;
            body_idx = index_alive_offset(p, body_idx, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
        }
    }
    std::size_t base_idx = SIZE_MAX;
    const Node* maybe_base = p.children[body_idx].get();
    if (maybe_base && (maybe_base->kind == NodeKind::BaseSpec
                        || maybe_base->kind == NodeKind::BaseSpecList)) {
        base_idx = body_idx;
        body_idx = index_alive_offset(p, body_idx, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    const Node* b = p.children[body_idx].get();
    const std::size_t s_idx = index_alive_offset(p, body_idx, 1);
    const Node* s = (s_idx == static_cast<std::size_t>(-1))
                      ? nullptr : p.children[s_idx].get();
    if (!b || b->kind != NodeKind::ClassBody) return std::nullopt;
    if (!is_punct(s, PunctuatorId::Semicolon)) return std::nullopt;

    auto rep = fresh(NodeKind::ClassDecl, *k, *s);
    rep->keyword_id = k->keyword_id;
    rep->is_final = class_is_final;
    if (name_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[name_idx]));
    }
    if (base_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[base_idx]));
    }
    rep->children.push_back(std::move(p.children[body_idx]));  // ClassBody
    return Match{std::move(rep), s_idx + 1 - i};
}

}  // namespace class_decl_logic

// ============================================================================
// Rule-engine wrapper
// ============================================================================
namespace {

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
    std::size_t lookforward() const override { return 32; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = class_decl_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_class_decl_rule() { return std::make_unique<ClassDeclRule>(); }
