# src/parser — the rule-rewriting parser

Tokens in, AST out. There is no recursive-descent grammar and no
parser generator here: the parser wraps the token stream in one flat
`Root` node and then **rewrites the tree in place** until it stops
changing. A "grammar rule" is a small object that matches a run of
sibling children and replaces it with one higher-level node.

Where this sits in the compiler: `lex → PARSE → scopes/lookup →
resolve/instantiate → lower → interpret`. See the pipeline map in
`CLAUDE.md` and `docs/pipeline-inventory.md`; the caller is
`Compiler::run_pipeline` (src/compiler.cpp).

Deep reference for anyone about to change behaviour:
**[docs/maps/parser.md](../../docs/maps/parser.md)** — entry points
with file:line anchors, the invariant/landmine list, hotspots. This
README is the orientation layer: what the pieces are, how to run
them, how to add a rule.

---

## Entry point and the three phases

`parse_tokens_spike(tokens, ParserOptions)` (parser.h:66,
implementation in parser.cpp) builds the flat `Root` and runs a
three-phase `Pipeline` (pipeline.h). Each phase mutates the tree in
place; no phase rewinds.

| # | Phase | Code | What it does |
|---|-------|------|--------------|
| 0 | flat passes | parser.cpp (`parse_tokens_spike`), gnu_words.cpp, angle_roles.cpp, specifier_order.cpp | On the tokens themselves: GNU words that say nothing leave the program, every `<` gets its role, and the decl-specifiers of each declaration come into one order. The rules rely on it. |
| 1 | `PreFoldPhase` | parser.cpp (`prefold_groups` / `close_frame`) | One O(N) sweep turns raw `(` `[` `{` punctuation into `ParenGroup` / `BracketGroup` / `Block` / `ClassBody` nesting, and pre-tags ambiguous `(` groups with the decl-context "silhouettes" (class head, `Type Name (`, ctor head). |
| 2 | `SkeletonPhase` | skeleton.cpp + skeleton_compose.cpp + skeleton_decls.cpp | Bottom-up walk: canonicalise leaves (`TokenId`→`NameRef`, type keyword→`BuiltinType`, literals), compose types in a fixed priority order, then fold unambiguous declarations at decl scope (`Root` / `NamespaceBody` / `ClassBody` only — **not** inside a `Block`). |
| 3 | `RuleFixpointPhase` | driver.cpp (`TreeRewriter`) over spike_rules.cpp | The general rule engine: post-order walk, level-local priority-first fixpoint per container, repeated until a whole pass changes nothing. Carries everything the skeleton can't decide locally — expressions, statements, the genuinely ambiguous shapes. |

The split is structural, not historical: the skeleton owns the
syntactically unambiguous parts of C++ (declaration structure, type
composition), the rule engine owns the parts that need deferred
resolution (`(T)*x` cast-vs-multiply, `a<b,c>(d)` template-id-vs-
comparison).

The grouped-declarator composer can also produce a function declaration
while composing its nested return type, including a block-scope prototype.
The general declaration walk described above still excludes blocks.

