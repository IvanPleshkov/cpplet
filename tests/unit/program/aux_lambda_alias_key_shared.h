// Shared declarations for the two `lambda_alias_key*` program tests
// (#1027). TU A returns `std::vector<NP>` from a LAMBDA whose declared
// return type spells the alias; TU B moves the elements out of such a
// vector in a range-for. Before the fix TU A minted a decoy
// `vector<std::unique_ptr<N>, allocator<std::unique_ptr<N>>>` instance
// (the alias peeled but not re-canonicalised, so `default_delete<N>`
// stayed unfilled) and whichever TU came later resolved against it.
#ifndef CPPLET_TEST_LAMBDA_ALIAS_KEY_SHARED_H
#define CPPLET_TEST_LAMBDA_ALIAS_KEY_SHARED_H

#include <memory>
#include <vector>

struct N;
using NP = std::unique_ptr<N>;

extern int g_live;
extern int g_made;

struct N {
    int x;
    N(int v) : x(v) { ++g_live; ++g_made; }
    ~N() { --g_live; }
};

std::vector<NP> make_n(std::size_t c);          // TU A — the lambda
std::vector<NP> move_all(std::vector<NP>& in);  // TU B — the range-for

#endif
