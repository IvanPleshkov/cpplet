#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// `[NameRef|QualifiedName, <, args, >]` → TemplateId. The
// unambiguous half of the `<` ambiguity: we fire when the surrounding
// shape leaves no room for a comparison-chain interpretation.
//
// Specifically, at least one of the following must hold:
//   - An argument is unambiguously a type (BuiltinType, PointerType,
//     ReferenceType, QualifiedType, nested TemplateId).
//   - Multiple args (commas) — `T<A, B>` can't be a comparison chain
//     because `(T < A) , B` isn't a binary expr.
//   - Trailing context indicates type-position: the next sibling is
//     a NameRef (declarator), `::`, `;`, `=`, `,`, `)`, or `*`/`&`
//     (pointer / reference to template-id).
//
// When only a single NameRef-as-arg appears AND the trailing context
// could be either a call or a comparison-chain, this rule defers;
// `template-id-ambig` (step 6) will produce an Ambiguous instead.
class TemplateIdTypedRule : public Rule {
public:
    std::string_view name() const override { return "template-id-typed"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef
            || k == NodeKind::QualifiedName
            // C++26 reflection: `template [: r :] <args>` — splicer
            // standing in for the template name. `fold_splicer`
            // rewrites the inner SpliceExpr to a NameRef-of-template
            // later, leaving the TemplateId's head looking normal.
            || k == NodeKind::SpliceExpr;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Less; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* nm = peek(p, i);
        const Node* lt = peek(p, i, 1);
        if (!nm) return {};
        if (nm->kind != NodeKind::NameRef
            && nm->kind != NodeKind::QualifiedName
            && nm->kind != NodeKind::SpliceExpr) return {};
        if (!is_punct(lt, PunctuatorId::Less)) return {};

        // Find the matching close. We treat `>>` as TWO `>` tokens
        // — common in nested template-ids like `vector<vector<int>>`.
        // If a `>>` appears at depth 1, we close at the first `>` and
        // leave the second behind via RuleResult::trailing for the
        // outer template-id to consume on the next pass.
        //
        // Walk alive-aware: prior firings (e.g. `int *` → PointerType)
        // leave tombstones in between which raw indexing would treat as
        // an early end. `j` starts one past the opening `<`'s real
        // position — using `i + 2` directly would re-visit the
        // opener when there are tombstones between `i` and `lt`,
        // double-counting the depth.
        const std::size_t lt_pos = index_alive_offset(p, i, 1);
        if (lt_pos == static_cast<std::size_t>(-1)) return {};
        std::size_t j = lt_pos + 1;
        int depth = 1;
        bool split_close = false;
        while (j < p.children.size()) {
            const Node* x = peek(p, j);
            if (!x) { ++j; continue; }  // skip tombstones from prior firings
            if (is_punct(x, PunctuatorId::Less)) {
                ++depth;
            } else if (is_punct(x, PunctuatorId::Greater)) {
                if (--depth == 0) break;
            } else if (is_punct(x, PunctuatorId::RightShift)) {
                // `>>` = two `>`s.
                depth -= 2;
                if (depth <= 0) {
                    split_close = (depth < 0);
                    depth = 0;
                    break;
                }
            }
            ++j;
        }
        if (j >= p.children.size() || depth != 0) return {};
        const std::size_t gt_idx = j;

        // Collect comma-separated args between `<` and `>`. Same
        // tombstone caveat as the close-search above — start from
        // `lt_pos + 1` so the opening `<` itself isn't mistaken for
        // an arg position.
        std::vector<std::size_t> args;
        bool has_unambig_type = false;
        bool expect_arg = true;
        for (std::size_t k = lt_pos + 1; k < gt_idx; ++k) {
            const Node* x = peek(p, k);
            if (!x) continue;  // skip tombstones from prior firings
            if (is_punct(x, PunctuatorId::Comma)) {
                if (expect_arg) return {};
                expect_arg = true;
                continue;
            }
            if (!expect_arg) return {};
            if (!is_type_kind(x->kind) && !is_expr_kind(x->kind)) return {};
            expect_arg = false;
            args.push_back(k);
            if (x->kind == NodeKind::BuiltinType
                || x->kind == NodeKind::PointerType
                || x->kind == NodeKind::ReferenceType
                || x->kind == NodeKind::QualifiedType
                || x->kind == NodeKind::TemplateId
                // A `Name ...` arg can only mean pack expansion in a
                // template-arg list — there's no comparison reading
                // that produces a PackExpansion.
                || x->kind == NodeKind::PackExpansion
                // CB-187 — a FunctionType arg (`F<int(int)>`) is
                // unambiguously a type-arg: no comparison reading
                // produces a FunctionType subtree (`a < b > (c)`
                // only ever folds as a CallExpr or BinaryOp, never
                // as `FunctionType(b)`). Without this, by the time
                // `template-id-typed` ran, the surrounding `*p =
                // nullptr` shape had already been claimed by the
                // unary-`*` and binary-`=` rules, eating the
                // trailing `*` that the unambig-trailing branch
                // below would have keyed on.
                || x->kind == NodeKind::FunctionType
                // Array-type arg (`F<int[3]>`) follows the same
                // logic — there's no expression-level reading
                // that produces an ArrayType subtree.
                || x->kind == NodeKind::ArrayType
                // QualifiedName carries enough structure
                // (`A::B`) that an expression reading is
                // structurally impossible — a comparison wouldn't
                // produce a QualifiedName.
                || x->kind == NodeKind::QualifiedName
                // CB-189(b) — `decltype(expr)` in template-arg
                // position is unambiguously a type. No expression
                // reading produces a DecltypeExpr subtree.
                // Needed for `__thread_entry<decltype(closure)>`
                // inside a templated ctor.
                || x->kind == NodeKind::DecltypeExpr) {
                has_unambig_type = true;
            }
        }
        // Dangling comma (`Foo<int,>` or `Foo<,>`) — reject.
        if (expect_arg && !args.empty()) return {};
        // Empty-args (`Foo<>`) is legal only against a variadic
        // primary template, and it is unambiguous *on its own*: `a < > b`
        // has no comparison reading, because `<` and `>` are both binary
        // operators and there is no operand between them for the inner
        // `<` to take. (The arg loop above returns on a leading comma, so
        // reaching here with no args means nothing at all sat between the
        // angle brackets — not that every arg was tombstoned.)
        //
        // Without this the empty form only folded when some *other*
        // signal happened to fire: `S<>::v` rode the `::` trailing case,
        // but `f<>()` — a NameRef head with a ParenGroup after `>`, which
        // only counts as unambiguous for QualifiedName heads — fell
        // through the gate below and never folded at all, leaving `f`,
        // `<`, `>` and the ParenGroup as loose sibling tokens that
        // Placeholder in the lowerer. #143.
        const bool empty_args = args.empty();

        const bool multiple_args = args.size() >= 2;

        // Look at what follows `>`. NameRef / `::` / declarator-
        // terminators / `*` / `&` mean type position.
        bool unambig_trailing = false;
        const Node* after = peek(p, gt_idx, 1);
        // Being the final alive child of a `ParenGroup` /
        // `ParenExpr` is itself an unambiguous trailing context
        // — the closing `)` already fenced the template-arg list,
        // so the bare `>` can't continue a comparison chain. This
        // matters for `static_assert(Tmpl<S>);` and `if (Tmpl<S>)`
        // shapes where the rule used to defer on a single-NameRef
        // arg because no token followed `>` inside the paren.
        if (!after
            && (p.kind == NodeKind::ParenGroup
                 || p.kind == NodeKind::ParenExpr)) {
            unambig_trailing = true;
        }
        if (after) {
            if (after->kind == NodeKind::NameRef
                || after->kind == NodeKind::QualifiedName
                // `template<class T> X<T> operator+(...)` — the trailing
                // OperatorName slot is unambiguously a function-name in
                // declarator position; the `<` opens a template-arg list,
                // not a comparison. Without this, binary-op claimed the
                // `<` first and the FuncDef never folded, leaving the
                // free templated operator entirely unregistered (and
                // every `a + b` falling through to a raw struct
                // BinaryOp instead of an overloaded call). CB-45 —
                // same rationale applies to every overloadable binary
                // operator (`+`/`-`/`*`/`/`/`%`/`==`/`!=`/`<`/`>`/`<=`/
                // `>=`/`<<`/`>>`/`&`/`|`/`^`/`&&`/`||`/...) since the
                // OperatorName carrier is shape-uniform.
                || after->kind == NodeKind::OperatorName
                // `Cls::tmpl<X>(arg)` — explicit-template-arg call
                // through a QualifiedName head. The qualified name is
                // a strong signal that LHS is a real named entity
                // (function template), not an arbitrary variable
                // that could legitimately participate in a
                // `a < b > (c)` comparison chain. Restricting this
                // to QualifiedName-headed forms keeps the genuinely-
                // ambiguous `a<b>(c)` (NameRef head) on the
                // `template-id-ambig` path. Required for
                // `std::chrono::duration_cast<seconds>(d)` and
                // similar. CB-48 follow-on.
                || ((after->kind == NodeKind::ParenExpr
                      || after->kind == NodeKind::ParenGroup)
                     && nm->kind == NodeKind::QualifiedName)) {
                unambig_trailing = true;
            } else if (after->kind == NodeKind::TokenPunct) {
                switch (after->punct_id) {
                    case PunctuatorId::ScopeResolution:
                    case PunctuatorId::Semicolon:
                    case PunctuatorId::Assign:
                    case PunctuatorId::Comma:
                    case PunctuatorId::RightParen:
                    case PunctuatorId::Star:
                    case PunctuatorId::Amp:
                    // Logical conjunction / disjunction between
                    // concept-ids in a constraint expression
                    // (`P<T> && Q<T>`). A comparison-chain
                    // interpretation requires the `>` to be a
                    // greater-than, but `T > &&` is not a valid Expr,
                    // so the template-id reading is unambiguous.
                    case PunctuatorId::LogicalAnd:
                    case PunctuatorId::LogicalOr:
                    // Equality / relational that can't start an Expr:
                    // `Tmpl<X> == Y`, `Tmpl<X> != Y`, `Tmpl<X> <= Y`,
                    // `Tmpl<X> >= Y`. None of `==`, `!=`, `<=`, `>=`
                    // can lead an expression, so the trailing `>`
                    // can't be parsed as a greater-than in any reading
                    // — the template-id interpretation is forced.
                    case PunctuatorId::Equal:
                    case PunctuatorId::NotEqual:
                    case PunctuatorId::LessEqual:
                    case PunctuatorId::GreaterEqual:
                        unambig_trailing = true;
                        break;
                    default:
                        break;
                }
            }
        }

        // Leading-context hint: `requires <NameRef>` introduces a
        // concept-id constraint — the `<` cannot be a comparison
        // because the result needs to be a Boolean constraint. This
        // claim fires *before* binary-op (which is later in the
        // pipeline) so concept-id forms inside a trailing requires-
        // clause survive intact.
        bool unambig_leading = false;
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (is_kw(before, KeywordId::Requires)) unambig_leading = true;
            // `!P<T>` — boolean negation cannot apply to a
            // comparison-chain `P < T > foo` either, so the
            // template-id reading is unambiguous.
            if (is_punct(before, PunctuatorId::LogicalNot)) {
                unambig_leading = true;
            }
            // Class-head position: `struct Foo<args>` /
            // `class Foo<args>` / `union Foo<args>` introduces a
            // partial or full specialisation. The `<` cannot be a
            // comparison because the surrounding context expects a
            // declarator, not a Boolean. This lets std-style
            // `template<> struct tuple_size<Wrap> { … };` parse
            // even when args resolve to a bare NameRef.
            if (is_kw(before, KeywordId::Struct)
                || is_kw(before, KeywordId::Class)
                || is_kw(before, KeywordId::Union)) {
                unambig_leading = true;
            }
            // Base-class spec colon: `struct X : Tmpl<args> { … };`.
            // After the `:` introducing a base-specifier list the
            // grammar expects a base-class name, never a comparison
            // chain, so a `<` here unambiguously opens a template-
            // arg-list. Letting this through lets `std`-style
            // `: bool_constant<__is_class(T)>` shapes parse without
            // the `<` getting eaten by the generic less-than binary-
            // op rule.
            if (is_punct(before, PunctuatorId::Colon)) {
                unambig_leading = true;
            }
            // Access / virtual keyword immediately before a base-
            // class name: `: public Tmpl<args>`. Same rationale as
            // the bare-`:` case — the grammar puts a type after the
            // access specifier, never a comparison chain.
            if (is_kw(before, KeywordId::Public)
                || is_kw(before, KeywordId::Private)
                || is_kw(before, KeywordId::Protected)
                || is_kw(before, KeywordId::Virtual)) {
                unambig_leading = true;
            }
            // CB-138: member-access context (`obj.fn<5>(...)` /
            // `obj->fn<5>(...)`). When the NameRef sits right
            // after `.` or `->`, [temp.names]/3 says `<` always
            // opens a template-arg-list — there's no
            // member-name-as-value reading that could continue a
            // comparison chain through `<`. Emit a bare TemplateId
            // so the surrounding `[Expr, ., TemplateId, ParenGroup]`
            // chain folds through MemberAccess + func-call. The
            // companion change in member_access.cpp accepts
            // TemplateId as the member slot.
            if (is_punct(before, PunctuatorId::Dot)
                || is_punct(before, PunctuatorId::Arrow)) {
                unambig_leading = true;
            }
            // Inside an unfolded outer template-arg list: walk back
            // to find an unmatched `<` whose left neighbour is a
            // NameRef / QualifiedName / SpliceExpr. A `<` in that
            // position can only open a template-arg-list, so any
            // nested template-id under it is also unambig. Required
            // for `class X : public base<derived<T>>` style bases
            // where the inner `derived<T>` sees the outer `<` as
            // its left neighbour.
            int lt_depth = 0;
            for (long k = static_cast<long>(i) - 1; k >= 0; --k) {
                const Node* prev_t = peek(p, static_cast<std::size_t>(k));
                if (!prev_t) continue;
                if (is_punct(prev_t, PunctuatorId::Semicolon)
                    || is_punct(prev_t, PunctuatorId::LeftBrace)) {
                    break;
                }
                if (is_punct(prev_t, PunctuatorId::Greater)) {
                    ++lt_depth;
                    continue;
                }
                if (is_punct(prev_t, PunctuatorId::Less)) {
                    if (lt_depth > 0) { --lt_depth; continue; }
                    if (k > 0) {
                        const Node* head =
                            peek(p, static_cast<std::size_t>(k - 1));
                        if (head
                            && (head->kind == NodeKind::NameRef
                                 || head->kind == NodeKind::QualifiedName
                                 || head->kind == NodeKind::SpliceExpr)) {
                            unambig_leading = true;
                        }
                        // `template < … <` — the outer `<` opens a
                        // template-param-list (or template-arg-list
                        // for a TemplateId head whose left wasn't yet
                        // folded). Any nested `<` after it can only
                        // be a template-id. Without this the default
                        // type arg in `template<class T, class A =
                        // allocator<T>>` fails to recognise
                        // `allocator<T>` as a template-id and the
                        // whole template-decl never folds.
                        if (head && head->kind == NodeKind::TokenKw
                            && head->keyword_id == KeywordId::Template) {
                            unambig_leading = true;
                        }
                        // `static_cast < … <` / dynamic / const /
                        // reinterpret — the outer `<` opens the
                        // named-cast's type slot, so any nested `<`
                        // can only be a template-arg opener. The
                        // named-cast keyword can't appear as an Expr,
                        // so the comparison reading is impossible.
                        // Required for `static_cast<vector<int>>(x)`
                        // and CB-60's
                        // `static_cast<underlying_type_t<Enum>>(e)`.
                        if (head && head->kind == NodeKind::TokenKw
                            && (head->keyword_id
                                    == KeywordId::StaticCast
                                || head->keyword_id
                                    == KeywordId::DynamicCast
                                || head->keyword_id
                                    == KeywordId::ConstCast
                                || head->keyword_id
                                    == KeywordId::ReinterpretCast)) {
                            unambig_leading = true;
                        }
                    }
                    break;
                }
            }
        }

