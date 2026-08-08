# Task #318 — one `<` disambiguator for the parser (progress log)

Branch: `refactor/318-angle`. Hand-off log; read this first.

## Stage status — ALL FOUR STAGES DONE (session 1)

| Stage | What | State |
|---|---|---|
| 1 | Characterization doc (`src/parser/angle_disambig.h`) | done — `f3c05c1` |
| 2 | Behavior-preserving consolidation, 5 slices | done |
| 3 | Divergence fixes: #227 `8aed0d5`, #228 `5ac4bf8` | done |
| 4 | docs/maps/parser.md + header sync | done |

Final state: `make -j8` clean, `tests/run-unit.sh` **1150 pass / 0 fail**,
full `tests/run-std.sh` **780 pass / 0 fail**, no pre-existing golden
modified in any commit. Both acceptance repros now match g++.

## Commits

```
f3c05c1 stage 1 — characterization doc (five decision tables, D1-D6)
b248e90 stage 2 — shared matcher + pointer-type (W5)
19fbf81 stage 2 — func-call (W4)
b48e326 stage 2 — binary-op (F2, W2, F3, W3); -121/+40 lines
74a2f7f stage 2 — template-id-typed (F1, W1)
062c14f stage 2 — prefold (S5)
0b1b7c7 progress log
8aed0d5 fix #227 — `a < b > c` after `return`
5ac4bf8 fix #228 — `f(a < b, c > d)` as two call arguments
c202cb1 docs — parser map hotspots + landmines
847d365 docs — refresh drifted file:line anchors
1483096 docs — sync the header's decision tables with what landed
```

## What the module looks like now

`src/parser/angle_disambig.{h,cpp}` — the header comment IS the
reference document (tables A–D, divergences D1–D6, Remaining R1–R4).
Three primitives: `match_forward` (F1/F2/F3), `find_enclosing_angle`
(W1–W4), `skip_angle_span_back` (S5, raw prefold tokens), plus the two
#228 predicates `in_expression_paren` / `comma_is_call_separator`.
Each site passes a named policy constant (`kFwd*`, `kBack*`, `kHead*`).

No hand-rolled angle depth walk remains in any of the five sites —
check with:
`grep -n 'PunctuatorId::Less\|depth' src/parser/rules/{template_id_typed,binary_op,func_call,pointer_type}.cpp src/parser/parser.cpp`

## Behavioural differences between the old copies (the expensive part)

Full tables live in the header. Summary — **do not re-derive this**:

- **D1** statement-boundary set differed three ways: none (F1) /
  `;` `{` (W1, W2, W5) / `;` `{` `}` (F2, F3, W3, W4). All preserved.
- **D2** `>>` handling differed four ways: split (F1) / abandon (F2) /
  clean-close (F3) / ignored (W1, W2, W5). Only S5 (prefold) is
  arithmetically correct. All preserved as `Shift::*` policies.
- **D3** accepted template-head kinds differed five ways. Only W1 knows
  about `SpliceExpr`, the `template` keyword and the named casts.
- **D4** tombstone discipline: W1's head lookup is RAW (null on a
  tombstone → signal silently dropped); W3 mixes a raw counter with an
  alive-relative read and can double-count a `>` (`Step::PrevAlive`
  exists only to reproduce that); F3's after-close read is raw.
  W2/W4 are correct. All preserved — see R3.
- **D5** only W4 has a parent-kind gate (CB-129; without it func-call
  declines every call in `if (y < 0 && x > f())`); only S5 has a
  32-slot lookback cap. Both stayed at their callsites.
- **D6** template-id-typed is the ONLY site that commits; the other
  four only defer. That is why an unsound committing signal was
  unrecoverable by any later rule.

## Stage-3 findings (read before touching this again)

1. **`is_pack` is the only local signal that separates a call-argument
   list from a param list**, and it was incomplete: a template-id
   return type (`duration<Rep, Period> abs(duration<Rep, Period> d)`)
   leaves a raw `>` where close_frame's CB-194 check expected a type.
   Fixed by skipping the matched span (shared matcher). There is NO
   information inside the ParenGroup that distinguishes
   `cmp(a<b, c>d)` from `abs(duration<Rep,Period> d)` — their child
   lists are token-for-token the same shape. Any future attempt to do
   this without prefold context is wasted effort.
2. **Two guards keep that prefold widening safe**, both with evidence:
   - no `*`/`&`/`&&` hop before the `>` — otherwise a concept body's
     `Cls<T> && __is_empty(T)` hops the `&&`, lands on `Cls<T>`'s `>`,
     and the intrinsic call becomes a ParamList, dropping the whole
     ConceptDecl (breaks tree_interp/constraint_concept_id_subsumption);
   - no default argument in the paren — otherwise std/regex's
     four-parameter `regex_replace` overloads fold for the first time
     and the call then Placeholders in the defaulted-parameter path
     (breaks std/regex/replace_basic). That is a bug OUTSIDE
     src/parser/; the clause should be dropped once it is fixed (R4).
3. **The `=` leading-context veto does not work** (R1): it fixes
   `int x = a < b > c;` but regresses tree_interp/var_template_recursive
   (`constexpr int fact = fact<(N-1)> * N;` needs the trailing-`*`
   signal after an `=`) and rewrites parser/ambig_template_id_vs_compare.
   Tried, measured, reverted — do not retry as-is.
4. **binary-op and template-id-typed must agree** about a comma inside
   `<…>`. If only one withdraws, nothing folds and the statement
   Placeholders. Both call `angle::comma_is_call_separator`.

## Unrelated bugs found on the way (not fixed — no drive-bys)

- `int c = 0, *pc = &c;` — a pointer declarator after a plain one in a
  multi-declarator statement folds as an ExprStmt `*pc = &c` with a
  stray `,`, and Placeholders. Pre-existing (reproduces on the stage-1
  binary). Reported on #318.
- std/regex's four-parameter `regex_replace` overloads Placeholder once
  they fold (R4 above). Reported on #318.

## Verification harness (reuse it)

- `/tmp/a318/cpplet-base` — binary built from the stage-1 commit.
  Rebuild via `git stash -u && make -j8 && cp cpplet <path> && git stash pop`.
- `/tmp/a318/statdiff.sh` — `CPPLET_PARSER_STATS=1` over 40 std + 40
  parser-golden inputs with both binaries, diffed. Printed
  `STATS IDENTICAL` for all five stage-2 slices. After stage 3 it shows
  a uniform +3 apps / −2.5k apply_calls per std input — the newly
  recognised declarators folding one pass earlier, which is the
  intended effect.
- Timings on this box (8 cores): `make -j8` ~25s, `tests/run-unit.sh`
  ~11s, full `tests/run-std.sh` ~2m35s. The std suite is CHEAP here.

## If there is a next session

The task's four stages are complete. Remaining work is R1–R4 in
`src/parser/angle_disambig.h`, all recorded as a comment on #318. R1
and R2 need the `Ambiguous`-node route (record both readings, let the
resolver pick) rather than another leading-context heuristic; R4 is a
defaulted-parameter bug outside the parser.
