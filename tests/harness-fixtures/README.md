Fixtures for `tests/run-harness-selftest.sh` — NOT a test suite.

This tree is deliberately a *failing* unit suite: twenty-nine of its
forty-nine cases must FAIL and one must SKIP (a default-target run). It lives outside `tests/unit/` so neither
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
  template/parked_unmapped.in FAIL — even with a `.skip`: the kind is
                                     checked first, in every runner
  tree_interp/dead_run.in    PASS  — and FAILs only under
                                     CPPLET_TEST_SIMULATE_DEAD_RUN=dead_run.in
                                     (cpplet-test's liveness rule, #901: a
                                     program that never ran FAILs whatever
                                     its golden says); the hook lives in the
                                     harness, never in cpplet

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
                                     i386 its `sizeof(long)` exit would read
                                     4, not the pinned 8)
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
  tree_interp/target_rejected.in   PASS  — a `static_assert` that fails on
                                     ILP32: the default run executes it,
                                     and under i386 its `.exit` (1) and
                                     `.expected` (the diagnostic) overrides
                                     decide it. A copy WITHOUT the overrides
                                     is blessed for i386 in a scratch tree
                                     and the bless must be REFUSED in both
                                     runners: the default run enters main,
                                     the i386 run does not (N3)
  build/no_target.in               PASS  — a build test gets no target flag,
                                     before or after `build`: its project
                                     returns 120, and 188 under i386
  build/override_on_build.in       FAIL  — nor any override
  rule_probe/override_on_probe.in  FAIL  — nor does a rule_probe test
  tree_interp/dotted.name.in       FAIL  — a test name may not contain '.'
  tree_interp/collide.in           PASS  — `collide.b.expected` belongs to
                                     the (dotted, FAILing) collide.b.in
  tree_interp/collide.b.in         FAIL
  parser/empty_suffix.in           FAIL  — `empty_suffix..expected` names
                                     no triple
  tree_interp/exit_decimal.in      PASS  — `.exit` `042` reads as 42
  tree_interp/exit_spaced.in       FAIL  — `.exit` `4 2`: an exit status is
  tree_interp/exit_empty.in        FAIL    decimal digits alone (surrounding
  tree_interp/exit_comment.in      FAIL    whitespace aside), so an empty
  tree_interp/exit_plus.in         FAIL    one, `42 # why` and `+42` FAIL
                                           in every runner
  tree_interp/exit_256.in          FAIL  — 256 is no exit status (0..255)
  tree_interp/exit_huge.in         FAIL  — 2^64 + 42 must not wrap to 42
  tree_interp/exit_1042.in         FAIL  — a non-zero digit before the last
  tree_interp/exit_1000.in         FAIL    three is no exit status (not 42 / 0)
  tree_interp/exit_0042.in         PASS  — leading zeros are allowed
  tree_interp/exit_lead_ws.in      PASS  — leading whitespace is trimmed
  tree_interp/exit_cr.in           PASS  — and CR, vertical tab, form feed
  tree_interp/exit_vt.in           PASS    are in the trim set (the same
  tree_interp/exit_ff.in           PASS    ASCII set in both runners)
  tree_interp/exit_nul.in          FAIL  — `4<NUL>2`: a NUL byte is no digit
  tree_interp/exit_bad_override.in FAIL  — a malformed `.exit` OVERRIDE
  tree_interp/exit_both_bad.in     FAIL  — both malformed: reported as such,
                                           never as a "stale" equal pair
  tree_interp/consteval_rejected.in PASS — a rejected program, diagnostic
                                     pinned; constant evaluation prints
                                     `[call] f` but main is never entered
                                     (no `[enter-main]` line):
                                     neither runner's liveness rule counts
                                     it as a run
  tree_interp/collide.b.exit             — malformed (`x`), and collide.b.in's
                                     own: collide.in must stay PASS
  tree_interp/sibling.in           PASS  — `sibling.b.c.expected` belongs to
  tree_interp/sibling.b.c.in       FAIL    the dotted (FAILing) test
                                           `sibling.b.c.in`, however many
                                           dots: one rule in both runners
  parser/exit_on_dump.in           FAIL  — an `.exit` override on a dump
                                     kind asserts nothing
  tree_interp/target_skip.in       PASS  — skipped for i386 only
                                     (`.i386-unknown-linux-gnu.skip`)
  tree_interp/stale_target_skip.in FAIL  — a per-target skip beside a
                                     `.skip` is stale (reported even though
                                     the test is skipped)
  tree_interp/args_target.in       FAIL  — its `.args` names `--target=`: a
                                     kind that takes the suite's target may
                                     not pick its own (#2559), on every run
  tree_interp/args_target_guest.in PASS  — a `--target=` past the `.args`
                                     `--` line is the guest's argv[1]
  driver/target_in_args.in         PASS  — a driver test's `.args` is its
                                     whole invocation and may name one (4)
  std/hdr/                         — run-std.sh's fixtures (STD_DIR), not
                                     part of the unit tree:
    target_rejected.in PASS  — the rejected-for-i386 override shape for std
    exit_decimal.in    PASS  — `042` is 42 (kills an `exit_value_of` -> `cat`)
    target_skip.in     PASS  — and SKIPs under i386 (its per-target skip)
    stale_override.in  FAIL  — a stale i386 `.exit` override
    bad_exit.in        FAIL  — a malformed `.exit` (`+42`)

The self-test also builds two scratch trees: a stray test beside test
directories (every runner FAILs the run) and a per-target bless tree (an
i386-rejected program and a default `.exit` that is malformed: both
refused). It runs with the OLD `TARGET`
variable set, which every runner must ignore.

run-one.sh is pointed at single fixtures above (a stale override, a parked
test with and without `--force` / `CPPLET_FORCE=1`, a malformed and a decimal
`.exit`, an unmapped kind), so its own copies of the rules are pinned too.
