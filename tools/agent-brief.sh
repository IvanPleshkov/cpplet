#!/bin/bash
# agent-brief.sh — write the brief for a fix or review agent, print the
# three-line launcher prompt. The rules live in docs/agent-briefs/*.md (in
# the repo, versioned); the issue text is cached under run/issues/; the
# per-run material goes to run/local/ (gitignored, shared by every agent).
#
#   tools/agent-brief.sh fix <issue> [--extra <file>] [--refresh]
#   tools/agent-brief.sh review <issue> --worktree <dir> [--extra <file>]
#
# `fix` produces run/local/<N>-brief.md; the agent is told to read it and
# nothing else. `review` produces run/local/<N>-review-brief.md pointing at
# the patch, report and worktree the fix agent left behind.
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
RUN=$ROOT/run/local; ISSUES=$ROOT/run/issues; mkdir -p "$RUN" "$ISSUES"
kind=${1:?usage: $0 fix|review <issue> [...]}; issue=${2:?issue number}; shift 2
extra=""; refresh=0; worktree=""
while [ $# -gt 0 ]; do
    case "$1" in
        --extra) extra=$2; shift 2 ;;
        --refresh) refresh=1; shift ;;
        --worktree) worktree=$2; shift 2 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done
if [ -f github-token.txt ]; then GH_TOKEN=$(tr -d '[:space:]' < github-token.txt); export GH_TOKEN; fi
if [ ! -s "$ISSUES/$issue.md" ] || [ $refresh = 1 ]; then
    # `gh issue view --comments` prints NOTHING when the issue has no
    # comments (gh 2.92) — the JSON form is the reliable one.
    gh issue view "$issue" --json number,title,labels,state,body,comments \
        --template '#{{.number}} {{.title}}  [{{.state}}; labels: {{range .labels}}{{.name}} {{end}}]

{{.body}}
{{range .comments}}
--- comment by {{.author.login}} ({{.createdAt}}):
{{.body}}
{{end}}' > "$ISSUES/$issue.md"
    [ -s "$ISSUES/$issue.md" ] || { echo "issue #$issue: empty fetch" >&2; exit 1; }
fi
fill() { sed -e "s#@ISSUE@#$issue#g" -e "s#@RUN@#$RUN#g" -e "s#@ROOT@#$ROOT#g" "$1"; }
case "$kind" in
fix)
    out=$RUN/$issue-brief.md
    { echo "# Brief: fix cpplet issue #$issue"; echo
      fill docs/agent-briefs/fix.md; echo
      echo "## Issue #$issue (from GitHub, with comments)"; echo
      cat "$ISSUES/$issue.md"
      if [ -n "$extra" ]; then echo; echo "## Notes from the orchestrator"; echo; cat "$extra"; fi
    } > "$out"
    echo "wrote $out ($(wc -l < "$out") lines)"
    echo "--- launcher prompt (Agent, isolation: worktree):"
    cat <<P
Fix cpplet issue #$issue. You are in an isolated git worktree of $ROOT. FIRST read $out completely and follow it — it is the whole task, including the rules and the deliverable. Do not commit. Your final message must be the report file it describes (at most 60 lines).
P
    ;;
review)
    [ -n "$worktree" ] || { echo "review needs --worktree <dir>" >&2; exit 2; }
    out=$RUN/$issue-review-brief.md
    { echo "# Brief: review the patch for cpplet issue #$issue"; echo
      fill docs/agent-briefs/review.md; echo
      echo "## Paths"; echo
      echo "- Issue text: $ISSUES/$issue.md"
      echo "- Patch: $RUN/$issue.patch"
      echo "- Author's report: $RUN/$issue-report.md"
      [ -f "$RUN/$issue-appendix.md" ] && echo "- Author's appendix: $RUN/$issue-appendix.md"
      echo "- Author's worktree (patched, built): $worktree"
      echo "- Pre-fix binary: $worktree/cpplet.prefix"
      if [ -n "$extra" ]; then echo; echo "## Notes from the orchestrator"; echo; cat "$extra"; fi
    } > "$out"
    echo "wrote $out ($(wc -l < "$out") lines)"
    echo "--- launcher prompt (Agent, no worktree needed):"
    cat <<P
Review the patch for cpplet issue #$issue. FIRST read $out completely and follow it — it is the whole task. Never commit or stash. Your final message must be the review file it describes (at most 50 lines, ending with the VERDICT line).
P
    ;;
*) echo "kind must be fix or review" >&2; exit 2 ;;
esac