        if (!has_unambig_type && !multiple_args && !empty_args
            && !unambig_trailing && !unambig_leading) {
            return {};
        }

        auto rep = fresh(NodeKind::TemplateId, *nm, *peek(p, gt_idx));
        // C++26 reflection splicer at the template-name head: if the
        // SpliceExpr wraps `^^X` (a `ReflectionExpr` whose operand
        // is a NameRef), collapse it to a fresh NameRef carrying
        // the same text. Keeps the downstream `TemplateId(NameRef,
        // ArgList)` shape uniform with user-written `X<args>`, so
        // var-decl / lookup / instantiator don't need a separate
        // splicer-aware path. The real Declaration binding flows
        // through `mark_dependent_names` over this NameRef like any
        // other.
        NodePtr head = std::move(p.children[i]);
        if (head && head->kind == NodeKind::SpliceExpr
            && !head->children.empty()
            && head->children[0]->kind == NodeKind::ReflectionExpr
            && !head->children[0]->children.empty()
            && head->children[0]->children[0]->kind == NodeKind::NameRef) {
            const Node& inner = *head->children[0]->children[0];
            auto nr = std::make_unique<Node>();
            nr->kind = NodeKind::NameRef;
            nr->text = inner.text;
            nr->start_loc = head->start_loc;
            nr->end_loc = head->end_loc;
            head = std::move(nr);
        }
        rep->children.push_back(std::move(head));
        // Find the last alive arg slot for the source-loc end of the
        // TemplateArgList. `gt_idx - 1` may land on a tombstone left
        // behind by a prior firing (e.g. `int *` → PointerType leaves
        // the `*` slot empty).
        const Node* last_arg_node = peek_prev_alive(p, gt_idx);
        if (!last_arg_node) last_arg_node = peek(p, i, 2);
        if (!last_arg_node) last_arg_node = nm;
        auto al = fresh(NodeKind::TemplateArgList,
                        *peek(p, i, 2),
                        *last_arg_node);
        for (std::size_t idx : args) {
            al->children.push_back(std::move(p.children[idx]));
        }
        rep->children.push_back(std::move(al));

