---
name: repro-minimize
description: >
  Delta-minimize a failing cpplet input on the cheap model to <30 lines
  with the same failure signature. Use as step 1 of the debugging protocol
  for any non-trivial repro (especially anything including std/ headers).
---

Launch the `repro-minimize` subagent (Agent tool, subagent_type:
"repro-minimize", run_in_background: false). Give it: the failing file or
test name, the exact command (or say "use tests/run-one.sh <name> --cmd"),
and the failure signature (exit code + key output line, or "hangs").

The agent returns the minimized source inline plus its saved path. Use
that minimized repro for all further debugging (typically hand it straight
to /phase-bisect); do not re-run minimization steps yourself in the main
loop.
