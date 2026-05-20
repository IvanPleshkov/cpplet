# `<bit>`

**Status:** 🚧 blocked — declarations complete, `popcount` shipped with
a real hand-rolled body, the other 11 functions remain `throw 0`
because none of the standard implementations can be expressed under
the current compiler limits.

See [compiler-blockers.md](compiler-blockers.md) for full blocker
detail.

## Done

- All 12 free function declarations match cppreference C++20 / C++23.
- `endian` enum class.
- `popcount<T>(x)` — hand-rolled bit-by-bit loop ([std/bit:51-58](../../std/bit#L51-L58)).
  Existing in-file comment already documented avoidance of `T{0}` /
  `T{1}` value-init (an instance of [CB-1](compiler-blockers.md#cb-1--value-initialisation-of-a-primitive-via-a-using-alias)).

## Blocked on

The standard library's `<bit>` functions all need the bit-width of the
template parameter `T`. cppreference uses `numeric_limits<T>::digits`
throughout. We've verified that *every* way of expressing T's bit-width
inside a template function body is broken:

| Approach | Result |
|----------|--------|
| `numeric_limits<T>::digits` | [CB-4](compiler-blockers.md#cb-4--numeric_limitstdigits-through-a-template-parameter-returns-the-primary-template-value) — returns the primary template's `0`, not the specialisation's value |
| `sizeof(T) * 8` | [CB-5](compiler-blockers.md#cb-5--sizeoft-for-a-template-parameter-inside-a-function-body-is-unresolved) — "type unresolved" |
| Compute by shifting `T(-1)` | [CB-6](compiler-blockers.md#cb-6--t-1--1-loop-on-unsigned-template-parameter-hangs) — infinite loop |

Without bit-width access, none of `countl_zero` / `countl_one` /
`countr_zero` / `countr_one` / `bit_width` / `bit_floor` / `bit_ceil` /
`has_single_bit` / `rotl` / `rotr` / `byteswap` can be written
faithfully — they all need the bit-width of `T` for their loop bounds
or mask construction.

`bit_cast` additionally needs `__builtin_bit_cast` (already tracked in
[intrinsics.md](../intrinsics.md)).

## Plan once unblocked

Once any of CB-4 / CB-5 / CB-6 lifts:

1. Implement `countl_zero` / `countl_one` / `countr_zero` /
   `countr_one` as the standard bit-by-bit loops.
2. `bit_width(x)` = `digits - countl_zero(x)` (for `x != 0`; 0 for `x == 0`).
3. `has_single_bit(x)` = `x != 0 && (x & (x - 1)) == 0`.
4. `bit_floor(x)` / `bit_ceil(x)` via `bit_width`.
5. `rotl` / `rotr` as standard mask-and-shift.
6. `byteswap<T>(x)` as byte-shuffle (also needs to iterate over
   `sizeof(T)` bytes — requires CB-5).
7. Add `tests/std/bit/` covering each function on `uint8_t`,
   `uint16_t`, `uint32_t`, `uint64_t` (boundary, zero, all-bits-set,
   middle-bit, etc.).
