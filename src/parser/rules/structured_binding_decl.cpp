#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Apply one type-keyword to the (primary, modifiers) accumulator.
// `[const]? auto [&|&&]? [name1, name2, ...] = init ;` — C++17
// structured binding. Each name in the bracket list becomes a
// Variable Declaration whose type is computed at scope-build time
// from the initializer's source type (array element type for
// `T[N]`, field type for aggregate classes).
//
// Type-prefix matches all four variants:
//   - `auto`            → BuiltinType auto
//   - `const auto`      → QualifiedType{const, auto} (when folded) or
//                         raw `[const, BuiltinType]` sequence
//   - `auto&`           → ReferenceType wrapper synthesised here
//   - `auto&&`          → ReferenceType wrapper synthesised here
//                         (we don't yet model lvalue-vs-rvalue
//                         references distinctly)
//   - `const auto&` etc → combinations of the above.
// The Type slot stored on the resulting `StructuredBindingDecl`
// carries the synthesised wrapper chain — the semantic side ignores
// the qualifiers today but the AST records them for fidelity.
class StructuredBindingDeclRule : public Rule {
public:
    std::string_view name() const override { return "structured-binding-decl"; }
    bool accepts_first_kind(NodeKind k) const override {
        // Leading token before the BracketGroup is one of: `const` kw,
        // BuiltinType (auto), or QualifiedType (already-folded `const auto`).
        return k == NodeKind::TokenKw
            || k == NodeKind::BuiltinType
            || k == NodeKind::QualifiedType;
    }
    bool accepts_second_kind(NodeKind k) const override {
        // After leading `const`: BuiltinType (`auto`).
        // After leading `auto`: TokenPunct (`&`/`&&`) or BracketGroup (`[...]`).
        // After leading QualifiedType: same as auto's tail.
        return k == NodeKind::BuiltinType
            || k == NodeKind::TokenPunct
            || k == NodeKind::BracketGroup;
    }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::Block; }
    // Window: `[const]? auto [&|&&]? [...] = init ;` — at most 7 slots
    // ahead of the leading token.
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind)
            && p.kind != NodeKind::Block) return {};

        // Recognise leading const + auto in any folded / raw form.
        // `cur` is an alive-offset relative to `i` — tombstones between
        // the relevant siblings are stepped over by peek_alive_offset.
        std::size_t cur = 0;
        bool has_const = false;
        const Node* auto_node = nullptr;

        const Node* first = peek_alive_offset(p, i, 0);
        if (!first) return {};
        if (first->kind == NodeKind::TokenKw
            && first->keyword_id == KeywordId::Const) {
            has_const = true;
            ++cur;
            const Node* second = peek_alive_offset(p, i, cur);
            if (!second) return {};
            if (second->kind == NodeKind::BuiltinType
                && second->keyword_id == KeywordId::Auto) {
                auto_node = second;
                ++cur;
            } else {
                return {};
            }
        } else if (first->kind == NodeKind::BuiltinType
                   && first->keyword_id == KeywordId::Auto) {
            auto_node = first;
            ++cur;
        } else if (first->kind == NodeKind::QualifiedType
                   && first->keyword_id == KeywordId::Const
                   && !first->children.empty()
                   && first->children[0]->kind == NodeKind::BuiltinType
                   && first->children[0]->keyword_id == KeywordId::Auto) {
            has_const = true;
            auto_node = first->children[0].get();
            ++cur;
        } else {
            return {};
        }

        // Optional ref qualifier: `&` (lvalue) or `&&` (rvalue).
        bool has_ref = false;
        if (is_punct(peek_alive_offset(p, i, cur), PunctuatorId::Amp)
            || is_punct(peek_alive_offset(p, i, cur), PunctuatorId::LogicalAnd)) {
            has_ref = true;
            ++cur;
        }

        const std::size_t bg_idx = index_alive_offset(p, i, cur);
        const Node* bg = peek_alive_offset(p, i, cur);
        if (!bg || bg->kind != NodeKind::BracketGroup) return {};
        ++cur;
        const Node* eq = peek_alive_offset(p, i, cur);
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        ++cur;
        const Node* init = peek_alive_offset(p, i, cur);
        if (!init || !is_expr_kind(init->kind)) return {};
        const std::size_t init_idx = index_alive_offset(p, i, cur);
        ++cur;
        const Node* semi = peek_alive_offset(p, i, cur);
        if (!is_punct(semi, PunctuatorId::Semicolon)) return {};
        const std::size_t end_idx = index_alive_offset(p, i, cur);

        // Validate bracket-group contents: NameRef, comma, NameRef, ...
        const auto& bg_kids = bg->children;
        if (bg_kids.empty()) return {};
        bool expect_name = true;
        for (std::size_t k = 0; k < bg_kids.size(); ++k) {
            const Node& c = *bg_kids[k];
            if (expect_name) {
                if (c.kind != NodeKind::NameRef) return {};
                expect_name = false;
            } else {
                if (!is_punct(&c, PunctuatorId::Comma)) return {};
                expect_name = true;
            }
        }
        if (expect_name) return {};

        // Build the Type slot: BuiltinType auto, optionally wrapped
        // in QualifiedType{const, …} and/or ReferenceType in that
        // order. We synthesise wrappers fresh rather than reusing
        // pre-fold nodes for shape uniformity.
        auto type_node = std::make_unique<Node>();
        type_node->kind = NodeKind::BuiltinType;
        type_node->keyword_id = KeywordId::Auto;
        type_node->start_loc = auto_node->start_loc;
        type_node->end_loc = auto_node->end_loc;
        if (has_const) {
            auto qt = std::make_unique<Node>();
            qt->kind = NodeKind::QualifiedType;
            qt->keyword_id = KeywordId::Const;
            qt->start_loc = auto_node->start_loc;
            qt->end_loc = auto_node->end_loc;
            qt->children.push_back(std::move(type_node));
            type_node = std::move(qt);
        }
        if (has_ref) {
            auto rt = std::make_unique<Node>();
            rt->kind = NodeKind::ReferenceType;
            rt->start_loc = auto_node->start_loc;
            rt->end_loc = auto_node->end_loc;
            rt->children.push_back(std::move(type_node));
            type_node = std::move(rt);
        }

        auto rep = fresh(NodeKind::StructuredBindingDecl, *first, *semi);
        rep->children.push_back(std::move(type_node));
        rep->children.push_back(std::move(p.children[bg_idx]));   // BracketGroup
        rep->children.push_back(std::move(p.children[init_idx])); // Init
        return {end_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_structured_binding_decl_rule() {
    return std::make_unique<StructuredBindingDeclRule>();
}
