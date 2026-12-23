Fixtures for `tests/run-harness-selftest.sh`: the rules a run under
`--backend=c` adds (tests/lib/backend.sh). NOT a test suite; `list.txt`
stands in for tests/backend-c.txt. Expected verdicts of both runners:

  agrees      PASS
  wrong_exit  FAIL  not listed, and its exit code differs
  listed      DIFF  listed, and it differs
  stale       FAIL  listed, and it agrees: the line must go
  by_chance   DIFF  listed as `by_chance.in?`: it may agree
  unsupported TODO  the generator refuses a construct
  trap        PASS  a trap in the generated program's own words
  late_trap   FAIL  it traps where the golden does not say it does
  signal      FAIL  a signal is no trap
  parser/     not run: the kind executes no program

`list.txt` also pins more passing tests than there are, which must fail
the run.
