#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[enum, [class]?, [NameRef]?, Block, ;]` → EnumDecl.
namespace enum_decl_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    if (!is_kw(k, KeywordId::Enum)) return std::nullopt;
    // Refuse `using enum Name;` — that's a using-enum-declaration
    // owned by `using-directive`, not a fresh enum forward decl.
    // The enum-key here is part of the using-clause's grammar.
    if (i > 0 && is_kw(peek(p, i, -1), KeywordId::Using)) {
        return std::nullopt;
    }

    std::size_t cur = i + 1;
    bool scoped = false;
    if (is_kw(peek(p, cur), KeywordId::Class)
        || is_kw(peek(p, cur), KeywordId::Struct)) {
        scoped = true;
        ++cur;
    }
    std::size_t name_idx = SIZE_MAX;
    const Node* maybe_name = peek(p, cur);
    if (maybe_name && maybe_name->kind == NodeKind::NameRef) {
        name_idx = cur;
        ++cur;
    }
    std::size_t under_idx = SIZE_MAX;
    if (is_punct(peek(p, cur), PunctuatorId::Colon)) {
        const Node* under = peek(p, cur + 1);
        if (!under || !is_type_kind(under->kind)) return std::nullopt;
        under_idx = cur + 1;
        cur += 2;
    }
    // Forward-declaration form: no body, just `;`.
    if (is_punct(peek(p, cur), PunctuatorId::Semicolon)) {
        if (name_idx == SIZE_MAX) return std::nullopt;
        auto rep = fresh(NodeKind::EnumDecl, *k, *peek(p, cur));
        if (scoped) rep->keyword_id = KeywordId::Class;
        rep->children.push_back(std::move(p.children[name_idx]));
        if (under_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[under_idx]));
        }
        return Match{std::move(rep), cur + 1 - i};
    }
    const Node* body = peek(p, cur);
    if (!body || body->kind != NodeKind::Block) return std::nullopt;
    const Node* term = peek(p, cur + 1);
    if (!is_punct(term, PunctuatorId::Semicolon)) return std::nullopt;

    // Dry-run body validation before any moves.
    auto& bc_ref = p.children[cur]->children;
    for (std::size_t jj = 0; jj < bc_ref.size(); ++jj) {
        const Node* c = bc_ref[jj].get();
        if (!c) return std::nullopt;
        if (is_punct(c, PunctuatorId::Comma)) continue;
        if (c->kind == NodeKind::NameRef) continue;
        if (c->kind == NodeKind::BinaryOp
            && c->punct_id == PunctuatorId::Assign
            && c->children.size() == 2
            && c->children[0]
            && c->children[0]->kind == NodeKind::NameRef
            && c->children[1]) continue;
        return std::nullopt;
    }

    auto rep = fresh(NodeKind::EnumDecl, *k, *term);
    if (scoped) rep->keyword_id = KeywordId::Class;
    if (name_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[name_idx]));
    }
    if (under_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[under_idx]));
    }

    auto& bc = p.children[cur]->children;
    std::size_t j = 0;
    while (j < bc.size()) {
        if (is_punct(bc[j].get(), PunctuatorId::Comma)) { ++j; continue; }
        const Node* c = bc[j].get();
        NodePtr enumerator;
        if (c->kind == NodeKind::NameRef) {
            enumerator = fresh(NodeKind::Enumerator, *c, *c);
            enumerator->children.push_back(std::move(bc[j]));
        } else {
            enumerator = fresh(NodeKind::Enumerator,
                                *c->children[0], *c->children[1]);
            enumerator->children.push_back(std::move(bc[j]->children[0]));
            enumerator->children.push_back(std::move(bc[j]->children[1]));
        }
        ++j;
        rep->children.push_back(std::move(enumerator));
        if (j < bc.size() && is_punct(bc[j].get(), PunctuatorId::Comma)) {
            ++j;
        }
    }

    return Match{std::move(rep), cur + 2 - i};
}

}  // namespace enum_decl_logic

namespace {

class EnumDeclRule : public Rule {
public:
    std::string_view name() const override { return "enum-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Enum; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            // Local enum (`int main() { enum E { … }; }`). Mirrors
            // `class-decl`'s Block allowance. CB-95.
            || k == NodeKind::Block;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = enum_decl_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_enum_decl_rule() { return std::make_unique<EnumDeclRule>(); }
