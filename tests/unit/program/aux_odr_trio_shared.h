// Shared header for the #800 order-independence tests: ONE class
// definition, textually included by two of the three TUs, so the merge
// sees the same spelling twice. `aux_odr_trio_wide.cpp` defines the same
// class with a DIFFERENT body without including this header — that
// disagreement is the conflict those tests pin, and it must be reported
// exactly once whichever TU argv puts first.
struct Sample {
    int a;
};

inline int sample_sum(Sample s) { return s.a; }
