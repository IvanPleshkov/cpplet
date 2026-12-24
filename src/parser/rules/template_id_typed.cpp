#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// #227 / #318 — leading contexts in which a DECLARATOR cannot appear.
// Two of the trailing signals below (a NameRef after the closing `>`,
// and a `*` / `&` after it) are read as "we're looking at a declarator,
// so the `<` opened a template-arg list". That inference is only
// available where the grammar admits a declaration at all. Right after
// `return` / `case` / `co_return` / `co_yield` it does not: the slot is
// an expression, and `a < b > c` / `a < b > *c` are ordinary relational
// chains. [temp.names]/3 makes the template-id reading conditional on
// the name denoting a template, which this phase cannot know — so in a
// pure-expression context the honest move is to decline and let
// binary-op fold the comparison.
//
// Deliberately narrow: only the keyword contexts where the standard
// leaves no declaration reading. Every other trailing signal
// (`::`, `;`, `,`, `)`, `==`, `!=`, `<=`, `>=`, `&&`, `||`,
// OperatorName) is unaffected — none of those can continue a
// comparison, so they stay unambiguous even here.
bool expr_only_leading_context(const Node& p, std::size_t i) {
    if (i == 0) return false;
    const Node* before = peek(p, i, -1);
    return is_kw(before, KeywordId::Return)
        || is_kw(before, KeywordId::Case)
        || is_kw(before, KeywordId::CoReturn)
        || is_kw(before, KeywordId::CoYield);
}

// #806 — `Tmpl<Args>{ init… }` in expression position.
//
// The trailing-signal table further down has no entry for a `{`, so
// `return Str<C>{p + 1};` inside a class-template member (the shape
// every `T<C>` temporary uses, and the one `std::basic_string`'s
// stream operators are written against) had NO signal at all: the
// `{…}` had already been folded into a `Block` by the block rule,
// binary-op then claimed the `<` as a comparison, the `>` was left
// loose, and the whole return statement never folded — it reached the
// lowerer as a run of Placeholders.
//
// A `>` immediately followed by a braced-init-list has no comparison
// reading: a braced-init-list is not an expression ([expr.rel] takes
// operands, and `a > {1}` is ill-formed), so the template-id reading
// is forced. Kept deliberately one-sided all the same — both halves
// must hold:
//   * the Block must LOOK like a braced-init-list (only
//     comma-separated expression-shaped entries, nested Blocks for
//     recursive brace-init, or designated initialisers). A compound
//     statement or a class body carries a `;` or a statement-kind
//     child and is rejected, which keeps class-head shapes
//     (`template<> struct S<int> { int a; };`) and base-clauses on
//     their existing paths;
//   * the slot must sit in EXPRESSION position — right after an
//     expression introducer, or first in a paren / bracket / arg /
//     init group.
bool brace_init_trailing_context(const Node& p, std::size_t i,
                                 const Node* after) {
    if (!after || after->kind != NodeKind::Block) return false;
    for (const auto& c : after->children) {
        if (!c) continue;
        if (is_punct(c.get(), PunctuatorId::Comma)) continue;
        // A nested Block is a recursive brace-init element; the
        // DesignatedInit form covers `.x = v` aggregate entries.
        if (c->kind == NodeKind::Block
            || c->kind == NodeKind::DesignatedInit) continue;
        if (!is_expr_kind(c->kind)) return false;
    }
    if (i == 0) {
        // `Block` covers the RECURSIVE case: in
        // `Box<Box<T>>{Box<T>{x}}` the outer brace group is still a raw
        // `Block` when the inner `Box<T>` is considered (it only
        // becomes an `InitList` once brace-construct-expr folds the
        // outer), and the inner sits at position 0 inside it. A
        // statement-position `Tmpl<A>{…}` reaches this arm too; that is
        // an expression statement, and no declaration can be spelled
        // `Name < … > {` at the head of a block.
        return p.kind == NodeKind::ParenGroup
            || p.kind == NodeKind::ParenExpr
            || p.kind == NodeKind::ArgList
            || p.kind == NodeKind::BracketGroup
            || p.kind == NodeKind::InitList
            || p.kind == NodeKind::Block;
    }
    const Node* before = peek(p, i, -1);
    if (!before) return false;
    if (is_kw(before, KeywordId::Return)
        || is_kw(before, KeywordId::Case)
        || is_kw(before, KeywordId::CoReturn)
        || is_kw(before, KeywordId::CoYield)
        || is_kw(before, KeywordId::Throw)
        || is_kw(before, KeywordId::CoAwait)) {
        return true;
    }
    if (before->kind != NodeKind::TokenPunct) return false;
    if (is_assign_punct(before->punct_id)) return true;
    switch (before->punct_id) {
        // A relational RHS can also be a braced temporary (#1868).
        // The completed inner `<Args>{...}` supplies its own type proof;
        // it does not decide whether an enclosing `<` opens arguments.
        // Keep the outer template closers `>` / `>>` on their existing path.
        case PunctuatorId::Assign:
        case PunctuatorId::LeftParen:
        case PunctuatorId::Comma:
        case PunctuatorId::Semicolon:
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::Amp:
        case PunctuatorId::Pipe:
        case PunctuatorId::Caret:
        case PunctuatorId::LeftShift:
        case PunctuatorId::Less:
        case PunctuatorId::LessOperator:
        case PunctuatorId::GreaterOperator:
        case PunctuatorId::RightShiftOperator:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship:
        case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr:
        case PunctuatorId::LogicalNot:
        case PunctuatorId::Tilde:
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
        case PunctuatorId::Question:
            return true;
        default:
            return false;
    }
}

