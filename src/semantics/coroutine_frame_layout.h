#pragma once

#include <cstddef>

// #2300 T7d-1 — the ORDER of the members of a coroutine frame class, a
// contract between the coroutine lowering (lower_coroutines.cpp
// `build_frame_class`, which declares them in this order, ahead of the
// parameters and locals) and the interpreter's coroutine intrinsics, which
// read them by POSITION — never by member name (target-abi.md §6, V8).
// The frame class has no base, so a position is its IR field index.
namespace coroutine_frame {
constexpr std::size_t kState = 0;     // int: the resume point, -1 when done
constexpr std::size_t kPromise = 1;   // the promise object
constexpr std::size_t kThis = 2;      // `Owner*`, member coroutines only
}  // namespace coroutine_frame
