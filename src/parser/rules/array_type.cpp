#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"
#include "semantics/declaration.h"

#include <vector>

using namespace rules;

namespace rules {

// #1528 — can the anonymous `Name [..]…` slot starting at `i` be a
// template ARGUMENT of the `<` at raw index `lt_idx`? The only evidence
// the anon form has in a template-arg slot is that `<`, and a `<` is
// just as often a comparison (`return k[a] < k[b];`, `a < k[b]`), so
// the escape must hold the grammar to BOTH ends of the argument:
//   * [temp.names]/3 — the `<` opens a template-argument-list only
//     after a template NAME. The head in front of it must be a name
//     shape (`angle::kHeadTemplateIdLeading`, the same mask W1 uses);
//     a `]` / `)` / literal there (`k[a] <`) is a comparison.
//   * [temp.names]/1 — a template-argument ends at the list's closing
//     `>` / `>>` or at the `,` before the next argument; `;` / `=` /
//     `)` after the brackets cannot close a template-arg list. A `,`
//     only counts when the `<` is actually closed before the statement
//     ends (`bool r = a < k[b], s = 0;` has no `>` at all).
// Anything else leaves the brackets to subscript-expr.
bool anonymous_array_template_argument(const Node& p, std::size_t i,
                               std::size_t lt_idx, int first_bg_off) {
    const Node* head = peek(p, lt_idx, -1);
    if (!angle::head_matches(head, angle::kHeadTemplateIdLeading)) return false;
    std::size_t last = static_cast<std::size_t>(-1);
    for (int off = first_bg_off; ; ++off) {
        const std::size_t at = index_alive_offset(p, i, off);
        if (at == static_cast<std::size_t>(-1)) break;
        if (p.children[at]->kind != NodeKind::BracketGroup) break;
        last = at;
    }
    if (last == static_cast<std::size_t>(-1)) return false;
    const Node* term = peek(p, last, 1);
    if (!term || term->kind != NodeKind::TokenPunct) return false;
    switch (term->punct_id) {
        case PunctuatorId::Greater:
        case PunctuatorId::RightShift:
            return true;
        case PunctuatorId::Comma:
            return angle::match_forward(p, lt_idx,
                                        angle::kFwdBinaryOpArgList).matched;
        default:
            return false;
    }
}

} // namespace rules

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
    bool accepts_second_kind(NodeKind k) const override {
        // Named form: `Type Name [N]`. Anonymous form (param list):
        // `Type [N]` where the bracket follows the type directly.
        // `Type Name<args> [N]`: a specialisation, `Type Cls::name [N]`:
        // a static data member (below).
        return k == NodeKind::NameRef || k == NodeKind::BracketGroup
            || k == NodeKind::TemplateId || k == NodeKind::QualifiedName;
    }
    // No third-kind narrow: in the named form the 3rd slot is the
    // first BracketGroup, but in the anonymous form the brackets sit
    // at slot 2 and slot 3 is whatever follows (`,`, `)`, end-of-
    // ParenGroup, …). Apply() does the actual shape check.
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* nm = peek(p, i, 1);
        if (!t || !is_type_kind(t->kind)) return {};
        // `vz<char>[1]`: an element of a variable template's array.
        if (is_variable_template_id(t)) return {};
        // Anonymous-array form inside a ParenGroup: `Type [N]…` with
        // no name slot. The leading bracket is at offset 1; the rest
        // of the rule shares the same multi-dim collection logic.
        //
        // Also fires in template-arg position: `Cls<int[5]>` (or
        // `using A = int[5];` after the alias's `=` token) — same
        // anonymous shape, different parent. The ParenGroup gate
        // alone was too narrow. We use the trailing terminator
        // check (`>` / `,` / `;`) below to confirm we're not in an
        // expression-shaped context. CB-50.
        //
        // Type-vs-expression disambiguation: a bare NameRef whose
        // ordinary lookup yields a Variable / Field is the
        // subscript-base of an expression `s[i]`, NOT an anonymous
        // array type. Refuse the anon form unless the slot is
        // unambiguously a type. Likewise, the rule only fires when
        // `i == 0` (start of the ParenGroup) AND the ParenGroup
        // doesn't contain anything else after the brackets — both
        // signals favour the param-list reading.
        bool anon = (nm && nm->kind == NodeKind::BracketGroup
                       && (p.kind == NodeKind::ParenGroup
                            || p.kind == NodeKind::Root
                            || p.kind == NodeKind::NamespaceBody
                            || p.kind == NodeKind::ClassBody
                            || p.kind == NodeKind::Block
                            || p.kind == NodeKind::TemplateArgList));
        // `auto [m] = s;` — a structured binding with one name (#2554).
        if (anon && is_cv_auto_type(t)) return {};
        // `int (*vt<int>[2])(int)`: no type begins behind a `*`.
        if (anon && t->kind == NodeKind::TemplateId) {
            const Node* before = peek_prev_alive(p, i);
            if (is_punct(before, PunctuatorId::Star) || is_punct(before, PunctuatorId::Amp)) return {};
        }
        // Pre-template-id-fold template-arg context check: if the
        // slot immediately before the NameRef is the `<` token of
        // a pending template-arg list, the inner NameRef is
        // unambiguously a type (a partial-spec head's template
        // arg, before `template-id-typed` folds the surrounding
        // `Name<…>` into a TemplateId). Skip the resolved_decl
        // gate in that context — `mark_dependent_names` hasn't
        // pinned the template-param's kind yet at parse time.
        //
        // Restricted to decl-scope / template-decl parents (Root /
        // NamespaceBody / ClassBody). Inside a ParenGroup, `<` is
        // overwhelmingly a comparison operator (`if (a < b[i])`),
        // and the partial-spec template-id pattern can't appear
        // there — gating by parent stops the rule from misfolding
        // `b[i]` into `ArrayType(b, i)` in `a < b[i]`.
        const bool prev_is_template_lt =
            (i > 0
             && is_punct(peek(p, i, -1), PunctuatorId::Less)
             && (p.kind == NodeKind::Root
                  || p.kind == NodeKind::NamespaceBody
                  || p.kind == NodeKind::ClassBody
                  // A namespace body initially parses as `Block` —
                  // `namespace_decl` only folds the surrounding shape
                  // into `NamespaceBody` later. When this rule fires
                  // mid-pass on a partial-spec head (`template<class
                  // T> struct Foo<T[]>`) inside a namespace, the
                  // parent is still `Block`. Without admitting it
                  // here the `T[]` falls through the resolved-decl
                  // gate (template-params aren't pinned yet at parse
                  // time), `anon` flips to false, and the trailing
                  // brackets never fold. CB-130 — manifested as
                  // `unique_ptr<T[], Deleter>` partial spec failing
                  // to register when preceding decls in std/memory
                  // perturb the rule firing order.
                  || p.kind == NodeKind::Block))
            // #1528 — a `<` in front of the name is evidence only when
            // the template-arg reading closes; `return k[a] < k[b];`
            // in a function-body Block has a `]` head and a `;` after.
            && anon
            && anonymous_array_template_argument(p, i, index_alive_offset(p, i, -1),
                                         /*first_bg_off=*/1);
        // #3010 — `Name []` with a class `N` parse-time lookup has not
        // pinned: an EMPTY bracket is no subscript ([expr.sub] needs an
        // expression or a braced list inside), but it is just as well
        // the `[]` of a declarator NAME the declaration's type sits
        // further left of (`const char p[] = "abc", q[] = "abd";`,
        // `void (*acts[])() = {…};`). So the name is a type only where
        // nothing but a type-id can stand: the right-hand side of an
        // alias-declaration (`using NU = N[];`), or a template argument
        // — the `<` walk W5 of #318 finds is a template name's and its
        // list closes right after the brackets (`is_x_v<N[]>`,
        // `same_v<NU, N[]>`), the proof the qualified branch below
        // asks of `Cls<ns::T[5]>`.
        //
        // The alias right-hand side is evidence for ANY bound, not only
        // an empty one: `using A = S[4];` / `using A = X[2][3];` /
        // `using B = ns::T[5];` / `using B = typename C<S>::type[3];`
        // are array type-ids ([dcl.pre]/1, an alias-declaration's
        // `defining-type-id`). At namespace and block scope
        // subscript-expr used to fold the RHS and using-alias rebuild
        // the ArrayType from it, but subscript-expr never fires in a
        // ClassBody, so a member alias of an array of a template
        // parameter or of a class stayed loose tokens: the class had no
        // member `A`, and `sizeof(typename types<S>::A)` folded to 0.
        bool alias_type_id = false;
        if (anon && i > 0) {
            int off = -1;
            if (is_kw(peek(p, i, -1), KeywordId::Typename)) off = -2;
            const Node* eq = peek(p, i, off);
            const Node* alias = eq ? peek(p, i, off - 1) : nullptr;
            const Node* kw = alias ? peek(p, i, off - 2) : nullptr;
            alias_type_id = is_punct(eq, PunctuatorId::Assign)
                && alias && alias->kind == NodeKind::NameRef
                && is_kw(kw, KeywordId::Using);
        }
        bool empty_bound_type_id = false;
        if (anon && nm->children.empty()) {
            // A whole element of a list in parentheses: `T(T[], int)`.
            const Node* before = peek_prev_alive(p, i);
            const Node* after = peek(p, i, 2);
            if (alias_type_id
                || (p.kind == NodeKind::ParenGroup && (!before || is_punct(before, PunctuatorId::Comma))
                    && (!after || is_punct(after, PunctuatorId::Comma) || is_punct(after, PunctuatorId::Assign)))) {
                empty_bound_type_id = true;
            } else {
                const angle::Enclosing enc = angle::find_enclosing_angle(
                    p, i, angle::kBackPointerTypeInTemplate);
                empty_bound_type_id =
                    enc.found
                    && anonymous_array_template_argument(p, i, enc.lt_idx,
                                                         /*first_bg_off=*/1);
            }
        }
        if (anon && t->kind == NodeKind::NameRef
            && p.kind != NodeKind::TemplateArgList
            && !prev_is_template_lt
            && !alias_type_id
            && !empty_bound_type_id) {
            // Only allow when the NameRef resolves to a type. If
            // resolved_decl is null we can't tell — bias toward the
            // expression reading. Template type-params (`T` from a
            // surrounding `template<class T>`) count as types so
            // `template<class T, int N> struct id<T[N]>` parses the
            // partial-spec head as an ArrayType. CB-50.
            if (!t->resolved_decl
                || (t->resolved_decl->kind != DeclKind::Type
                     && t->resolved_decl->kind != DeclKind::TypeAlias
                     && t->resolved_decl->kind
                         != DeclKind::TemplateParam)) {
                anon = false;
            }
        }
        // #571 — the same type-vs-expression question for a QUALIFIED
        // head. `QualifiedName` satisfies both `is_type_kind` and
        // `is_expr_kind`, but the anon branch used to accept it with no
        // gate at all, so EVERY expression subscript on a namespace-
        // qualified name folded into an anonymous ArrayType and the
        // enclosing statement was silently dropped: `auto v =
        // ns::arr[1];`, `return ns::arr[3];`, `ns::arr[2] = 7;`,
        // `f(ns::arr[1])` — anything whose bracket is followed by one of
        // the terminators accepted below. Parse-time lookup cannot say
        // whether `ns::x` names a type, so demand the same kind of
        // positive evidence the bare-NameRef branch does: a slot where
        // only a type-id can appear.
        //   * a decl-context ParenGroup — prefold's `is_pack`
        //     silhouette marks a declarator param list, so
        //     `int f(ns::T[5]);` still folds while a call argument
        //     `f(ns::arr[1])` does not;
        //   * an unfolded template-arg list — `Cls<ns::T[5]>` (walk W5
        //     of #318, the same gate pointer-type uses), plus the
        //     already-folded TemplateArgList / `prev_is_template_lt`
        //     escapes above.
        // `using A = ns::T[5];` needs no escape here: subscript-expr
        // folds the RHS and using-alias rebuilds the ArrayType from it
        // (the SubscriptExpr branch in rules/using_alias.cpp) — except
        // for `using A = ns::T[];`, which no subscript folds (#3010,
        // `empty_bound_type_id`).
        if (anon && t->kind == NodeKind::QualifiedName
            && !alias_type_id
            && !empty_bound_type_id) {
            // #1528 — the unfolded `<` W5 finds is held to the same
            // template-argument reading as `prev_is_template_lt`:
            // `bool r = a < ns::k[0];` has a `<` to its left too.
            const angle::Enclosing enc = angle::find_enclosing_angle(
                p, i, angle::kBackPointerTypeInTemplate);
            const bool in_template_args =
                p.kind == NodeKind::TemplateArgList
                || prev_is_template_lt
                || (enc.found
                    && anonymous_array_template_argument(p, i, enc.lt_idx,
                                                 /*first_bg_off=*/1));
            const bool decl_context_paren =
                p.kind == NodeKind::ParenGroup && p.is_pack;
            if (!in_template_args && !decl_context_paren) anon = false;
            // `P<&C::d[1]>`: no type-id follows an operator `&`.
            if (is_punct(peek(p, i, -1), PunctuatorId::Amp)
                && (is_punct(peek(p, i, -2), PunctuatorId::Less)
                    || is_punct(peek(p, i, -2), PunctuatorId::Comma))) {
                anon = false;
            }
        }
        // The out-of-line DEFINITION of a static data member array,
        // `int S::a[3] = {…};` / `template<class T> int X<T>::a[3];`:
        // the declarator-id is a QualifiedName. Only a namespace-scope
        // declaration can spell one (a namespace body is still a
        // `Block` while it folds, see `prev_is_template_lt`), and in
        // no expression does a type sit directly left of `ns::x[…]`.
        // Unfolded, the definition stayed loose tokens: the member's
        // storage never got its initializer, and every `S::a[i]` read
        // an untyped subscript base.
        // `template <> int arr<int>[2] = {3, 4};` (#3352) likewise: the
        // declarator-id of a variable template's specialisation.
        const bool qualified_declarator =
            !anon && nm
            && ((nm->kind == NodeKind::QualifiedName
                 && (p.kind == NodeKind::Root
                     || p.kind == NodeKind::NamespaceBody
                     || p.kind == NodeKind::Block))
                || (nm->kind == NodeKind::TemplateId
                    && under_folded_template_head(p, i)));
        if (!anon) {
            if (!nm || (nm->kind != NodeKind::NameRef
                        && !qualified_declarator)) return {};
            const Node* first_bg = peek(p, i, 2);
            if (!first_bg || first_bg->kind != NodeKind::BracketGroup) return {};
        }
        const int first_bg_off = anon ? 1 : 2;

        // Collect raw positions of consecutive BracketGroup children
        // after the name. Walk via `index_alive_offset` so we step
        // OVER tombstones left by prior firings.
        std::vector<std::size_t> bg_pos;
        for (int off = first_bg_off; ; ++off) {
            const std::size_t p_at = index_alive_offset(p, i, off);
            if (p_at == static_cast<std::size_t>(-1)) break;
            if (p.children[p_at]->kind != NodeKind::BracketGroup) break;
            bg_pos.push_back(p_at);
        }
        if (bg_pos.empty()) return {};

        // Validate the terminator (first alive past the last BG).
        const std::size_t term_pos =
            index_alive_offset(p, bg_pos.back(), 1);
        const Node* term = (term_pos == static_cast<std::size_t>(-1))
                            ? nullptr : p.children[term_pos].get();
        bool term_ok = false;
        if (term && term->kind == NodeKind::TokenPunct) {
            switch (term->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                    term_ok = true;
                    break;
                // Template-arg / using-alias-RHS context. CB-50 —
                // `int[5]` in `Cls<int[5]>` (closing `>`) or in
                // `using A = int[5];` (the semicolon's already
                // covered; the `>` here covers the in-template-arg
                // case before the TemplateId fold).
                case PunctuatorId::Greater:
                case PunctuatorId::RightShift:
                    term_ok = true;
                    break;
                default:
                    break;
            }
        }
        if (!term && p.kind == NodeKind::ParenGroup) term_ok = true;
        // Postfix attributes follow the complete named declarator.
        if (!anon && term && term->kind == NodeKind::AttributeList) term_ok = true;
        // #537: direct-list-init — `int s[2] {1, 2};` terminates the
        // declarator with a raw brace Block (or an already-folded
        // InitList), not a punctuator. Accept it only in declaration
        // scopes and only for the named form: an anonymous `[2] {…}`
        // has no declarator to init, and expression contexts
        // (`arr[i] {…}` cannot occur — a subscript is never followed
        // by a brace in a valid expression statement, and the
        // decl-scope gate keeps `if (a[i]) {…}` heads out because
        // there the BracketGroup's parent is the ParenGroup head.
        if (!term_ok && term
            && (term->kind == NodeKind::Block
                || term->kind == NodeKind::InitList)
            && (p.kind == NodeKind::Root
                || p.kind == NodeKind::NamespaceBody
                || p.kind == NodeKind::ClassBody
                || p.kind == NodeKind::Block)
            && !anon) {
            term_ok = true;
        }
        // `int a[3](1, 2);`: a list in parentheses, which `var-decl` and
        // `multi-decl` make a list of elements. There is no function that
        // returns an array, nor an array of functions.
        const bool list_in_parentheses = !anon && is_parenthesized_initializer(term)
            && (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody || p.kind == NodeKind::Block)
            && (is_punct(peek(p, term_pos, 1), PunctuatorId::Semicolon)
                || is_punct(peek(p, term_pos, 1), PunctuatorId::Comma));
        if (list_in_parentheses) term_ok = true;
        if (!term_ok) return {};
        // A definition ends in `;`, `=` or a brace initializer — not
        // in the `,` / `)` / `>` a parameter or template argument
        // allows.
        if (qualified_declarator
            && !(term->kind == NodeKind::Block || list_in_parentheses
                 || term->kind == NodeKind::InitList
                 || is_punct(term, PunctuatorId::Semicolon)
                 || is_punct(term, PunctuatorId::Assign))) {
            return {};
        }

        // Validate each BracketGroup's contents: empty (incomplete) or
        // a single Expr (size). Anything else is unsupported here.
        for (auto pos : bg_pos) {
            const Node& bg = *p.children[pos];
            if (bg.children.empty()) continue;
            if (bg.children.size() == 1
                && is_expr_kind(bg.children[0]->kind)) continue;
            return {};
        }

        // Build ArrayType chain from the right (innermost dim wrapped
        // first). The element-Type starts as `t` and grows outward.
        NodePtr inner = std::move(p.children[i]);
        for (auto it = bg_pos.rbegin(); it != bg_pos.rend(); ++it) {
            auto& bg = *p.children[*it];
            auto wrap = fresh(NodeKind::ArrayType, *inner, bg);
            wrap->children.push_back(std::move(inner));
            if (!bg.children.empty()) {
                wrap->children.push_back(std::move(bg.children[0]));
            }
            inner = std::move(wrap);
        }

        // Raw consumed window: from `i` up to and including the last
        // BracketGroup's slot (NameRef goes back as trailing in the
        // named form; the anonymous form has no name to carry back).
        const std::size_t consumed = bg_pos.back() + 1 - i;
        RuleResult r;
        r.consumed = consumed;
        r.replacement = std::move(inner);
        if (!anon) {
            r.trailing = std::move(p.children[index_alive_offset(p, i, 1)]);
        }
        return r;
    }
};

}  // namespace

RulePtr make_array_type_rule() { return std::make_unique<ArrayTypeRule>(); }
