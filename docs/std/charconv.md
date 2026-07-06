# `<charconv>`

**Status:** 🟡 partial — integer `to_chars` and `from_chars` work
end-to-end for `signed char` / `unsigned char` / `short` /
`unsigned short` / `int` / `unsigned int` / `long` / `unsigned long`
/ `long long` / `unsigned long long`, base 2 through 36. The
float-family overloads (`to_chars(double)`, `from_chars(double)`,
etc.) remain `throw 0;` stubs — they need real float-to-decimal
algorithms (Ryū or Grisu) and the float-from-decimal counterpart.

## Done

- `to_chars(char*, char*, T, int base = 10)` for all 10 integer
  types listed above. Bases 2–36 covered (lowercase letters for
  digit-> char above 9, per cppreference).
- `from_chars(const char*, const char*, T&, int base = 10)` for the
  same 10 integer types.
- Buffer-too-small case returns `to_chars_result{last,
  errc::value_too_large}` per [charconv.to.chars]/8.
- No-digit-at-all case returns `from_chars_result{first,
  errc::invalid_argument}` per [charconv.from.chars]/3.

## Standards compliance

The **bodies** are spec-conformant — the digit-counting + reverse-
fill loop and the digit-parse loop produce the same outputs as
libstdc++'s reference impls for every test case we exercise. No
mathematical or algorithmic shortcut was taken.

The **internal mechanics** (how the body is written rather than what
it computes) use a few non-canonical constructs to route around
tree-interp gaps. None of these change semantics — they're
syntactic rewrites:

- `static_cast<errc>(0)` instead of `errc{}` for the no-error
  sentinel inside bodies. Same value (enum-class default = 0); the
  value-init form trips a "call target unresolved" gap.
- `U b = base;` (assignment-into-local) instead of `(U)base`
  (functional cast) for converting `int base` to the destination
  unsigned type inside the template loop. Same numeric result.
- Internal helpers (`_write_unsigned`, `_signed_to_chars`, etc.) are
  called without explicit template-argument lists — argument
  deduction picks the right instantiation. Same dispatched body.

## Header-local quirks (not spec violations, surface in tests)

The tests under `tests/std/charconv/` use a few non-canonical
idioms because the canonical user-level forms don't yet parse on
tree-interp. The library itself is fine; only the **call-site
ergonomics** in user code are reduced. None of these are filed as
[`compiler-blockers.md`](compiler-blockers.md) entries because they
also surface in other headers and have been noted in
[`bit.md`](bit.md) and [`math.md`](math.md).

### 1. `auto` from a struct-returning call

```cpp
auto r = std::to_chars(buf, last, 42);   // ❌ `r` deduces to non-struct
if (r.ec != ...) ...                     //    `r.ec` then trips
                                         //    "member-access on non-class type"
```

Workaround in tests: declare the receiver with its explicit type.

```cpp
std::to_chars_result r = std::to_chars(buf, last, 42);   // ✅
```

### 2. `errc{}` value-init

```cpp
if (r.ec != std::errc{}) ...   // ❌ "call target unresolved"
```

Workaround in tests:

```cpp
if (r.ec != static_cast<std::errc>(0)) ...   // ✅
```

`std::errc::invalid_argument` / `std::errc::value_too_large` (named
enumerators) work fine — only the default-value `errc{}` form trips.

## Stubbed

- All `to_chars(float|double|long double, ...)` overloads (with
  and without `chars_format` / `precision`).
- All `from_chars(float|double|long double, ...)` overloads.
- `chars_format` enum is declared and its bitwise operators have
  real bodies — only the actual float conversion is missing.

## Plan

1. Once `auto`-from-struct-return parses cleanly, drop the explicit
   `to_chars_result` / `from_chars_result` in tests.
2. Once `errc{}` value-init lands, replace the `static_cast<errc>(0)`
   sentinel in both bodies and tests.
3. Implement float-family overloads — Ryū-d2s is the standard
   reference; for cpplet's scale a simpler `printf`-style approach
   might be acceptable as long as round-trip semantics hold.
