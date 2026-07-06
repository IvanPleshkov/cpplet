---
name: golden-bless
description: >
  Batch-regenerate test goldens on the cheap model after an intentional
  output change; returns every golden diff for eyeballing. House rule:
  never bless a golden nobody has read — this skill produces the diffs to
  read.
---

Launch the `golden-bless` subagent (Agent tool, subagent_type:
"golden-bless", run_in_background: false). Give it: the test list or
directory AND a one-line description of the intentional change (it uses
this to flag unrelated-looking diffs instead of blessing them).

Then READ the returned diffs (house rule — blessed-garbage risk is real):
relay the Blessed diffs to the user compactly, and resolve every Flagged
entry yourself (fix the underlying bug or explicitly re-bless with
justification). Do not re-run the blessing in the main loop.