// Later constructor initializers need the same type reading as the first.
// Stop at the signature's colon; expression initializers cannot supply it.
bool mem_init_leading_context(const Node& p, std::size_t i) {
    if (!(is_decl_scope_kind(p.kind) || p.kind == NodeKind::ClassBody)
        || !is_punct(peek_prev_alive(p, i), PunctuatorId::Comma)) return false;
    for (std::size_t k = i; k-- > 0;) {
        const Node* n = p.children[k].get();
        if (!n) continue;
        if (n->kind == NodeKind::MemInitList) return true;
        if (is_punct(n, PunctuatorId::Colon))
            return is_constructor_mem_init_colon(p, k);
        if (is_punct(n, PunctuatorId::Assign)
            || is_punct(n, PunctuatorId::Semicolon)
            || n->kind == NodeKind::Block || n->kind == NodeKind::VarDecl) return false;
    }
    return false;
}

// How far left the constraint-expression walk below looks before
// giving up. A requires-clause that long does not occur in practice;
// the cap only keeps the walk off the front of a large ClassBody.
constexpr int kMaxConstraintLookback = 64;

// Same idea for the base-specifier-list walk below: a base list that
// long does not occur in practice.
constexpr int kMaxBaseListLookback = 64;

// #583 — a template-id in a NON-FIRST base-specifier.
//
// The `:` and access-keyword leading signals further down only cover
// the FIRST base of a list. Every later base sees a plain `,` as its
// left neighbour, and by the time this rule runs its right neighbour
// is the already-folded ClassBody — so `struct X : A<int>, A<T> { }`
// had no signal at all for `A<T>`: binary-op folded `A < T` as a
// comparison, base-spec kept deferring on the leftover `>`, and the
// whole class head never became a ClassDecl (silently — the tokens
// just stayed unfolded and every use of `X` read as undeclared).
//
// The comma is only an unambiguous lead when it really continues a
// base list, so walk left across the earlier base entries to the
// introducing `:` and confirm the `class/struct/union Name [final]?`
// head sits in front of it. That head anchor is what keeps ordinary
// comma expressions (`f(a < b, c < d > e)`) and the `?:` / bit-field /
// mem-init colons out.
bool base_list_leading_context(const Node& p, std::size_t i) {
    if (i == 0) return false;
    if (!is_punct(peek(p, i, -1), PunctuatorId::Comma)) return false;
    for (int back = 2; back <= kMaxBaseListLookback; ++back) {
        const Node* n = peek(p, i, -back);
        if (!n) return false;
        if (is_punct(n, PunctuatorId::Colon)) {
            int extra = 1;
            const Node* head = peek(p, i, -(back + extra));
            if (head && head->kind == NodeKind::NameRef
                && head->text == "final") {
                ++extra;
                head = peek(p, i, -(back + extra));
            }
            if (!head || (head->kind != NodeKind::NameRef
                           && head->kind != NodeKind::TemplateId)) {
                return false;
            }
            const Node* kw = peek(p, i, -(back + extra + 1));
            return is_kw(kw, KeywordId::Class)
                || is_kw(kw, KeywordId::Struct)
                || is_kw(kw, KeywordId::Union);
        }
        switch (n->kind) {
            case NodeKind::TokenPunct:
                // Only the punctuation a base list can be built from.
                switch (n->punct_id) {
                    case PunctuatorId::Comma:
                    case PunctuatorId::Less:
                    case PunctuatorId::Greater:
                    case PunctuatorId::RightShift:
                    case PunctuatorId::Ellipsis:
                    case PunctuatorId::ScopeResolution:
                        break;
                    default:
                        return false;
                }
                break;
            case NodeKind::TokenKw:
                if (n->keyword_id != KeywordId::Public
                    && n->keyword_id != KeywordId::Private
                    && n->keyword_id != KeywordId::Protected
                    && n->keyword_id != KeywordId::Virtual) {
                    return false;
                }
                break;
            // Base-name shapes, folded or not. BinaryOp covers an
            // EARLIER base this same bug already mis-folded, so the
            // recovery reaches the remaining ones on a later pass.
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::BuiltinType:
            case NodeKind::PackExpansion:
            case NodeKind::BinaryOp:
            case NodeKind::BaseSpec:
            case NodeKind::BaseSpecList:
                break;
            default:
                return false;
        }
    }
    return false;
}

