Fixtures for `tests/run-harness-selftest.sh` — NOT a test suite.

This tree is deliberately a *failing* unit suite: eight of its fourteen
cases must FAIL and one must SKIP (a default-target run). It lives outside `tests/unit/` so neither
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

The per-target protocol (#2300 T7e stage 4, tests/lib/target.sh and
`cpplet-test --target=`), checked by a default run and by a run for
`i686-linux-gnu` (an alias: the runners canonicalise it):

  preprocessor/target_override.in  PASS  — `__SIZEOF_LONG__`: the default
                                     golden reads 8; under i386 the
                                     `.i386-unknown-linux-gnu.expected`
                                     override (4) decides it, and the run
                                     counts it
  tree_interp/exit_override.in     PASS  — an `.exit` override for another
                                     target does not touch a default run
  driver/no_target.in              PASS  — a driver test's `.args` is its
                                     whole invocation: no target flag (under
                                     i386 its `--execute` would be refused)
  preprocessor/stale_override.in   FAIL  — an override identical to the
                                     default golden is stale, on every run
  tree_interp/stale_exit_override.in FAIL — the same for an `.exit` (0, as
                                     the absent default asserts)
  parser/alias_override.in         FAIL  — an override must name a CANONICAL
                                     triple, not an alias
  parser/default_override.in       FAIL  — an override for the default
                                     target duplicates the default golden
  driver/override_on_driver.in     FAIL  — a kind that takes no target can
                                     carry no override
