---
name: doc-sync
description: >
  Audit docs against code on the cheap model: dead paths, drifted
  file:line anchors, contradicted claims. Run after refactors or before
  trusting a doc; returns a ranked fix list.
---

Launch the `doc-sync` subagent (Agent tool, subagent_type: "doc-sync",
run_in_background: false). Give it: which docs to check ("all" or a
list), and mention any recent refactor that likely invalidated anchors.

Relay its four sections unchanged, then apply the Suggested edits that
are unambiguous (path renames, line-number drift) directly; bring genuine
contradictions (doc says X, code does Y — which is intended?) to the user
instead of guessing.