// #490 — a concept-id in the RIGHT operand of a constraint
// expression's `&&` / `||`.
//
// C5 (angle_disambig.h) already treats a leading `requires` keyword as
// unambiguous, so `requires Concept<T>` folds. But in
// `requires (!A<T>) && B<T>` the second concept-id's left neighbour is
// the `&&`, and no other signal fires either — the node after its
// closing `>` is the declaration's type slot, which C4 doesn't
// recognise. binary-op then folds `B < T` as a comparison, the
// requires-clause never becomes the single Expr that template-decl
// wants, and the whole member is left as a bare FuncDef carrying NO
// constraint at all. That unconstrained overload then wins picks it
// should have lost: it is how `std::ranges::begin`'s ADL fallback
// (constrained `(!__member_begin<T>) && __adl_begin<T>`) got selected
// for a type that HAS `.begin()`, calling itself until the
// interpreter ran out of memory.
//
// `&&` / `||` is an unambiguous lead only when the expression it
// continues is a constraint-expression, so walk left across the
// constraint operators and their operands looking for the introducing
// `requires`. Anything that cannot appear inside a
// constraint-expression ends the walk, which keeps ordinary
// `x && a < b` comparisons out.
bool constraint_expr_leading_context(const Node& p, std::size_t i) {
    if (i == 0) return false;
    const Node* before = peek(p, i, -1);
    if (!is_punct(before, PunctuatorId::LogicalAnd)
        && !is_punct(before, PunctuatorId::LogicalOr)) {
        return false;
    }
    for (int back = 2; back <= kMaxConstraintLookback; ++back) {
        const Node* n = peek(p, i, -back);
        if (!n) return false;
        if (is_kw(n, KeywordId::Requires)) return true;
        switch (n->kind) {
            case NodeKind::TokenPunct:
                // Only the constraint operators themselves may sit
                // between us and the `requires`.
                if (n->punct_id != PunctuatorId::LogicalAnd
                    && n->punct_id != PunctuatorId::LogicalOr
                    && n->punct_id != PunctuatorId::LogicalNot) {
                    return false;
                }
                break;
            // Operand shapes a constraint-expression can be built
            // from, folded or not.
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::ParenExpr:
            case NodeKind::ParenGroup:
            case NodeKind::RequiresExpr:
            case NodeKind::BoolLit:
            case NodeKind::BinaryOp:
            case NodeKind::UnaryOp:
                break;
            default:
                return false;
        }
    }
    return false;
}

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
bool is_arithmetic_literal(const Node* n) {
    return n && (n->kind == NodeKind::IntegerLit || n->kind == NodeKind::FloatLit
                 || n->kind == NodeKind::CharLit || n->kind == NodeKind::BoolLit);
}

