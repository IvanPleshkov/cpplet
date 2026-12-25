#pragma once

// ============================================================
//  angle_disambig — the ONE `<` template-arg-vs-comparison
//  decision, shared by every rule that has to make it (#318).
// ============================================================
//
// STATUS: consolidated (stage 2) and two divergences resolved
// (stage 3: #227, #228). The angle arithmetic lives here once; each of
// the five sites calls it with its OWN named policy constant, so every
// quirk documented below that is marked "preserved" is still in force,
// bit for bit. Do not "simplify" a policy away without re-reading the
// evidence line attached to it: each one is the reason some real test
// passes. What is still open is listed under "Remaining" at the end.
//
// ------------------------------------------------------------
//  Why one module
// ------------------------------------------------------------
// `<` is the parser's only genuinely context-dependent punctuator:
// [temp.names]/3 says it opens a template-argument-list iff the name
// to its left denotes a template, and cpplet's rule-rewriting parser
// has no name lookup at this phase. Five places guess instead, each
// with its own hand-rolled angle matcher, its own set of committing
// signals, and its own tombstone/`>>`/statement-boundary handling.
// Which guess wins is decided by rule-firing order (array position in
// `all_rules()`, spike_rules.cpp), not by the grammar:
//
//     pointer-type        idx  93   (earliest)
//     template-id-typed   idx 160
//     template-id-ambig   idx 164
//     func-call           idx 204
//     binary-op           idx 295   (latest)
//
// So `template-id-typed` gets first refusal on nearly every `<`, and
// binary-op only ever sees the ones it declined. That is exactly why
// #227 / #228 mis-parse: template-id-typed commits on signals that
// are *not* actually unambiguous, and no later rule can undo it.
//
// ------------------------------------------------------------
//  The five sites
// ------------------------------------------------------------
//  S1  rules/template_id_typed.cpp   — THE decider. Forward matcher
//                                      F1 + committing-signal set +
//                                      backward walk W1.
//  S2  rules/binary_op.cpp           — three separate deferral
//                                      probes: F2 (`>::` lookahead),
//                                      F3 (CB-44 comma / call-paren),
//                                      W2 + W3 (backward walks).
//  S3  rules/func_call.cpp           — W4: `Tmpl<args> name(args)` is
//                                      a declarator, not a call.
//  S4  rules/pointer_type.cpp        — W5: "am I inside an unfolded
//                                      template-arg list?" gate on
//                                      the `Type * Name ::` shape.
//  S5  parser.cpp `detect_class_head_raw` (prefold, feeds the
//                                      `is_pack` decl-context flag on
//                                      ParenGroup) — P5: a *backward*
//                                      matched-`<…>`-span skipper over
//                                      RAW tokens.
//
// `template-id-ambig` (rules/template_id_ambig.cpp) is deliberately
// NOT in this list: it does not decide, it records both readings in
// an `Ambiguous` node for the resolver. It stays separate by design.
//
// ============================================================
//  DECISION TABLE A — forward matchers (find the closing `>`)
// ============================================================
//
//                       | F1 tid-typed | F2 binop `>::` | F3 binop CB-44
//  ---------------------+--------------+----------------+---------------
//  start depth          | 1            | 0 (the `<` at  | 1
//                       |              | the start pos  |
//                       |              | bumps it to 1) |
//  `<`                  | ++depth      | ++depth        | ++depth
//  `>` closing          | --depth, 0   | --depth, 0     | --depth, 0
//                       | → close      | → close        | → close
//  `>>`                 | depth -= 2;  | depth -= 2;    | depth -= 2;
//                       | <= 0 → close | <= 0 → ABANDON | <= 0 → close
//                       | (split_close |  (no result)   | (NO split
//                       |  if < 0)     |                |  awareness)
//  stops at `;` `{` `}` | NO — runs to | YES            | YES
//                       | end of list  |                |
//  tombstones           | skipped      | skipped        | skipped
//  top-level `,`        | collected as | ignored        | collected as
//                       | arg list     |                | `saw_comma`
//  node after close     | alive-aware  | alive-aware    | RAW index
//                       | peek(gt,+1)  | (inner loop)   | peek(close+1)
//
//  → POLICY Boundary::None      (F1)     evidence: S1 has to work
//        inside an unfolded ParenGroup where a `;` cannot appear, and
//        its arg-shape loop rejects anything non-type/non-expr anyway,
//        so the missing boundary check has never bitten. Keep as a
//        named policy; do NOT unify to FullStmt in stage 2 — a `>` on
//        the far side of a `;` would then stop closing spans that
//        currently close (behaviour change, not a refactor).
//  → POLICY Shift::Split (F1) / Shift::Abandon (F2) / Shift::Close (F3)
//        evidence: F3 treating `>>` as a clean close means
//        `A<B<C,D>>` reports `saw_comma` for the OUTER `<` too, which
//        makes binary-op defer — harmless (S1 fixes it next pass), but
//        it is a real semantic difference from F1's split handling.
//  → POLICY AfterClose::Raw (F3) — `peek(p, close_idx + 1)` is the
//        2-arg peek, which returns nullptr on a tombstone. A prior
//        firing between the `>` and the `(` therefore silently
//        disables the CB-48 single-arg call defer. Latent; no known
//        repro, but it is the reason F3 and S1 can disagree on the
//        very same token pair.
//
// ============================================================
//  DECISION TABLE B — backward walks ("is there an unmatched `<`
//  to my left, and what sits in front of it?")
// ============================================================
//
//                | W1 tid-typed | W2 binop  | W3 binop  | W4 func-  | W5 ptr-
//                | (leading)    | (prec)    | (closer)  | call      | type
//  --------------+--------------+-----------+-----------+-----------+---------
//  stops at `;`  | yes          | yes       | yes       | yes       | yes
//  stops at `{`  | yes          | yes       | yes       | yes       | yes
//  stops at `}`  | NO           | NO        | yes       | yes       | NO
//  `>` seen      | ++depth      | ++depth   | ++depth   | ++depth   | ++depth
//  `>>` seen     | IGNORED      | IGNORED   | depth+=2  | depth+=2  | IGNORED
//  head lookup   | alive        | alive     | alive     | alive     | none —
//                | (#978; was   | (pk loop) | (peek     | (j loop)  | any
//                |  RAW k-1)    |           |  k-1,-1)  |           | unmatched
//                |              |           |           |           | `<` counts
//  head kinds    | NameRef,     | NameRef,  | NameRef,  | NameRef,  | (n/a)
//   accepted     | QualifiedName| Qualified | Qualified | Qualified |
//                | SpliceExpr,  | Name      | Name,     | Name      |
//                | `template`kw,|           | TemplateId| (W4':     |
//                |              |           |           | `template`|
//                |              |           |           | kw only,  |
//                |              |           |           | #2164)    |
//                | static_cast /|           |           |           |
//                | dynamic_cast/|           |           |           |
//                | const_cast / |           |           |           |
//                | reinterpret_ |           |           |           |
//                | cast kw      |           |           |           |
//  parent gate   | none         | none      | none      | Root /    | not
//                |              |           |           | Namespace |ParenGroup
//                |              |           |           | Body /    |
//                |              |           |           | Block /   |
//                |              |           |           | ClassBody |
//  iteration     | raw index    | raw index | RAW index | raw index | raw index
//                | --k          | --k       | --k, but  | --k       | --k
//                |              |           | reads via |           |
//                |              |           | peek(k,-1)|           |
//
//  → POLICY Shift::IgnoreBackward (W1, W2, W5): a `>>` to the left is
//        not counted, so the depth undercounts by two and a `<` that
//        is actually matched can be reported as "unmatched". For W1
//        that means MORE template-ids get committed (false
//        `unambig_leading`); for W5 it means pointer-type declines
//        more often. Both are conservative in the direction their
//        site wants, which is why nothing caught it. Keep the flag,
//        note the asymmetry.
//  → POLICY HeadLookup::Alive (W1) — FIXED in #978. It used to be
//        `HeadLookup::Raw`, `peek(p, k - 1)` on a computed index,
//        i.e. the documented tombstone hazard (rule_helpers.h:239):
//        a prior firing immediately left of the enclosing `<`
//        silently dropped the nested-template-id signal. That is
//        exactly what `ns::vector<ns::vector<ns::vector<Sub>>>` at
//        BLOCK scope hit — `qualified-name` folds `ns :: vector`
//        into one slot and TOMBSTONES the other two, so the head in
//        front of every inner `<` read as nullptr, `unambig_leading`
//        stayed false, and `binary-op` claimed the `<` as a
//        comparison. The unqualified spelling (no tombstone) and the
//        two-deep nest (a NameRef declarator right after the close,
//        which is its own trailing signal) both parsed, which is why
//        this looked depth- and qualification-specific. The alive
//        read makes the signal independent of what fired earlier.
//  → POLICY W3's `for (k = i; k > 0; --k) peek(p, k, -1)`: mixing a
//        RAW loop counter with an ALIVE-relative read. With a
//        tombstone at k-1 the same alive node is visited twice, so a
//        `>` there is counted twice and the depth never returns to 0.
//        Behaviour: the CB-48 template-call-closer defer silently
//        stops working after an earlier firing in the same span.
//        Reproduce by inserting any rule firing between the `<` and
//        the `>`; not currently covered by a golden.
//  → POLICY ParentGate::DeclScope (W4) — evidence in-code (CB-129):
//        inside a ParenGroup `if (y < 0 && x > foo())` the `<`/`>`
//        ARE comparisons. Without the gate func-call would decline
//        every call in such a condition. Must survive consolidation.
//
// ============================================================
//  DECISION TABLE C — committing signals (S1 only; the other four
//  sites only ever DEFER, they never build a TemplateId)
// ============================================================
//
//  S1 commits to TemplateId if ANY of:
//
//   C1 has_unambig_type — some arg's node kind is one of
//        BuiltinType, PointerType, ReferenceType, QualifiedType,
//        TemplateId, PackExpansion, FunctionType (CB-187),
//        ArrayType, QualifiedName, DecltypeExpr (CB-189b).
//        SOUND: no comparison chain produces these subtrees.
//
//   C2 multiple_args (>= 2 comma-separated args)
//        WAS UNSOUND — root cause of #228, FIXED: the signal is now
//        withdrawn when `comma_is_call_separator()` holds (expression
//        paren AND a declarator-shaped slot after the `>`), and
//        binary-op's F3 withdraws its mirror-image defer on the same
//        predicate. Original rationale in-code was
//        "`(T < A), B` isn't a binary expr", which holds at
//        statement level but NOT inside a call-argument list, where
//        the comma is the argument separator:
//            cmp(a < b, c > d)   →  TemplateId(a, <b, c>) + stray `d`
//        Standard: [temp.names]/3 — a `<` after a non-template name
//        is less-than; the enclosing `(`…`)` makes the comma an
//        argument separator, so both readings are available and the
//        template one requires lookup we do not have.
//        Note binary-op's F3 encodes the SAME belief (`closed &&
//        saw_comma → defer`), so the two agree here; fixing #228
//        means changing both, consistently, in stage 3.
//        `comma-expr` asks a related but DIFFERENT question about the
//        same comma — see the COMMA CONTEXT note next to the API
//        declarations (#482).
//
//   C3 empty_args (`Foo<>`), #143 — SOUND: `a < > b` has no operand
//        between the two operators.
//
//   C4 unambig_trailing — the alive node after the closing `>`:
//        a) nothing at all AND parent is ParenGroup / ParenExpr
//           (`static_assert(Tmpl<S>)`) — SOUND.
//        b) NameRef / QualifiedName  — WAS UNSOUND, root cause of
//           #227: `a < b > c` is a legal relational chain. FIXED, but
//           only where the leading context admits no declaration at
//           all (`return` / `case` / `co_return` / `co_yield`; see
//           `expr_only_leading_context` in template_id_typed.cpp) and
//           where C2's comma predicate fires. Elsewhere it still
//           commits — see "Remaining".
//        c) OperatorName (CB-45) — SOUND in practice: `operator@`
//           cannot continue a comparison.
//        d) ParenExpr / ParenGroup, but ONLY when the head is a
//           QualifiedName (CB-48). Deliberately narrower than (b);
//           NameRef heads are left to template-id-ambig. This is the
//           model the #227 fix should follow for (b).
//        e) punctuator in { :: ; = , ) * & && || == != <= >= }
//           `*` and `&` were UNSOUND (#227's `a < b > *c` case) and
//           carry the same veto as (b) now; the rest are sound (none
//           can lead an expression).
//
//   C5 unambig_leading — the alive node before the head:
//        `requires` kw, `!`, struct/class/union kw, `:`,
//        public/private/protected/virtual kw, `.` / `->`
//        ([temp.names]/3 makes the member case genuinely
//        unambiguous, CB-138), `&&` / `||` whose left operand chain
//        walks back to a `requires` kw (#490 — the right operand of
//        a constraint-expression's conjunction; the walk over
//        constraint operators + operands lives in
//        `constraint_expr_leading_context`, template_id_typed.cpp,
//        and is what keeps a plain `x && a < b` out), or W1
//        reporting an enclosing template-arg list. All SOUND — each
//        is a position where the grammar admits no expression.
//
//  C4(b), C4(e for `*`/`&`) and C2 were the three unsound signals.
//  C4(b)+C4(e) → #227, C2 → #228; both fixed, both narrowly.
//
// ============================================================
//  DECISION TABLE D — S5, the prefold `is_pack` detector
// ============================================================
//
// parser.cpp `detect_class_head_raw` walks left over RAW tokens
// looking for a class-head keyword, and must skip a template-arg span
// on the way (`template<class T> struct S<T*> { … }`). Its angle
// handling is a fourth variant again:
//
//   - operates on `std::vector<NodePtr>` (prefold frames), not on a
//     Node's child list — none of the `peek` helpers apply;
//   - counts BACKWARD from a `>` / `>>`: depth starts at 1 (or 2 for
//     `>>`), `>` ++, `>>` += 2, `<` --, and on reaching 0 it jumps
//     `scan` to the matching `<`;
//   - if the span does NOT close (depth never hits 0) it falls
//     through to `break` — i.e. an unmatched `<` ends the walk,
//     the opposite of W1/W2/W5 which treat it as a signal;
//   - has a 32-slot lookback cap (`kMaxLookback`) that the four rule
//     walks do not have. A class head further than 32 raw tokens back
//     is simply not seen.
//
// It is the only backward matcher that gets `>>` right, and the only
// one with a lookback cap. Consolidation target: it can share the
// depth arithmetic, but NOT the Node-based traversal — stage 2 must
// keep a raw-token overload rather than force prefold through the
// alive-aware helpers.
//
// ============================================================
//  Cross-site behavioural differences discovered (summary)
// ============================================================
//  D1  Statement-boundary set differs three ways: {} vs {`;`,`{`} vs
//      {`;`,`{`,`}`}. (Table A/B rows 1-3.)
//  D2  `>>` handling differs four ways: split / abandon / clean-close
//      / ignored. Only S5 (prefold) is arithmetically correct.
//  D3  Head-kind acceptance differs five ways; only W1 knows about
//      SpliceExpr, `template` and the named-cast keywords, so a
//      nested template-id inside `static_cast<vector<int>>` is
//      "unambiguous" to S1 and invisible to S2/S3/S4.
//  D4  Tombstone discipline differs: W3 mixed (double-counts),
//      W1/W2/W4 alive-aware (W1 was raw until #978), F3's
//      after-close read raw.
//  D5  Only W4 has a parent-kind gate; only S5 has a lookback cap.
//  D6  S1 is the only site that ever COMMITS. The other four only
//      defer, which is why every unsound signal in Table C is
//      unrecoverable: no later rule is given the chance to disagree.
//
// ============================================================
//  Remaining (tracked on #318)
// ============================================================
//  R1  `int x = a < b > c;` still folds as a template-id. Extending
//      `expr_only_leading_context` to a leading `=` fixes it and
//      regresses tree_interp/var_template_recursive, whose
//      `constexpr int fact = fact<(N-1)> * N;` needs the trailing-`*`
//      signal in exactly that position. Needs a signal that separates
//      a variable-template reference from a comparison — probably the
//      `Ambiguous` route, not another heuristic.
//  R2  `(a < b > c)` inside a plain grouping paren still folds as a
//      template-id: the C4(b) veto is keyed on the leading keyword,
//      and there is none inside the paren. The comma predicate does
//      not apply (no comma).
//  R3  D2/D4 are still PARTLY live: three backward walks don't count
//      `>>` (Shift::Ignore) and binary-op's closer walk can
//      double-count a `>` through a tombstone (Step::PrevAlive).
//      Those two are preserved deliberately — each is load-bearing
//      for some passing test, and neither has a known repro of its
//      own. The third, template-id-typed's raw head lookup, DID get
//      a repro (#978: a qualified template-id nested three deep at
//      block scope) and is now HeadLookup::Alive.
//  R4  prefold's decl silhouette declines a paren carrying a default
//      argument (see close_frame). Lifting that makes std/regex's
//      four-parameter `regex_replace` overloads fold for the first
//      time, which then Placeholders in the defaulted-parameter path
//      — a bug outside src/parser/.
//
// ------------------------------------------------------------
//  API
// ------------------------------------------------------------
//  Boundary / Shift / Step / HeadLookup / HeadMask — the policy
//  dimensions the five sites disagree on (D1..D5).
//  match_forward()        — F1, F2, F3
//  find_enclosing_angle() — W1, W2, W3, W4
//  skip_angle_span_back() — S5 (raw prefold tokens)
//  Each caller passes its OWN named policy constant (kFwd* / kBack*
//  below), so the consolidation is a pure refactor.

