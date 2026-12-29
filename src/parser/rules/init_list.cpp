#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `{ e1, e2, … }` in an expression position → InitList. The brace
// rule has already wrapped the braces as a `Block` (outside a class/
// struct head). When that Block sits in an expression slot — directly
// after `=` in a var-decl, after `return`, or as a comma-separated
// arg element — we re-classify it.
//
// Detection: look at the preceding sibling.  If it's a `=` punctuator,
// a `return` keyword, a `,` punctuator (arg-list context), or `(` /
// `[` open of a paren/bracket group, this is an init-list slot.
class InitListRule : public Rule {
public:
    std::string_view name() const override { return "init-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::Block; }
    std::size_t lookforward() const override { return 0; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* b = peek(p, i);
        if (!b || b->kind != NodeKind::Block) return {};
        // Init-list fires in sequence-shaped parents OR inside a
        // ClassBody (member declarations may carry brace-init).
        if (!is_sequence_kind(p.kind) && p.kind != NodeKind::ClassBody) {
            return {};
        }

        bool ok = false;
        if (i == 0) {
            // Position 0 inside a ParenGroup/BracketGroup/ArgList — an
            // init-list shape like `f({1,2})` first arg.
            ok = (p.kind == NodeKind::ParenGroup
                  || p.kind == NodeKind::BracketGroup
                  || p.kind == NodeKind::ArgList);
            // Position 0 inside a Block — nested init-list element of
            // an array-of-aggregate init: `{ {1,2}, {3,4}, … }`. The
            // outer Block contains only nested Blocks (or already-
            // folded InitLists, if a sibling fired first) separated by
            // commas; recognise that shape and reclassify the first
            // inner Block as an InitList so the outer Block can be
            // folded by `init-list` on a later pass. Walks alive
            // children only — tombstones from prior multi-consumer
            // firings (block, bracket-group, …) are skipped.
            if (!ok && p.kind == NodeKind::Block
                && p.children.size() >= 2) {
                bool aggregate_shape = true;
                std::size_t alive_idx = 0;
                for (std::size_t k = 0; k < p.children.size(); ++k) {
                    const Node* c = p.children[k].get();
                    if (!c) continue;  // skip tombstones
                    if (alive_idx % 2 == 0) {
                        if (c->kind != NodeKind::Block
                            && c->kind != NodeKind::InitList) {
                            aggregate_shape = false;
                            break;
                        }
                    } else {
                        if (!is_punct(c, PunctuatorId::Comma)) {
                            aggregate_shape = false;
                            break;
                        }
                    }
                    ++alive_idx;
                }
                // Require at least one element and end on a non-comma
                // (alive_idx is odd → last alive was comma → trailing
                // comma → not a clean aggregate).
                if (aggregate_shape && alive_idx >= 1
                    && (alive_idx % 2) == 1) ok = true;
            }
        } else {
            const Node* prev = peek(p, i, -1);
            // [expr.ass]/1-2 — the braced-init-list is the RHS of EVERY
            // assignment operator, not only plain `=` (#1321):
            // `p += {10, 20}` is `p.operator+=({10, 20})`, and the same
            // for `-= *= /= %= &= |= ^= <<= >>=`. ONE list, shared with
            // binary-op's right-associativity tier (`is_assign_punct`).
            if (prev && prev->kind == NodeKind::TokenPunct
                && is_assign_punct(prev->punct_id)) ok = true;
            else if (is_punct(prev, PunctuatorId::Comma)) ok = true;
            // `f<{1, 2}>()`: no operand of `<` begins with a brace.
            else if (is_punct(prev, PunctuatorId::Less)) ok = true;
            // [stmt.return.coroutine]/1 — `co_return` takes an
            // expr-or-braced-init-list exactly as `return` does, and
            // [expr.yield]/1 — so does `co_yield` (#2436).
            else if (is_kw(prev, KeywordId::Return)
                     || is_kw(prev, KeywordId::CoReturn)
                     || is_kw(prev, KeywordId::CoYield)) ok = true;
            else if (is_mem_initializer_brace(p, i)) ok = true;
            // `auto [a, b]{e};` ([dcl.pre]/6) — #2554.
            else if (is_binding_identifier_list(
                         p, index_alive_offset(p, i, -1))) ok = true;
            // Range-for header: `for (T v : {1, 2, 3})`. The header
            // ParenGroup holds `[Type, NameRef, :, Block]`; the Block
            // is the range initialiser, which per [stmt.ranged]/1 is
            // a braced-init-list deduced as `initializer_list<T>`.
            // Only this exact shape qualifies — a ternary's `:` never
            // has a `Type NameRef` pair to its left (#538).
            else if (is_punct(prev, PunctuatorId::Colon)
                     && p.kind == NodeKind::ParenGroup
                     && i >= 3) {
                const Node* prev2 = peek(p, i, -2);
                const Node* prev3 = peek(p, i, -3);
                if (prev2 && prev2->kind == NodeKind::NameRef
                    && prev3 && is_type_kind(prev3->kind)) {
                    ok = true;
                } else if (is_binding_identifier_list(
                               p, index_alive_offset(p, i, -2))) {
                    // `for (auto [w, k] : {P{1, 2}, …})` (#2726).
                    ok = true;
                }
            }
            // `template <> int gv<char>{7};` (#3352): the declarator-id
            // of a variable-template specialisation is a template-id.
            else if (prev && prev->kind == NodeKind::TemplateId
                     && i >= 2 && peek(p, i, -2)
                     && is_type_kind(peek(p, i, -2)->kind)
                     && under_folded_template_head(
                            p, index_alive_offset(p, i, -2))
                     && is_punct(peek(p, i, 1), PunctuatorId::Semicolon)) {
                ok = true;
            }
            // Brace-init for a var-decl: `Type Name {init}` shape.
            // Fire when the preceding NameRef sits at the tail of a
            // `Type Name` declarator (its left neighbour is a type-
            // shape node). Restricted to declaration / block contexts
            // so an inline `name { … }` in expression position doesn't
            // accidentally re-classify. QualifiedName also accepted
            // for out-of-class static-member definitions
            // (`inline constexpr X X::less{-1};` at namespace scope).
            else if (prev
                     && (prev->kind == NodeKind::NameRef
                          || prev->kind == NodeKind::QualifiedName)
                     && i >= 2
                     && (is_decl_scope_kind(p.kind)
                          || p.kind == NodeKind::Block
                          || p.kind == NodeKind::ClassBody
                          // For/if/while-header init or condition:
                          // `for (int n{}; …)` (#600). Safe — an
                          // expression can never juxtapose
                          // `Type Name {…}` inside parens (default
                          // args use `=`, not braces).
                          || p.kind == NodeKind::ParenGroup)) {
                const Node* prev2 = peek(p, i, -2);
                if (prev2 && is_type_kind(prev2->kind)) ok = true;
                // Mem-init brace-init shape: `: e_{42}` inside a
                // class-body ctor head, or `, e_{42}` mid-list. Two
                // disambiguations needed:
                //   * `enum class id : int { ... }` puts a Block
                //     after a `: NameRef` too — there the Block is
                //     the enum body, not an InitList. Filter on
                //     "the slot before the `:` is a `ParenGroup`"
                //     (the ctor head's params). Enum sits behind
                //     `enum class Name`, so its `:` is preceded by
                //     the underlying type's `NameRef`, NOT a
                //     ParenGroup.
                //   * The comma branch is mid-list: prev was the
                //     previous mem-init slot's args ParenGroup /
                //     ParenExpr / InitList. Accept any of those.
                // CB-227 follow-on.
                if (!ok && p.kind == NodeKind::ClassBody && i >= 3) {
                    const Node* prev3 = peek(p, i, -3);
                    const bool ctor_head_before_colon =
                        is_punct(prev2, PunctuatorId::Colon)
                        && prev3 && (prev3->kind == NodeKind::ParenGroup
                                      || prev3->kind == NodeKind::ParenExpr);
                    const bool mid_list_after_comma =
                        is_punct(prev2, PunctuatorId::Comma)
                        && !follows_comma_of_open_list(p, index_alive_offset(p, i, -1))
                        && !comma_in_conditional_operand(
                               p, index_alive_offset(p, i, -2));
                    if (ctor_head_before_colon || mid_list_after_comma) {
                        ok = true;
                    }
                }
            }
        }
        if (!ok) return {};

        // First pass: validate every child is either a comma or an
        // Expr-shaped node. We do this before moving anything so a
        // failed match leaves the original Block intact (otherwise
        // partially-moved children leave dangling nulls).
        // Raw nested Blocks count as valid aggregate elements — they
        // get folded to InitList on a later pass.
        for (const auto& c : p.children[i]->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            if (!is_expr_kind(c->kind)
                && c->kind != NodeKind::Block) return {};
        }
        auto rep = fresh(NodeKind::InitList, *b, *b);
        // Recursively reclassify nested raw Block children. Pre-fold
        // removed the tombstone padding that historically made the
        // Block-of-Block aggregate-shape branch (above) handle this
        // via separate firings. Without those tombstones, single-
        // element nested brace-init `{{a, b}}` would leave the inner
        // Block raw and break lowering. Do the conversion in the same
        // firing instead. Cheap and only walks children whose parent
        // we've already determined is in init position.
        // The walk itself lives in `fold_brace_init_element`
        // (rule_helpers.h) so `brace-construct-expr` — the `Type{ … }`
        // spelling of the same initialisation — folds nested elements
        // identically instead of leaving them raw (#865).
        for (auto& c : p.children[i]->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            rep->children.push_back(
                fold_brace_init_element(std::move(c)));
        }
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_init_list_rule() { return std::make_unique<InitListRule>(); }
