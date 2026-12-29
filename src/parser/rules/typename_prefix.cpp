#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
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
// Does a (partially folded) type node already carry a nested-name on
// its spine? Used by the named-cast context below to tell a ripe slot
// from a half-folded one. Depth-bounded; type spines are shallow.
bool subtree_has_qualified_name(const Node* n, int depth) {
    if (!n || depth > 6) return false;
    if (n->kind == NodeKind::QualifiedName) return true;
    for (const auto& c : n->children) {
        if (subtree_has_qualified_name(c.get(), depth + 1)) return true;
    }
    return false;
}

// A declaration-specifier keyword — the only kind of token that may sit
// between a declaration's start (or its template head) and the type it
// declares. Neither of the two OTHER meanings of `typename` can ever
// follow one: a template type-PARAMETER introducer appears only right
// after `<` / `,` inside a template head, and a requires-body
// type-REQUIREMENT (`typename T::nested;`) admits no specifiers at all.
// That is what makes `#1421`'s context below unambiguous in any parent.
bool is_decl_specifier_kw(const Node* n) {
    if (!n || n->kind != NodeKind::TokenKw) return false;
    switch (n->keyword_id) {
        case KeywordId::Const:
        case KeywordId::Volatile:
        case KeywordId::Constexpr:
        case KeywordId::Consteval:
        case KeywordId::Constinit:
        case KeywordId::Static:
        case KeywordId::Extern:
        case KeywordId::ThreadLocal:
        case KeywordId::Register:
        case KeywordId::Inline:
        case KeywordId::Mutable:
        case KeywordId::Virtual:
        case KeywordId::Explicit:
        case KeywordId::Friend:
        case KeywordId::Operator:
            return true;
        default:
            return false;
    }
}

