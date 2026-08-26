#!/usr/bin/env python3
"""Select the tests that EXECUTE the lines your diff touches (#981).

    tools/affected-tests.py                 # list the affected tests
    tools/affected-tests.py --run -j 4      # …and hand them to ./cpplet-test
    tools/affected-tests.py --base HEAD~3   # diff against something else
    tools/affected-tests.py --count-only    # just the number

Needs run/cov/map.pickle, built by `make coverage && tools/coverage-map.sh`.

What this can and cannot see
----------------------------
The map records which tests executed which src/ lines AS OF THE MAP'S
COMMIT, and llvm-cov only reports lines that CONTAIN EXECUTABLE CODE in a
translation unit it compiled. The map is therefore blind to, in order of
how often it bites:

  * `src/*.h` -- 73 of 96 tracked headers have no line in the map at all.
    A header that is declarations, `constexpr` policy constants, or inline
    code the optimiser folded into its callers contributes nothing.
  * data-only lines anywhere -- a constant, a table entry, an initialiser
    folded at compile time. This is the #978 shape: that fix changed one
    `constexpr` limit in src/parser/angle_disambig.h and altered every `<`
    parse, while an exact-hit-only selection said "0 of 2665 tests".
  * a NEW path made reachable -- no test executed those lines before, so an
    exact lookup reports nothing while many tests just changed behaviour.
  * `std/` headers -- guest source, never compiled into cpplet.
  * files added, deleted, or still untracked since the map was built.

So a changed line that is not in the map is never silently worth zero
tests. The fallback ladder:

  1. the line is in the map -> its bitset (an exact hit).
  2. it is not, but the FILE has coverage -> every test that touches ANY
     line of that file, with a warning naming the lines.
  3. the file has no coverage at all (header, data-only .cpp, deleted or
     brand-new) -> a warning, and under `--run` the FULL unit suite,
     announced. `--run` never exits 0 having run nothing.

The final line says how many tests came from exact hits and how many the
fallback added, so a selection resting entirely on a fallback is visible
rather than reassuring.
"""

import argparse
import os
import pickle
import re
import subprocess
import sys
import tempfile

MAP_PATH = "run/cov/map.pickle"
HUNK_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(?:\d+)(?:,\d+)? @@")


def git(*args: str) -> str:
    r = subprocess.run(["git", *args], capture_output=True, text=True)
    if r.returncode != 0:
        raise subprocess.CalledProcessError(r.returncode, args, r.stdout, r.stderr)
    return r.stdout


def warn(msg: str) -> None:
    print("affected-tests: WARNING: " + msg, file=sys.stderr)


def diff_lines(base: str, pathspec: str):
    """-> ({path: set(old-side lines)}, [added paths], [deleted paths]).

    A DELETED file's old path is read from the `--- a/…` header: its `+++`
    is `/dev/null`, and keying on `+++` alone dropped it silently.
    """
    out = git("diff", "-U0", base, "--", pathspec)
    touched: dict = {}
    added, deleted = [], []
    path = None
    old_path = None
    for line in out.splitlines():
        if line.startswith("--- "):
            p = line[4:]
            old_path = None if p == "/dev/null" else (
                p[2:] if p.startswith("a/") else p)
            continue
        if line.startswith("+++ "):
            p = line[4:]
            if p == "/dev/null":
                path = old_path
                if path:
                    deleted.append(path)
                    touched.setdefault(path, set())
            else:
                path = p[2:] if p.startswith("b/") else p
                if old_path is None:
                    added.append(path)
            continue
        if not line.startswith("@@") or path is None:
            continue
        m = HUNK_RE.match(line)
        if not m:
            continue
        start, count = int(m.group(1)), int(m.group(2) or "1")
        s = touched.setdefault(path, set())
        if count == 0:
            # Pure insertion after old line `start`: the map knows nothing
            # about a line that did not exist, so take the two neighbours.
            s.add(start)
            s.add(start + 1)
        else:
            s.update(range(start, start + count))
    return touched, added, deleted


def popcount(acc: bytearray) -> int:
    return sum(bin(b).count("1") for b in acc)


