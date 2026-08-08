#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// A parenthesised spec built only from BuiltinType / QualifiedType /
// PointerType / ArrayType — no NameRef anywhere, so it is
// unambiguously a *type* and the `(spec) expr` form is a C-style
// cast rather than a parenthesised value. Mirrors the canonical copy
// in cast_builtin.cpp (kept local to avoid pulling the predicate into
// the shared rule_helpers header).
bool is_pure_builtin_type_spec(const Node& n) {
    if (n.kind == NodeKind::BuiltinType) return true;
    if (n.kind == NodeKind::QualifiedType
        || n.kind == NodeKind::PointerType
        || n.kind == NodeKind::ArrayType) {
        for (const auto& c : n.children) {
            if (!c) continue;
            if (c->kind == NodeKind::IntegerLit) continue;  // array size
            if (!is_pure_builtin_type_spec(*c)) return false;
        }
        return true;
    }
    return false;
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
            int depth = 0;
            for (std::size_t k = index_alive_offset(p, i, 3);
                 k < p.children.size(); ++k) {
                const Node* x = peek(p, k);
                if (!x) continue;
                if (is_punct(x, PunctuatorId::Less)) {
                    ++depth;
                } else if (is_punct(x, PunctuatorId::Greater)) {
                    if (--depth == 0) {
                        const Node* after = nullptr;
                        for (std::size_t m = k + 1;
                             m < p.children.size(); ++m) {
                            if ((after = peek(p, m))) break;
                        }
                        if (is_punct(after, PunctuatorId::ScopeResolution)) {
                            return {};
                        }
                        break;
                    }
                } else if (is_punct(x, PunctuatorId::RightShift)) {
                    // `>>` closes two levels — not our single `> ::`.
                    depth -= 2;
                    if (depth <= 0) break;
                } else if (is_punct(x, PunctuatorId::Semicolon)
                           || is_punct(x, PunctuatorId::LeftBrace)
                           || is_punct(x, PunctuatorId::RightBrace)) {
                    break;
                }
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
        if (next && next->kind == NodeKind::TokenPunct
            && op_precedence(next->punct_id) > my_prec) {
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
            if (next->punct_id != PunctuatorId::Greater) {
                return {};
            }
            bool template_context = false;
            int lt_depth = 0;
            for (long k = static_cast<long>(i) - 1; k >= 0; --k) {
                const Node* prev = peek(p, static_cast<std::size_t>(k));
                if (!prev) continue;
                if (is_punct(prev, PunctuatorId::Semicolon)
                    || is_punct(prev, PunctuatorId::LeftBrace)) {
                    break;
                }
                if (is_punct(prev, PunctuatorId::Greater)) {
                    ++lt_depth;
                    continue;
                }
                if (is_punct(prev, PunctuatorId::Less)) {
                    if (lt_depth > 0) { --lt_depth; continue; }
                    long pk = k - 1;
                    while (pk >= 0
                            && !peek(p, static_cast<std::size_t>(pk))) {
                        --pk;
                    }
                    if (pk >= 0) {
                        const Node* before_lt =
                            peek(p, static_cast<std::size_t>(pk));
                        if (before_lt
                            && (before_lt->kind == NodeKind::NameRef
                                 || before_lt->kind == NodeKind::QualifiedName)) {
                            template_context = true;
                        }
                    }
                    break;
                }
            }
            if (!template_context) {
                return {};
            }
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
            int depth = 1;
            bool saw_comma = false;
            bool closed = false;
            std::size_t close_idx = 0;
            for (std::size_t k = index_alive_offset(p, i, 2);
                 k < p.children.size(); ++k) {
                const Node* x = peek(p, k);
                if (!x) continue;
                if (is_punct(x, PunctuatorId::Less)) {
                    ++depth;
                } else if (is_punct(x, PunctuatorId::Greater)) {
                    if (--depth == 0) {
                        closed = true; close_idx = k; break;
                    }
                } else if (is_punct(x, PunctuatorId::RightShift)) {
                    depth -= 2;
                    if (depth <= 0) {
                        closed = true; close_idx = k; break;
                    }
                } else if (is_punct(x, PunctuatorId::Comma)
                            && depth == 1) {
                    saw_comma = true;
                } else if (is_punct(x, PunctuatorId::Semicolon)
                            || is_punct(x, PunctuatorId::LeftBrace)
                            || is_punct(x, PunctuatorId::RightBrace)) {
                    break;
                }
            }
            if (closed && saw_comma) return {};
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
            // Walk back from this `>` looking for a matching `<` at
            // depth 0. Bail on `;`/`{`/`}` (statement boundaries).
            int depth = 1;
            for (std::size_t k = i; k > 0; --k) {
                const Node* x = peek(p, k, -1);
                if (!x) continue;
                if (is_punct(x, PunctuatorId::Greater)) {
                    ++depth;
                } else if (is_punct(x, PunctuatorId::Less)) {
                    if (--depth == 0) {
                        // Found the matching `<`. The slot two
                        // positions before that `<` should be a
                        // NameRef / QualifiedName / TemplateId for
                        // this to be a template-call shape.
                        if (k >= 2) {
                            const Node* head = peek(p, k - 1, -1);
                            if (head
                                && (head->kind == NodeKind::NameRef
                                     || head->kind == NodeKind::QualifiedName
                                     || head->kind == NodeKind::TemplateId)) {
                                return {};
                            }
                        }
                        break;
                    }
                } else if (is_punct(x, PunctuatorId::RightShift)) {
                    depth += 2;
                } else if (is_punct(x, PunctuatorId::Semicolon)
                            || is_punct(x, PunctuatorId::LeftBrace)
                            || is_punct(x, PunctuatorId::RightBrace)) {
                    break;
                }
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
        rep->punct_id = o->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_binary_op_rule() { return std::make_unique<BinaryOpRule>(); }
