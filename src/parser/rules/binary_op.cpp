#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Is there a `...` between the `<` and its `>`? `tuple<Types&&...> f(…)`:
// no rule folds such a list yet, whichever way it is read.
bool holds_pack_expansion(const Node& p, std::size_t lt, std::size_t close) {
    for (std::size_t k = lt + 1; k < close; ++k) {
        if (is_punct(p.children[k].get(), PunctuatorId::Ellipsis)) return true;
    }
    return false;
}

// #2986 — does the `<` at raw index `lt` open the template-argument
// list of a DECLARATION, `X<1 && 2> x;`? Its head is a name that starts
// a statement, and its matching `>` is followed by a declarator name
// and a declaration terminator — the `Tmpl<args> name ;` silhouette
// `template-id-typed` reads as a declaration. That rule needs every
// argument folded to one node, and an argument with an operator looser
// than `<` (`&&`, `||`, `==`, `&`, `?:`) only folds once binary-op stops
// claiming `X < 1` and `2 > x` as comparisons. Without lookup the
// parser cannot tell a class template `X` from a variable `a`, so the
// silhouette is taken only where the comparison reading is impossible:
//  * at namespace and class scope, where no expression statement
//    exists, after any declaration terminator (`;` `,` `=` `{…}`, and
//    `(…)`: `F<E&(E)> g(rf);`, a variable or a function);
//  * in a block, only behind a decl-specifier keyword or before `=`:
//    `a < b && c > d = 5;` would assign to the prvalue of `&&`, which is
//    ill-formed, while `a < b && f(5) > d;`,
//    `a < b ? x : y > d, e;` and `a < b && c > D{};` (a functional cast)
//    are valid expression statements and stay comparisons. When `X`
//    names a template, scope_builder's `reread_call_as_declaration`
//    turns `X<1 && 2> x;` / `F<E&(E)> f(c), g;` back into declarations.
// Not in a ParenGroup: a `for` condition (`i < n && j > k;`) follows a
// `;` too. A nested list (`X<Y<1 && 2>> x;`) is not covered: its inner
// head starts nothing.
bool opens_declaration_template_list(const Node& p, std::size_t lt) {
    if (lt == static_cast<std::size_t>(-1)) return false;
    if (p.kind != NodeKind::Block && p.kind != NodeKind::Root
        && p.kind != NodeKind::NamespaceBody
        && p.kind != NodeKind::ClassBody) {
        return false;
    }
    if (!is_punct(peek(p, lt), PunctuatorId::Less)) return false;
    const std::size_t head_idx = index_alive_offset(p, lt, -1);
    if (head_idx == static_cast<std::size_t>(-1)) return false;
    const Node* head = p.children[head_idx].get();
    if (!head || (head->kind != NodeKind::NameRef
                  && head->kind != NodeKind::QualifiedName)
        || !type_starts_statement(p, head_idx)) {
        return false;
    }
    const angle::Match m =
        angle::match_forward(p, lt, angle::kFwdTemplateIdClose);
    if (!m.matched || m.split_close) return false;
    const std::size_t name_idx = index_alive_offset(p, m.close_idx, 1);
    if (name_idx == static_cast<std::size_t>(-1)) return false;
    const Node* name = p.children[name_idx].get();
    const Node* term = peek(p, name_idx, 1);
    if (!name || !term || (name->kind != NodeKind::NameRef
                           && (name->kind != NodeKind::QualifiedName
                               || p.kind == NodeKind::Block))) return false;
    const bool specified =
        is_declarator_specifier_kw(peek(p, head_idx, -1));
    if (p.kind == NodeKind::Block && !specified) {
        return is_punct(term, PunctuatorId::Assign);
    }
    return (is_punct(term, PunctuatorId::Semicolon)
            || is_punct(term, PunctuatorId::Assign)
            || is_punct(term, PunctuatorId::Comma)
            || term->kind == NodeKind::InitList
            || term->kind == NodeKind::Block
            || ((term->kind == NodeKind::ParenGroup
                 || term->kind == NodeKind::ParenExpr)
                && !holds_pack_expansion(p, lt, m.close_idx)));
}