def check_provenance(m: dict, map_commit: str, base_arg) -> None:
    if base_arg and base_arg != map_commit:
        warn(f"--base {base_arg} is not the map's commit {map_commit[:8]}; "
             f"line numbers may not line up")
    bin_commit = m.get("binary_commit")
    if bin_commit and bin_commit.replace("-dirty", "") != map_commit:
        warn(f"the map was built with a cpplet-cov stamped {bin_commit[:16]}, "
             f"not the map's own commit {map_commit[:8]}")
    elif bin_commit and bin_commit.endswith("-dirty"):
        warn("the map was built from a DIRTY worktree; its line numbers are "
             "not those of any commit")
    anc = subprocess.run(["git", "merge-base", "--is-ancestor", map_commit, "HEAD"],
                         capture_output=True)
    if anc.returncode == 128:
        warn(f"map commit {map_commit[:8]} is not in this repo -- the map came "
             f"from another clone; refresh it")
        return
    if anc.returncode != 0:
        warn(f"map commit {map_commit[:8]} is NOT an ancestor of HEAD -- the "
             f"map is from a diverged branch, so its line numbers are "
             f"unrelated to this tree. Refresh with tools/coverage-map.sh.")
        return
    drift = git("diff", "--name-only", map_commit, "HEAD", "--", "src/").split()
    if drift:
        warn(f"stale map -- {len(drift)} src/ file(s) changed between the map's "
             f"commit {map_commit[:8]} and HEAD; those changes are selected "
             f"too, but lines that MOVED select imprecisely. Refresh with "
             f"tools/coverage-map.sh.")