#include "parser/ast.h"

#include <cstddef>
#include <vector>

namespace angle {

// What terminates a scan. See DECISION TABLE A/B row "stops at".
enum class Boundary {
    None,       // scan the whole sibling list          (F1)
    OpenStmt,   // stop at `;` or `{`                    (W1, W2, W5)
    FullStmt,   // stop at `;`, `{` or `}`               (F2, F3, W3, W4)
};

// How a `>>` token is counted. See DECISION TABLE A/B row "`>>`".
enum class Shift {
    Split,      // closes two levels; leftover `>` reported (F1)
    Abandon,    // closing on a `>>` gives up the scan      (F2)
    Close,      // closing on a `>>` is a clean close       (F3)
    Ignore,     // not counted at all                       (W1, W2, W5)
    Count,      // counted exactly (+= 2 backward)          (W3, W4, S5)
};

// How a backward walk steps through the sibling list (D4).
enum class Step {
    Raw,          // raw index `--k`, tombstones skipped     (W1, W2, W4, W5)
    PrevAlive,    // raw counter, but each read is
                  // `peek(p, k, -1)` — bug-compatible with
                  // binary-op's closer walk, which revisits
                  // an alive node once per tombstone in
                  // front of it and double-counts its `>`   (W3)
};

// How the node in front of the located `<` is fetched (D4).
enum class HeadLookup {
    None,   // don't look                                    (W5)
    Raw,    // `peek(p, k - 1)` — nullptr on a tombstone      (unused)
    Alive,  // nearest alive predecessor                (W1 (#978), W2–W4)
};

// Which node kinds in front of a `<` count as a template-name head (D3).
struct HeadMask {
    bool name_ref = false;
    bool qualified_name = false;
    bool template_id = false;
    bool splice_expr = false;
    bool template_kw = false;    // `template < … <`
    bool named_cast_kw = false;  // static_cast / dynamic_cast / …
};

struct FwdPolicy {
    Boundary boundary;
    Shift shift;
};

struct BackPolicy {
    // 0 — look for an `<` that nothing to our right matched.
    // 1 — we just stepped left off a `>`; look for ITS partner.
    int start_depth;
    Boundary boundary;
    Shift shift;
    Step step;
    HeadLookup head;
};

// ---- per-site policies (names match the decision tables) ----

// F1 — template-id-typed's own close search. Boundary::None: the scan
// deliberately runs past `;` / `{`; see the POLICY note in table A.
inline constexpr FwdPolicy kFwdTemplateIdClose{Boundary::None, Shift::Split};
// F2 — binary-op's `>::` lookahead. A `>>` abandons the scan.
inline constexpr FwdPolicy kFwdBinaryOpScopeAhead{Boundary::FullStmt,
                                                  Shift::Abandon};
// F3 — binary-op's CB-44 comma / CB-48 call-paren probe. A `>>` counts
// as a clean close (no split awareness).
inline constexpr FwdPolicy kFwdBinaryOpArgList{Boundary::FullStmt,
                                               Shift::Close};

// A `<` with no closing angle in this statement is a comparison, so
// a following builtin functional cast / unary operand may fold (#2125, #905).
inline constexpr FwdPolicy kFwdExpressionAngle{Boundary::FullStmt, Shift::Split};

// W1 — template-id-typed's `unambig_leading` walk. The head read is
// `Alive` since #978: a tombstone left by an earlier fold (notably
// `qualified-name` on `ns :: vector`) is not a "missing head".
inline constexpr BackPolicy kBackTemplateIdLeading{
    0, Boundary::OpenStmt, Shift::Ignore, Step::Raw, HeadLookup::Alive};
// W2 — binary-op's higher-precedence-defer escape hatch.
inline constexpr BackPolicy kBackBinaryOpPrecedence{
    0, Boundary::OpenStmt, Shift::Ignore, Step::Raw, HeadLookup::Alive};
// W3 — binary-op's template-call-closer defer (starts from a `>`).
inline constexpr BackPolicy kBackBinaryOpCloser{
    1, Boundary::FullStmt, Shift::Count, Step::PrevAlive, HeadLookup::Alive};
// W4 — func-call's `Tmpl<args> name(args)` declarator defer.
inline constexpr BackPolicy kBackFuncCallDeclarator{
    1, Boundary::FullStmt, Shift::Count, Step::Raw, HeadLookup::Alive};
// W5 — pointer-type's "inside an unfolded template-arg list?" gate.
inline constexpr BackPolicy kBackPointerTypeInTemplate{
    0, Boundary::OpenStmt, Shift::Ignore, Step::Raw, HeadLookup::None};
// A typename-specifier inside a named template argument list, including
// nested arguments and later bases in a base-specifier-list.
inline constexpr BackPolicy kBackTypenameArgument{
    0, Boundary::FullStmt, Shift::Count, Step::Raw, HeadLookup::Alive};

// ---- head-kind masks (D3) ----

inline constexpr HeadMask kHeadTemplateIdLeading{
    /*name_ref=*/true, /*qualified_name=*/true, /*template_id=*/false,
    /*splice_expr=*/true, /*template_kw=*/true, /*named_cast_kw=*/true};
inline constexpr HeadMask kHeadNameOrQualified{
    true, true, false, false, false, false};
inline constexpr HeadMask kHeadNameQualifiedOrTemplateId{
    true, true, true, false, false, false};
// W4' (#2164) — `closes_template_head` below: only the `template`
// keyword — the `>` closes a still-unfolded TEMPLATE-HEAD (a default
// that needs the expression rules, `class X = decltype(1)` /
// `int N = sizeof(T)`, keeps template-param-list from folding first).
// Asked by func-call, binary-op, pointer-type, reference-type,
// qualified-type-const and typename-prefix wherever they read a `>` to
// their left as an operator or a template-id close.
inline constexpr HeadMask kHeadTemplateHead{
    /*name_ref=*/false, /*qualified_name=*/false, /*template_id=*/false,
    /*splice_expr=*/false, /*template_kw=*/true, /*named_cast_kw=*/false};

// ---- primitives ----

struct Match {
    bool matched = false;
    std::size_t close_idx = 0;   // raw index of the closing `>` / `>>`
    bool split_close = false;    // closer was `>>`, one `>` left over
    bool saw_top_comma = false;  // a `,` at the outermost arg level
};

// Forward scan for the `>` that closes the `<` at raw index `lt_idx`.
// The scan starts one slot past `lt_idx` at depth 1 and skips
// tombstones.
Match match_forward(const Node& p, std::size_t lt_idx, const FwdPolicy& pol);

struct Enclosing {
    bool found = false;
    std::size_t lt_idx = 0;      // raw index of the `<` we stopped on
                                 // (Step::PrevAlive: the loop counter)
    const Node* head = nullptr;  // node in front of it, per HeadLookup
};

// Backward walk from `from` (exclusive) for the `<` described by
// `pol.start_depth`. See DECISION TABLE B.
Enclosing find_enclosing_angle(const Node& p, std::size_t from,
                               const BackPolicy& pol);

// Does `head` name a template per `mask`? Null head → false.
bool head_matches(const Node* head, const HeadMask& mask);

// #2164 — does the `>` at raw index `gt_idx` close a still-unfolded
// TEMPLATE-HEAD (`template < … >`)? Walk W4 from it (start_depth 1,
// stops at `;` / `{` / `}`, `>>` counted) and require the `template`
// keyword in front of its `<` (kHeadTemplateHead). Decl-scope parents
// only (Root / NamespaceBody / ClassBody — a template-head cannot open
// anywhere else; inside a ParenGroup the `<` / `>` are comparisons).
// [temp.param]/15: the first non-nested `>` ends the
// template-parameter-list, and [temp.pre]/1: a declaration follows —
// so that `>` is never a relational operator and the `Name ( … )`
// after it is never a call.
bool closes_template_head(const Node& p, std::size_t gt_idx);
// The decl-specifier position of an NTTP, excluding its default.
bool starts_template_parameter(const Node& p, std::size_t i);
// `int* (T)` in `D<T, int*(T)>`, `T& (U) const` in `D<T&(U) const>`: the type
// at `i` and the ptr-operator behind it are the return type of a function type.
// `T * (U)` alone may be a product.
bool ptr_operator_in_template_argument(const Node& p, std::size_t i);

// ------------------------------------------------------------
//  COMMA CONTEXT — three predicates, one judgement (#482)
// ------------------------------------------------------------
// "What does this `,` separate?" is asked at two different
// granularities, and both answers used to be hand-rolled in the rule
// that needed them. They live here TOGETHER so a change to one is made
// in sight of the other:
//
//   in_expression_paren(p)          — the shared premise. Is this
//        ParenGroup an expression context at all? Both predicates below
//        are false outside one, and neither may be read as evidence in
//        a declarator's param list.
//
//   comma_is_call_separator(p, at)  — PAREN-level, asked by the angle
//        disambiguator (S1/C2, S2/F3). "The span `<…,…>` I am looking
//        at sits in this paren; is the paren's comma an argument
//        separator, so the comparison reading `(x < A), (B > name)`
//        also parses?" Evidence: a declarator-shaped slot after the
//        closing `>`.
//
//   in_argument_slot(p, i)          — SLOT-level, asked by `comma-expr`
//        (#274). "Can slot `i` hold anything but an argument?"
//        Evidence: the slot is first, or the live slot in front of it
//        is a `,` or an operator no callee could end with.
//
// They are NOT interchangeable and neither implies the other: the
// paren-level one is about a comma that has already been seen inside an
// angle span, the slot-level one is about the position a `(…)` group
// occupies among its siblings. What they must not do is disagree about
// the premise — hence the single `in_expression_paren`.
//
// Is `p` a parenthesised EXPRESSION context — a call-argument list —
// rather than a declarator param-list? Inside one, a top-level `,`
// between a `<` and a `>` may be the ARGUMENT separator, so it is not
// evidence of a template-arg list (#228; signal C2 in table C).
//
// The discriminator is prefold's `is_pack` flag, which close_frame
// (parser.cpp) sets exactly on the declarator silhouettes — `Type Name
// (`, `operator@(`, `operator()(` — at decl scope (CB-104 / CB-191 /
// CB-194). A ParenGroup without it is a call, an `if` / `while`
// condition, a `for` header or a plain grouping paren.
bool in_expression_paren(const Node& p);

// #228 — given a `<…>` span in `p` closing at `close_idx`, is its
// top-level comma the ARGUMENT separator of a call rather than a
// template-argument separator? True only when both readings actually
// parse: an expression paren (in_expression_paren) AND a
// declarator-shaped slot after the `>`, so the span reads either as
// `Tmpl<A,B> name` or as `(x < A), (B > name)`.
//
// A `(` after the `>` does NOT qualify — `scale<sec, milli>(2)` has no
// comparison reading (CB-48) — and neither does `&` / `*` / `::` / `;`.
// template-id-typed and binary-op MUST agree on this predicate: one
// declines to fold the template-id and the other has to be willing to
// fold the two comparisons, or nothing folds at all.
bool comma_is_call_separator(const Node& p, std::size_t close_idx);

// #3242 — does the `<` at raw index `lt_idx`, after a name, PROVABLY open a
// template-argument list, whatever stands between it and its `>`? Yes when
// the comparison reading has no right operand: the token after the `>`
// cannot begin one (`;`, `,`, `::`, `==`, a closing group, `{`), or the
// name starts a declaration outside a block (`B<1 | 2> b;`). binary-op
// asks it for an operator that binds looser than `<`: without it
// `B < 1` folds first and `| 2 >` is stranded. False means undecided.
bool proven_argument_list(const Node& p, std::size_t lt_idx);

// Must a prefix operator in front of the name before `lt_idx` wait for a
// template-id? Yes when the `<` has a `>`, unless a bare operand follows it:
// `!x < y > z` is `((!x) < y) > z`. A `>>` may close an outer list as well,
// `X<&vt<1>> x;`, and keeps the answer.
bool prefix_operand_is_template_id(const Node& p, std::size_t lt_idx);

// #274 / #634 / #1722 — is slot `i` of `p` a position that can ONLY
// hold a call ARGUMENT? True when it is the first live slot, when the live
// slot in front of it is a `,`, or when that slot is an operator token
// that no callee could ever end with (the `:` of `(c ? 0 : (0, 1))`,
// the `+` of `(1 + (0, 1))`). A callee — or a declarator's `(*g)` —
// would occupy the slot otherwise, so `(f)(a, b)` and
// `int (*g)(int, int)` are both excluded.
//
// Only meaningful inside an `in_expression_paren`; `comma-expr`, the
// one caller, gates on that first. See the COMMA CONTEXT note above
// for how this differs from `comma_is_call_separator`.
bool in_argument_slot(const Node& p, std::size_t i);

// S5 — prefold. `at` is the index of a `>` / `>>` in a RAW token
// vector; returns the index of the matching `<`, or SIZE_MAX when the
// span doesn't close. This is the only matcher that counts `>>`
// correctly, and it is deliberately NOT expressed through the
// Node-based helpers above: at prefold time there is no alive/tombstone
// notion and no folded node kinds.
std::size_t skip_angle_span_back(const std::vector<NodePtr>& sibs,
                                 std::size_t at);

}  // namespace angle
