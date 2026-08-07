# Task #472 progress log

Branch: refactor/472-nodecopy. Read this before doing anything.

## Status

- **Stage 1 (characterization) — DONE** (this file, table below).
- **Stage 2 (consolidation) — IN PROGRESS, next up.**
- **Stage 3 (lifting drops) — N/A, see the headline finding.** To be
  replaced by regression tests that pin the already-correct behavior.
- **Stage 4 (docs) — not started.**

Everything below the stage-1 section describes the PLAN, not landed work,
until this status block says otherwise.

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

## Stage 3 — regression tests instead of exception-lifting

The behavior #473/#474 describe is already correct, so these tests pass
both before and after stage 2. They exist so the drops cannot silently
return — which is precisely how they got in the first time.

- `tests/unit/tree_interp/nodecopy_deleted_in_template_instance` (#473) —
  `= delete` member of a class template is rejected in an instance.
- `tests/unit/tree_interp/nodecopy_rewritten_ops_in_pack_expansion` (#474)
  — `!=` / `<` rewritten from `==` / `<=>` keep their markers through a
  pack expansion.

Both `.expected` / `.exit` written **by hand** from verified-correct
output, never `--bless`, per the task protocol.

## Nothing next — task complete

Do NOT "finish" these; they are deliberate:
- The E1 policy block stays in `walk()`. It is site-specific logic, not
  payload copying.
- The PackExpansion shell (E6) stays hand-written.
- Sites 3 and 4 remain near-identical twins. Merging *them* is a separate
  question (they differ in shadowing logic) and is out of #472's scope.

## Issue hygiene left for a human

`gh` comments were NOT posted (the task forbids closing issues; the outer
loop owns pushes). Someone should note on **#473** and **#474** that they
were fixed by `5c74954` on 2026-08-05 and now have regression tests, and
on **#472** that stage 3 was satisfied by test-only commits because the
drops were already gone.
