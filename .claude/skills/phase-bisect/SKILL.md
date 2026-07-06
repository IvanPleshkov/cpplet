---
name: phase-bisect
description: >
  Localize a cpplet bug to a pipeline phase on the cheap model: runs the
  dump flags in order on a repro and reports the first phase whose output
  is wrong. Use after /repro-minimize, before reading any compiler source.
---

Launch the `phase-bisect` subagent (Agent tool, subagent_type:
"phase-bisect", run_in_background: false). Give it: the repro file path,
whether it needs `-I std`, and the observed bad behaviour (wrong output /
crash / hang / silent exit — quote the expected vs actual).

Relay its three sections (Verdict / Evidence / Where to look) unchanged.
Then read ONLY the module it names (start from its docs/maps/ pointer) —
do not run the dump flags yourself in the main loop; that is the point of
this skill.
