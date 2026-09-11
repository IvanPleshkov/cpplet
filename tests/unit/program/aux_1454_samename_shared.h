// #1454 — the function template both TUs call. Its parameter is a
// plain `C&`, so each TU's own anonymous-namespace `ir::Ctrl` must get
// its OWN instance; before the fix the first one materialised swallowed
// the second TU's call and the program ran the wrong body (loudly here,
// because the two layouts disagree — silently in cpplet's own src).
#pragma once
template <class C> int take_tag(C& c) { return c.tag; }
