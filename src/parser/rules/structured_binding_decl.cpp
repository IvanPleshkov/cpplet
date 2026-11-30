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
    // ParenGroup: the init-statement of `if` / `switch` / `for` is a
    // simple-declaration, and a structured binding declaration is one
    // ([stmt.pre]/1, [dcl.pre]/1, #2720). `apply` admits it only as the
    // FIRST live child of the group — the init-statement position.
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::Block || k == NodeKind::ParenGroup; }
    // Window: `[const]? auto [&|&&]? [...] = init ;` — at most 7 slots
    // ahead of the leading token.
    std::size_t lookforward() const override { return 7; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // Recognise leading const + auto in any folded / raw form.
        // `cur` is an alive-offset relative to `i` — tombstones between
        // the relevant siblings are stepped over by the 3-arg peek.
        std::size_t cur = 0;
        bool has_const = false;
        const Node* auto_node = nullptr;

        const Node* first = peek(p, i, 0);
        if (!first) return {};
        if (p.kind == NodeKind::ParenGroup && peek_prev_alive(p, i))
            return {};
        if (first->kind == NodeKind::TokenKw
            && first->keyword_id == KeywordId::Const) {
            has_const = true;
            ++cur;
            const Node* second = peek(p, i, cur);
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

        // Optional ref qualifier: `&` (lvalue) or `&&` (rvalue). The
        // WHICH is kept, not just the whether: the synthesised
        // ReferenceType below stamps `punct_id` with it, which is the
        // AST-level discriminator every downstream consumer reads
        // (deduction's forwarding-ref case, `decltype`'s value
        // category, and — since the IR type carries the bit — overload
        // ranking). Collapsing both spellings into one bool is how
        // `auto&& [a, b]` used to reach the rest of the pipeline
        // spelled `auto& [a, b]`.
        bool has_ref = false;
        PunctuatorId ref_punct = PunctuatorId::Amp;
        if (is_punct(peek(p, i, cur), PunctuatorId::Amp)
            || is_punct(peek(p, i, cur), PunctuatorId::LogicalAnd)) {
            has_ref = true;
            ref_punct = peek(p, i, cur)->punct_id;
            ++cur;
        }

        const std::size_t bg_idx = index_alive_offset(p, i, cur);
        const Node* bg = peek(p, i, cur);
        if (!bg || bg->kind != NodeKind::BracketGroup) return {};
        ++cur;
        const Node* eq = peek(p, i, cur);
        if (!is_punct(eq, PunctuatorId::Assign)) return {};
        ++cur;
        const Node* init = peek(p, i, cur);
        if (!init || !is_expr_kind(init->kind)) return {};
        const std::size_t init_idx = index_alive_offset(p, i, cur);
        ++cur;
        const Node* semi = peek(p, i, cur);
        if (!is_punct(semi, PunctuatorId::Semicolon)) return {};
        const std::size_t end_idx = index_alive_offset(p, i, cur);

        // Validate bracket-group contents:
        //   `Name, Name, …`  or
        //   `Name, …, …Name, …, Name`   (C++26 P1061 — at most one
        //                                  pack, marked by a `...`
        //                                  before the NameRef).
        // The pack NameRef is recorded with `is_pack = true`; the
        // ellipsis token is consumed (it doesn't survive into the
        // StructuredBindingDecl). Multiple packs in a single
        // binding list are ill-formed.
        const auto& bg_kids = bg->children;
        if (bg_kids.empty()) return {};
        bool expect_name = true;
        bool seen_pack = false;
        bool next_is_pack = false;
        for (std::size_t k = 0; k < bg_kids.size(); ++k) {
            const Node& c = *bg_kids[k];
            if (expect_name) {
                if (is_punct(&c, PunctuatorId::Ellipsis)) {
                    if (next_is_pack || seen_pack) return {};
                    next_is_pack = true;
                    continue;
                }
                if (c.kind != NodeKind::NameRef) return {};
                if (next_is_pack) {
                    seen_pack = true;
                    next_is_pack = false;
                }
                expect_name = false;
            } else {
                if (!is_punct(&c, PunctuatorId::Comma)) return {};
                expect_name = true;
            }
        }
        if (expect_name || next_is_pack) return {};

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
            rt->punct_id = ref_punct;
            rt->start_loc = auto_node->start_loc;
            rt->end_loc = auto_node->end_loc;
            rt->children.push_back(std::move(type_node));
            type_node = std::move(rt);
        }

        auto rep = fresh(NodeKind::StructuredBindingDecl, *first, *semi);
        rep->children.push_back(std::move(type_node));
        if (seen_pack) {
            // C++26 P1061 — rebuild the BracketGroup, dropping the
            // ellipsis token and marking the pack NameRef with
            // `is_pack = true`. Commas are also dropped along the
            // way so downstream walkers iterate over a clean
            // NameRef-only sequence. The non-pack form leaves the
            // original BracketGroup intact (commas preserved) to
            // keep golden-AST stability with earlier tests.
            auto orig_bg = std::move(p.children[bg_idx]);
            auto rebuilt_bg = std::make_unique<Node>();
            rebuilt_bg->kind = NodeKind::BracketGroup;
            rebuilt_bg->start_loc = orig_bg->start_loc;
            rebuilt_bg->end_loc = orig_bg->end_loc;
            bool pending_pack = false;
            for (auto& c : orig_bg->children) {
                if (!c) continue;
                if (is_punct(c.get(), PunctuatorId::Ellipsis)) {
                    pending_pack = true;
                    continue;
                }
                if (is_punct(c.get(), PunctuatorId::Comma)) continue;
                c->is_pack = pending_pack || c->is_pack;
                pending_pack = false;
                rebuilt_bg->children.push_back(std::move(c));
            }
            rep->children.push_back(std::move(rebuilt_bg));
        } else {
            rep->children.push_back(std::move(p.children[bg_idx]));
        }
        rep->children.push_back(std::move(p.children[init_idx])); // Init
        return {end_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_structured_binding_decl_rule() {
    return std::make_unique<StructuredBindingDeclRule>();
}
