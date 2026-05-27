#pragma once

// Compile-time options shared across the lexer, preprocessor, parser, and
// semantic passes. Surfaced via the CLI `-std=` flag and threaded through
// each phase that needs to gate on the C++ standard version.
//
// cpplet only models two standards: `c++23` (the previous release — every
// feature shipped through M-tier and C-tier-minus-C1 is c++23-compatible)
// and `c++26` (the latest, adds reflection / pack indexing / `template for`
// / etc.). Finer version gates for older standards (c++17 / c++20) are
// deliberately not modelled — re-introducing version distinctions for
// features that landed years ago is busywork with no user upside.
enum class CppStandard {
    Cpp23,
    Cpp26,
};

// C++26 / P2900 — TU-level contract evaluation semantic. cpplet ships
// all four modes; the IR `ContractCheck` reads this and either skips
// the check, runs the predicate and ignores the result, or runs +
// dispatches to the violation handler. CLI surface: `-fcontracts=`
// (default `enforce`, matching the proposal's recommended default).
enum class ContractsSemantic {
    Ignore,
    Observe,
    Enforce,
    QuickEnforce,
};