def main() -> int:
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--base", default=None,
                    help="commit to diff against (default: the map's commit)")
    ap.add_argument("--map", default=MAP_PATH)
    ap.add_argument("--run", action="store_true",
                    help="run the selected tests with ./cpplet-test --list")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--count-only", action="store_true")
    ap.add_argument("--no-fallback", action="store_true",
                    help="exact hits only -- for measuring the map's reach, "
                         "never for gating a commit")
    args = ap.parse_args()

    os.chdir(git("rev-parse", "--show-toplevel").strip())
    if not os.path.exists(args.map):
        print(f"affected-tests: no {args.map} -- build it with "
              f"`make coverage && tools/coverage-map.sh`", file=sys.stderr)
        return 2
    with open(args.map, "rb") as fh:
        m = pickle.load(fh)

    map_commit = m["commit"]
    base = args.base or map_commit
    tests = m["tests"]
    lines = m["lines"]
    nbytes = (len(tests) + 7) // 8

    # file -> [bitset, …]: the file-level fallback set, and the set of files
    # the map knows anything about at all.
    by_file: dict = {}
    for (f, _ln), bs in lines.items():
        by_file.setdefault(f, []).append(bs)

    check_provenance(m, map_commit, args.base)

    touched, added, deleted = diff_lines(base, "src/")
    std_touched, _, _ = diff_lines(base, "std/")
    untracked = git("ls-files", "--others", "--exclude-standard", "--",
                    "src/").split()

    # ---- select ----------------------------------------------------------
    exact = bytearray(nbytes)
    fb = bytearray(nbytes)
    fb_by_line: dict = {}     # file -> changed lines the map has no bit for
    unmapped: list = []       # files the map knows nothing about
    exact_hits = 0

    for path, lns in sorted(touched.items()):
        if path not in by_file:
            unmapped.append(path)
            continue
        missing = []
        for ln in sorted(lns):
            bs = lines.get((path, ln))
            if bs is None:
                missing.append(ln)
                continue
            exact_hits += 1
            for i in range(nbytes):
                exact[i] |= bs[i]
        if missing:
            fb_by_line[path] = missing
            if not args.no_fallback:
                for bs in by_file[path]:
                    for i in range(nbytes):
                        fb[i] |= bs[i]

    # ---- say out loud what the map could not see -------------------------
    for path, missing in sorted(fb_by_line.items()):
        shown = ", ".join(str(x) for x in missing[:8])
        more = f" (+{len(missing) - 8} more)" if len(missing) > 8 else ""
        if args.no_fallback:
            warn(f"{path}: {len(missing)} changed line(s) not in the map "
                 f"[{shown}{more}] -- --no-fallback, so they select nothing")
        else:
            warn(f"{path}: {len(missing)} changed line(s) have no coverage "
                 f"[{shown}{more}] -- falling back to every test that touches "
                 f"this FILE")
    for path in unmapped:
        warn(f"cannot select for {path}: not in the map (a header, a data-only "
             f"file, or new since the map was built)")
    for path in added:
        warn(f"{path} is NEW in this diff -- it has no old side, so the map "
             f"cannot see it")
    for path in deleted:
        warn(f"{path} was DELETED in this diff -- selecting every test that "
             f"executed it")
    for path in untracked:
        warn(f"{path} is UNTRACKED -- `git diff` does not report it and the "
             f"map cannot see it; `git add` it or select by hand")
    if std_touched:
        warn(f"{len(std_touched)} std/ header(s) changed -- std/ is guest "
             f"source and is NOT in the map; run the matching "
             f"tests/std/<kind> directories by hand")

    sel_acc = bytearray(exact[i] | fb[i] for i in range(nbytes))
    selected = [tests[i] for i in range(len(tests))
                if sel_acc[i >> 3] & (1 << (i & 7))]
    n_exact = popcount(exact)
    n_total = popcount(sel_acc)

    # Per-test hit count = how many of the changed lines that test executes
    # EXACTLY. A test pulled in only by a fallback scores 0, which is the
    # honest number: nothing says it touches the changed lines.
    counts = {t: 0 for t in selected}
    if selected and exact_hits:
        idx = {t: i for i, t in enumerate(tests)}
        for path, lns in touched.items():
            for ln in lns:
                bs = lines.get((path, ln))
                if bs is None:
                    continue
                for t in selected:
                    i = idx[t]
                    if bs[i >> 3] & (1 << (i & 7)):
                        counts[t] += 1

    # ---- "no diff" and "diff selected nothing" are DIFFERENT answers -----
    if not touched and not untracked:
        print(f"affected-tests: no src/ change against {base[:8]} -- nothing "
              f"to select", file=sys.stderr)
        if args.count_only:
            print(0)
        return 0

    changed_lines = sum(len(v) for v in touched.values())
    print(f"affected-tests: {len(touched)} src/ file(s), {changed_lines} "
          f"old-side line(s), {exact_hits} covered exactly -> {n_total} of "
          f"{len(tests)} tests ({n_exact} exact, {n_total - n_exact} added by "
          f"file-level fallback)", file=sys.stderr)

    empty_but_changed = not selected
    if empty_but_changed:
        warn("this diff touches src/ but selects NO test. That is not "
             "'nothing to test' -- it is the map failing to see the change "
             "(see the blind spots in this script's docstring). Run the "
             "changed kind's directory and the unit suite.")

    if args.count_only:
        print(n_total)
        return 0

    for t in sorted(selected, key=lambda t: (-counts[t], t)):
        print(f"{t}\t{counts[t]}")

    if not args.run:
        return 0

    # Flush before handing stdout to a child: when this script's stdout is a
    # pipe, Python's own buffer would otherwise land AFTER the harness's
    # verdict lines and scramble the transcript.
    sys.stdout.flush()

    if empty_but_changed:
        print("affected-tests: nothing selected for a real src/ change -- "
              "running the FULL unit suite rather than nothing "
              f"(./cpplet-test --suite tests/unit -j {args.j})", file=sys.stderr)
        sys.stderr.flush()
        return subprocess.run(["./cpplet-test", "--suite", "tests/unit",
                               "-j", str(args.j)]).returncode

    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as fh:
        for t in sorted(selected):
            fh.write(t + "\n")
        list_path = fh.name
    try:
        print(f"affected-tests: ./cpplet-test --list {list_path} -j {args.j}",
              file=sys.stderr)
        sys.stderr.flush()
        rc = subprocess.run(["./cpplet-test", "--list", list_path,
                             "-j", str(args.j)]).returncode
    finally:
        os.unlink(list_path)
    return rc


if __name__ == "__main__":
    sys.exit(main())
