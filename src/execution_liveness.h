#pragma once

#include <cstdint>

// Host-side bookkeeping about an executed program run (#906; design in
// #901).
//
// The test harness reads this INSTEAD of inferring liveness from a process
// exit code. Its whole value is that a guest program cannot forge it:
// these are fields of interpreter state, and no `RuntimeHost` intrinsic —
// the complete set of ways a guest reaches outside itself — addresses
// them. That is what makes it a property rather than a heuristic; both
// standard streams and the exit code are guest-writable and therefore
// unusable as a verdict channel.
//
// What it closes: a behavioural test asserts "exit 0, no output", which is
// also exactly what a compiler that executed NOTHING produces. #901
// measured that with a mutant whose scheduler never runs — 845 of 1088
// tree_interp tests and 123 of 123 sampled std tests stayed green.
struct ExecutionLiveness {
    // How the run ended. The exit code cannot say: a guest `return 1`, a
    // rejected compilation and an interpreter trap all leave the process
    // with status 1 (#901 §1).
    enum class Completion {
        NotRun,    // the interpreter was never handed the entry point
        Returned,  // the program ran to completion and its value was latched
        Trapped,   // the run left by exception — a trap, a deadlock, or an
                   // uncaught throw reaching std::terminate semantics
    };
    Completion completion = Completion::NotRun;

    // The scheduler actually stepped the program: at least one machine
    // transition happened between main's activation being pushed and the
    // scheduler returning. False means the frame was prepared and never
    // run — the mutant's signature.
    //
    // Deliberately a DELTA across the scheduler run, not `transitions > 0`:
    // dynamic initialisation of namespace-scope globals (#483) happens
    // first and on main's own Machine, so a program whose globals do work
    // while main never runs must not read as live.
    bool entered_main = false;

    // Machine steps taken by every Machine sharing this run's state —
    // main, spawned threads, and the nested sub-machines used for field
    // initialisers, destructors, contract handlers and coroutine resumes.
    // Includes the global-initialisation steps described above.
    //
    // Reported as a magnitude for diagnostics only. It is deliberately NOT
    // something to assert against a blessed number: the count moves on any
    // lowering change, and ~1900 goldens that drift on every such change
    // would be a pipeline of re-blessings nobody reads.
    std::uint64_t transitions = 0;
};