class TypenamePrefixRule : public Rule {
public:
    std::string_view name() const override { return "typename-prefix"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TokenKw;
    }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Typename;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* t = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Typename)) return {};
        // #3295 — `typename T::num (*p)(int) = f;`: func-pointer-decl took
        // the declaration from its type on.
        if (t && p.kind == NodeKind::Block && t->kind == NodeKind::VarDecl) {
            const std::size_t at = index_alive_offset(p, i, 1);
            return {at + 1 - i, std::move(p.children[at])};
        }
        if (!t || !is_type_kind(t->kind)) return {};
        // The keyword is what proves the declaration to func-call and
        // paren-declarator; drop it once the name is out of its parentheses.
        if (typename_opens_declaration(p, i)) return {};
        if (is_template_template_parameter_key(p, i)) return {};
        // `for (typename T::type(x); …)`: ask again when `T::type` is one
        // node.
        // `if (typename B<N - 1>::T* p = q)`: ask again when the type is composed.
        if (begins_declaring_slot(p, i)) {
            if ((t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName || t->kind == NodeKind::TemplateId)
                && (is_punct(peek(p, i, 2), PunctuatorId::ScopeResolution) || is_punct(peek(p, i, 2), PunctuatorId::Less)))
                return {};
            const Node* const op = peek(p, i, 2);
            if (op && op->kind == NodeKind::TokenPunct
                && (op->punct_id == PunctuatorId::Star || op->punct_id == PunctuatorId::Amp || op->punct_id == PunctuatorId::LogicalAnd)
                && late_template_id_starts_declaration(p, index_alive_offset(p, i, 1), op->punct_id)) return {};
        }

        const auto enclosing = angle::find_enclosing_angle(
            p, i, angle::kBackTypenameArgument);
        const bool in_named_targs = enclosing.found
            && angle::head_matches(enclosing.head, angle::kHeadNameQualifiedOrTemplateId);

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
        // Exception: in a function-body Block or ClassBody, `typename X::Y name`
        // is a var-decl, not a type-requirement. Recognise this by
        // requiring the slot after the Type to be a NameRef (the
        // declarator name) — type-requirements are followed by a
        // terminator instead. `in_block_targs` below adds the second
        // Block exception (statement-position template-arg lists).
        const bool in_block_var_decl =
            (p.kind == NodeKind::Block || p.kind == NodeKind::ClassBody)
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
            // #2153 — an unmatched `<` on the way is HOPPED, not a
            // stand-down: it is either a relational operator inside the
            // same initialiser (`static constexpr bool value = bits<D>::
            // value < bits<typename src<S>::type>::value;` — a static
            // member's initialiser in a ClassBody, where no other
            // context below applies) or the opener of an enclosing
            // template-arg list (`class C = X<Y<typename T::v>>`). The
            // `=` that decides is still required at depth 0, and every
            // stop below still applies — a partial-specialisation head
            // reaches its `class` / `struct` / `union` keyword, a member
            // declaration its `;` / `{` / `}`.
            int outer_depth = 0;
            for (long k = outer_lt - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Greater)) ++outer_depth;
                else if (is_punct(prev, PunctuatorId::RightShift)) outer_depth += 2;
                else if (is_punct(prev, PunctuatorId::Less)) {
                    if (outer_depth == 0) continue;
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
                        long j = k - 1;
                        while (j >= 0
                                && !peek(p, static_cast<std::size_t>(j))) --j;
                        const Node* head = j < 0
                            ? nullptr
                            : peek(p, static_cast<std::size_t>(j));
                        // #2153 — a `<` whose left operand is a folded
                        // NON-name expression (`return 16 < bits<
                        // typename …>::v;`, `(a) < …`) cannot open a
                        // template-arg list: it is a relational
                        // operator of the same expression, so the walk
                        // goes on past it, uncounted.
                        if (head && is_expr_kind(head->kind)
                            && head->kind != NodeKind::NameRef
                            && head->kind != NodeKind::QualifiedName
                            && head->kind != NodeKind::TemplateId) {
                            continue;
                        }
                        if (lt_hops++ > 0) return false;
                        // Only a template-id opener is hoppable; a bare
                        // relational `<` means this is not an arg list.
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
        // #2164 — or the raw `>` closing a template-head that has not
        // folded yet because a default still needs the expression rules
        // (`template<class T, int N = sizeof(T)> typename T::type f(T)`).
        const bool after_template_head =
            i > 0 && peek(p, i, -1)
            && (peek(p, i, -1)->kind == NodeKind::TemplateParamList
                || angle::closes_template_head(
                       p, index_alive_offset(p, i, -1)));
        // #1421 — the same disambiguator, but with a DECL-SPECIFIER run
        // in front of it:
        //   template <class T> const typename rr<T>::type& f(T&);
        //   template <class T> const typename rr<T>::type& C<T>::f(T&);
        //   struct C { template <class T> static const typename
        //              rr<T>::type& m(T&); };
        //   struct C { const typename rr<T>::type& f(T&); };   // member
        //   struct C { static const typename rr<T>::type* p; }; // data
        // `after_template_head` above sees only a TemplateParamList
        // DIRECTLY before the keyword, so a leading `const` (or
        // `static` / `constexpr` / …) hid every one of these from the
        // rule, and no other context matched either: the parent is a
        // decl scope, there is no enclosing `<`, and the `using`
        // silhouette does not fit. Left un-stripped, `const` and
        // `typename` stayed loose `TokenKw` siblings, `func-def` never
        // folded the return type, `template-decl` never joined the
        // FuncDef to its head, and the call bound the UNINSTANTIATED
        // primary (silent — it passed by luck through the reference
        // bit until the C2 ownership arm made it trap).
        //
        // A non-empty specifier run is the whole gate: see
        // `is_decl_specifier_kw` — neither of the other two meanings of
        // `typename` can follow one, so no parent-kind test is needed
        // and the Block exclusions above stay untouched (a requires-body
        // type-requirement has no specifiers).
        //
        // The ORDERING guard is needed here for the same reason as in
        // `in_named_cast_type` below, and only when a cv-qualifier is
        // present: strip while `rr<T>` has folded to a TemplateId but
        // `::type` has not yet joined it, and `qualified-type-const`
        // folds `const` onto the TemplateId, stranding the `::type`
        // tail for good. The disambiguator always precedes a
        // nested-name ([temp.res]/5), so require a QualifiedName on the
        // type's spine; the fixpoint retries once it is there.
        const bool after_decl_specifiers = [&]() -> bool {
            if (i == 0) return false;
            int off = -1;
            int seen = 0;
            const Node* prev = peek(p, i, off);
            while (is_decl_specifier_kw(prev)) {
                ++seen;
                --off;
                prev = peek(p, i, off);
            }
            if (seen == 0) return false;
            return subtree_has_qualified_name(t, 0);
        }();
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
            if (!nm || nm->kind != NodeKind::NameRef
                || !is_kw(us, KeywordId::Using)) {
                return false;
            }
            // #1421 — when a cv-qualifier run WAS skipped above, the
            // same ordering hazard as in `after_decl_specifiers` /
            // `in_named_cast_type` applies: strip while `rr<T>` is a
            // TemplateId but `::type` has not joined it yet, and
            // `qualified-type-const` folds `const` onto the TemplateId,
            // stranding the tail — `using U = const typename
            // rr<T>::type;` became `(QualifiedType const (TemplateId
            // rr<T>))` with a loose `(NameRef type global-qualified)`
            // beside it and the `using` never folded at all. Without a
            // cv-qualifier nothing can steal the head, so the guard is
            // asked for only in that case.
            if (off < -1 && !subtree_has_qualified_name(t, 0)) return false;
            return true;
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
        // #1225 — a template-argument list inside the DECLARATION
        // introduced by a template head that has already folded into a
        // `TemplateParamList`, at any decl scope (Root / NamespaceBody
        // / ClassBody — `in_block_targs` above covers statement
        // position only, and refuses on a TemplateParamList because in
        // a Block that node can only be a nested template head).
        //   template<class I, class A = allocator<…>>
        //   vector(I, I, A = A()) -> vector<typename
        //                                   iterator_traits<I>::value_type, A>;
        // Left un-stripped the keyword sits between `<` and the type,
        // `template-id-typed`'s arg-slot loop rejects a raw `TokenKw`
        // (see `in_spec_head_targs` above), the trailing return type
        // never becomes a TemplateId, and with it the whole
        // `deduction-guide` window fails to match — the guide stayed a
        // run of loose siblings at namespace scope, so no
        // `TemplateDecl`, no parameter scope, and its template-
        // parameter names were UNRESOLVED at the request scan (#1202's
        // 16 `reject unresolved-name` survivors: std/vector:729/967 and
        // std/string's twins).
        //
        // Safe because a template-PARAMETER `typename` can only appear
        // INSIDE the head's `< … >`, and once that head has folded
        // into a TemplateParamList node those keywords are no longer
        // loose siblings. Stand down at a class-declaration head
        // (`class`/`struct`/`union`/`template`), which is the
        // partial-specialisation arg list `in_spec_head_targs` owns,
        // and at a `;` / `{` / `}` (the template head belongs to an
        // earlier declaration, not to this one). Nested arg lists hop
        // out through their own NameRef-headed opener, bounded to 4
        // hops like `in_spec_head_targs`.
        const bool in_template_decl_targs = outer_lt >= 0 && [&] {
            int depth = 0;
            int hops = 0;
            for (long k = outer_lt - 1; k >= 0; --k) {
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
                    k = j;
                    continue;
                }
                if (depth > 0) continue;
                if (prev->kind == NodeKind::TemplateParamList) return true;
                if (is_kw(prev, KeywordId::Class)
                    || is_kw(prev, KeywordId::Struct)
                    || is_kw(prev, KeywordId::Union)
                    || is_kw(prev, KeywordId::Template)
                    || is_punct(prev, PunctuatorId::Semicolon)
                    || is_punct(prev, PunctuatorId::LeftBrace)
                    || is_punct(prev, PunctuatorId::RightBrace)) {
                    return false;
                }
            }
            return false;
        }();
        // #1443 — the trailing result type of a DEDUCTION GUIDE (and,
        // by the same silhouette, any trailing return type written at
        // a declaration scope):
        //   template<class InputIt,
        //            class Compare = less<typename iterator_traits<
        //                                     InputIt>::value_type>,
        //            class Allocator = allocator<...>>
        //   set(InputIt, InputIt, Compare = Compare(), Allocator = Allocator())
        //       -> set<typename iterator_traits<InputIt>::value_type,
        //              Compare, Allocator>;
        // `in_template_decl_targs` (#1225) already OWNS this shape --
        // but only once the guide's template head has folded into a
        // `TemplateParamList`. When a template-parameter DEFAULT is
        // itself a template-id (`less<...>`, `allocator<...>`), that
        // fold costs an extra parse pass, and in that pass
        // `typename-prefix` is asked with the head still a RAW
        // `template < class ... >` token run: the backward walk leaves
        // the head through its own `<` and stands down on the
        // `template` keyword. The node is clean afterwards and the rule
        // is never asked again, so the keyword survives,
        // `template-id-typed`'s arg-slot loop rejects the raw
        // `TokenKw`, the result type never becomes a TemplateId and
        // `deduction-guide`'s window never matches -- std/set:203,
        // std/set:427, std/map:381 and std/map:620 all stranded as
        // loose siblings at namespace scope. Their template-parameter
        // names were then UNRESOLVED (no TemplateDecl, so no parameter
        // scope), `args_are_concrete_at` reads an unpinned name inside
        // a QualifiedName as CONCRETE, and `instantiate_all` FILED the
        // decoys `less<InputIt::value_type>` /
        // `allocator<InputIt::value_type>` -- whose members
        // (`operator()`, `allocate_at_least`, `deallocate`) lower with
        // untyped parameters (families C + D of the #1051 census).
        //
        // Recognised by the silhouette alone -- the `<` this slot
        // belongs to is headed by a name that a `->` immediately
        // precedes -- so it is independent of how far the head has
        // folded. Unambiguous: the other reading of `-> Name <` is a
        // member-arrow followed by a relational `<`, and
        // `a->count < typename T::x` is not a C++ expression, so a
        // `typename` right after that `<` can only be the
        // [temp.res]/5 disambiguator.
        const bool in_trailing_result_targs = outer_lt >= 0 && [&] {
            long j = outer_lt - 1;
            while (j >= 0 && !peek(p, static_cast<std::size_t>(j))) --j;
            if (j <= 0) return false;   // `outer_lt` proved j is the head
            long m = j - 1;
            while (m >= 0 && !peek(p, static_cast<std::size_t>(m))) --m;
            if (m < 0) return false;
            return is_punct(peek(p, static_cast<std::size_t>(m)),
                            PunctuatorId::Arrow);
        }();
        // #903 — the type operand of a named cast:
        //   `static_cast<typename rr<T>::type&&>(x)` (the hand-written
        //   `std::move` shape). The `<` right after `static_cast` /
        //   `const_cast` / `dynamic_cast` / `reinterpret_cast` is
        //   always the cast's type-slot opener (the keyword can never
        //   be an expression, so it is never a relational `<`), so a
        //   `typename` in that slot can only be the disambiguator —
        //   in ANY parent, statement position included.
        //   None of the contexts above reach it: `outer_lt` requires
        //   the `<`'s head to be a NameRef/QualifiedName, and a cast
        //   keyword is a TokenKw, so `in_block_targs` /
        //   `in_unfolded_targs` both bail out at -1. Left un-stripped
        //   the keyword sits between `<` and the type, `named-cast`'s
        //   fixed 5-slot window never matches, and the whole
        //   `return static_cast<…>(x);` run stays as loose tokens in
        //   the Block — lowered as `Placeholder "unsupported statement
        //   kind: TokenKw"`, i.e. a run-time trap.
        //   A cv-qualifier run may sit between the `<` and the
        //   `typename` — `static_cast<const typename B<T>::x&>(r)`,
        //   which is exactly the shape of `std/tuple:160`'s
        //   `get<I>(const tuple&&)`. Skip it the way `in_using_target`
        //   below already skips `const`/`volatile`; the `ok_prev`
        //   check further down accepts a cv keyword as `prev`, so the
        //   only thing that was missing is this context.
        //   One ordering guard is needed here that the other contexts
        //   get for free from their parent kinds: this slot is still
        //   a raw token run, so `typename` may become strippable
        //   while the type is only HALF folded — after `B<T>` has
        //   become a TemplateId but before `qualified-name` has
        //   joined it to `::x`. Stripping then lets
        //   `qualified-type-const` fold `const` onto the TemplateId
        //   and the `::x` tail is stranded for good. Stand down while
        //   a `::` still follows the type node; the fixpoint retries
        //   once the QualifiedName is complete.
        const bool in_named_cast_type = [&]() -> bool {
            if (i == 0) return false;
            // The disambiguator always precedes a nested-name
            // ([temp.res]/5), so the slot is only ripe once a
            // QualifiedName has actually formed on the type's spine.
            if (!subtree_has_qualified_name(t, 0)) return false;
            int off = -1;
            const Node* prev = peek(p, i, off);
            while (prev
                   && (is_kw(prev, KeywordId::Const)
                       || is_kw(prev, KeywordId::Volatile))) {
                --off;
                prev = peek(p, i, off);
            }
            if (!is_punct(prev, PunctuatorId::Less)) return false;
            const Node* kw = peek(p, i, off - 1);
            return kw && kw->kind == NodeKind::TokenKw
                && (kw->keyword_id == KeywordId::StaticCast
                    || kw->keyword_id == KeywordId::DynamicCast
                    || kw->keyword_id == KeywordId::ConstCast
                    || kw->keyword_id == KeywordId::ReinterpretCast);
        }();
        // #1496 — the DEFAULT of a template type-parameter, in the
        // still-unfolded head:
        //   template<class It, class C = typename traits<It>::value_type>
        // After a `=` inside `template < … >` the keyword can only be
        // the disambiguator ([temp.res]/5): a template-PARAMETER
        // `typename` follows `<` or `,`, never `=`. No context above
        // matched (the parent is a decl scope and there is no
        // enclosing template-id `<`), so the keyword stayed a loose
        // `TokenKw`, `template-param-list` never folded, and the class
        // was registered as a NON-template: std/regex's
        // `regex_iterator` / `regex_token_iterator` were lowered as
        // one untyped primary for every `BidirIt`. Recognised by the
        // exact back-context `[class|typename, NameRef, =]` and a walk
        // back (depth-aware) to the head's own `<`, which must follow
        // the `template` keyword.
        // #2138 — the parameter may be UNNAMED (`[class|typename, =]`):
        // `template<class T, class = typename en_if<C<T>>::type>`, the
        // SFINAE idiom itself. The keyword stayed raw there, the head's
        // default slot was a TokenKw, and the whole template head never
        // folded — the function was registered as a plain non-template.
        const bool in_template_param_default = [&]() -> bool {
            if (i < 2) return false;
            if (!is_punct(peek(p, i, -1), PunctuatorId::Assign)) return false;
            const Node* nm = peek(p, i, -2);
            long ck_off = -3;
            if (is_kw(nm, KeywordId::Class) || is_kw(nm, KeywordId::Typename)) {
                ck_off = -2;  // unnamed
            } else if (!nm || nm->kind != NodeKind::NameRef || i < 3) {
                return false;
            }
            const Node* ck = peek(p, i, ck_off);
            if (!is_kw(ck, KeywordId::Class)
                && !is_kw(ck, KeywordId::Typename)) {
                return false;
            }
            int depth = 0;
            const std::size_t ck_idx = index_alive_offset(p, i, ck_off);
            if (ck_idx == static_cast<std::size_t>(-1)) return false;
            for (long k = static_cast<long>(ck_idx) - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Greater)) { ++depth; continue; }
                if (is_punct(prev, PunctuatorId::RightShift)) { depth += 2; continue; }
                if (is_punct(prev, PunctuatorId::Less)) {
                    if (depth > 0) { --depth; continue; }
                    long j = k - 1;
                    while (j >= 0 && !peek(p, static_cast<std::size_t>(j))) --j;
                    return j >= 0
                        && is_kw(peek(p, static_cast<std::size_t>(j)),
                                 KeywordId::Template);
                }
                if (is_punct(prev, PunctuatorId::Semicolon)
                    || is_punct(prev, PunctuatorId::LeftBrace)
                    || is_punct(prev, PunctuatorId::RightBrace)) {
                    return false;
                }
            }
            return false;
        }();
        // `return typename X<T>::e{};`, `1 + typename X<T>::I(2)`, `new
        // typename X<T>::e` ([expr.type.conv], [expr.new]): where an operand
        // stands, a typename-specifier makes a value. At the start of a
        // statement only `e{…}` and `e()` do, `typename X<T>::I (x);`
        // declares.
        const bool in_expression = [&] {
            if (t->kind != NodeKind::QualifiedName
                && !(t->kind == NodeKind::TemplateId && !t->children.empty() && t->children[0]
                     && t->children[0]->kind == NodeKind::QualifiedName)) return false;
            const Node* left = peek(p, i, -1);
            const Node* next = peek(p, i, 2);
            // `new (p) typename X<T>::e(1)`: the placement stands between.
            const bool placed = left && i > 1 && is_kw(peek(p, i, -2), KeywordId::New)
                && (left->kind == NodeKind::ParenGroup || left->kind == NodeKind::ParenExpr);
            if (is_kw(left, KeywordId::New) || placed)
                return !is_punct(next, PunctuatorId::ScopeResolution)
                    && !is_punct(next, PunctuatorId::Less);
            if (!next || (next->kind != NodeKind::ParenGroup && next->kind != NodeKind::ParenExpr
                          && next->kind != NodeKind::Block && next->kind != NodeKind::InitList))
                return false;
            if (keyword_takes_expression_operand(left)
                || is_punct(left, PunctuatorId::Assign)
                || is_punct(left, PunctuatorId::Question)
                || is_punct(left, PunctuatorId::LogicalNot)
                || is_punct(left, PunctuatorId::Tilde)) return true;
            // `(void)typename X<T>::I(2)`
            if (left && left->kind == NodeKind::ParenGroup && left->children.size() == 1
                && left->children[0] && is_type_kind(left->children[0]->kind)) return true;
            if (is_punct(left, PunctuatorId::Colon)) {
                if (p.kind == NodeKind::Block && is_punct(peek(p, i, 3), PunctuatorId::Semicolon)) return true;
                for (long back = -2;; --back) {   // `b ? 1 : typename …`
                    const Node* before = peek(p, i, back);
                    if (!before || is_punct(before, PunctuatorId::Semicolon)) return false;
                    if (is_punct(before, PunctuatorId::Question)) return true;
                }
            }
            if (left && left->kind == NodeKind::TokenPunct
                && !is_punct(left, PunctuatorId::Less) && !is_punct(left, PunctuatorId::Comma)
                && infix_precedence(left) > 0) return true;
            // `return k, typename T::t(1);`: no declarator starts with the
            // keyword; a parameter in a loose template head does.
            if (p.kind == NodeKind::Block && is_punct(left, PunctuatorId::Comma)
                && !angle::find_enclosing_angle(p, index_alive_offset(p, i, -1), angle::kBackFuncCallDeclarator).found)
                return true;
            // `M m{typename M::A(1)}`: braces without a `;` hold values.
            if (p.kind == NodeKind::Block && !left) {
                const Node* after = nullptr;
                for (long k = 3; (after = peek(p, i, k)); ++k)
                    if (is_punct(after, PunctuatorId::Semicolon) || is_stmt_kind(after->kind)) break;
                if (!after) return true;
            }
            const bool starts_statement = p.kind == NodeKind::Block
                && (!left || is_punct(left, PunctuatorId::Semicolon) || is_stmt_kind(left->kind));
            return starts_statement
                && (next->kind == NodeKind::Block || next->kind == NodeKind::InitList
                    || (next->kind == NodeKind::ParenGroup && next->children.empty()));
        }();
        // #2778 — after the `<` or a `,` of a lambda's template-parameter-
        // list the keyword is the type-parameter KEY (`[]<typename T =
        // long(char)>`), or names the type of a non-type parameter, which
        // the head's own parse reads with its keyword
        // (template_param_list_logic). A call argument holds that list as
        // loose tokens of a ParenGroup, where a `<` or `,` reads as an
        // argument slot.
        if (i > 0
            && (is_punct(peek(p, i, -1), PunctuatorId::Less)
                || is_punct(peek(p, i, -1), PunctuatorId::Comma))
            && in_lambda_template_head(p, i)) {
            return {};
        }
        if (p.kind != NodeKind::ParenGroup
            && p.kind != NodeKind::BracketGroup
            && !in_template_param_default
            && !in_expression
            && p.kind != NodeKind::ArgList
            && p.kind != NodeKind::TemplateArgList
            && !in_block_var_decl
            && !in_unfolded_targs
            && !in_block_targs
            && !after_template_head
            && !after_decl_specifiers
            && !in_using_target
            && !in_spec_head_targs
            && !in_named_targs
            && !in_template_decl_targs
            && !in_trailing_result_targs
            && !left_is_trailing_return_arrow(p, i)
            && !in_named_cast_type) {
            return {};
        }
        if (i > 0 && !in_block_var_decl && !in_expression) {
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
                || after_template_head
                || after_decl_specifiers
                || begins_declaring_slot(p, i)   // `if (int k = 2; typename T::type* p = q)`
                || left_is_trailing_return_arrow(p, i);
            if (!ok_prev) return {};
        }

        // Hand the type node through verbatim — replace the
        // 2-slot `[typename, T]` window with just T.
        const std::size_t kw_idx = index_alive_offset(p, i, 0);
        const std::size_t t_idx = index_alive_offset(p, i, 1);
        auto type_owned = std::move(p.children[t_idx]);
        for (Node* n = type_owned.get(); n; n = n->children.empty() ? nullptr : n->children[0].get()) {
            if (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId) {
                n->after_typename = true;
                break;
            }
        }
        return {t_idx - kw_idx + 1, std::move(type_owned)};
    }
};

}  // namespace

RulePtr make_typename_prefix_rule() {
    return std::make_unique<TypenamePrefixRule>();
}
