Fixtures for `tests/run-harness-selftest.sh` — NOT a test suite.

This tree is deliberately a *failing* unit suite: three of its five cases
must FAIL and one must SKIP. It lives outside `tests/unit/` so neither
`run-unit.sh` (globs `tests/unit/*/*.in`) nor `run-std.sh` nor
`run-one.sh`'s bare-name search can pick it up.

Do not "fix" the failing fixtures — each one pins a harness invariant
that used to be silently violated (#293/#294/#458):

  tree_interp/ok.in          PASS  — the baseline, so a self-test failure
                                     means the invariant broke, not cpplet
  tree_interp/wrong_exit.in  FAIL  — a behavioural test really gates on
                                     the exit code (absent `.exit` ≡ 0)
  tree_interp/parked.in      SKIP  — an explicit `.skip` is the only way
                                     out, and it is NOT counted as a pass
  parser/no_golden.in        FAIL  — a dump test with no `.expected`
                                     asserts nothing, so it must not pass
  template/unmapped.in       FAIL  — a directory with no runner mapping
                                     is a harness bug, not a free pass
