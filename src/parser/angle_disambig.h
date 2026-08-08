#pragma once

// ============================================================
//  angle_disambig — the ONE `<` template-arg-vs-comparison
//  decision, shared by every rule that has to make it (#318).
// ============================================================
//
// STATUS: stage 1 (characterization) — this header currently carries
// the decision table only. Nothing includes it yet; the five sites
// still run their private copies. Stage 2 extracts the primitives
// declared at the bottom and makes each site delegate, keeping its
// current quirks as NAMED POLICY constants. Do not "simplify" a
// policy away without re-reading the evidence line attached to it.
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
//  head lookup   | RAW k-1      | alive     | alive     | alive     | none —
//                | (null on a   | (pk loop) | (peek     | (j loop)  | any
//                |  tombstone)  |           |  k-1,-1)  |           | unmatched
//                |              |           |           |           | `<` counts
//  head kinds    | NameRef,     | NameRef,  | NameRef,  | NameRef,  | (n/a)
//   accepted     | QualifiedName| Qualified | Qualified | Qualified |
//                | SpliceExpr,  | Name      | Name,     | Name      |
//                | `template`kw,|           | TemplateId|           |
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
//  → POLICY HeadLookup::Raw (W1): `peek(p, k - 1)` — 2-arg form on a
//        computed index, i.e. the documented tombstone hazard
//        (rule_helpers.h:239). A prior firing immediately left of the
//        enclosing `<` silently drops the nested-template-id signal.
//        This is the single most likely cause of "the same source
//        parses differently depending on what fired earlier".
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
//        UNSOUND — root cause of #228. Rationale in-code is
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
//
//   C3 empty_args (`Foo<>`), #143 — SOUND: `a < > b` has no operand
//        between the two operators.
//
//   C4 unambig_trailing — the alive node after the closing `>`:
//        a) nothing at all AND parent is ParenGroup / ParenExpr
//           (`static_assert(Tmpl<S>)`) — SOUND.
//        b) NameRef / QualifiedName  — UNSOUND, root cause of #227:
//           `a < b > c` is a legal relational chain.
//        c) OperatorName (CB-45) — SOUND in practice: `operator@`
//           cannot continue a comparison.
//        d) ParenExpr / ParenGroup, but ONLY when the head is a
//           QualifiedName (CB-48). Deliberately narrower than (b);
//           NameRef heads are left to template-id-ambig. This is the
//           model the #227 fix should follow for (b).
//        e) punctuator in { :: ; = , ) * & && || == != <= >= }
//           `*` and `&` are UNSOUND (#227's `a < b > *c` case);
//           the rest are sound (none can lead an expression).
//
//   C5 unambig_leading — the alive node before the head:
//        `requires` kw, `!`, struct/class/union kw, `:`,
//        public/private/protected/virtual kw, `.` / `->`
//        ([temp.names]/3 makes the member case genuinely
//        unambiguous, CB-138), or W1 reporting an enclosing
//        template-arg list. All SOUND — each is a position where the
//        grammar admits no expression.
//
//  Ranking for stage 3: C4(b), C4(e for `*`/`&`) and C2 are the three
//  unsound signals. C4(b)+C4(e) → #227, C2 → #228.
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
//  D4  Tombstone discipline differs: W1 raw, W3 mixed (double-counts),
//      W2/W4 alive-aware, F3's after-close read raw.
//  D5  Only W4 has a parent-kind gate; only S5 has a lookback cap.
//  D6  S1 is the only site that ever COMMITS. The other four only
//      defer, which is why every unsound signal in Table C is
//      unrecoverable: no later rule is given the chance to disagree.
//
// ------------------------------------------------------------
//  Stage-2 API sketch (implemented in angle_disambig.cpp)
// ------------------------------------------------------------
//  Boundary        — which tokens terminate a scan (D1)
//  Shift           — how `>>` is counted (D2)
//  HeadMask        — which node kinds count as a template-name head (D3)
//  match_forward() — F1/F2/F3
//  find_enclosing_angle() — W1..W5
//  Each caller passes its OWN policy triple, so stage 2 is a pure
//  refactor; stage 3 changes the policies, one commit per divergence.

namespace angle {

// What terminates a scan. See DECISION TABLE A/B row "stops at".
enum class Boundary {
    None,       // scan the whole sibling list         (F1)
    OpenStmt,   // stop at `;` or `{`                   (W1, W2, W5)
    FullStmt,   // stop at `;`, `{` or `}`              (F2, F3, W3, W4)
};

// How a `>>` token is counted. See DECISION TABLE A/B row "`>>`".
enum class Shift {
    Split,      // closes two levels; leftover `>` reported (F1)
    Abandon,    // closing on a `>>` gives up the scan      (F2)
    Close,      // closing on a `>>` is a clean close       (F3)
    Ignore,     // not counted at all                       (W1, W2, W5)
    Count,      // counted exactly (+=2 backward)           (W3, W4, S5)
};

// Which node kinds in front of a `<` count as a template-name head.
struct HeadMask {
    bool name_ref = false;
    bool qualified_name = false;
    bool template_id = false;
    bool splice_expr = false;
    bool template_kw = false;    // `template < … <`
    bool named_cast_kw = false;  // static_cast / dynamic_cast / …
    bool any = false;            // W5: no head check at all
};

}  // namespace angle
