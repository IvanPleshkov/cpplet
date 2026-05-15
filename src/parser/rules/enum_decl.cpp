#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[enum, [class]?, [NameRef]?, Block, ;]` → EnumDecl. The Block's
// children are a comma-separated list of NameRefs, optionally each
// `= Expr` for the initializer. Trailing comma allowed. Scoped enum
// (`enum class`) is recorded by `keyword_id = Class`; unscoped by
// `KeywordId::Invalid`.
class EnumDeclRule : public Rule {
public:
    std::string_view name() const override { return "enum-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Enum; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Enum)) return {};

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
        // Optional `: UnderlyingType` (C++11). Recognises the most
        // common builtin shapes; the underlying-type slot is
        // recorded so dumps and downstream code can see it.
        std::size_t under_idx = SIZE_MAX;
        if (is_punct(peek(p, cur), PunctuatorId::Colon)) {
            const Node* under = peek(p, cur + 1);
            if (!under || !is_type_kind(under->kind)) return {};
            under_idx = cur + 1;
            cur += 2;
        }
        // Forward-declaration form: no body, just `;`.
        if (is_punct(peek(p, cur), PunctuatorId::Semicolon)) {
            if (name_idx == SIZE_MAX) return {};  // forward needs a name
            auto rep = fresh(NodeKind::EnumDecl, *k, *peek(p, cur));
            if (scoped) rep->keyword_id = KeywordId::Class;
            rep->children.push_back(std::move(p.children[name_idx]));
            if (under_idx != SIZE_MAX) {
                rep->children.push_back(std::move(p.children[under_idx]));
            }
            return {cur + 1 - i, std::move(rep)};
        }
        const Node* body = peek(p, cur);
        if (!body || body->kind != NodeKind::Block) return {};
        const Node* term = peek(p, cur + 1);
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        // DRY-RUN the body first: any malformed enumerator would have
        // us bail with {} after we'd already moved out name/under and
        // earlier enumerators — leaving nulls in p.children. Validate
        // every body-child up-front before committing any moves.
        auto& bc_ref = p.children[cur]->children;
        for (std::size_t jj = 0; jj < bc_ref.size(); ++jj) {
            const Node* c = bc_ref[jj].get();
            if (!c) return {};
            if (is_punct(c, PunctuatorId::Comma)) continue;
            if (c->kind == NodeKind::NameRef) continue;
            if (c->kind == NodeKind::BinaryOp
                && c->punct_id == PunctuatorId::Assign
                && c->children.size() == 2
                && c->children[0]
                && c->children[0]->kind == NodeKind::NameRef
                && c->children[1]) continue;
            return {};
        }

        auto rep = fresh(NodeKind::EnumDecl, *k, *term);
        if (scoped) rep->keyword_id = KeywordId::Class;
        if (name_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[name_idx]));
        }
        if (under_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[under_idx]));
        }

        // Commit moves on the body.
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
                // BinaryOp(=, NameRef, Expr) — verified by dry-run.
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

        return {cur + 2 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_enum_decl_rule() { return std::make_unique<EnumDeclRule>(); }
