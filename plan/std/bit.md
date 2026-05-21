# `<bit>`

**Status:** 🟡 partial — 11 of 12 functions have standard-compliant
bodies and pass behavioural tests, including `rotl` / `rotr`. Only
`bit_cast` remains stubbed (needs `__builtin_bit_cast`).

## Done

- `endian` enum class (declaration only).
- ✅ `popcount`, `countl_zero`, `countl_one`, `countr_zero`,
  `countr_one`, `bit_width`, `has_single_bit`, `bit_floor`, `bit_ceil`,
  `byteswap`, `rotl`, `rotr` — all tested under `tests/std/bit/`.
  Every body uses `numeric_limits<T>::digits` for the bit count
  (canonical form now that CB-4 / CB-5 / CB-6 / CB-15 are all landed).
- ❌ `bit_cast` — still `throw 0`. Needs the `__builtin_bit_cast`
  intrinsic per [INTRINSICS.md](../intrinsics.md).

## Known caveats

The bodies use plain `1u` / `0xFFu` integer literals instead of
`T(1)` / `T(0xFF)` functional casts inside expressions because of the
[CB-15](compiler-blockers.md#cb-15) parser gap (now landed, but the
literal form is still cleaner — implicit conversion to T gives
identical semantics for unsigned integer T, the only valid input
domain per the standard).

Direct-literal call sites are now fine — integer literal suffixes
(`u`, `ul`, `ull`) carry through to template deduction:

```cpp
if (std::countl_zero(0xF0u) != 24) return 1;   // ✅ T deduces unsigned int
```

## Plan

1. Once `__builtin_bit_cast` lands → implement `bit_cast` (5 LoC
   wrapper over the intrinsic).