// #2986 — is the NameRef at raw index `i` (followed by `=`) a declarator
// of a statement `Head < … > name = …` whose list
// `opens_declaration_template_list` claims — the name right after the
// list's closer, or one after a top-level comma past it? The walk back
// stops at the statement's start.
bool declares_in_raw_template_declaration(const Node& p, std::size_t i) {
    const std::size_t prev_idx = index_alive_offset(p, i, -1);
    if (prev_idx == static_cast<std::size_t>(-1)) return false;
    const Node* prev = p.children[prev_idx].get();
    const bool after_close = is_punct(prev, PunctuatorId::Greater);
    if (!after_close && !is_punct(prev, PunctuatorId::Comma)) return false;
    for (long off = 2; ; ++off) {
        const std::size_t idx = index_alive_offset(p, i, -off);
        if (idx == static_cast<std::size_t>(-1)) return false;
        const Node* c = p.children[idx].get();
        if (is_punct(c, PunctuatorId::Semicolon)
            || is_punct(c, PunctuatorId::LeftBrace)
            || is_punct(c, PunctuatorId::RightBrace)) {
            return false;
        }
        if ((c->kind == NodeKind::NameRef
             || c->kind == NodeKind::QualifiedName)
            && is_punct(peek(p, idx, 1), PunctuatorId::Less)
            && type_starts_statement(p, idx)) {
            const std::size_t lt = index_alive_offset(p, idx, 1);
            if (!opens_declaration_template_list(p, lt)) return false;
            const angle::Match m =
                angle::match_forward(p, lt, angle::kFwdTemplateIdClose);
            return after_close ? m.close_idx == prev_idx
                               : m.close_idx < prev_idx;
        }
        if (type_starts_statement(p, idx)) return false;
    }
}

