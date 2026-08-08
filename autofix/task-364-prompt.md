# Task run: issue #364 — identity through default template args, then re-land string_view interop

You are running unattended in a network-restricted container on a
dedicated branch of IvanPleshkov/cpplet. Nobody will answer questions —
never ask, decide conservatively. Multi-session: a fresh session
resumes from the branch state.

## The task

Read, in full: `gh issue view 364` (especially the LAST comment — the
refined analysis), `gh issue view 267` (the identity-gate story this
builds on), and the header comment above the identity gate in
src/semantics/overload.cpp `conversion_rank` (search "GATE (the
a8bd5e4 lesson)").

Two stages:
1. Teach overload ranking that an instance spelling that EXTENDS
   another with that template's own DEFAULT arguments names the same
   type: `basic_string_view<char>` ≡ `basic_string_view<char,
   char_traits<char>>` must reach an identity-grade rank
   (Exact/CvAdjust) instead of dying in the lenient kRankConversion
   fallback that the #267 gate (correctly) blocks.
2. Re-land the string_view interop commit VERBATIM:
   `git cherry-pick 1fd1cf6` (it is in main's history). Its test
   tests/unit/tree_interp/string_view_interop.in is the acceptance
   test and must pass unmodified.

## Non-negotiable design constraints (the risk is SILENT over-merge)

- **Do NOT touch the canonical spellers.** No changes to
  canonical_name.cpp / `canonical::spell`, `spell_tid_canonical`,
  or `alias_reduce_hook` — CLAUDE.md documents TWO spelling contracts
  that exist BY DESIGN (a09d620); this task must not go near them.
  Implement the identity check as a LOCAL helper in overload.cpp,
  used at/next to the existing identity-gated peel re-ranks in
  `conversion_rank`.
- **Conservative identity criterion, all four conditions or no
  claim:** (a) both spellings' heads resolve to the SAME TemplateDecl
  (pointer identity of the resolved decl — not name equality);
  (b) the shorter arg list is a prefix of the longer (element-wise
  same type spelling); (c) every extra trailing arg of the longer
  equals that TemplateDecl's own default for that position AFTER
  substituting the earlier args (`char_traits<CharT>` with
  `CharT=char` must equal `char_traits<char>`); (d) the comparison of
  (b)/(c) is structural/spelled — if anything is dependent,
  unresolved, or shape-unknown, answer "not identical" and fall back
  to existing behavior. A wrong "identical" here MERGES DISTINCT
  TYPES silently; no existing test would catch it.
- **Mandatory adversarial test in the same commit as stage 1:** two
  instances differing in a NON-default trailing arg must stay
  distinct — e.g. a user `template<class C, class T = Tr<C>> struct
  V;` where `V<char>` ≡ `V<char, Tr<char>>` but `V<char, Other>` is
  NOT identical to either, proven behaviorally (overload picks /
  distinct instance behavior), cross-checked against g++. This test
  is the over-merge canary; without it the commit is incomplete.

## Execution environment

ONE-SHOT `claude -p` process: ending your turn kills everything;
foreground suites only; never end with pending work; uncommitted work
is destroyed between sessions; verdict is the last line, every time.

## Session protocol

`git log --oneline origin/main..HEAD` + autofix/task-364-progress.md
to orient; finish a stage per session; commit per slice
(`fix(semantics): ... (#364)`); progress file committed too; standard
Co-Authored-By trailer.

## Verification gates

- Stage 1 alone: unit suite green with ZERO golden changes (identity
  of spellings that never co-occurred must change nothing), the new
  adversarial test green, full `tests/run-std.sh` green, and the
  canary dirs individually: tests/std/chrono/ (all), tests/std/string*
  , tests/std/optional/.
- Stage 2: cherry-pick applies clean, string_view_interop passes
  UNMODIFIED, unit + full std green.
- If stage 1 cannot be made safe under the constraints: report
  BLOCKED with the analysis in the progress file and a comment on
  #364 — do not loosen the criterion to make the test pass.
- No changes outside src/semantics/overload.cpp, the cherry-picked
  files (std/string + its test), new tests, docs, the progress file.

## Report

Last line exactly one of: `CONTINUE` / `DONE` / `BLOCKED: <reason>`
