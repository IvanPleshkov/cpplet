# Shared per-test timeout wrapper for the test runners.
#
#   run_with_timeout <seconds> <cmd> [args...]
#
# Runs <cmd> in its OWN process group and, when <seconds> elapse, kills
# the whole group with SIGKILL. Killing the group (not just the direct
# child) is what stops a hung cpplet from surviving as an orphan burning
# 100% CPU after the runner is gone (#465).
#
# Exit status: 124 on timeout, otherwise the child's own status
# (128+signal when the child died on a signal).
#
# The child reads /dev/null: what a test does must not depend on the input of
# the runner (a script's own lines, a terminal).
#
# perl's alarm is used rather than coreutils `timeout` because the
# latter is not installed by default on macOS.
#
# Sourced by tests/run-one.sh, tests/run-unit.sh and tests/run-std.sh —
# the suite runners `export -f run_with_timeout` so it survives into the
# `bash -c` worker processes xargs spawns.
run_with_timeout() {
    local secs="$1"; shift
    perl -e '
        my $t = shift @ARGV;
        my $pid = fork // exit 127;
        if ($pid == 0) { setpgrp(0, 0); open(STDIN, "<", "/dev/null"); exec @ARGV; exit 127; }
        $SIG{ALRM} = sub { kill "KILL", -$pid; waitpid $pid, 0; exit 124 };
        alarm $t;
        waitpid $pid, 0;
        exit(($? & 127) ? 128 + ($? & 127) : ($? >> 8));
    ' "${secs}" "$@"
}
