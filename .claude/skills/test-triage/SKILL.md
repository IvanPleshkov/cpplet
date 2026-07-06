---
name: test-triage
description: >
  Run a test directory or the unit suite on the cheap model and get
  failures clustered by root-cause signature instead of raw logs. Use
  after refactors or multi-test breakage; never read raw suite output in
  the main loop.
---

Launch the `test-triage` subagent (Agent tool, subagent_type:
"test-triage", run_in_background: false). Give it: which tests to run
(directory, list, or "full unit suite") and, if relevant, what change
just landed (helps it judge which failures are expected).

Relay its Summary/Clusters/Flakes sections unchanged. Pick ONE
representative per cluster for debugging (typically via /repro-minimize →
/phase-bisect); never debug every member of a cluster individually.