// `Expr <op> Expr` → BinaryOp. Single generic rule for every binary
// punctuator; precedence is honoured by deferring when the next
// sibling is a binary op of strictly higher precedence.
class BinaryOpRule : public Rule {
public:
    std::string_view name() const override { return "binary-op"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return op_precedence(pid) > 0; }
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* l = peek(p, i);
        const Node* o = peek(p, i, 1);
        const Node* r = peek(p, i, 2);
        if (!l || !is_expr_kind(l->kind)) return {};
        if (!o || o->kind != NodeKind::TokenPunct) return {};
        const int my_prec = op_precedence(o->punct_id);
        if (my_prec == 0) return {};
        if (!r || !is_expr_kind(r->kind)) return {};
        if (follows_explicit_object_this(p, i)) return {};
        // `typename B<N - 1>::T* f(T& t);`: late-pointer-type and late-reference-type take it.
        if ((o->punct_id == PunctuatorId::Star || o->punct_id == PunctuatorId::Amp || o->punct_id == PunctuatorId::LogicalAnd)
            && late_template_id_starts_declaration(p, i, o->punct_id)) return {};
        if (o->punct_id == PunctuatorId::Assign && l->kind == NodeKind::NameRef && declared_with_late_template_id(p, i)) return {};
        // The declarations of the names settled it (angle_roles.h): an angle
        // of a list is no operator, and the right operand is a template-id.
        if (opens_list(o) || closes_list(o) || opens_list(peek(p, i, 3))) return {};
        // `t = s.g<1 | 2>(3)`: member-access waits for that template-id, and
        // binds tighter than any operator.
        if (is_punct(peek(p, i, 3), PunctuatorId::Dot)
            || is_punct(peek(p, i, 3), PunctuatorId::Arrow)) return {};
        // `B<N - 1>::v * a[1] * f(2)`: subscript-expr and func-call have waited for that list, and bind tighter, too.
        if (const Node* const group = peek(p, i, 3); r->kind == NodeKind::NameRef && names_with_template_id(l) && group
            && ((group->kind == NodeKind::BracketGroup && !group->children.empty())
                || group->kind == NodeKind::ParenGroup || group->kind == NodeKind::ParenExpr)) return {};
        // `B<N - 1>::v * f(2) * k`: nor is the `(2)` the left operand, before func-call has seen it.
        if (l->kind == NodeKind::ParenExpr && !is_assign_punct(o->punct_id) && i > 0)
            if (const Node* const callee = peek(p, i, -1); callee && callee->kind == NodeKind::NameRef
                && names_with_template_id(peek(p, i, -3))) return {};
        // `template<size_t N = sizeof(T)>`: a parameter and its default.
        // `B<1 | 2> a[2], *p = a;`: a declarator and its initializer.
        if (is_assign_punct(o->punct_id)
            && (closes_list(peek(p, i, 3)) || follows_comma_after_raw_list(p, i))) return {};
        // `B<c ? 7 : 8>::v != 7`, `f<c ? 1 : 2>(3) != 4`.
        if (operand_waits_for_list(p, i)) return {};
        // #2164 — the `>` that closes a still-unfolded template-head is
        // never a relational operator ([temp.param]/15: the first
        // non-nested `>` ends the template-parameter-list). A default
        // that needs the expression rules (`int N = sizeof(T)`) keeps
        // template-param-list from folding first, and `sizeof(T) > T`
        // (the return type of `T id(T t)`) was folded as a comparison:
        // the whole function template was lost.
        if (o->punct_id == PunctuatorId::Greater
            && angle::closes_template_head(p, index_alive_offset(p, i, 1))) {
            return {};
        }
        // #2986 — `X<1 && 2> x;`, `I<a != b ? 1 : 2> i;`: see
        // `opens_declaration_template_list`. Neither the `<` nor its
        // closing `>` is a comparison there; deferring both lets the
        // looser operator inside fold first (its `> x` neighbour is the
        // list closer, the W2 walk below), then template-id-typed takes
        // the list.
        if (o->punct_id == PunctuatorId::Less
            && opens_declaration_template_list(p, index_alive_offset(p, i, 1))) {
            return {};
        }
        if (o->punct_id == PunctuatorId::Greater) {
            const angle::Enclosing e = angle::find_enclosing_angle(
                p, i, angle::kBackBinaryOpPrecedence);
            if (e.found && opens_declaration_template_list(p, e.lt_idx)
                && angle::match_forward(p, e.lt_idx, angle::kFwdTemplateIdClose)
                           .close_idx == index_alive_offset(p, i, 1)) {
                return {};
            }
        }
        // ... and a `name =` after that closer, or after a later
        // top-level comma, is a declarator and its initializer.
        // `ternary-expr` runs after us, so in `I<a != b ? 1 : 2> i = {},
        // j = {};` the list is still raw when we reach `i = {}` and
        // `j = {}`; folding either lost the declaration.
        if (o->punct_id == PunctuatorId::Assign
            && l->kind == NodeKind::NameRef
            && declares_in_raw_template_declaration(p, i)) {
            return {};
        }
        // #896 — a stacked prefix-unary chain to our left is still
        // half-folded (`* UnaryOp(*,pp) = 9`). Every prefix unary
        // binds tighter than every binary operator, so the pending
        // `*` owns our left operand; defer until it folds. Without
        // this `**pp = 9` parsed as `*(*pp = 9)` — the store landed
        // on `p` instead of `*p`, silently for `+=` and as a null
        // deref for `=`. The CB-147 prev-punct guard below covers
        // the same shape for the arithmetic band only, and by
        // accident (a pending `*`/`-` scores as a tighter BINARY
        // operator), which is why the assignment and relational
        // tiers were the visible casualties. See
        // `left_is_pending_prefix_unary` for the no-deadlock
        // contract.
        if (left_is_pending_prefix_unary(p, i)) return {};
        // C-style cast binds tighter than every binary operator:
        // when our LEFT operand is immediately preceded by a pending
        // cast — a ParenGroup holding a single pure built-in type
        // spec that cast-builtin hasn't folded yet — defer so
        // `(T)x OP y` parses as `((T)x) OP y`, not `(T)(x OP y)`.
        //
        // The inner operand of a nested / compound cast (`(long)
        // (unsigned)a - 1`) folds first, leaving `ParenGroup{long},
        // CastExpr(unsigned,a), -, 1`; without this guard binary-op
        // claims `CastExpr - 1` before cast-builtin folds the outer
        // `(long)`, mis-scoping the cast over the whole subtraction.
        // That dropped the `(long)` Convert on the left operand and
        // left the subtraction running in the operand's (here
        // unsigned) type — corrupting e.g. chrono's `year_month`
        // difference. Restricted to pure-built-in type specs (no
        // NameRef), so a parenthesised value like `(a) - b` is
        // unaffected.
        if (i > 0) {
            const Node* prev_cast = peek(p, i, -1);
            if (prev_cast && prev_cast->kind == NodeKind::ParenGroup
                && prev_cast->children.size() == 1
                && prev_cast->children[0]
                && is_pure_builtin_type_spec(*prev_cast->children[0])) {
                return {};
            }
        }
        // `a OP Name<…>::member` — when our RIGHT operand is a Name
        // that heads a template-id whose closing `>` is followed by
        // `::` (an unambiguous template-id-then-scope shape), defer so
        // `template-id-typed` folds `Name<…>` BEFORE we combine
        // `a OP Name`. Otherwise a tighter-binding operator
        // (`a + Sum`) consumes the name and the `<…>` is mis-read as a
        // comparison — `(a + Sum) < (I-1) > ::v`. The `>::` look-ahead
        // is what makes this safe: a plain comparison `a + b < c` has
        // no matching `>`, and `a < b > c` doesn't have `::` after `>`.
        // Already-folded head followed directly by `::` — `a OP R::m`
        // where `R` is a NameRef / QualifiedName / TemplateId. Defer so
        // the qualified name (and any trailing call `R::f()`) forms
        // before we combine `a OP R`. Needed once the `<…>` of a
        // template-id head has folded: `1 + CountDown<I-1>::f()` becomes
        // `1 + TemplateId :: f()`, and without this `1 + TemplateId`
        // folds first, stranding the `::f()`.
        if ((r->kind == NodeKind::NameRef
             || r->kind == NodeKind::QualifiedName
             || r->kind == NodeKind::TemplateId)
            && is_punct(peek(p, i, 3), PunctuatorId::ScopeResolution)) {
            return {};
        }
        if ((r->kind == NodeKind::NameRef
             || r->kind == NodeKind::QualifiedName)
            && is_punct(peek(p, i, 3), PunctuatorId::Less)) {
            // Matcher F2 of #318 — a `>>` abandons the scan, since it
            // closes two levels and can't be our single `> ::`.
            const angle::Match m = angle::match_forward(
                p, index_alive_offset(p, i, 3),
                angle::kFwdBinaryOpScopeAhead);
            if (m.matched
                && is_punct(peek_next_alive(p, m.close_idx + 1),
                            PunctuatorId::ScopeResolution)) {
                return {};
            }
        }
        // `using Name = …` — defer to using-alias so RHS isn't
        // captured as a binary `=` chain when the RHS is an Expr-
        // kind that's actually a type-alias target (e.g.
        // SubscriptExpr from `T[N]`).
        if (o->punct_id == PunctuatorId::Assign
            && i >= 1
            && is_kw(peek(p, i, -1), KeywordId::Using)) {
            return {};
        }
        // #927 — `virtual void run(N& r) = 0;`. The `= 0` pure-specifier
        // gives us a legal expression reading of a mis-folded single
        // parameter paren, and we outrank `func-param-rescue`, which
        // exists to undo that mis-fold. Committing here loses the whole
        // declaration silently. Full rationale at the definition in
        // func_param_rescue.cpp.
        if (o->punct_id == PunctuatorId::Assign
            && pure_specifier_defers_to_param_rescue(p, i)) {
            return {};
        }
        // `void f(std::size_t = 0)`, `Json(std::nullptr_t = nullptr)`: the type and the default argument of
        // a parameter without a name. `param-list` takes them; it was asked before `std::size_t` was one node.
        if (o->punct_id == PunctuatorId::Assign && p.kind == NodeKind::ParenGroup && p.is_pack
            && (l->kind == NodeKind::QualifiedName || l->kind == NodeKind::TemplateId)
            && (!peek(p, i, -1) || is_punct(peek(p, i, -1), PunctuatorId::Comma))) return {};
        // `template <class T, enable_if_t<!is_same_v<T, int>, int> = 0, class U>`: `template-param-list` takes the type
        // and the default argument of a parameter without a name; it was asked before `enable_if_t<…>` was one node.
        if (o->punct_id == PunctuatorId::Assign
            && ((l->kind == NodeKind::NameRef && p.kind != NodeKind::Block)   // the enumerators of a long list
                || l->kind == NodeKind::QualifiedName || l->kind == NodeKind::TemplateId)
            && angle::starts_template_parameter(p, i)) return {};
        // `virtual int f(int a) noexcept(c) = 0;`: `noexcept(c)` is a
        // prvalue of type bool, nothing assigns to it.
        if (o->punct_id == PunctuatorId::Assign && l->kind == NodeKind::NoexceptExpr) return {};
        // `int f(int a) override = 0;`: no expression stands among the
        // members of a class.
        if (o->punct_id == PunctuatorId::Assign && p.kind == NodeKind::ClassBody
            && l->kind == NodeKind::NameRef && (l->text == "override" || l->text == "final")) return {};
        // #3094 — `int i = x ? y : z, j = 1;`: a `Name =` right after
        // the comma of a declaration is the NEXT declarator and its
        // initializer ([dcl.decl.general]/1), never an assignment.
        // multi-decl outranks us and splits it off once the leading
        // initializer is one node — but `ternary-expr` runs after us,
        // so a conditional initializer was still raw when we reached
        // `j = 1`, and folding it here left multi-decl a BinaryOp
        // where it needs a declarator: the whole declaration was lost.
        // Same question `func-call` / `subscript-expr` ask of a
        // post-comma `b(…)` / `(*q)[3]`.
        // #3129 — the declarator may carry ptr-operators or array
        // dimensions that `unary-prefix` / `subscript-expr` (both ahead
        // of us) already folded as an expression silhouette:
        // `int a = x ? 1 : 2, *pa = &a;` reaches us as
        // `UnaryOp(*, pa) = …`. multi-decl rebuilds exactly those
        // silhouettes (`is_folded_declarator`), so they defer too.
        if (o->punct_id == PunctuatorId::Assign
            && is_folded_declarator(l)
            && comma_continues_declaration(p, i)) {
            return {};
        }
        // #2555 — and the FIRST declarator of such a list: `Type Name =
        // init ,` is a declaration whatever comes after the comma. When a
        // later declarator needs more than one firing (`int *p = &a, **q
        // = &p;`), multi-decl declined while `**q` was still raw, and the
        // assignment folded here took the declaration's `=` away.
        if (o->punct_id == PunctuatorId::Assign
            && l->kind == NodeKind::NameRef
            && is_punct(peek(p, i, 3), PunctuatorId::Comma)
            && is_declaration_container(p)) {
            const std::size_t ti = index_alive_offset(p, i, -1);
            if (ti != static_cast<std::size_t>(-1)
                && is_type_kind(p.children[ti]->kind)
                && type_starts_statement(p, ti)) {
                return {};
            }
        }

