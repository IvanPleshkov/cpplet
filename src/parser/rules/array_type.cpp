#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, NameRef, BracketGroup+, term]` — collect all trailing
// BracketGroups and wrap the Type from the rightmost dimension
// inward. `int matrix[3][4]` becomes `ArrayType(ArrayType(int, 4), 3)`
// because the C++ type reads outside-in: `matrix` is an array of 3
// arrays of 4 ints. Empty brackets `[]` produce an ArrayType without
// a size child (incomplete array).
//
// The rule consumes the `[Type, NameRef, brackets…]` slice and emits
// the new ArrayType with the NameRef as the `trailing` so var-decl /
// param-list see `[ArrayType, NameRef, term]` next.
class ArrayTypeRule : public Rule {
public:
    std::string_view name() const override { return "array-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    bool accepts_third_kind(NodeKind k) const override { return k == NodeKind::BracketGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* nm = peek(p, i + 1);
        const Node* first_bg = peek(p, i + 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!nm || nm->kind != NodeKind::NameRef) return {};
        if (!first_bg || first_bg->kind != NodeKind::BracketGroup) return {};

        // Collect consecutive BracketGroup children after the name.
        std::size_t end = i + 2;
        while (end < p.children.size()
               && p.children[end]->kind == NodeKind::BracketGroup) {
            ++end;
        }
        // `end` now points to the first non-BracketGroup sibling (or
        // past-end). Validate the terminator.
        const Node* term = (end < p.children.size())
                            ? p.children[end].get() : nullptr;
        bool term_ok = false;
        if (term && term->kind == NodeKind::TokenPunct) {
            switch (term->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                    term_ok = true;
                    break;
                default:
                    break;
            }
        }
        if (!term && p.kind == NodeKind::ParenGroup) term_ok = true;
        if (!term_ok) return {};

        // Validate each BracketGroup's contents: empty (incomplete) or
        // a single Expr (size). Anything else is unsupported here.
        for (std::size_t k = i + 2; k < end; ++k) {
            const Node& bg = *p.children[k];
            if (bg.children.empty()) continue;
            if (bg.children.size() == 1
                && is_expr_kind(bg.children[0]->kind)) continue;
            return {};
        }

        // Build ArrayType chain from the right (innermost dim wrapped
        // first). The element-Type starts as `t` and grows outward.
        NodePtr inner = std::move(p.children[i]);
        // Walk dimensions right→left so the outermost dim is the last
        // wrapper applied.
        std::size_t k = end;
        while (k > i + 2) {
            --k;
            auto& bg = *p.children[k];
            auto wrap = fresh(NodeKind::ArrayType, *inner, bg);
            wrap->children.push_back(std::move(inner));
            if (!bg.children.empty()) {
                wrap->children.push_back(std::move(bg.children[0]));
            }
            inner = std::move(wrap);
        }

        RuleResult r;
        r.consumed = end - i;
        r.replacement = std::move(inner);
        r.trailing = std::move(p.children[i + 1]);
        return r;
    }
};

}  // namespace

RulePtr make_array_type_rule() { return std::make_unique<ArrayTypeRule>(); }
