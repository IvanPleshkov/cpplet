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
// #2613 — the `state` VALUE that makes the resume function run its unwind
// entry (lower_coroutines.cpp `build_resume_body`): destroy the frame's
// alive locals and return. Set by the interpreter for
// `coroutine_handle::destroy()` at a suspend point and for an exception
// escaping the body; -1 is "done", positive values are resume points.
constexpr long long kStateUnwind = -2;
}  // namespace coroutine_frame
