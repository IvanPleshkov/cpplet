#!/usr/bin/env python3
"""Fold tools/coverage-map.sh's per-test line lists into run/cov/map.pickle (#981).

Not called directly -- coverage-map.sh runs it after the profiles are in.

Schema of the pickle:

    {
      "version": 2,
      "commit":   "<40-hex>",      # src/ line numbers are in THIS commit's
                                   # coordinates; tools/affected-tests.py
                                   # diffs against it by default
      "binary_commit": "<40-hex>[-dirty]",   # the cpplet-cov the map came from
      "built_at": "<iso8601>",
      "tests":    [ "tests/unit/…/x.in", … ],          # index = bit position
      "status":   { "<test>": "ok" | "skip:…" | "timeout" | "error:…" },
      "lines":    { ("src/foo.cpp", 123): bytearray },  # little-endian bitset
                                                        # over `tests`
    }

Only `ok` tests own a bit that is ever set; skipped/timed-out/errored tests
keep their index (so bit positions stay stable against `tests`) and are
listed in `status` so a consumer can say "this line is covered by nothing
that actually ran".
"""

import argparse
import datetime
import os
import pickle
import sys


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", required=True)
    ap.add_argument("--tests", required=True)
    ap.add_argument("--commit", required=True)
    ap.add_argument("--binary-commit", default="")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    with open(args.tests) as fh:
        tests = [ln.strip() for ln in fh if ln.strip()]
    nbytes = (len(tests) + 7) // 8

    lines: dict = {}
    status: dict = {}
    interned: dict = {}
    covered_tests = 0
    total_pairs = 0

    for idx, test in enumerate(tests):
        slug = test.replace("/", "__")
        byte_i, bit = idx >> 3, 1 << (idx & 7)
        st_path = os.path.join(args.work, "lines", slug + ".status")
        try:
            with open(st_path) as fh:
                status[test] = fh.readline().strip() or "error:empty"
        except OSError:
            status[test] = "error:missing"
        if status[test] != "ok":
            continue

        cov_path = os.path.join(args.work, "lines", slug + ".cov")
        try:
            fh = open(cov_path)
        except OSError:
            status[test] = "error:missing"
            continue
        with fh:
            path = None
            for raw in fh:
                if raw.startswith("SF:"):
                    p = raw[3:].rstrip("\n")
                    path = interned.setdefault(p, p)
                    continue
                if path is None:
                    continue
                for tok in raw.split():
                    key = (path, int(tok))
                    bs = lines.get(key)
                    if bs is None:
                        bs = bytearray(nbytes)
                        lines[key] = bs
                    bs[byte_i] |= bit
                    total_pairs += 1
        covered_tests += 1

    counts: dict = {}
    for st in status.values():
        counts[st.split(":", 1)[0]] = counts.get(st.split(":", 1)[0], 0) + 1

    payload = {
        "version": 2,
        "commit": args.commit,
        # The stamp build-cov/commit.txt carried, i.e. the commit the
        # INSTRUMENTED BINARY was built from (with `-dirty` when the tree
        # was not clean). coverage-map.sh refuses a mismatch, so these
        # normally agree -- storing it makes that checkable downstream
        # instead of merely asserted here.
        "binary_commit": args.binary_commit,
        "built_at": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "tests": tests,
        "status": status,
        "lines": lines,
    }
    tmp = args.out + ".tmp"
    with open(tmp, "wb") as fh:
        pickle.dump(payload, fh, protocol=pickle.HIGHEST_PROTOCOL)
    os.replace(tmp, args.out)

    size_mb = os.path.getsize(args.out) / (1 << 20)
    print(f"tests: {len(tests)}  with coverage: {covered_tests}")
    print("  " + "  ".join(f"{k}={v}" for k, v in sorted(counts.items())))
    print(f"distinct (file,line): {len(lines)}   bits set: {total_pairs}")
    print(f"files: {len(interned)}   map: {size_mb:.1f} MB   commit {args.commit[:8]}")
    if covered_tests == 0:
        print("ERROR: no test produced coverage", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
