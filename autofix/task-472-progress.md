# Task #472 progress log

Branch: refactor/472-nodecopy. Read this before doing anything.

## Status: ALL STAGES DONE (2026-08-07, session 1)

- **Stage 1 (characterization) — DONE** (commit fdb0507; table below).
- **Stage 2 (consolidation) — DONE** (commit be2af9b). Unit 1107/1107,
  FULL std 773/773, zero golden changes.
- **Stage 3 (lifting drops) — N/A by finding, see below.** There was
  nothing to lift. Replaced by an ablation study + one test.
- **Stage 4 (docs) — DONE.**

## HEADLINE FINDING (read this before touching #473/#474)

**The drops that #472/#473/#474 were filed for no longer exist.** Every one
of the four sites already copies an identical 23-field payload set. The fix
landed in commit `5c74954` (2026-08-05, "fix(semantics): node-copy flag
parity, anonymous namespaces, one canonical speller (#343, #381, #459,
#405)") — **one day after** the 2026-08-04 audit that the three issues were
written from. The issue bodies' "KNOWN drops" tables are stale.

Verified mechanically, not by eyeballing — extract the assigned field names
from each site and diff the sets:

```
$ extract() { sed -n "$2,$3p" "$1" | grep -oP '^\s*out->\K[a-z_]+(?= =)' | sort -u; }
site1 ast.cpp:170-218                 23 fields
site2 substitute.cpp:360-454          23 fields
site3 substitute.cpp:180-204          23 fields
site4 expand_template_for.cpp:61-85   23 fields
diff s1 s2 / s1 s3 / s1 s4  →  all empty
```

`git blame` confirms provenance: the site-2 flag block (`is_noexcept` …
`is_default_filled_arg`) and the site-3/4 equivalents are all `5c74954`.

Consequence for staging: **stage 3 has nothing to lift.** There is no
exception list to remove, because after stage 2 there are no behavioral
exceptions except the one load-bearing policy (E1 below). What #473/#474
still need is *regression coverage* — the fix landed without tests, so the
drops can silently come back. Session 1 added those tests (see below).

## Stage 1 — field × site census (all 28 `Node` fields)

Canonical copy of this table lives in the header comment above
`copy_node_payload` in **src/parser/ast.h** — keep the two in sync, or
better, treat ast.h as canonical and this as the historical record.

### Payload — 23 fields, copied identically by sites 1–4

`kind` · `start_loc` · `end_loc` · `keyword_id` · `punct_id` · `text` ·
`int_value` · `float_value` · `ud_suffix` · `type_modifiers` ·
`is_dependent` · `is_pack` · `is_defaulted` · `is_noexcept` · `is_final` ·
`is_pure_virtual` · `is_deleted` · `deleted_reason` · `is_destructor_name` ·
`is_rewritten_eq` · `is_rewritten_spaceship` · `is_default_filled_arg` ·
`resolved_decl` *(see E1)*

These are now the members of `struct NodePayload`, and every site copies
them with one `static_cast<NodePayload&>(dst) = src`.

### Named exceptions (the load-bearing differences — do NOT "unify" these)

- **E1 `resolved_decl` — site 2 (`walk`) filters, sites 1/3/4 copy raw.**
  LOAD-BEARING, the a09d620/CB-105 case of this refactor. `walk()` runs a
  `DeclKind` switch (Type/TypeAlias/Namespace/Concept/Enumerator propagate;
  namespace-scope Variables propagate for CPOs; everything else is dropped
  so it re-resolves at instance scope) plus the CB-75 guard that drops pins
  into the *primary's* class scope. Evidence: the 50-line comment at
  substitute.cpp:393-453; CLAUDE.md's "substitute() fires only on NameRefs
  pre-marked is_dependent". Copying it unconditionally would re-point
  instance bodies at the template's own ParamDecls.
  Expressed as `copy_node_payload(dst, src, CopyResolvedDecl::No)` — the
  exception is a **named argument at the call site**, not a silent omission.

- **E2 `serial` — skipped by all sites.** CB-215 per-Node identity, must
  stay fresh; copying it would defeat `NodeKey`'s address-reuse guard.
  Now enforced *structurally* (it lives in `Node`, not `NodePayload`, so
  no payload copy can reach it).

- **E3 `children` — skipped by all sites.** Each site's own recursion is
  the entire reason the four sites exist. Structurally excluded.

- **E4 `parse_clean` / `parse_clean_epoch` — skipped by all sites.**
  Parser-driver fixpoint marks. Dropping them yields `false`, which is the
  *conservative* value (a fresh node gets re-walked). Copying `true` would
  let the driver skip a subtree that must be re-examined. Structurally
  excluded.

- **E5 `skel_walked` — skipped by all sites.** Skeleton-pass mark, same
  conservative-false argument as E4. Structurally excluded.

- **E6 the PackExpansion shell at substitute.cpp:115 is NOT a copy site.**
  Classified per the issue's request. It *synthesizes* a fresh wrapper
  rather than copying a node: `pack_expansion.cpp:57` builds these with
  `fresh(NodeKind::PackExpansion, *pattern, *ell)`, i.e. PackExpansion
  nodes carry only kind + locs + children, which is exactly what the shell
  sets. Deliberately left hand-written — routing it through the core would
  start copying `is_dependent` et al. onto the wrapper, which is a
  behavior change and therefore out of bounds for stage 2.

### ast.h comment audit (issue's stage-1 ask)

The issue says ast.h's claim that rewritten flags "travel through
`deep_copy` and `substitute`" is contradicted by sites 3/4. **As of
`5c74954` the comment is correct and the issue is the stale side** —
`is_rewritten_eq` / `is_rewritten_spaceship` are copied by all four sites.
Comment left as-is; no fix needed on either side.

## Stage 2 — what landed

`src/parser/ast.h`:
- `struct NodePayload` — the 23 payload fields, moved verbatim **with all
  their doc comments**, no edits.
- `struct Node : NodePayload` — keeps `serial`, `children`, `parse_clean`,
  `parse_clean_epoch`, `skel_walked` (E2–E5).
- `enum class CopyResolvedDecl { Yes, No }` + `copy_node_payload()`, with
  the census table as its header comment.

Why a base-struct split rather than the issue's suggested plain function or
X-macro: it is the only one of the three that actually delivers the issue's
stated goal ("adding a `Node` field updates every copy **by construction**").
A plain function still needs a human to remember the one place. An X-macro
would have destroyed the 23 fields' doc comments, which are the best
documentation in the file. A `static_assert(sizeof(Node) == N)` guard was
considered and **rejected**: `Node` has 12+ `bool`s, so a newly added flag
lands in existing padding and `sizeof` does not change — the guard would
be silent in exactly the case that caused this issue.

Sites migrated (each keeps its own recursion/substitution logic verbatim;
only the scalar-payload block changed):
- ast.cpp `deep_copy` → `copy_node_payload(*out, node)`
- substitute.cpp `clone_with_namesubst` → same
- expand_template_for.cpp `deep_copy_with_substitution` → same
- substitute.cpp `walk` → `copy_node_payload(*out, subtree,
  CopyResolvedDecl::No)` + its existing E1 policy block, unchanged

Verification: unit **1107/1107**, full std **773/773**, **zero golden
changes**, zero diff in `--dump-ast` / `--dump-resolved-ast` /
`--dump-tree-ir` across a template-heavy corpus.

## Stage 3 — the ablation study (THE MOST REUSABLE RESULT HERE)

There were no drops to lift, so the useful question became: *would we
even notice if a flag started being dropped again?* Answered
mechanically, not by reasoning. Method — temporarily clear a flag at the
end of `copy_node_payload` behind an `#ifdef`, rebuild with
`make CPPFLAGS="-Isrc -DCPPLET_ABLATE_X"` (note: `CPPFLAGS`, not
`CXXFLAGS`; and `touch src/parser/ast.cpp` since a flag change alone
does not trigger a rebuild), run `tests/run-unit.sh`, see what fails.
The `#ifdef` scaffolding was removed again before committing.

**Coverage map — which flags any test actually detects the loss of:**

| Flag(s) | Unit tests that catch the loss |
|---|---|
| `is_deleted` | 1 — `tree_interp/deleted_method_in_instance` |
| `is_default_filled_arg` + `is_destructor_name` (ablated together) | 2 — `tree_interp/brace_init_call_arg`, `tree_interp/cb74_priority_queue_typename_default` |
| `is_rewritten_eq`, `is_rewritten_spaceship` | **0 — full 1107/1107 still passes** |
| `is_noexcept`, `is_defaulted`, `is_final`, `is_pure_virtual`, `ud_suffix`, `deleted_reason` | **0 — full 1107/1107 still passes** |

**Conclusion: most of the flag family is LATENT, not merely untested.**
Directed attempts to build a detecting repro all failed because
downstream re-resolution recomputes the same answer:
- non-dependent `a != b` inside a function template *and* inside a class
  template member → ablated build returns 13, and `g++ -x c++ -std=c++20`
  agrees 13 is correct. The rewrite is redone in the instance.
- `__is_final(F<int>)` / `__is_abstract(A<int>)` → unaffected by
  ablation; the intrinsics read the *primary* template's Declaration,
  not the copied instance node.
- `template for` + rewritten `!=` → unaffected; the unroll happens
  before the operator is resolved, so the flag is not yet set when the
  copy runs.

This is why #474 says "verified by field-list diff" rather than by
repro. **Do not spend another session hunting for a #474 runtime repro
without first re-reading this section** — the next person's instinct
will be to try exactly the three shapes above.

Follow-on worth having (out of #472's scope): the ablation harness is a
real completeness check and could be a build mode rather than a
throwaway `#ifdef`.

### The one test added

`tests/unit/tree_interp/template_for_rewritten_ne` — a rewritten `!=`
(from a lone `operator==`) inside a `template for` body, i.e.
behavioural cover for site 4's copy path, which had none. `.exit` (`2`)
written **by hand**, never `--bless`; `g++` cannot check the file
directly (`template for` is C++26 and g++ rejects it), so the value was
cross-checked by running the hand-unrolled equivalent under
`g++ -std=c++20`, which also exits 2.

The test's own comment states plainly that it pins the *behaviour*, not
the flag — it passes under ablation too. Recorded that way on purpose so
nobody later mistakes it for a guard it isn't.

No test was added for #473: `tree_interp/deleted_method_in_instance`
(filed under #343) already covers it, and the ablation proves it does.

## Nothing next — task complete

Do NOT "finish" these; they are deliberate:
- The E1 policy block stays in `walk()`. It is site-specific logic, not
  payload copying.
- The PackExpansion shell (E6) stays hand-written.
- Sites 3 and 4 remain near-identical twins. Merging *them* is a separate
  question (they differ in shadowing logic) and is out of #472's scope.

## Stage 4 — docs

- `docs/maps/resolve.md` — the "node copying is hand-maintained in 4
  places and has already drifted" landmine was the single most stale
  thing in the maps; rewritten around the new mechanism, with the
  "choose the right struct" rule, the [E1] `CopyResolvedDecl` note, and
  the latency warning. All file:line anchors re-verified post-change.
  A second bullet was split out for `deep_copy_with_substitution`'s
  by-`text` loop-variable match: the doc claimed it has "no scope
  check", which #361 fixed — corrected to describe the `no_subst`
  gating that is actually there.
- `docs/maps/parser.md` — the `Node` entry pointed at the pre-split
  ast.h:718 and said "~25 payload fields"; now describes the
  `NodePayload` / `Node` split and the choose-the-right-struct rule.

## Left for a human (deliberately NOT done — out of the task's scope)

1. **CLAUDE.md's node-copying landmine is now STALE.** It still reads
   "Node copying exists in 4 places with hand-maintained field lists …
   Adding a Node field means updating all of them (they have already
   drifted — see issues)". The correct replacement is the
   choose-the-right-struct rule. Not edited here because the task's
   scope list is explicit (ast.{h,cpp}, substitute.cpp,
   expand_template_for.cpp, new tests, docs/maps/*, this file — and
   "NOTHING else"), and CLAUDE.md is a shared file a parallel run may
   also be touching. **This is the highest-value remaining edit.**
2. **Issue hygiene.** No `gh` comments were posted (the task forbids
   closing issues; the outer loop owns pushes). Someone should note:
   - **#473** — fixed by `5c74954` (2026-08-05); covered by
     `tree_interp/deleted_method_in_instance`; closable.
   - **#474** — flags are copied correctly by all four sites as of
     `5c74954`; **no runtime repro exists and the ablation study above
     suggests none does** (the flags are recomputed downstream).
     Closable as already-fixed, but the "impact" paragraph in its body
     is speculative and should be marked as such rather than inherited
     by a future issue.
   - **#472** — stages 1/2/4 done as specified; stage 3 was a no-op by
     finding, replaced by the ablation coverage map.
   - **#321** — its `deep_copy` half is resolved; the god-struct /
     overloaded-fields half stays open.
