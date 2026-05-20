# `<string_view>`

**Status:** 🚧 blocked — declarations complete, bodies pending compiler
fixes. See [compiler-blockers.md](compiler-blockers.md) for the unified
blocker list.

## Done

- Header declarations are complete per cppreference C++23 / C++26: all
  ctors, accessors, search functions, `starts_with` / `ends_with` /
  `contains`, six-`find` family, `compare` overloads, deduction
  guides, hash specialisations, literal `_sv`.
- `char_traits<CharT>` primary + 5 specialisations
  (`char` / `wchar_t` / `char8_t` / `char16_t` / `char32_t`) carry
  real `constexpr` bodies for `length`, `compare`, `find`, `move`,
  `copy`, `assign(p, n, c)`, `not_eof`. `char` specialisation uses the
  required `(unsigned char)` ordering trick; the other four share the
  `_STD_CHAR_TRAITS_DIRECT_BODIES` helper macro that expands to
  identical bodies (direct `==` / `<` per cppreference).

## Blocked on

| Blocker | Effect |
|---------|--------|
| [CB-1](compiler-blockers.md#cb-1--value-initialisation-of-a-primitive-via-a-using-alias) | `char_traits<CharT>::length` body uses `eq(s[n], char_type())` per spec — `char_type()` value-init fails |
| [CB-2](compiler-blockers.md#cb-2--c-style-cast-around-a-member-call-on-a-class-template-instance) | Test idioms `return (int)sv.size();` — workaroundable via local var |
| [CB-3](compiler-blockers.md#cb-3--static-method-on-explicit-class-template-specialisation-via-include) | Direct user-side `std::char_traits<char>::*` calls |

## Plan once unblocked

1. **CB-1** unblocks `char_traits::length` bodies → `basic_string_view(const CharT* s)` ctor → most `string_view` constructions from string literals.
2. **CB-3** unblocks `Traits::*` calls inside `string_view` member bodies (`compare`, `find`, `starts_with`, …).
3. Fill `basic_string_view` member bodies in terms of `Traits::*` (no shortcuts — every comparison routes through `Traits::eq` / `Traits::compare`, every find-family loops with `Traits::eq`).
4. Add `tests/std/string_view/` behavioural tests covering construction, size / empty / data / front / back, `operator[]`, `at` (out-of-range throw), `remove_prefix` / `remove_suffix`, `substr`, `compare` (6 overloads), `find` family (6 × 4 overloads), `starts_with` / `ends_with` / `contains` (3 forms each), `operator==` / `operator<=>`, literal `_sv`.
