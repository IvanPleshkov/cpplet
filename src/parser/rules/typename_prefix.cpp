#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `typename Type` — strip the disambiguating `typename` keyword when
// the next sibling is already a type-shape node. cpplet's parser
// types resolve structurally so the keyword has no semantic effect
// in cpplet's pipeline. Recognising it explicitly lets `typename
// T::name` appear in arg-list / template-arg positions where bare
// `T::name` already works.
//
// Restricted to contexts where stripping is unambiguous: inside
// a `ParenGroup` (function-call arg), `ArgList` (already-folded
// arg list), `BracketGroup`, or after a punct that opens a new
// expression slot (`,` / `=` / `(` / `[`).
class TypenamePrefixRule : public Rule {
public:
    std::string_view name() const override { return "typename-prefix"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TokenKw;
    }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Typename;
    }
    std::size_t lookforward() const override { return 1; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* t = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Typename)) return {};
        if (!t || !is_type_kind(t->kind)) return {};

        // Limit the contexts to avoid clashing with template-param
        // `typename T` (where the keyword introduces a template type
        // parameter, not a disambiguator) or `typename` followed by a
        // splice expression (handled by `typename-splice`).
        // `Block` parent is excluded — a requires-body is Block-shaped
        // and a leading `typename T::nested;` there is a *type
        // requirement* (`[TokenKw typename, ExprStmt(Type)]`) that
        // `eval_requires_expr` reads as a unit. Stripping the
        // keyword would collapse it to a bare simple-requirement.
        //
        // Exception: in a function-body Block, `typename X::Y name`
        // is a var-decl, not a type-requirement. Recognise this by
        // requiring the slot after the Type to be a NameRef (the
        // declarator name) — type-requirements are followed by a
        // terminator instead. `in_block_targs` below adds the second
        // Block exception (statement-position template-arg lists).
        const bool in_block_var_decl =
            p.kind == NodeKind::Block
            && peek(p, i, 2)
            && peek(p, i, 2)->kind == NodeKind::NameRef;
        // Detect being inside an unfolded template-arg-list that
        // is in turn the default-arg value of a template parameter
        // — `template<…, class C = less<typename T::v_t>>`. We walk
        // back over any nested `<…>` depths until we find the
        // outermost `<` with a NameRef/QualifiedName head, then
        // continue further back. The outer parse is in template-
        // PARAMETER scope when the walk hits `=` (default-arg
        // separator) before any class/struct/union keyword (which
        // would mean we are at class-decl partial-spec scope) and
        // before any `;` / `{` / `}` (statement / scope boundaries).
        //
        // Without the `=` requirement, the rule also fires inside
        // partial-spec arg-lists like
        // `struct alloc_pointer<A, void_t<typename A::pointer>>`,
        // which surfaces previously-inactive SFINAE specs that the
        // picker can't yet reject for ill-formed substitutions.
        const long outer_lt = [&]() -> long {
            int depth = 0;
            for (long k = static_cast<long>(i) - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Greater)) ++depth;
                else if (is_punct(prev, PunctuatorId::RightShift)) depth += 2;
                else if (is_punct(prev, PunctuatorId::Less)) {
                    if (depth == 0) {
                        long j = k - 1;
                        while (j >= 0
                                && !peek(p, static_cast<std::size_t>(j))) --j;
                        if (j < 0) return -1;
                        const Node* head =
                            peek(p, static_cast<std::size_t>(j));
                        if (!head
                            || (head->kind != NodeKind::NameRef
                                && head->kind != NodeKind::QualifiedName)) {
                            return -1;
                        }
                        return k;
                    }
                    --depth;
                } else if (is_punct(prev, PunctuatorId::Semicolon)
                            || is_punct(prev, PunctuatorId::LeftBrace)
                            || is_punct(prev, PunctuatorId::RightBrace)) {
                    return -1;
                }
            }
            return -1;
        }();
        const bool in_unfolded_targs = outer_lt >= 0 && [&] {
            // Continue walking back from outer_lt-1 looking for an
            // `=` (template-parameter default-arg separator) before
            // any class/struct/union keyword, `;`, `{`, `}`, or `>`
            // / `>>` closing an enclosing template-id (which would
            // indicate we are inside a NESTED template-arg-list of
            // a partial spec).
            int outer_depth = 0;
            for (long k = outer_lt - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Greater)) ++outer_depth;
                else if (is_punct(prev, PunctuatorId::RightShift)) outer_depth += 2;
                else if (is_punct(prev, PunctuatorId::Less)) {
                    if (outer_depth == 0) return false;
                    --outer_depth;
                } else if (outer_depth == 0
                            && is_punct(prev, PunctuatorId::Assign)) {
                    return true;
                } else if (is_punct(prev, PunctuatorId::Semicolon)
                            || is_punct(prev, PunctuatorId::LeftBrace)
                            || is_punct(prev, PunctuatorId::RightBrace)
                            || is_kw(prev, KeywordId::Class)
                            || is_kw(prev, KeywordId::Struct)
                            || is_kw(prev, KeywordId::Union)) {
                    if (outer_depth == 0) return false;
                }
            }
            return false;
        }();
        // Same shape but in STATEMENT position — an unfolded
        // template-arg-list inside a function-body `Block`:
        //   `return Box<typename decay_<A>::type>::n;`
        //   `Box<typename decay_<A>::type> b;`
        // The `=` guard above exists to keep the rule out of class
        // partial-specialisation arg-lists (`struct alloc_pointer<A,
        // void_t<typename A::pointer>>`). Those live at namespace
        // scope, which is `Block`-shaped too, so `p.kind == Block`
        // alone is NOT enough to tell the two apart — an earlier
        // attempt that stopped there re-activated the SFINAE specs in
        // std/iterator + std/memory and broke 8 std tests. Walk back
        // past the enclosing `<`'s head instead and stand down when it
        // belongs to a class-declaration head; a statement boundary
        // (or the start of the block) means genuine statement
        // position.
        // Requires-expression bodies are also Block-shaped, but their
        // type-requirement `typename T::nested;` has no enclosing
        // `<`, so `outer_lt` stays -1 there and the requirement
        // survives intact.
        //
        // An enclosing unmatched `<` is NOT by itself a reason to stand
        // down (#520): `Box<Outer<typename T::type>> x;` nests one
        // arg-list inside another, and the inner walk reaches `Box`'s
        // `<` before any statement boundary. Hop over one such `<` and
        // keep classifying from ITS context — a partial-spec head still
        // stands the rule down, because the walk then reaches the
        // `class`/`struct`/`union`/`template` keyword that guards it.
        // Bounded to a single hop: deeper nesting keeps the old
        // stand-down (fails toward pre-#209 behaviour, never a misfire).
        const bool in_block_targs = outer_lt >= 0
            && p.kind == NodeKind::Block && [&] {
            int outer_depth = 0;
            int lt_hops = 0;
            for (long k = outer_lt - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Greater)) ++outer_depth;
                else if (is_punct(prev, PunctuatorId::RightShift)) outer_depth += 2;
                else if (is_punct(prev, PunctuatorId::Less)) {
                    if (outer_depth == 0) {
                        if (lt_hops++ > 0) return false;
                        // Only a template-id opener is hoppable; a bare
                        // relational `<` means this is not an arg list.
                        long j = k - 1;
                        while (j >= 0
                                && !peek(p, static_cast<std::size_t>(j))) --j;
                        const Node* head = j < 0
                            ? nullptr
                            : peek(p, static_cast<std::size_t>(j));
                        if (!head
                            || (head->kind != NodeKind::NameRef
                                && head->kind != NodeKind::QualifiedName)) {
                            return false;
                        }
                        continue;
                    }
                    --outer_depth;
                } else if (outer_depth == 0) {
                    // Class-declaration head — the `<` we found opens a
                    // partial-specialisation arg list, not an
                    // expression's template-id.
                    if (is_kw(prev, KeywordId::Class)
                        || is_kw(prev, KeywordId::Struct)
                        || is_kw(prev, KeywordId::Union)
                        || is_kw(prev, KeywordId::Template)
                        || prev->kind == NodeKind::TemplateParamList) {
                        return false;
                    }
                    if (is_punct(prev, PunctuatorId::Semicolon)
                        || is_punct(prev, PunctuatorId::LeftBrace)
                        || is_punct(prev, PunctuatorId::RightBrace)) {
                        return true;
                    }
                }
            }
            return true;
        }();
        // Directly after a template head (#531): `template <class I>
        // typename W::type f(I a) {…}` — the return type of a function
        // template. The template-PARAMETER meaning of `typename` lives
        // *inside* the `< … >`, so once the head has folded into a
        // TemplateParamList the keyword sitting right after it can only
        // be a disambiguator, in any decl scope (namespace-scope Block,
        // ClassBody, …). Left un-stripped it stays a stray TokenKw
        // between the head and the FuncDef, `template-decl` never folds
        // the two together, and the function is registered as a plain
        // non-template whose parameter types never resolve.
        const bool after_template_head =
            i > 0 && peek(p, i, -1)
            && peek(p, i, -1)->kind == NodeKind::TemplateParamList;
        // `using X = const typename T::name;` (#729): using-alias
        // swallows a typename sitting DIRECTLY after its `=`, but a
        // cv-qualifier in between hides it from that rule and from
        // every context above (a ClassBody/NamespaceBody parent
        // matches none of them). Recognise the exact back-context
        // `[using, NameRef, =, cv+]` — unambiguous in any decl scope:
        // template-parameter `typename` can't follow `=` + cv, and a
        // requires-body type-requirement has no `using` head.
        const bool in_using_target = [&] {
            int off = -1;
            const Node* prev = i > 0 ? peek(p, i, off) : nullptr;
            while (prev
                   && (is_kw(prev, KeywordId::Const)
                       || is_kw(prev, KeywordId::Volatile))) {
                --off;
                prev = peek(p, i, off);
            }
            if (!prev || !is_punct(prev, PunctuatorId::Assign)) return false;
            const Node* nm = peek(p, i, off - 1);
            const Node* us = peek(p, i, off - 2);
            return nm && nm->kind == NodeKind::NameRef
                && is_kw(us, KeywordId::Using);
        }();
        // #746 — the argument list of a PARTIAL-SPECIALISATION HEAD:
        //   template <class T> struct S<T, typename T::tag> { … };
        //   template <class T> struct H<T, void_t<typename T::type>> { … };
        // This is the one context `in_unfolded_targs` above explicitly
        // walks INTO and then refuses (its `=` requirement is what
        // rules it out), because stripping the keyword here makes the
        // head fold — `template-id-typed`'s arg-slot loop rejects any
        // slot node that is neither type- nor expr-shaped, and a raw
        // `TokenKw typename` is neither, so the whole
        // `struct S < … > { … }` run stayed as loose sibling tokens
        // under Root and scope_builder registered NO specialisation at
        // all. Same reason `func-type-template-arg` has to fold
        // `int(int)` before template-id-typed runs (#661).
        //
        // The historical reason for standing down was downstream, not
        // syntactic: a spec that finally PARSES also becomes eligible,
        // and the picker used to accept a dependent `T::member` pattern
        // vacuously (it is a non-deduced context, so deduction binds
        // nothing), so every detection-idiom spec matched everything.
        // That hole is now closed in `specialize.cpp` — the substituted
        // pattern's member must exist AND, for a bare `typename T::m`
        // argument, must name the requested type ([temp.deduct]/5).
        //
        // Recognised by walking back to the `<` this slot belongs to
        // and requiring the exact head silhouette
        // `[TemplateParamList, class|struct|union, Name] <`. Nested
        // arg-lists (`void_t<…>` inside the head's list) hop out
        // through their own opener, bounded to 4 hops; a statement
        // boundary stands the rule down.
        const bool in_spec_head_targs = [&]() -> bool {
            int depth = 0;
            int hops = 0;
            for (long k = static_cast<long>(i) - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Greater)) { ++depth; continue; }
                if (is_punct(prev, PunctuatorId::RightShift)) { depth += 2; continue; }
                if (is_punct(prev, PunctuatorId::Less)) {
                    if (depth > 0) { --depth; continue; }
                    if (++hops > 4) return false;
                    long j = k - 1;
                    while (j >= 0 && !peek(p, static_cast<std::size_t>(j))) --j;
                    const Node* head =
                        j < 0 ? nullptr : peek(p, static_cast<std::size_t>(j));
                    if (!head
                        || (head->kind != NodeKind::NameRef
                            && head->kind != NodeKind::QualifiedName)) {
                        return false;
                    }
                    long m = j - 1;
                    while (m >= 0 && !peek(p, static_cast<std::size_t>(m))) --m;
                    const Node* kw =
                        m < 0 ? nullptr : peek(p, static_cast<std::size_t>(m));
                    if (is_kw(kw, KeywordId::Class)
                        || is_kw(kw, KeywordId::Struct)
                        || is_kw(kw, KeywordId::Union)) {
                        long q = m - 1;
                        while (q >= 0
                               && !peek(p, static_cast<std::size_t>(q))) --q;
                        const Node* th = q < 0
                            ? nullptr
                            : peek(p, static_cast<std::size_t>(q));
                        return th
                            && th->kind == NodeKind::TemplateParamList;
                    }
                    // Not a class head — hop out of this arg list and
                    // keep classifying from ITS context.
                    k = j;
                    continue;
                }
                if (is_punct(prev, PunctuatorId::Semicolon)
                    || is_punct(prev, PunctuatorId::LeftBrace)
                    || is_punct(prev, PunctuatorId::RightBrace)) {
                    return false;
                }
            }
            return false;
        }();
        if (p.kind != NodeKind::ParenGroup
            && p.kind != NodeKind::BracketGroup
            && p.kind != NodeKind::ArgList
            && p.kind != NodeKind::TemplateArgList
            && !in_block_var_decl
            && !in_unfolded_targs
            && !in_block_targs
            && !after_template_head
            && !in_using_target
            && !in_spec_head_targs) {
            return {};
        }
        if (i > 0 && !in_block_var_decl) {
            const Node* prev = peek(p, i, -1);
            // Allow only when prev is a separator that introduces a
            // new arg slot, OR a cv-qualifier token that prefixes a
            // type slot (`const typename T::name`), OR the typename
            // is at position 0. The cv-qualifier case is needed for
            // param lists like `(const typename Container::value_type&
            // v)` — without it, `typename` stays as a raw TokenKw
            // child and the surrounding ParenGroup never folds into
            // a ParamList.
            const bool ok_prev =
                !prev
                || is_punct(prev, PunctuatorId::Comma)
                || is_punct(prev, PunctuatorId::Assign)
                || is_punct(prev, PunctuatorId::LeftParen)
                || is_punct(prev, PunctuatorId::LeftBracket)
                || is_punct(prev, PunctuatorId::Less)
                || is_punct(prev, PunctuatorId::Semicolon)
                || is_kw(prev, KeywordId::Const)
                || is_kw(prev, KeywordId::Volatile)
                || after_template_head;
            if (!ok_prev) return {};
        }

        // Hand the type node through verbatim — replace the
        // 2-slot `[typename, T]` window with just T.
        const std::size_t kw_idx = index_alive_offset(p, i, 0);
        const std::size_t t_idx = index_alive_offset(p, i, 1);
        auto type_owned = std::move(p.children[t_idx]);
        return {t_idx - kw_idx + 1, std::move(type_owned)};
    }
};

}  // namespace

RulePtr make_typename_prefix_rule() {
    return std::make_unique<TypenamePrefixRule>();
}
