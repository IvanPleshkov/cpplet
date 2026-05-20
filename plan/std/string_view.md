# `<string_view>`

**Status:** 🟡 partial — full standard-compliant bodies for every
`basic_string_view` member except `rfind` / `find_first_of` /
`find_last_of` / `find_first_not_of` / `find_last_not_of` (still
`throw 0;`). Element access, `data` / `size` / `length` / `empty` /
`remove_prefix` / `remove_suffix`, the `find(basic_string_view, …)` and
`find(CharT, …)` cores, `substr`, `compare`, `starts_with`,
`ends_with`, and `contains` all have spec-conformant bodies. Several
behaviours pass tests; others sit behind CB-18 / CB-19.

## Done

- Header declarations complete per cppreference C++23 / C++26 (ctors,
  accessors, search functions, `starts_with` / `ends_with` /
  `contains`, six-`find` family, six `compare` overloads, deduction
  guides, hash specialisations, `_sv` literal).
- `char_traits<CharT>` primary + 5 specialisations
  (`char` / `wchar_t` / `char8_t` / `char16_t` / `char32_t`) carry
  real `constexpr` bodies for `length` / `compare` / `find` / `move`
  / `copy` / `assign(p, n, c)` / `not_eof`. `char` specialisation
  uses the required `(unsigned char)` ordering trick; the other four
  share the `_STD_CHAR_TRAITS_DIRECT_BODIES` helper macro.
- `basic_string_view` bodies that **work** end-to-end against the
  pinned binary:
  - default ctor, `(const CharT*)` ctor (routes through
    `Traits::length`), `(const CharT*, count)` ctor, iterator-pair
    ctor.
  - `size` / `length` / `empty` / `data` / `begin` / `end`.
  - `operator[]` / `at` / `front` / `back` (unblocked by CB-17).
  - `remove_prefix` / `remove_suffix`.
- `basic_string_view` bodies that are **correct** per cppreference
  but cannot yet be tested through the public surface:
  - `substr(pos, n)` — body matches [string.view.ops]/13; blocked
    only at the call site by CB-19 (return-by-value of a class with
    a `size_t` field loses class identity at the receiver).
  - `compare(basic_string_view)`, plus the 5 derived `compare`
    overloads that route through `substr` and the single-arg core.
    Bodies match [string.view.ops]/15-21; blocked by CB-18 (the 1-arg
    call dispatches to the 3-arg overload).
  - `starts_with` / `ends_with` / `contains` (3 forms each).
    Blocked by CB-18 on the CharT-overload path.
  - `find(basic_string_view, …)` and `find(CharT, …)` core; two
    `(const CharT*, …)` forwarders. Blocked by CB-18 on the CharT
    path.

## Stubbed (still `throw 0;`)

- `max_size`, `swap` (declaration only).
- `rfind`, `find_first_of`, `find_last_of`, `find_first_not_of`,
  `find_last_not_of` — all four overloads each, 20 functions total.
  Mechanical implementations once CB-18 lifts: the body is just a
  reverse-iteration variant of the `find` core that's already in.
- Free `operator==` / `operator<=>` — bodies pending. Equality is
  trivially expressible (`size_ == s.size_ && Traits::compare(...)
  == 0`); the spaceless `operator<=>` needs `<compare>`'s strong /
  weak ordering type to be more than a placeholder.
- `hash` specialisations — declarations present; bodies need a real
  hash algorithm (FNV-1a is fine for cpplet's scale).
- `operator<<` for `basic_ostream` — out-of-line declaration only.

## Blocked on

| Blocker | Effect |
|---------|--------|
| [CB-20](compiler-blockers.md#cb-20--ownfield-cmp-paramfield--member-call-parse-gap) | `starts_with` / `ends_with` `(basic_string_view)` bodies spec as `size_ >= sv.size_ && compare(...) == 0` — parses fine in main, faults inside the member fn. Pinned at [`starts_with_basic`](../../tests/std/string_view/starts_with_basic.skip). |
| [CB-21](compiler-blockers.md#cb-21--member-overload-class-vs-pointer-in-class-template) | `a.compare(sv)` mis-routes to `compare(const CharT*)`; `a.find('c')` mis-routes to `find(const CharT*, …)`. Pinned at [`compare_basic`](../../tests/std/string_view/compare_basic.skip) / [`find_basic`](../../tests/std/string_view/find_basic.skip). |
| [CB-22](compiler-blockers.md#cb-22--return-by-value-of-non-int-primitive-field-class-loses-class-type) | `b = a.substr(...)` loses class identity because `size_type = size_t`. Lvalue copy works (CB-19); return-by-value is the remaining facet. Pinned at [`substr_basic`](../../tests/std/string_view/substr_basic.skip). |
| [CB-16](compiler-blockers.md#cb-16--wide-string-literals-l-not-supported-in-tree-interp) | `wstring_view` tests can't even feed a `L"..."` literal. |

## Plan once CB-20 / CB-21 / CB-22 land

1. **CB-22** unblocks the substr-chain form `b = a.substr(...); b.method();`. Activate `substr_basic`.
2. **CB-21** unblocks the `compare(sv)` / `find(CharT)` / `starts_with(CharT)` overloads. Activate `compare_basic`, `find_basic`. Add an `ends_with_basic` clone.
3. **CB-20** unblocks the canonical `starts_with` / `ends_with` `(basic_string_view)` bodies (or rewrite with parens — minor).
4. Fill `rfind` / `find_first_of` / `find_last_of` /
   `find_first_not_of` / `find_last_not_of` bodies (4 each × 5 = 20
   functions, ~50 LoC total — mechanical, mirror the existing `find`
   core). Add a single test per family.
5. Implement free `operator==` and `operator<=>` once
   `<compare>::strong_ordering` is more than a placeholder.
6. Implement `hash` specialisations (FNV-1a, ~10 LoC).
