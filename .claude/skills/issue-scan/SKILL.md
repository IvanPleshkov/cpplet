---
name: issue-scan
description: >
  Triage cpplet's GitHub issues on the cheap model: stats, prioritized
  next-work queue, close candidates, and audit findings missing from the
  tracker. Use at session start ("what to work on"), before filing new
  issues (dedup), or after landing fixes (close sweep).
---

Launch the `issue-scan` subagent (Agent tool, subagent_type: "issue-scan",
run_in_background: false) and pass it the user's specific request verbatim
(e.g. "plan the next session", "dedup these findings: ...", "which issues
did the last 5 commits fix?"). If the user gave no specifics, ask the agent
for the default full triage: stats + recommended next + close candidates +
missing-from-tracker.

Relay the agent's four sections to the user unchanged (they are already
compact). Do not re-read the issue tracker yourself — that is the point of
this skill.
