# Task #318 — one `<` disambiguator for the parser (progress log)

Branch: `refactor/318-angle`. Hand-off log; read this first.

## Stage status

| Stage | What | State |
|---|---|---|
| 1 | Characterization doc (`src/parser/angle_disambig.h`) | **done** (session 1) |
| 2 | Behavior-preserving consolidation | **done** (session 1, 5 slices) |
| 3 | Divergence fixes (#227, #228) | in progress |
| 4 | docs/maps/parser.md | not started |

Stage-2 slices (each: build + unit 1148 + full std 780 + stats-identical,
zero golden changes):
`b248e90` pointer-type W5 · `19fbf81` func-call W4 ·
`b48e326` binary-op F2/W2/F3/W3 · `74a2f7f` template-id-typed F1/W1 ·
`062c14f` prefold S5.

There is no hand-rolled angle depth walk left in any of the five sites
(`grep -n 'PunctuatorId::Less\|depth' src/parser/rules/{template_id_typed,
binary_op,func_call,pointer_type}.cpp src/parser/parser.cpp` shows only
policy callsites and comments). binary_op.cpp lost 121 lines, gained 40.

## Verification harness (reuse it)

- Reference binary: `/tmp/a318/cpplet-base` (built from the stage-1
  commit). Rebuild after stage 3 lands if you want a new baseline.
- `/tmp/a318/statdiff.sh` — runs `CPPLET_PARSER_STATS=1` over 40 std +
  40 parser-golden inputs with both binaries and diffs the counts.
  Printed `STATS IDENTICAL` for all five stage-2 slices.
- Timings on this box (8 cores): `make -j8` ~25s, `tests/run-unit.sh`
  ~11s, full `tests/run-std.sh` ~2m35s. The std suite is CHEAP here —
  run it on every slice as the task requires.

## Baselines (verified session 1, 2026-08-08)

Both acceptance repros still reproduce exactly as filed:

```
/tmp repro 227:  int main(){int a=5,b=2,c=0; return a<b>c;}
  --dump-ast → VarDecl(TemplateId(a,<b>), NameRef c)   [after `return`]
  --execute  → "statement kind not yet supported: Placeholder", exit 1
  g++        → exit 0

/tmp repro 228:  int cmp(bool,bool); ... return cmp(a<b,c>d);
  --dump-ast → NameRef cmp, ParenGroup(ParamList(ParamDecl(
                 TemplateId(a,<b,c>), NameRef d)))   — no CallExpr
  --execute  → Placeholder, exit 1
  g++        → exit 3
```

## Where the five copies live (verified file:line, session 1)

| Site | File | Angle logic |
|---|---|---|
| S1 | rules/template_id_typed.cpp | F1 forward matcher (66-84), arg loop (94-143), signals (161-245 / 253-378), W1 back-walk (318-377) |
| S2 | rules/binary_op.cpp | F2 `>::` lookahead (99-127), W2 (245-274), F3 CB-44 (311-367), W3 (382-411) |
| S3 | rules/func_call.cpp | W4 (160-195) |
| S4 | rules/pointer_type.cpp | W5 (279-295) |
| S5 | parser.cpp | `detect_class_head_raw` backward span skip (104-119); feeds `is_pack` at 327 |

Rule priority (array index in `all_rules()`, spike_rules.cpp):
pointer-type 93 · template-id-typed 160 · template-id-ambig 164 ·
func-call 204 · binary-op 295. **Lower index fires first**, so S1 gets
first refusal on nearly every `<` and the later sites only ever see the
ones it declined.

## Behavioural differences between the copies

The full decision tables (A: forward matchers, B: backward walks,
C: S1's committing signals, D: the prefold detector) are the header
comment of `src/parser/angle_disambig.h`. Summary of what diverges —
**this is the expensive knowledge, do not re-derive it**:

- **D1** statement-boundary set differs three ways: none (F1) /
  `;` `{` (W1, W2, W5) / `;` `{` `}` (F2, F3, W3, W4).
- **D2** `>>` handling differs four ways: split (F1) / abandon (F2) /
  clean-close (F3) / ignored (W1, W2, W5). Only S5 (prefold) is
  arithmetically correct (`+= 2`).
- **D3** accepted template-head kinds differ five ways. Only W1 knows
  about `SpliceExpr`, the `template` keyword and the named-cast
  keywords, so a nested template-id inside `static_cast<vector<int>>`
  is "unambiguous" to S1 and invisible to S2/S3/S4.
- **D4** tombstone discipline differs: W1 head lookup is RAW
  (`peek(p, k-1)` → null on a tombstone, silently drops the signal);
  W3 mixes a raw loop counter with an alive-relative read and can
  double-count a `>`; F3's after-close read is raw. W2/W4 are correct.
- **D5** only W4 has a parent-kind gate (Root/NamespaceBody/Block/
  ClassBody, CB-129 — needed so `if (y < 0 && x > foo())` still folds
  its call); only S5 has a lookback cap (32 raw slots).
- **D6** S1 is the ONLY site that ever commits to a TemplateId. The
  other four only defer. That is why every unsound signal in table C
  is unrecoverable — no later rule gets a chance to disagree.

Unsound committing signals (stage-3 targets):
- **C2** `multiple_args` → #228. binary-op's F3 encodes the same
  belief (`closed && saw_comma → defer`), so a fix must touch both.
- **C4(b)** trailing NameRef/QualifiedName → #227.
- **C4(e)** trailing `*` / `&` → #227's `a < b > *c` form.
- The sound model to copy is **C4(d)** (CB-48): commit on a trailing
  ParenGroup/ParenExpr only for a `QualifiedName` head, and leave
  `NameRef` heads to `template-id-ambig`.

## Next session

Stage 2. Add `src/parser/angle_disambig.cpp` implementing
`match_forward()` / `find_enclosing_angle()` against the
`Boundary` / `Shift` / `HeadMask` policy triple already declared in
the header, then convert the sites one slice at a time, in this order
(cheapest blast radius first): S4 (W5) → S3 (W4) → S2 (W2, W3, F2, F3)
→ S1 (W1, F1). S5 needs a raw-token overload (it walks
`std::vector<NodePtr>` prefold frames, not a Node child list) — do it
last or leave it sharing only the depth arithmetic.

Gates per slice: `make -j8`, `tests/run-unit.sh` (ZERO golden changes),
full `tests/run-std.sh`. Also diff `CPPLET_PARSER_STATS=1` rule-firing
counts before/after on a template-heavy input — a count shift on an
unchanged input is a red flag even when tests pass.