        RuleResult result;
        result.consumed = gt_idx + 1 - i;
        result.replacement = std::move(rep);
        // CB-187 — trailing `&` / `&&` after the closing `>` of the
        // template-id forms a declarator-suffix reference type. The
        // dispatcher's restart-skip doesn't reliably bring
        // `reference_type` back into the candidate set after this
        // rule fires when the inner template-arg list contains a
        // FunctionType (`F<int(int)>&&` — observed parsing for
        // `static_cast<std::function<int(int)>&&>(m)`); the
        // `reference_type` slot is never re-scanned and the chain
        // never folds. Fix here by absorbing the `&` / `&&` token in
        // the same firing and emitting `ReferenceType(TemplateId)`
        // directly. Restricted to shapes where the slot after the
        // `&`/`&&` is one of `,` / `>` / `)` / `;` / `=` — those are
        // the only contexts where a reference *declarator-suffix*
        // is unambiguous; an expression `tmpl<x> && y` reading is
        // syntactically impossible because `<` opened a template-arg
        // list, not a comparison (the `has_unambig_type` /
        // `multiple_args` / `unambig_trailing` / `unambig_leading`
        // gate above already committed to that interpretation).
        if (!split_close && gt_idx + 1 < p.children.size()) {
            const Node* amp = peek(p, gt_idx, 1);
            const bool is_amp =
                amp && amp->kind == NodeKind::TokenPunct
                && (amp->punct_id == PunctuatorId::Amp
                     || amp->punct_id == PunctuatorId::LogicalAnd);
            // Don't wrap when the LEFT context has a `const` /
            // `volatile` cv-qualifier — `const Tmpl<args>&` is
            // canonically `ReferenceType(QualifiedType(const,
            // TemplateId))`, with the qualified-type wrap landing
            // first. Synthesising ReferenceType here would reverse
            // the nesting to `QualifiedType(const,
            // ReferenceType(TemplateId))`, which semantically means
            // the same thing but breaks every AST golden that
            // matches against the canonical layered shape. Defer to
            // `reference_type` for those cases — it sees the full
            // `QualifiedType(const, TemplateId)` once
            // `qualified-type-const` wraps the inner type.
            bool left_has_cv = false;
            if (is_amp && i > 0) {
                const Node* prev = peek(p, i, -1);
                if (prev && prev->kind == NodeKind::TokenKw
                    && (prev->keyword_id == KeywordId::Const
                         || prev->keyword_id == KeywordId::Volatile)) {
                    left_has_cv = true;
                }
            }
            if (is_amp && !left_has_cv
                && gt_idx + 2 < p.children.size()) {
                const Node* after_amp = peek(p, gt_idx, 2);
                bool wrap_ok = false;
                if (after_amp && after_amp->kind == NodeKind::TokenPunct) {
                    switch (after_amp->punct_id) {
                        case PunctuatorId::Comma:
                        case PunctuatorId::Greater:
                        case PunctuatorId::RightShift:
                        case PunctuatorId::RightParen:
                        case PunctuatorId::Semicolon:
                        case PunctuatorId::Assign:
                            wrap_ok = true;
                            break;
                        default:
                            break;
                    }
                } else if (after_amp
                            && after_amp->kind == NodeKind::NameRef
                            && gt_idx + 3 < p.children.size()) {
                    // `Tmpl<args>&& name <term>` — only treat as a
                    // reference declarator when the slot AFTER the
                    // name is an unambiguous declarator terminator
                    // (`;`, `=`, `,`, `)`). Otherwise the shape is
                    // a logical-AND chain on a templated boolean
                    // (`Yes<T> && No<T>` in a concept body) and
                    // wrapping would mis-parse the comparison.
                    const Node* after_name = peek(p, gt_idx, 3);
                    if (after_name
                        && after_name->kind == NodeKind::TokenPunct) {
                        switch (after_name->punct_id) {
                            case PunctuatorId::Semicolon:
                            case PunctuatorId::Assign:
                            case PunctuatorId::Comma:
                            case PunctuatorId::RightParen:
                                wrap_ok = true;
                                break;
                            default:
                                break;
                        }
                    }
                }
                if (wrap_ok) {
                    auto rt = fresh(NodeKind::ReferenceType, *nm, *amp);
                    rt->punct_id = amp->punct_id;
                    rt->children.push_back(std::move(result.replacement));
                    result.replacement = std::move(rt);
                    result.consumed += 1;
                }
            }
        }
        if (split_close) {
            // The closing token was `>>`; we consumed one `>` to
            // close ourselves and leave the other behind for the
            // outer template-id.
            const Node& src = *peek(p, gt_idx);
            auto gt_tok = std::make_unique<Node>();
            gt_tok->kind = NodeKind::TokenPunct;
            gt_tok->punct_id = PunctuatorId::Greater;
            gt_tok->start_loc = src.start_loc;
            gt_tok->end_loc = src.end_loc;
            result.trailing = std::move(gt_tok);
        }
        return result;
    }
};

}  // namespace

RulePtr make_template_id_typed_rule() {
    return std::make_unique<TemplateIdTypedRule>();
}