        // `int g(U && u) & noexcept(c) { … }`: a parameter list read as an
        // expression, right after the name it belongs to. (The parentheses
        // of a call, `f(x) & noexcept(c)`, are no operand of ours either.)
        if ((o->punct_id == PunctuatorId::Amp || o->punct_id == PunctuatorId::LogicalAnd)
            && r->kind == NodeKind::NoexceptExpr && l->kind == NodeKind::ParenExpr && i > 0) {
            const Node* const name = peek(p, i, -1);
            if (name && (name->kind == NodeKind::NameRef || name->kind == NodeKind::QualifiedName
                         || name->kind == NodeKind::OperatorName || name->kind == NodeKind::TemplateId)) return {};
        }

        // CB-147 — left-associativity guard for arithmetic /
        // shift / bitwise / logical same-precedence chains
        // (`a + b - c + d`). The dispatcher visits every Expr
        // position in one pass, so a same-precedence op further
        // right would otherwise fold first and produce a
        // right-leaning tree (`(a+b) - (c+d)`). Defer when our
        // PREVIOUS sibling is a TokenPunct of the same-or-higher
        // precedence — the fold at that earlier position should
        // commit first.
        //
        // Restricted to genuinely arithmetic-band ops where the
        // prev-punct context is unambiguous. Excludes `<` / `>` /
        // `<=` / `>=` (template-id parsing has its own deferral
        // chain — adding a prev-punct guard here interferes with
        // it) and assignment-tier (right-associative — different
        // fold direction).
        const bool arith_band =
               o->punct_id == PunctuatorId::Plus
            || o->punct_id == PunctuatorId::Minus
            || o->punct_id == PunctuatorId::Star
            || o->punct_id == PunctuatorId::Slash
            || o->punct_id == PunctuatorId::Percent
            || o->punct_id == PunctuatorId::LeftShift
            || o->punct_id == PunctuatorId::RightShift
            || o->punct_id == PunctuatorId::Amp
            || o->punct_id == PunctuatorId::Pipe
            || o->punct_id == PunctuatorId::Caret
            || o->punct_id == PunctuatorId::LogicalAnd
            || o->punct_id == PunctuatorId::LogicalOr
            || o->punct_id == PunctuatorId::Equal
            || o->punct_id == PunctuatorId::NotEqual;
        // `<<` closes no template argument list: whatever binds no tighter waits for it, a
        // relational operator too (`Log{1} << a < b`, `Log{1} << a == b` with the braces of the
        // left operand not folded yet).
        if (i > 0 && my_prec <= op_precedence(PunctuatorId::LeftShift)
            && is_punct(peek(p, i, -1), PunctuatorId::LeftShift)) return {};
        if (arith_band && i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && prev->kind == NodeKind::TokenPunct) {
                const int prev_prec = op_precedence(prev->punct_id);
                // Don't treat `<` / `>` / `<=` / `>=` / `<<` / `>>`
                // as left-chain anchors — they might be template-arg
                // delimiters or shift operators in unfolded context.
                // Restrict the prev-punct guard to genuinely
                // binary-arithmetic / bitwise / logical punctuators
                // whose role is unambiguous in any position.
                const bool prev_unambig =
                       prev->punct_id == PunctuatorId::Plus
                    || prev->punct_id == PunctuatorId::Minus
                    || prev->punct_id == PunctuatorId::Star
                    || prev->punct_id == PunctuatorId::Slash
                    || prev->punct_id == PunctuatorId::Percent
                    || prev->punct_id == PunctuatorId::Amp
                    || prev->punct_id == PunctuatorId::Pipe
                    || prev->punct_id == PunctuatorId::Caret
                    || prev->punct_id == PunctuatorId::LogicalAnd
                    || prev->punct_id == PunctuatorId::LogicalOr
                    || prev->punct_id == PunctuatorId::Equal
                    || prev->punct_id == PunctuatorId::NotEqual;
                if (prev_unambig && prev_prec > 0
                    && prev_prec >= my_prec) {
                    return {};
                }
            }
        }
        const Node* next = peek(p, i, 3);
        // `?` ternary: defer when the current op is assignment-class
        // (precedence ≤ ternary's). `a = b ? c : d` must parse as
        // `a = (b ? c : d)`; without this defer, binary-op fires
        // `a = b` first (since op_precedence(?) returns 0 here and
        // the higher-prec defer below misses it), leaving the
        // surrounding `? c : d` orphaned and the enclosing VarDecl
        // never forms. CB-28: blocks every `T x = cond ? a : b;`
        // declarator-init shape — canonical `<numeric>::gcd` body
        // (`R a = m < 0 ? R(-m) : R(m);`) hits this.
        if (is_punct(next, PunctuatorId::Question)
            && my_prec <= 10) {  // assignment / compound-assign tier
            return {};
        }
        // #229 — right-associativity guard for the assignment tier.
        // The higher-precedence defer below only fires on a *strictly*
        // tighter follower, so a same-tier `=` further right would
        // otherwise lose the race and produce a left-leaning
        // `(a = b) = c`. C++ assignment is right-associative
        // (`a = (b = c)`), and the shape matters: the left-leaning tree
        // makes the outer LHS an rvalue Assign, which the interpreter
        // rejects outright ("lvalue kind not yet supported: Assign").
        // Defer so the RIGHTMOST assignment folds first. Mirrors the
        // arith-band guard above, but looks forward instead of back.
        if (is_assign_punct(o->punct_id) && next
            && next->kind == NodeKind::TokenPunct
            && is_assign_punct(next->punct_id)) {
            return {};
        }
        if (infix_precedence(next) > my_prec) {
            // `>` after the right operand is normally a comparison
            // that should pull us into a higher-precedence chain;
            // but inside an unfolded template-arg list (`Tmpl <
            // EXPR1 || EXPR2 >`) it's actually the list closer.
            // When we detect that context (an unmatched `<` to the
            // left, fronted by a NameRef / QualifiedName, with no
            // statement-terminator in between), drop the
            // higher-precedence defer: folding the lower-prec
            // operator here lets template-id-typed fire on the
            // outer `<args>` next pass.
            // `X<B<1 | 2>>`: a `>>` that closes two lists (#3242).
            if (next->punct_id != PunctuatorId::Greater
                && !(next->punct_id == PunctuatorId::RightShift
                     && angle::proven_argument_list(
                            p, angle::find_enclosing_angle(
                                   p, i, angle::kBackTypenameArgument).lt_idx))) {
                return {};
            }
            // Walk W2 of #318 — any unmatched `<` to our left fronted
            // by a NameRef / QualifiedName. Stops at `;` / `{` only,
            // and does not count `>>`.
            angle::Enclosing e = angle::find_enclosing_angle(
                p, i, angle::kBackBinaryOpPrecedence);
            // #3215 — not across an init-declarator's `=`: in
            // `int k = x < y, l = x > y, m = x < y && y > x;` the `<`
            // the walk finds is `k`'s comparison, still raw while `m`'s
            // initializer folds. A template-argument list holds no
            // top-level `=` (an argument is a constant-expression; a
            // template-head parameter's default sits LEFT of the `<` it
            // contains), so that `<` opens no list our `>` could close,
            // and the `>` is a comparison binding tighter than us.
            if (e.found) {
                for (std::size_t k = e.lt_idx + 1; k < i; ++k) {
                    if (is_punct(p.children[k].get(), PunctuatorId::Assign)) {
                        e.found = false;
                        break;
                    }
                }
            }
            // #2874 — or the `>` closes a still-unfolded TEMPLATE-HEAD
            // (`template<class S, bool = A<S>::value && true>`): the
            // #2164 rule above never folds it as a comparison, so a
            // defer here waited for a fold that cannot happen and the
            // whole template declaration stayed raw tokens — a
            // lower-precedence default (`&&`, `||`, `==`, `&`, …)
            // lost the template it belongs to. Never for the
            // assignment tier: in a template-head `N = E` is the
            // parameter and its default, which template-param-list
            // folds — not an assignment expression.
            if (!(e.found
                  && angle::head_matches(e.head,
                                         angle::kHeadNameOrQualified))
                && (is_assign_punct(o->punct_id)
                    || !angle::closes_template_head(
                           p, index_alive_offset(p, i, 3)))) {
                return {};
            }
        }
        // `2 * vt<3 | 4>`: the right operand is a template-id (#3242).
        if ((r->kind == NodeKind::NameRef || r->kind == NodeKind::QualifiedName)
            && is_punct(next, PunctuatorId::Less)
            && angle::proven_argument_list(p, index_alive_offset(p, i, 3))) {
            return {};
        }
        // `Name < OtherName (...)` — the right operand looks like
        // the start of an intrinsic / function call inside a
        // template-arg list. Defer to let `arg-list` / `func-call`
        // ripen the `OtherName(...)` shape into a CallExpr, then
        // `template-id-typed` will fold the surrounding `<…>` into
        // a TemplateId on the next pass. Without this guard the
        // raw `<` got swallowed as less-than for shapes like
        // `bool_constant<__is_trivially_constructible(T, const T&)>`
        // inside a base-spec.
        if (o->punct_id == PunctuatorId::Less
            && r->kind == NodeKind::NameRef) {
            const Node* after_r = peek(p, i, 3);
            if (after_r
                && (after_r->kind == NodeKind::ParenGroup
                     || after_r->kind == NodeKind::ParenExpr
                     || is_punct(after_r, PunctuatorId::LeftParen))) {
                return {};
            }
        }
        // `Name < ... , ... >` — the trailing comma at depth 0
        // proves this `<` opens a template-arg list, not a
        // comparison (no binary form admits a top-level comma).
        // Defer so the inner ops (`R1::num + R2::num`) ripen into
        // BinaryOp nodes before `template-id-typed` folds the
        // surrounding `<…>`. CB-44 — without this, the canonical
        // `<ratio>::ratio_add` shape
        // `ratio<R1::num * R2::den + ..., R1::den * R2::den>`
        // had `<` eaten as a comparison and the `using` lost its
        // alias body.
        if (o->punct_id == PunctuatorId::Less
            && (l->kind == NodeKind::NameRef
                 || l->kind == NodeKind::QualifiedName)) {
            // Matcher F3 of #318 — unlike template-id-typed's own
            // close search this one has no `>>`-split awareness: a
            // `>>` counts as a clean close.
            const angle::Match m = angle::match_forward(
                p, index_alive_offset(p, i, 1),
                angle::kFwdBinaryOpArgList);
            const bool closed = m.matched;
            const bool saw_comma = m.saw_top_comma;
            const std::size_t close_idx = m.close_idx;
            // …except inside a call-argument list, where that comma is
            // the argument separator and the `<` really is a
            // less-than. template-id-typed declines there for the same
            // reason (#228), so deferring here would leave the whole
            // call unfolded. The two sites must agree — see signal C2
            // in angle_disambig.h.
            if (closed && saw_comma
                && !angle::comma_is_call_separator(p, close_idx)) {
                return {};
            }
            // #3242 — an argument with an operator that binds looser than
            // `<` (`B<1 | 2>`, `B<a == b>`): the list is proven by what
            // follows it, so its operators fold first.
            if (angle::proven_argument_list(p, index_alive_offset(p, i, 1))) {
                return {};
            }
            // Single-arg template call disambiguator: when the `<…>`
            // chain closes cleanly and is immediately followed by
            // `(` / ParenGroup / ParenExpr, this is `T<X>(arg)` /
            // `Cls::tmpl<X>(arg)` — a template-call, not a comparison
            // chain. Defer so `template-id-typed` + `func-call` claim
            // the shape. The "no comma" guard above ensures we don't
            // weaken the CB-44 multi-arg defer; this branch handles
            // the single-arg shape. Required for
            // `std::chrono::duration_cast<std::chrono::milliseconds>(d)`,
            // any explicit-template-arg function call with one type
            // arg followed by a single `(arg)` invocation.
            // CB-48 follow-on.
            //
            // A bare `a < b > (c)` parse (comparison chain with parens
            // around `c`) is permitted by the grammar but semantically
            // ill-formed in any cpplet test (`a < b` would be bool;
            // `bool > (int)` doesn't typecheck). The aggressive defer
            // is safe in practice and unblocks the common
            // function-template-call shape.
            if (closed && !saw_comma && close_idx > 0) {
                const Node* after = peek(p, close_idx + 1);
                if (after
                    && (is_punct(after, PunctuatorId::LeftParen)
                         || after->kind == NodeKind::ParenGroup
                         || after->kind == NodeKind::ParenExpr)) {
                    return {};
                }
                // #748 — `Name < … > ::` is a template-id followed by a
                // nested-name-specifier, the SFINAE spelling
                // `typename enable_if<sizeof(T) == 1>::type`. Same
                // shape, same reason as the `(` case above, and the
                // same site pairing as the `>::` look-ahead higher up
                // (matcher F2): `template-id-typed`'s own trailing
                // signal already COMMITS on a `::` after the closing
                // `>`, but it can only see the argument once the
                // argument has folded — and its arg loop rejects a raw
                // `TokenPunct`, so `< sizeof(T) == 1 >` stays three
                // siblings. Whoever gets the `<` first wins for good;
                // without this defer binary-op took it as a comparison
                // and the enclosing parameter (and with it the whole
                // function template) never folded.
                //
                // The comparison reading `a < b > ::c` — `(a < b)`
                // compared against a global-scope `::c` — is grammatical
                // but never typechecks (a `bool` against a name), the
                // same "aggressive defer is safe in practice" trade the
                // `(` branch above already makes.
                if (is_punct(after, PunctuatorId::ScopeResolution)) {
                    return {};
                }
            }
        }
        // Template-call closer: `>` with ParenExpr / ParenGroup as
        // RHS AND a matching `<` earlier in the chain that's preceded
        // by a NameRef/QualifiedName — defer so the surrounding
        // `<…>` chain folds into a TemplateId first, then `func-
        // call` claims the trailing `(arg)`. Required for
        // `std::chrono::duration_cast<T>(d)` and any explicit-
        // template-arg function call. CB-48 follow-on.
        if (o->punct_id == PunctuatorId::Greater
            && (r->kind == NodeKind::ParenExpr
                 || r->kind == NodeKind::ParenGroup)) {
            // Walk W3 of #318 — back from this `>` for its matching
            // `<`, then require a template-name head. Uses
            // Step::PrevAlive, which is bug-compatible with the
            // hand-rolled loop this replaced: the counter is a raw
            // index but each read is alive-relative, so a tombstone
            // makes a node show up twice. Documented, not fixed here.
            const angle::Enclosing e = angle::find_enclosing_angle(
                p, i, angle::kBackBinaryOpCloser);
            if (e.found
                && angle::head_matches(
                       e.head, angle::kHeadNameQualifiedOrTemplateId)) {
                return {};
            }
        }
        // `lhs OP rhs {…}` / `lhs OP rhs (…)` — the right operand is
        // a type-shape / NameRef followed by an unfolded brace-init
        // (`Block` / `{`) or a not-yet-folded ParenGroup (`(` / a
        // `ParenGroup` waiting for `func-call` to land). Defer so
        // those compound shapes (brace-init prvalue, call expr) form
        // first; otherwise binary-op steals rhs as a bare NameRef
        // and the trailing chunk strands. Required for
        //   `auto x = Month{3} + 5;`
        //   `auto p = add(flip(Pair{1, 2}), 100);`
        // style — without this `x = Month` / `p = add` fold first
        // and the `{...}` / `(...)` chunk is dropped on the floor.
        if (is_type_kind(r->kind)) {
            const Node* after_r = peek(p, i, 3);
            if (after_r
                && (after_r->kind == NodeKind::Block
                     || is_punct(after_r, PunctuatorId::LeftBrace)
                     || after_r->kind == NodeKind::ParenGroup
                     || is_punct(after_r, PunctuatorId::LeftParen))) {
                return {};
            }
            // ClassBody init-context (`= rhs (...)`): paren-expr
            // already lifted `(arg)` to ParenExpr, but `func-call`
            // hasn't been allowed to fire here in earlier passes —
            // defer so the ClassBody-init exception path in
            // func-call gets a chance to fold the call before this
            // binary-op steals the bare NameRef.
            if (p.kind == NodeKind::ClassBody
                && after_r
                && after_r->kind == NodeKind::ParenExpr) {
                return {};
            }
        }
        // Partial-spec head context: `struct/class/union Name<...>` —
        // the `<` opens a template-arg list for the spec's pattern,
        // not a comparison. Defer so `array-type` / `template-id-
        // typed` can fold the head. Without this defer, when other
        // top-level decls before the partial spec carry named
        // parameters (the parser-state interaction is subtle), the
        // binary-op rule eagerly folds `Name < T` into BinaryOp and
        // strands the trailing `[]>` tokens. CB-130.
        if (o->punct_id == PunctuatorId::Less
            && l->kind == NodeKind::NameRef
            && i >= 1) {
            const Node* prev = peek(p, i, -1);
            if (prev && prev->kind == NodeKind::TokenKw
                && (prev->keyword_id == KeywordId::Struct
                     || prev->keyword_id == KeywordId::Class
                     || prev->keyword_id == KeywordId::Union)) {
                return {};
            }
        }
        // Base-spec context: `class/struct X : [virtual|access]* Tmpl
        // < ...`. The `:` introducer (possibly followed by `virtual`,
        // `public` / `private` / `protected`) belongs to a base-
        // specifier — it isn't a comparison chain anchor. Defer so
        // `template-id-typed` (or further iteration of its arg-walk)
        // can fold the surrounding `<…>` into a TemplateId once the
        // inner args ripen. Walk back past optional access / virtual
        // keywords to find a leading `:` and behind it the
        // `class/struct/union` head — including the deeply-nested
        // case `class X : public base<X<T>>` where the outer `<`
        // would otherwise be greedily consumed as less-than against
        // the inner `<`.
        if (o->punct_id == PunctuatorId::Less && i >= 2) {
            long lookback = 1;
            // Skip access / virtual keywords directly before `l`.
            while (true) {
                const Node* prev = peek(p, i, -lookback);
                if (!prev || prev->kind != NodeKind::TokenKw) break;
                if (prev->keyword_id != KeywordId::Public
                    && prev->keyword_id != KeywordId::Private
                    && prev->keyword_id != KeywordId::Protected
                    && prev->keyword_id != KeywordId::Virtual) {
                    break;
                }
                ++lookback;
            }
            const Node* maybe_colon = peek(p, i, -lookback);
            if (is_punct(maybe_colon, PunctuatorId::Colon)) {
                ++lookback;
                const Node* before_colon = peek(p, i, -lookback);
                if (before_colon && before_colon->kind == NodeKind::NameRef
                    && before_colon->text == "final") {
                    ++lookback;
                    before_colon = peek(p, i, -lookback);
                }
                const Node* head_name = before_colon;
                const Node* head_kw = peek(p, i, -(lookback + 1));
                if (head_name
                    && (head_name->kind == NodeKind::NameRef
                         || head_name->kind == NodeKind::TemplateId)
                    && head_kw && head_kw->kind == NodeKind::TokenKw
                    && (head_kw->keyword_id == KeywordId::Class
                         || head_kw->keyword_id == KeywordId::Struct
                         || head_kw->keyword_id == KeywordId::Union)) {
                    return {};
                }
            }
        }

        auto rep = fresh(NodeKind::BinaryOp, *l, *r);
        rep->punct_id = spelled_punct(o->punct_id);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_binary_op_rule() { return std::make_unique<BinaryOpRule>(); }