Both phase 2 and phase 3 install a firing through the *same* commit
path, `commit_rule_result` (rule.h) — mutate the pivot, tombstone the
consumed window, splice `trailing` / `trailing_extra` (#320). Don't
add a second one.

---

## File layout

| File | Role |
|---|---|
| `parser.h` / `parser.cpp` | Public entry point, `ParserOptions`, the depth/pass caps, the pre-fold phase, the phase assembly, the stats block. |
| `pipeline.h` | Minimal `Phase` / `Pipeline` framework (an ordered list of tree transforms). |
| `ast.h` / `ast.cpp` | `Node`, `NodePayload`, `ChildList`, node kinds, `--dump-ast` printing, tu-order numbering. |
| `driver.h` / `driver.cpp` | `TreeRewriter` — the rule dispatcher: `accepts_*` bitmaps, the post-order walk, `scan_rule_in_block`, the outer fixpoint. |
| `rule.h` | `Rule` base class, `RuleResult`, and the single commit path. |
| `rule_helpers.h` | Shared read-only helpers every rule may use: `peek` / `peek_prev_alive` / `peek_next_alive`, `is_kw` / `is_punct`, kind classifiers, `op_precedence`, the vexing-declarator predicate. |
| `rules/` | 104 `.cpp` files, one grammar rule family each, plus `all.h` (the `make_*_rule()` factory declarations) and `RULE_LOGIC.md` (the `*_logic::try_match` extraction contract). |
| `spike_rules.cpp` | The registry: `build_rules()` lists every rule **in priority order**; `spike_rules()` returns the main-fixpoint subset. |
| `skeleton.h` / `skeleton.cpp` / `skeleton_compose.cpp` / `skeleton_decls.cpp` / `skeleton_internal.h` | Phase 2. |
| `angle_roles.h` / `angle_roles.cpp` | Runs before prefold: marks each `<` whose name the file declares only as a template, or only as something else ([temp.names]/3), and the `>` that closes it. What it marks is settled; the rest goes to `angle_disambig`. |
| `pending_operand.h` | "Does this operand / declarator still wait for a marked list?" — asked by the operator, call, member and declarator rules. |
| `angle_disambig.h` / `angle_disambig.cpp` | The **only** place that decides, for a `<` that `angle_roles` left undecided, whether it opens a template argument list or is a comparison (#318). Its header comment is a reference document (decision tables A–D). |

Not in this directory but part of "parsing" in practice: the
post-parse rescue pass `semantics::parser_rescue`
(src/semantics/parser_rescue.cpp), which runs immediately after
`parse_tokens_spike`.

---

## Rules

* **Priority is registration order** in `build_rules()`
  (spike_rules.cpp). A higher-priority rule's match anywhere in the
  tree beats a lower-priority rule's match. The file's head comment
  explains each priority group.
* Two registration verbs, and the choice rides the **call site**, not
  the rule's name (#319): `rs.add()` enrols a rule in the main
  fixpoint; `rs.skeleton_only()` constructs it (so it keeps its place
  and rationale in the priority list) and drops it, because the
  skeleton composer covers that shape completely. Leaf-conversion
  rules are dropped automatically via `is_leaf_conversion()`.
* Some factories in `rules/all.h` are deliberately not registered:
  `paren-group`, `bracket-group` and `block`
  were replaced by the pre-fold sweep, and
  `func-type-template-arg-composer` and `grouped-declarator` are
  instantiated only by the skeleton composer (skeleton_compose.cpp).
* The skeleton composer keeps its **own** ordered array of composer
  rules (`compose_types_at_scope`, skeleton_compose.cpp) — a
  hand-maintained mirror of the same priority intent. Nothing checks
  the two agree.
* Larger rules are split into a pure `<rule>_logic::try_match`
  function plus a thin dispatcher wrapper, so the skeleton can call
  the detection logic directly. Contract:
  [`rules/RULE_LOGIC.md`](rules/RULE_LOGIC.md).

### Adding a rule

1. Write `rules/<name>.cpp`: a `Rule` subclass in an anonymous
   namespace plus a `make_<name>_rule()` factory. Extract a
   `*_logic::try_match` if the body is large (see RULE_LOGIC.md).
2. Declare the factory in `rules/all.h`. The Makefile globs
   `src/**/*.cpp`, so no build-file edit is needed.
3. Register it in `build_rules()` **at the right priority position** —
   that placement is the design decision, not an afterthought.
4. Declare the dispatcher filters on the wrapper (`accepts_first_kind`,
   `accepts_parent_kind`, `lookforward`, …). They are materialized
   into bitmaps once at `TreeRewriter` construction; a filter narrower
   than what `apply()` actually matches means the rule silently never
   fires at those positions. Only the reverse is checked — an
   `#ifndef NDEBUG` assert in driver.cpp trips when a rule fires at a
   position its own filters reject, and the default build does not
   define `NDEBUG`, so that check is live.
5. Add a golden under `tests/unit/parser/` (see Testing). While
   developing, `rule-probe --rule=<name>` (below) runs the fixpoint
   with only your rule enabled, so a firing you don't expect is
   attributable immediately.

---

## What the parser does *not* do

* **It does not report syntax errors.** Exactly two fatals exist, and
  both mean "the tree is unfinished, stop" rather than "your code is
  wrong": the nesting/AST-depth cap `kMaxParseDepth` = 2000 (#298) and
  rule-fixpoint non-convergence at `kDefaultMaxParsePasses` = 100
  (#316). Both go to `ParserOptions::diagnostics`; **every caller must
  check `has_fatal()`**, because the tree handed back is deliberately
  partial.
* Any other malformed input exits 0 with a partially folded tree. The
  only tell is unfolded nodes surviving in `--dump-ast` where a
  higher-level kind was expected — a `TokenId` / `TokenPunct` /
  `TokenKw` leaf, or a bare `ParenGroup` / `Block` / `BracketGroup`
  deep in the tree.
* It does not resolve names, types, or overloads; `--dump-ast` output
  stops before every semantic fixup.

---

## Debugging and tracing

Everything here is opt-in via env var (raw `fprintf` to stderr) or a
CLI flag. Nothing is on by default: the golden protocol compares
combined stdout+stderr, so any always-on trace would break every test.

| Knob | Effect |
|---|---|
| `--dump-ast <file>` | The primary tool. Each line is `(Kind payload child…)`. |
| `--max-parse-passes=N` | Lower the outer-fixpoint cap; the only way a test reaches the #316 non-convergence fatal (`tests/unit/tree_interp/parse_passes_cap`). |
| `CPPLET_PARSER_STATS=1` | One `[skeleton-stats] matches=… positions_walked=… leaves_canon=…` line (skeleton.cpp) and one `[parser-stats] passes=… apps=… apply_calls=… kind_skips=… inner_iters=… outer_passes=…` line (parser.cpp). |
| `CPPLET_PARSER_STATS=12` | The above **plus** three per-rule top-20 tables (by failed `apply_calls`, by total `apply_calls`, by `inner_iters`) — how you find a spinning or misfiring rule. Note the value really is `12`: the outer gate tests the first character for `1` and the breakdown gate tests the second for `2`, so a bare `2` prints nothing. |
| `CPPLET_SKEL_TRACE=1` | Skeleton walk-enter lines plus every successful fire. `=2` also traces failed `try_decl_at` / `try_apply_at` attempts (very noisy). |
| `CPPLET_TRACE=1` | Writes `<input>.trace` next to the input (overwritten per run, created empty when there's nothing to say). It is a **hotspot** trace, not a step-by-step one: one `[step]` line per AST node whose local fixpoint burned more than 1e6 inner iterations. Ordinary inputs produce an empty file. |
| `CPPLET_DISABLE_SUBIDX=1` | Turns off the child-list position sub-index (driver.cpp, read once at construction). Performance A/B only — no semantic effect. |

`Pipeline::run` also accepts an optional `[phase]` trace sink, but
`parse_tokens_spike` does not pass one — it is available for
temporary local instrumentation, not a supported knob.

### The per-rule probe (#322)

The knobs above answer "which rules fired across the whole input".
`rule-probe` (tools/rule-probe.cpp, built by `make` next to `cpplet`)
answers the narrower question: **what does ONE rule do to this input?**

```
rule-probe --list-rules                     # every selectable rule, in priority order
rule-probe --rule=binary-op snippet.cpp     # run the fixpoint with ONLY that rule
rule-probe --rule=var-decl,binary-op x.cpp  # …or that subset (repeatable, or comma-separated)
rule-probe --rule=cast-builtin --no-skeleton x.cpp   # feed it raw pre-folded tokens
rule-probe --no-ast x.cpp                   # firings only, no tree
```

It prints one line per committed firing —

```
[fire] binary-op parent=Block pos=6 consumed=3 -> BinaryOp
```

— i.e. the `RuleResult` as installed (` trailing=<Kind>` is appended
when the rule splayed a token back), followed by the resulting tree.
`pos` is the raw child index the rule matched at, tombstones included,
so `consumed` can exceed the number of live children in the window.

Mechanics: the probe links the same objects the compiler does and
drives `ParserOptions::only_rules` / `skip_skeleton` / `fire_trace`
(parser.h). Those three fields are inert for every production caller,
and rule selection filters `spike_rules()` by name in `select_rules`
(parser.cpp) — priority order is preserved, so a subset behaves
exactly as it does inside the full set, minus the rules you dropped.

Two limits worth knowing before you read a probe result as a finding:

* Only main-fixpoint rules are selectable. Leaf conversions and the
  composer set are dispatched inline by the skeleton
  (`skeleton_only()` / `is_leaf_conversion()`), and `[fire]` lines
  cover the fixpoint only — skeleton firings are traced by
  `CPPLET_SKEL_TRACE=1` instead. In particular, `grouped-declarator`
  composes raw nested pointer/reference/member declarators before the
  expression rules can consume their parentheses. The older
  `func-pointer-return-decl`, `nested-func-pointer-decl` and
  `member-func-pointer-param` rules remain fallbacks; no `[fire]` line
  for them is expected when the skeleton has already built the type.
  The `*_isolated` pointer-declarator fixtures pin this phase boundary,
  including preserved parameter lists and member-function qualifiers.
* With `--no-skeleton` the leaves are never canonicalised, so any rule
  that wants `NameRef` / `IntegerLit` / `BuiltinType` operands finds
  none and correctly does nothing. "Didn't fire" in that mode usually
  means "its input never arrived", not "the rule is broken" — see
  `tests/unit/rule_probe/no_skeleton_leaves_raw_tokens`.

Recipe: `--dump-ast` first to find *where* folding gave up, then
`CPPLET_PARSER_STATS=12` / `CPPLET_SKEL_TRACE=1` to find *which* rule
did (or didn't) fire, then read docs/maps/parser.md before opening the
rule. Running the dump flags in pipeline order (CLAUDE.md, "Debugging
protocol") does the same across the whole pipeline.

---

## Testing

* `tests/unit/parser/` — `--dump-ast` goldens (`<name>.in` +
  `.expected`, optional `.args`). Run one with
  `tests/run-one.sh tests/unit/parser/<name>`; `--cmd` prints the
  underlying command line.
* `tests/unit/rule_probe/` — per-rule goldens (#322). Same protocol,
  but the command is `rule-probe` with the test's `.args` supplying the
  rule selection, and the golden is the `[fire]` trace plus the tree.
  This is where a rule's *own* behaviour and its priority relative to
  another rule can be pinned without a whole-program parse standing in
  between — `binary_op_isolated` vs `var_decl_outranks_binary_op` is
  the worked example.
* House rule: never bless a golden you haven't read.
* Almost all parser goldens are self-contained. The exception is
  `structured_bindings_variants`, which includes `<utility>` via
  `-I std` — editing that std header shifts this golden.
* Behavioural coverage for parse changes lives in
  `tests/unit/tree_interp/` (run under `--execute`); a shape that
  parses but doesn't run is only half-verified.
* Known parse gaps are catalogued in
  [docs/parser-gaps.md](../../docs/parser-gaps.md).

## Further reading

* [docs/maps/parser.md](../../docs/maps/parser.md) — module map,
  invariants, landmines, hotspots.
* [rules/RULE_LOGIC.md](rules/RULE_LOGIC.md) — the `*_logic` split.
* [docs/parser/hybrid-parser.md](../../docs/parser/hybrid-parser.md) —
  why the skeleton phase exists.
* `angle_disambig.h` — the `<` decision tables.
* [docs/pipeline-inventory.md](../../docs/pipeline-inventory.md) —
  where parsing sits in `run_pipeline`.