class TemplateIdTypedRule : public Rule {
public:
    std::string_view name() const override { return "template-id-typed"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef
            || k == NodeKind::OperatorName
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
        // #2214: a literal operator specialization has a template-id
        // head too. Other operator spellings retain their existing path.
        const bool literal_operator = nm->kind == NodeKind::OperatorName
            && !nm->ud_suffix.empty();
        // #1218 — a MEMBER operator-function-id with explicit template
        // arguments: `s.operator()<int>(1)`, `p->template
        // operator()<long>(2)`, `b.operator> <int>(4)` ([temp.names]/5
        // allows the `template` keyword before it). After `.` / `->` the
        // name can only be a callee, so `<` opens its template-argument
        // list — no comparison reading exists. The head takes the NameRef
        // spelling member-access gives a bare `recv.operator@` (#622), so
        // `MemberAccess(recv, TemplateId(NameRef operator(), …))` is the
        // same shape as `recv.f<int>(…)`.
        std::string_view member_operator;
        if (nm->kind == NodeKind::OperatorName && nm->ud_suffix.empty()) {
            const Node* before = peek(p, i, -1);
            if (is_kw(before, KeywordId::Template)) before = peek(p, i, -2);
            if (is_punct(before, PunctuatorId::Dot)
                || is_punct(before, PunctuatorId::Arrow))
                member_operator = spell_operator_function_id(*nm);
        }
        // #3065 — any other operator-function-id with a template-argument
        // list: the explicit specialisation `template <> bool operator<
        // <long>(V, long)` and the call `operator< <long>(x, 2L)`.
        // [temp.names]/3: after an operator-function-id (not a
        // conversion-function-id) the `<` delimits a template-argument-
        // list — ordinary lookup of an operator name finds functions or
        // nothing, and no comparison has a function name as its left
        // operand. The head stays the OperatorName, as for a literal
        // operator.
        const bool free_operator = nm->kind == NodeKind::OperatorName
            && nm->ud_suffix.empty() && member_operator.empty()
            && !conv_target_of_operator_name(*nm);
        if (!literal_operator && !free_operator && member_operator.empty()
            && nm->kind != NodeKind::NameRef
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
        // Matcher F1 of #318 — the only one that splits a `>>` and the
        // only one with Boundary::None (it deliberately scans past a
        // `;` / `{`; see the POLICY note in angle_disambig.h table A).
        const angle::Match close =
            angle::match_forward(p, lt_pos, angle::kFwdTemplateIdClose);
        if (!close.matched) return {};
        const std::size_t gt_idx = close.close_idx;
        const bool split_close = close.split_close;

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
                || x->kind == NodeKind::MemberPointerType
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

        // #228 / #318 signal C2 — a top-level comma between `<` and
        // `>` normally proves the `<` opened a template-arg list,
        // because `(T < A) , B` is not a binary expression. That
        // reasoning holds at statement and declaration level, but NOT
        // inside a call-argument list, where the comma is the argument
        // separator: `cmp(a < b, c > d)` is the two arguments
        // `(a < b)` and `(c > d)`. Telling the two apart needs to know
        // whether `a` names a template ([temp.names]/3), which this
        // phase cannot do — so inside an expression paren the comma
        // proves nothing, and neither does the declarator-shaped
        // trailing context (the `d` of `c > d` looks exactly like a
        // declarator name). Decline and let binary-op fold the two
        // comparisons; arg-list and func-call then form the call.
        // A following `(expr)` admits a comparison/comma reading too
        // (#1799). Leave expression arguments to template-id-ambig;
        // a definite type argument or declaration context still wins here.
        const bool comma_is_arg_separator =
            args.size() >= 2
            && angle::comma_is_call_separator(p, gt_idx);
        const Node* after_args = peek(p, gt_idx, 1);
        const bool ambiguous_call = after_args
            && (after_args->kind == NodeKind::ParenGroup
                || after_args->kind == NodeKind::ParenExpr)
            && nm->kind == NodeKind::NameRef;
        const bool multiple_args =
            args.size() >= 2 && !comma_is_arg_separator && !ambiguous_call;

        // Look at what follows `>`. NameRef / `::` / declarator-
        // terminators / `*` / `&` mean type position.
        bool unambig_trailing = false;
        // See `expr_only_leading_context` — vetoes the two
        // declarator-shaped trailing signals only (#227).
        const bool expr_only = expr_only_leading_context(p, i)
            || block_proves_no_declaration(p)
            || comma_is_arg_separator;
        const Node* after = peek(p, gt_idx, 1);
        // Being the final alive child of a `ParenGroup` /
        // `ParenExpr` is itself an unambiguous trailing context
        // — the closing `)` already fenced the template-arg list,
        // so the bare `>` can't continue a comparison chain. This
        // matters for `static_assert(Tmpl<S>);` and `if (Tmpl<S>)`
        // shapes where the rule used to defer on a single-NameRef
        // arg because no token followed `>` inside the paren.
        // The closing `]` of a `BracketGroup` fences it the same way:
        // `arr[vt<5>]` has no comparison reading at all, and declining
        // it left the whole statement unfolded (#2642).
        if (!after
            && (p.kind == NodeKind::ParenGroup
                 || p.kind == NodeKind::ParenExpr
                 || p.kind == NodeKind::BracketGroup)) {
            unambig_trailing = true;
        }
        if (after) {
            // A bare `T<A> name` in expression parens is a comparison
            // chain (#1577). Keep the declaration candidate when its name
            // has an initializer or a declaration/list terminator: control
            // headers can declare objects, including range-for variables.
            const Node* after_name = peek(p, gt_idx, 2);
            const bool declaration_tail = is_punct(after_name, PunctuatorId::Assign)
                || is_punct(after_name, PunctuatorId::Semicolon)
                || is_punct(after_name, PunctuatorId::Comma)
                || is_punct(after_name, PunctuatorId::Colon)
                || (after_name && (after_name->kind == NodeKind::Block
                                  || after_name->kind == NodeKind::InitList));
            if ((!expr_only && (!angle::in_expression_paren(p)
                               || declaration_tail)
                  && (after->kind == NodeKind::NameRef
                       || after->kind == NodeKind::QualifiedName))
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
                     && nm->kind == NodeKind::QualifiedName)
                // #2723 — `C<T> auto x` / `C<T> decltype(auto) x`: a
                // type-constraint with written arguments. `auto` (and
                // `decltype(auto)`) cannot begin an expression, so
                // `a < b > auto` has no comparison reading.
                || (after->kind == NodeKind::BuiltinType
                     && after->keyword_id == KeywordId::Auto)
                || (after->kind == NodeKind::DecltypeExpr
                     && after->children.size() == 1 && after->children[0]
                     && after->children[0]->kind == NodeKind::BuiltinType
                     && after->children[0]->keyword_id == KeywordId::Auto)) {
                unambig_trailing = true;
            } else if (after->kind == NodeKind::TokenPunct) {
                switch (after->punct_id) {
                    case PunctuatorId::ScopeResolution:
                    case PunctuatorId::Semicolon:
                    case PunctuatorId::Assign:
                    case PunctuatorId::Comma:
                    case PunctuatorId::RightParen:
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
                    // Nor can `<` / `>` (#2642): `vt<5> < vt<6>`,
                    // `a + vt<5> > 40` — `x < y > < z` is no
                    // comparison chain, so these left the statement
                    // unfolded.
                    case PunctuatorId::Less:
                    case PunctuatorId::Greater:
                    case PunctuatorId::LessOperator:
                    case PunctuatorId::GreaterOperator:
                    // #3369 — nor a shift: `K<X> << 4`.
                    case PunctuatorId::LeftShift:
                    case PunctuatorId::RightShiftOperator:
                    case PunctuatorId::Slash:
                    case PunctuatorId::Percent:
                    case PunctuatorId::Caret:
                    case PunctuatorId::Pipe:
                    case PunctuatorId::Question:
                    // #2816 — nor can a member access or a compound
                    // assignment: `mt<M>.v`, `p<1>->v`, `vt<e1> += 2`. A
                    // variable-template-id is a primary expression
                    // ([expr.prim.id]), so these are its postfix /
                    // assignment operators, and `x < y > .v` no
                    // comparison chain.
                    case PunctuatorId::Dot:
                    case PunctuatorId::Arrow:
                    case PunctuatorId::DotStar:
                    case PunctuatorId::ArrowStar:
                    case PunctuatorId::PlusAssign:
                    case PunctuatorId::MinusAssign:
                    case PunctuatorId::StarAssign:
                    case PunctuatorId::SlashAssign:
                    case PunctuatorId::PercentAssign:
                    case PunctuatorId::AmpAssign:
                    case PunctuatorId::PipeAssign:
                    case PunctuatorId::CaretAssign:
                    case PunctuatorId::LeftShiftAssign:
                    case PunctuatorId::RightShiftAssign:
                        unambig_trailing = true;
                        break;
                    // #2816 — `vt<1>++` / `vt<1>--`: the operator may
                    // also be the PREFIX `++` of a right operand
                    // (`a < b > ++c`), so it commits only when no operand
                    // follows it — a postfix increment then, never a
                    // comparison.
                    case PunctuatorId::PlusPlus:
                    case PunctuatorId::MinusMinus: {
                        const Node* nx = peek(p, gt_idx, 2);
                        if (!nx
                            || is_punct(nx, PunctuatorId::Semicolon)
                            || is_punct(nx, PunctuatorId::RightParen)
                            || is_punct(nx, PunctuatorId::Comma)
                            || is_punct(nx, PunctuatorId::RightBracket)
                            || is_punct(nx, PunctuatorId::Colon)
                            || is_punct(nx, PunctuatorId::Question)
                            // #3277 — `vt<1>++ + 1`: nor do these begin
                            // an operand of a prefix `++`, whose operand
                            // is an lvalue (`++ +c` is ill-formed).
                            || (nx->kind == NodeKind::TokenPunct
                                && nx->punct_id != PunctuatorId::Star
                                && nx->punct_id != PunctuatorId::LeftParen
                                && nx->punct_id != PunctuatorId::PlusPlus
                                && nx->punct_id != PunctuatorId::MinusMinus
                                && nx->punct_id != PunctuatorId::ScopeResolution)
                            // `vt<1>++ * 2`: no literal is dereferenced.
                            || (is_punct(nx, PunctuatorId::Star)
                                && is_arithmetic_literal(peek(p, gt_idx, 3)))) {
                            unambig_trailing = true;
                        }
                        break;
                    }
                    // Pointer / reference declarator suffix
                    // (`Tmpl<T>* p`, `Tmpl<T>& r`) — but `*` and `&`
                    // are equally happy as unary deref / address-of at
                    // the head of the right operand of a `>`, which is
                    // exactly #227's `a < b > *c`. Same veto as the
                    // trailing-NameRef case above.
                    case PunctuatorId::Star:
                    case PunctuatorId::Amp:
                        if (!expr_only) unambig_trailing = true;
                        break;
                    default:
                        break;
                }
            }
            // #2966 — `Tmpl<R>(*)[]` / `Tmpl<R>(&)[N]` / `Tmpl<R>(*)()`:
            // a parenthesised ABSTRACT ptr-declarator ([dcl.name]/1)
            // after the `>`. A group holding nothing but `*` / `&` /
            // `&&` (and cv after a `*`) has no operand, so it is no
            // expression and `a < b > (*)` no comparison chain — sound
            // in every context, expression position included.
            //
            // #2968 — the NAMED form `Tmpl<T> (&arr)[N]` / `Tmpl<T>
            // (*fp)(int)` does have an expression reading (`a < b >
            // (&arr)[N]`), so it commits only where a parameter is
            // declared: a declarator param-list (prefold's `is_pack`
            // silhouette) at a slot that is not a default argument —
            // [dcl.ambig.res]/1 resolves the rest in favour of the
            // declaration. std/span's `span(type_identity_t<
            // element_type> (&arr)[N])` stayed loose tokens without it.
            if (!unambig_trailing && after->kind == NodeKind::ParenGroup) {
                bool saw_op = false, only_declarator = true;
                const Node* declarator_name = nullptr;
                for (const auto& c : after->children) {
                    if (!c) continue;
                    if (declarator_name) {   // nothing follows the name
                        only_declarator = false;
                        break;
                    }
                    if (c->kind == NodeKind::TokenPunct
                        && (c->punct_id == PunctuatorId::Star
                            || c->punct_id == PunctuatorId::Amp
                            || c->punct_id == PunctuatorId::LogicalAnd)) {
                        saw_op = true;
                    } else if (saw_op
                               && (is_kw(c.get(), KeywordId::Const)
                                   || is_kw(c.get(), KeywordId::Volatile))) {
                    } else if (saw_op && c->kind == NodeKind::NameRef) {
                        declarator_name = c.get();
                    } else {
                        only_declarator = false;
                        break;
                    }
                }
                auto parameter_declaration_slot = [&]() {
                    if (p.kind != NodeKind::ParenGroup || !p.is_pack) {
                        return false;
                    }
                    for (std::size_t k = i; k-- > 0;) {
                        const Node* q = p.children[k].get();
                        if (!q) continue;
                        if (is_punct(q, PunctuatorId::Comma)) break;
                        if (is_punct(q, PunctuatorId::Assign)) return false;
                    }
                    return true;
                };
                if (saw_op && only_declarator
                    && (!declarator_name || parameter_declaration_slot())) {
                    unambig_trailing = true;
                }
            }
            // #3110 — an EMPTY group after the `>`: `a < b > ()` has no
            // comparison reading (`()` is no operand), so the list
            // belongs to a template-id called with no arguments — in
            // expression position too, e.g. `(m.get<P[4]>())`, where
            // `P[4]` folds as a subscript and gives no type evidence
            // (#1578 rewrites it to the array type-id once lookup can
            // tell).
            if (!unambig_trailing && after->kind == NodeKind::ParenGroup) {
                bool any_alive = false;
                for (const auto& c : after->children)
                    if (c) { any_alive = true; break; }
                if (!any_alive) unambig_trailing = true;
            }
            // #806 — `Tmpl<Args>{init}`. Unlike every other signal in
            // this block it is NOT vetoed by `expr_only`: expression
            // position is exactly where it applies.
            if (!unambig_trailing
                && brace_init_trailing_context(p, i, after)) {
                unambig_trailing = true;
            }
        }

        // The proof binary-op deferred on (#3242): the two must agree.
        if (!unambig_trailing && angle::proven_argument_list(p, lt_pos)) {
            unambig_trailing = true;
        }

        // Leading-context hint: `requires <NameRef>` introduces a
        // concept-id constraint — the `<` cannot be a comparison
        // because the result needs to be a Boolean constraint. This
        // claim fires *before* binary-op (which is later in the
        // pipeline) so concept-id forms inside a trailing requires-
        // clause survive intact.
        bool unambig_leading = mem_init_leading_context(p, i);
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (is_kw(before, KeywordId::Requires)) unambig_leading = true;
            // A new-type-id: `new B<1 | 2>[2]` (#3242).
            if (is_kw(before, KeywordId::New)) unambig_leading = true;
            // #1223 — `operator W<3>()` / `operator W<N>()`: a name
            // right after `operator` is a conversion-type-id
            // ([class.conv.fct]/1), a TYPE, so its `<` can only open a
            // template-argument list. A type argument (`operator
            // W<int>`) already folded through `has_unambig_type`; a
            // non-type one had no signal and `template-id-ambig` (which
            // declines at the same pin) read `W<3>()` as a call.
            if (is_kw(before, KeywordId::Operator)) unambig_leading = true;
            // The right-hand side of an alias-declaration is a
            // defining-type-id ([dcl.pre]/1), never an expression, so a
            // `<` after the name that starts it opens a template-arg
            // list. The trailing signals already cover `using A =
            // C<S>;`, but not an array of it — `using A = C<S>[2];`
            // (also `= typename …`) folded `C < S` as a comparison and
            // the alias stayed loose tokens.
            {
                int off = -1;
                if (is_kw(before, KeywordId::Typename)) off = -2;
                const Node* eq = peek(p, i, off);
                const Node* alias = eq ? peek(p, i, off - 1) : nullptr;
                const Node* kw = alias ? peek(p, i, off - 2) : nullptr;
                if (is_punct(eq, PunctuatorId::Assign)
                    && alias && alias->kind == NodeKind::NameRef
                    && is_kw(kw, KeywordId::Using)) {
                    unambig_leading = true;
                }
            }
            // #3254 — a DECLARATOR-ID: `template <> int tk<S>(S)`,
            // `template int tk<S>(S);`, `friend int tk<T>(T);`. Where only
            // declarations stand, a name right after a type is the
            // declarator, and two operands never stand side by side.
            // `tk<int>(int)` folded through `has_unambig_type`; a user
            // type gave no signal, and the declaration read as a call.
            if (before && is_type_kind(before->kind)
                && (is_decl_scope_kind(p.kind)
                    || p.kind == NodeKind::ClassBody)) {
                unambig_leading = true;
            }
            // … and behind a ptr-operator, `S* pk<S>(S*)`, the marked
            // parameter group (close_frame's silhouette) is the proof.
            if (is_declared_template_id_params(p, gt_idx)) unambig_leading = true;
            // A prefix ! can also apply to the first comparison operand.
            // Keep that reading until lookup (#2263).
            // `requires … && P<T>` / `… || P<T>` — same reasoning one
            // operand to the right. See
            // `constraint_expr_leading_context` (#490).
            if (constraint_expr_leading_context(p, i)) {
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
            // `struct X : A<int>, B<T> { … }` — a later base in the
            // same list. See `base_list_leading_context` (#583).
            if (base_list_leading_context(p, i)) {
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
            //
            // Walk W1 of #318. Accepted heads (kHeadTemplateIdLeading)
            // are wider than any other site's:
            //   - NameRef / QualifiedName / SpliceExpr — the outer
            //     `<` opens that name's template-arg-list;
            //   - `template < … <` — the outer `<` opens a template-
            //     param-list, so a nested `<` can only be a
            //     template-id. Without this the default type arg in
            //     `template<class T, class A = allocator<T>>` isn't
            //     recognised and the whole template-decl never folds;
            //   - `static_cast < … <` / dynamic / const / reinterpret
            //     — the outer `<` opens the cast's type slot, and a
            //     named-cast keyword can't appear as an Expr, so the
            //     comparison reading is impossible. Required for
            //     `static_cast<vector<int>>(x)` and CB-60's
            //     `static_cast<underlying_type_t<Enum>>(e)`.
            // Head lookup is HeadLookup::Alive (#978). It was Raw,
            // which read a TOMBSTONE in front of the enclosing `<`
            // as "no head" (D4 in angle_disambig.h) — and
            // `qualified-name` leaves exactly that: folding
            // `ns :: vector` keeps one slot and tombstones two, so
            // `ns::vector<ns::vector<ns::vector<Sub>>>` at block
            // scope lost this signal at every inner `<` and
            // `binary-op` folded the head as a comparison.
            const angle::Enclosing enclosing = angle::find_enclosing_angle(
                p, i, angle::kBackTemplateIdLeading);
            if (enclosing.found
                && angle::match_forward(p, enclosing.lt_idx,
                     angle::kFwdTemplateIdClose).matched
                && angle::head_matches(enclosing.head,
                                       angle::kHeadTemplateIdLeading)) {
                unambig_leading = true;
            }
        }

        // #3137 — `a.b < c > d`, `(p->n < k > m)`: after `.` / `->`
        // the CB-138 signal above reads `<` as a template-argument
        // list, yet [temp.names]/3 makes it one only when the member
        // name is a template, which lookup alone can tell. An operand
        // right after the `>` settles it without lookup: `x.f<A> d` is
        // no expression (nothing joins the template-id to `d`) and no
        // declaration (a class member access names no type), so the
        // `<` and `>` are both comparisons. A type argument
        // (`x.f<int> d`) has no comparison reading either way and
        // keeps the template-id.
        //
        // #3215 — the same operand settles it in an expression-only
        // slot: right after an initializer's or an assignment's `=`, or
        // after `return` / `case` / `co_return` / `co_yield`, or in a
        // for-header's condition / increment that the operand ends,
        // `x < y > z` and `ca < int(cb) > 0` cannot be a template-id
        // followed by an operand (no operator joins them, and no
        // declaration starts there), so `<` and `>` are comparisons — whatever the
        // arguments look like: `int(cb)` is also a functional cast, and
        // an argument that is only a type leaves no valid reading.
        const bool operand_after = !opens_list(lt) && !empty_args && after
            && nm->kind == NodeKind::NameRef
            && (after->kind == NodeKind::NameRef
                || after->kind == NodeKind::QualifiedName
                || after->kind == NodeKind::IntegerLit
                || after->kind == NodeKind::FloatLit
                || after->kind == NodeKind::CharLit
                || after->kind == NodeKind::StringLit
                || after->kind == NodeKind::BoolLit
                || after->kind == NodeKind::NullPtrLit
                || after->kind == NodeKind::ThisExpr);
        if (operand_after) {
            const Node* before = i > 0 ? peek(p, i, -1) : nullptr;
            if (!has_unambig_type
                && (is_punct(before, PunctuatorId::Dot)
                    || is_punct(before, PunctuatorId::Arrow))) {
                return {};
            }
            // A `>>` closer splits: its second `>` follows the list,
            // not `after` (`template<class A = alloc<T>> vec(…)`).
            if (is_punct(peek(p, gt_idx), PunctuatorId::Greater)
                && comparison_by_operand_after_angle(p, i, gt_idx)) {
                return {};
            }
        }
        if (!literal_operator && !free_operator && member_operator.empty()
            && !has_unambig_type && !multiple_args && !empty_args
            && !unambig_trailing && !unambig_leading) {
            return {};
        }

        auto rep = fresh(NodeKind::TemplateId, *nm, *peek(p, gt_idx));
        const bool lt_names_variable = lt->names_variable_template;
        rep->names_variable_template = lt_names_variable;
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
        if (!member_operator.empty()) {
            auto nr = fresh(NodeKind::NameRef, *head, *head);
            nr->text = member_operator;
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
            // `return is_v<T> && b;`, `r = is_v<T> & b;`: an operand.
            const Node* left = i > 0 ? peek(p, i, -1) : nullptr;
            const bool operand = lt_names_variable || keyword_takes_expression_operand(left)
                || is_punct(left, PunctuatorId::Assign)
                || is_punct(left, PunctuatorId::LogicalNot)
                || is_punct(left, PunctuatorId::Question)
                || (left && left->kind == NodeKind::TokenPunct
                    && !is_punct(left, PunctuatorId::Less)
                    && !is_punct(left, PunctuatorId::Greater)
                    && !is_punct(left, PunctuatorId::RightShift)
                    && !is_punct(left, PunctuatorId::Comma)
                    && op_precedence(left->punct_id) > 0);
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
                } else if (after_amp && !operand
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
                    // #1209 — `amp` is the next ALIVE sibling of the
                    // closing `>`; `consumed` is a RAW span, so the `&`
                    // may sit further than one slot away (the `>>`
                    // split refills `gt_idx` and leaves its tombstones
                    // right after it). A literal `+= 1` would leave the
                    // `&` alive next to the ReferenceType that already
                    // claimed it. Not `raw_span`: that helper is anchored
                    // at `i` (an ALIVE count from the rule's own start),
                    // while this window is anchored at `gt_idx`, the
                    // refilled `>` — the raw index of the NEXT alive
                    // sibling after it is what the span needs (#1209).
                    result.consumed = index_alive_offset(p, gt_idx, 1) + 1 - i;
                }
            }
        }
        if (split_close) {
            // The closing token was `>>`; we consumed one `>` to
            // close ourselves and leave the other behind for the
            // outer template-id.
            result.trailing = second_half_of(*peek(p, gt_idx));
        }
        return result;
    }
};

}  // namespace

RulePtr make_template_id_typed_rule() {
    return std::make_unique<TemplateIdTypedRule>();
}
