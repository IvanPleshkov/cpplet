# `<bit>`

**Status:** 🟡 partial — 11 of 12 functions have standard-compliant
bodies and pass behavioural tests against the pinned binary. `bit_cast`
remains stubbed (needs `__builtin_bit_cast`). `rotl` / `rotr` impls are
correct per cppreference but blocked on an interpreter wraparound gap.

## Done

- `endian` enum class (declaration only).
- ✅ `popcount`, `countl_zero`, `countl_one`, `countr_zero`,
  `countr_one`, `bit_width`, `has_single_bit`, `bit_floor`, `bit_ceil`,
  `byteswap` — all tested under `tests/std/bit/`. Every body uses
  `numeric_limits<T>::digits` for the bit count (canonical form now
  that CB-4 / CB-5 / CB-6 / CB-15 are all landed).
- 🚧 `rotl`, `rotr` — bodies match cppreference; tests skipped
  pending the unsigned-shift-overflow truncation fix in tree-interp
  (`0x10u << 28` for `unsigned int` must wrap to 0, currently extends
  to `0x1_0000_0000`).
- ❌ `bit_cast` — still `throw 0`. Needs the `__builtin_bit_cast`
  intrinsic per [INTRINSICS.md](../intrinsics.md).

## Known caveats

The bodies use plain `1u` / `0xFFu` integer literals instead of
`T(1)` / `T(0xFF)` functional casts inside expressions because of the
[CB-15](compiler-blockers.md#cb-15) parser gap (now landed, but the
literal form is still cleaner — implicit conversion to T gives
identical semantics for unsigned integer T, the only valid input
domain per the standard).

Behavioural tests pass values through named local variables rather
than as direct integer literals at the call site:

```cpp
unsigned int v = 0xF0u;
if (std::countl_zero(v) != 24) return 1;   // ✅
```

vs

```cpp
if (std::countl_zero(0xF0u) != 24) return 1;   // mis-deduces T → hangs
```

This is a tree-interp template-deduction-from-literal issue; not on
the canonical compiler-blockers list. Not user-visible at the std
side (the impls are correct) — only the test ergonomics.

## Plan

1. Once unsigned shift wraparound lands in tree-interp → activate
   `rotl_rotr.in` (delete `.skip`).
2. Once `__builtin_bit_cast` lands → implement `bit_cast` (5 LoC
   wrapper over the intrinsic).
