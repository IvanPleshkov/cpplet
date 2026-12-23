#pragma once

#include "target/target.h"

#include <cstddef>
#include <cstdint>

// #2300 T7d-1 — the ORDER of the members of a coroutine frame class, a
// contract between the coroutine lowering (lower_coroutines.cpp
// `build_frame_class`, which declares them in this order, ahead of the
// parameters and locals) and the backends' coroutine operations, which
// read them by POSITION — never by member name (target-abi.md §6, V8).
// The frame class has no base, so a position is its IR field index.
namespace coroutine_frame {
constexpr std::size_t kOps = 0;       // void*: the coroutine's operations in
                                      // generated code (the interpreter knows
                                      // a frame by its address)
constexpr std::size_t kState = 1;     // int: the resume point, -1 when done
constexpr std::size_t kPromise = 2;   // the promise object
constexpr std::size_t kThis = 3;      // `Owner*`, member coroutines only
// Where the promise is in its frame: what `coroutine_handle<P>` needs to go
// from one to the other knowing `P` alone (std/coroutine).
inline std::uint64_t promise_offset(const ::target::TargetInfo& t, std::uint64_t promise_align) {
    const std::uint64_t before = std::uint64_t{t.pointer_rep(::target::AddressSpace::Data).size}
                                 + t.int_rep(::target::IntKind::Int).size;
    return (before + promise_align - 1) / promise_align * promise_align;
}
// #2613 — the `state` VALUE that makes the resume function run its unwind
// entry (lower_coroutines.cpp `build_resume_body`): destroy the frame's
// alive locals and return. Set by the interpreter for an exception
// escaping the body; -1 is "done", positive values are resume points.
constexpr long long kStateUnwind = -2;
// #2688 — the `state` VALUE for `coroutine_handle::destroy()`: the same
// entry destroys the alive locals, then the promise, then the parameter
// copies in reverse order — the whole coroutine state
// ([dcl.fct.def.coroutine]/11, /13). Set by the interpreter at a suspend
// point and at the final suspend point alike.
constexpr long long kStateDestroy = -3;
// The `state` VALUE that makes the resume function jump to its final
// suspend point (`__coro_final`): [dcl.fct.def.coroutine]/5 — the final
// await follows the handler `catch (...) { promise.unhandled_exception(); }`,
// so the interpreter enters with it once `unhandled_exception()` returned.
constexpr long long kStateFinal = -4;
// The `state` VALUE the destroy entry stores before it destroys the
// promise and the parameter copies: the coroutine state is being (or has
// been) destroyed. `coroutine_handle::destroy()` reads it to know that the
// state's own objects were reached (cps_interp.cpp `coro_unwind`).
constexpr long long kStateDestroyed = -5;
// `destroy()` of a coroutine suspended at the suspend point K > 0 enters
// the resume function with `kStateDestroyAt - K`: one inside a `try` block
// destroys that block's locals inside it, so its handlers see an exception
// out of a destructor (lower_coroutines.cpp `route_resumes_into_tries`);
// any other is converted to `kStateDestroy` by the dispatcher.
constexpr long long kStateDestroyAt = -1000;
}  // namespace coroutine_frame
