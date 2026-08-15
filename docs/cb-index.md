# CB-NNN → GitHub issue index

`CB-NNN` tags are scattered through comments in `src/` (642 occurrences over
77 files), `std/` (137 over 38) and `tests/` (431 over 313 — mostly test
names; all measured 2026-08-15). They name entries of the **old markdown
tracker**, which no longer exists: commit `62a7c88` ("chore(tracking): migrate plan/ to GitHub
issues + docs/") deleted `plan/std/compiler-blockers.md` and the three
`plan/std/open-blockers*.md` files and renamed `plan/` → `docs/`. So a
`CB-NNN` comment on its own is a dead reference — this file is the lookup
table that makes it live again.

## The mapping is NOT `CB-N` → `#N`

`62a7c88`'s own commit message says a follow-up could replace the tags with
issue URLs "1:1 with the CB number". That is wrong, and so is any reading of
CLAUDE.md's "map to issues #1–226" as an identity. The 226 CB blockers became
issues **#1–#226**, but the order was not preserved:

| | |
|---|---|
| CB-1 | #1 |
| CB-2 | #4 |
| CB-101 | #2 |
| CB-112 | #113 |
| CB-124 | #114 (CB-113…CB-123 were never migrated — see below) |
| CB-239 | #3 |
| CB-240 | #226 |

The relation is a bijection between the 226 CB numbers listed below and the
226 issues #1–#226 — no duplicates on either side, and no issue in that range
that is not a migrated CB blocker — but the offset drifts, and two entries
(CB-101 → #2 and CB-239 → #3) are outright out of order. Always look the
number up; never compute it.

## How to use a `CB-NNN` comment

1. Find the number in the table below → open the issue (`gh issue view <N>`).
   The issue body carries the original tracker entry, i.e. the *why* of the
   workaround branch you are standing on.
2. If the number is in the CB-113…CB-123 gap, the issue does not exist;
   recover the entry from git history (below).
3. **A closed CB issue does not mean the workaround is removable.** All 226
   migrated CB issues were closed as of 2026-08-15 (the migration closed the
   already-resolved ones and the rest were closed later), so the state field
   carries no signal at the call site. Re-verify against the current compiler
   before deleting a CB-tagged branch.

## The eleven unmigrated numbers: CB-113 … CB-123

These are cited in live comments — 12 files under `src/` (heaviest:
`semantics/instantiate.cpp`, `ir/lower_stmt.cpp`, `ir/lower_call.cpp`,
`parser/ast.h`), 11 std headers (heaviest: `std/deque`, `std/unordered_set`,
`std/vector`), plus tests and docs — but have **no GitHub issue**:

```
grep -rlE 'CB-1(1[3-9]|2[0-3])' -I src std tests
```

They were already dangling *before* the migration. At `62a7c88^` the tracker
file that covers this range, `plan/std/open-blockers-cb112-cb140.md`, jumps
straight from `## CB-112` to `## CB-124`; no file under `plan/` carried a
heading for any of the eleven, only passing cross-references ("related but
distinct from CB-116", "CB-113 closed"). So the migration had nothing to
import, and these numbers are the one part of the tag space the table below
cannot resolve.

The definitions survive in git history. All eleven are present in one blob:

```
git show af732bd:plan/std/open-blockers.md      # full text, headings "## CB-11x — ..."
```

| Tag | Original tracker title (from `af732bd:plan/std/open-blockers.md`) |
|---|---|
| CB-113 | Unary `!` on class with `operator bool` faults in bool context |
| CB-114 | Templated `friend operator==` inside class template doesn't dispatch |
| CB-115 | Two-ctor partial-spec disambiguation corrupts receiver |
| CB-116 | Class-template default ctor body does not execute |
| CB-117 | `new T[N]` in member-init-list does not allocate |
| CB-118 | `allocator_traits::allocate` from deque's push_back throws int |
| CB-119 | `deque<T>` as member of class template loses class type |
| CB-120 | Dependent default template arg as member type loses class type |
| CB-121 | `pair(const T1&, const T2&)` with prvalue temp argument faults uninitialised reference |
| CB-122 | Non-zero member-init-list values lost under positional default-init |
| CB-123 | User-defined `operator->` / `operator==` on templated wrapper class doesn't dispatch |

CB-228, CB-233 and CB-234 have no issue either, but nothing in the tree cites
them. Apart from the CB-113…123 gap, every `CB-NNN` tag cited anywhere in the
tree resolves through the table below: 218 distinct numbers are cited, all
inside CB-1…CB-240, and the 207 outside the gap are all in the table.

## Table

Titles are copied verbatim from the issues; some were truncated with `...` by
the migration itself.

| Tag | Issue | Title |
|---|---|---|
| CB-1 | [#1](https://github.com/IvanPleshkov/cpplet/issues/1) | Value-initialisation of a primitive via a `using` alias |
| CB-2 | [#4](https://github.com/IvanPleshkov/cpplet/issues/4) | C-style cast around a member call on a class-template instance |
| CB-3 | [#5](https://github.com/IvanPleshkov/cpplet/issues/5) | Static method on explicit class-template specialisation via `#include` |
| CB-4 | [#6](https://github.com/IvanPleshkov/cpplet/issues/6) | `numeric_limits<T>::digits` through a template parameter returns the primary template value |
| CB-5 | [#7](https://github.com/IvanPleshkov/cpplet/issues/7) | `sizeof(T)` for a template parameter inside a function body is unresolved |
| CB-6 | [#8](https://github.com/IvanPleshkov/cpplet/issues/8) | `T(-1) >> 1` loop on unsigned template parameter hangs |
| CB-7 | [#9](https://github.com/IvanPleshkov/cpplet/issues/9) | Free function template called with an explicit template argument |
| CB-8 | [#10](https://github.com/IvanPleshkov/cpplet/issues/10) | Forwarding via `static_cast<T&&>(x)` loses the argument value |
| CB-9 | [#11](https://github.com/IvanPleshkov/cpplet/issues/11) | `static_cast<T&&>` on an lvalue doesn't pick the `T&&` overload |
| CB-10 | [#12](https://github.com/IvanPleshkov/cpplet/issues/12) | Template function returning `T&&` doesn't carry xvalue category at the call site |
| CB-11 | [#13](https://github.com/IvanPleshkov/cpplet/issues/13) | Trait-wrapped rvalue-ref return doesn't prefer `T&&` over `const T&` overload |
| CB-12 | [#14](https://github.com/IvanPleshkov/cpplet/issues/14) | Alias-template in parameter position blocks call dispatch |
| CB-13 | [#15](https://github.com/IvanPleshkov/cpplet/issues/15) | C-style cast to `unsigned char` in a comparison expression |
| CB-14 | [#16](https://github.com/IvanPleshkov/cpplet/issues/16) | `using` alias to template-instance blocks aliased static-method dispatch |
| CB-15 | [#17](https://github.com/IvanPleshkov/cpplet/issues/17) | `T(integer)` functional conversion inside template control flow |
| CB-16 | [#18](https://github.com/IvanPleshkov/cpplet/issues/18) | Wide string literals `L"..."` not supported in tree-interp |
| CB-17 | [#19](https://github.com/IvanPleshkov/cpplet/issues/19) | Subscript on field declared via using-alias to pointer type |
| CB-18 | [#20](https://github.com/IvanPleshkov/cpplet/issues/20) | Member overload resolution picks by name only, ignoring arg count |
| CB-19 | [#21](https://github.com/IvanPleshkov/cpplet/issues/21) | Copy-init of a class with a non-`int` primitive field loses class type |
| CB-20 | [#22](https://github.com/IvanPleshkov/cpplet/issues/22) | `own_field <cmp> param_field && member-call` parse gap |
| CB-21 | [#23](https://github.com/IvanPleshkov/cpplet/issues/23) | Member overload: class vs pointer in class template |
| CB-22 | [#24](https://github.com/IvanPleshkov/cpplet/issues/24) | Return-by-value of non-`int`-primitive-field class loses class type |
| CB-23 | [#25](https://github.com/IvanPleshkov/cpplet/issues/25) | Unary `!` on a call whose first arg is subscript / member / deref in conditional context |
| CB-24 | [#26](https://github.com/IvanPleshkov/cpplet/issues/26) | Unqualified static-member access from a member fn body |
| CB-25 | [#27](https://github.com/IvanPleshkov/cpplet/issues/27) | Return-by-value of multi-field class zeros out fields |
| CB-26 | [#28](https://github.com/IvanPleshkov/cpplet/issues/28) | Char literal deduces to `int` in template-arg-context overload |
| CB-27 | [#29](https://github.com/IvanPleshkov/cpplet/issues/29) | Comma operator in for-loop post-iter |
| CB-28 | [#30](https://github.com/IvanPleshkov/cpplet/issues/30) | Ternary in declarator-init position |
| CB-29 | [#31](https://github.com/IvanPleshkov/cpplet/issues/31) | Alias-template-id as functional cast `R(x)` |
| CB-30 | [#32](https://github.com/IvanPleshkov/cpplet/issues/32) | Operator-resolution depends on unrelated includes |
| CB-31 | [#33](https://github.com/IvanPleshkov/cpplet/issues/33) | Member overload 3-arg narrowing broken by unrelated 5-arg sibling |
| CB-32 | [#34](https://github.com/IvanPleshkov/cpplet/issues/34) | Qualified static-member access on class template from outside |
| CB-33 | [#35](https://github.com/IvanPleshkov/cpplet/issues/35) | C-style cast on void pointer |
| CB-34 | [#36](https://github.com/IvanPleshkov/cpplet/issues/36) | Calling template-deduced function-pointer callable fails |
| CB-35 | [#37](https://github.com/IvanPleshkov/cpplet/issues/37) | Field access on same-obj as call arg AND as trailing arg |
| CB-36 | [#38](https://github.com/IvanPleshkov/cpplet/issues/38) | Qualified-name through `allocator_traits` typedef chain unresolved |
| CB-37 | [#39](https://github.com/IvanPleshkov/cpplet/issues/39) | `bool` → `int` implicit conversion yields 0 |
| CB-38 | [#40](https://github.com/IvanPleshkov/cpplet/issues/40) | `assign(InputIt, InputIt)` template picks over `(size_type, const T&)` with integral args |
| CB-39 | [#41](https://github.com/IvanPleshkov/cpplet/issues/41) | Spec picker rejects type-alias requests |
| CB-40 | [#42](https://github.com/IvanPleshkov/cpplet/issues/42) | Member `operator=` picker rejects copy overload for lvalue arg |
| CB-41 | [#43](https://github.com/IvanPleshkov/cpplet/issues/43) | `std::move(x)` inlining defeats member-op= ref-binding tie-break |
| CB-42 | [#44](https://github.com/IvanPleshkov/cpplet/issues/44) | C++17 default-template-arg SFINAE not probed by picker |
| CB-43 | [#45](https://github.com/IvanPleshkov/cpplet/issues/45) | Static constexpr member init via nested using-alias fails |
| CB-44 | [#46](https://github.com/IvanPleshkov/cpplet/issues/46) | Parser ambiguity on `<` in template args with `::` + binary ops |
| CB-45 | [#47](https://github.com/IvanPleshkov/cpplet/issues/47) | Free templated operator+ syntax loses return-class identity |
| CB-46 | [#48](https://github.com/IvanPleshkov/cpplet/issues/48) | Two-arg ctor with default on second arg binds incorrectly |
| CB-47 | [#49](https://github.com/IvanPleshkov/cpplet/issues/49) | Multi-element brace-init of `std::initializer_list<T>` |
| CB-48 | [#50](https://github.com/IvanPleshkov/cpplet/issues/50) | Member-method lookup via class-template instance on `<chrono>::seconds` |
| CB-49 | [#51](https://github.com/IvanPleshkov/cpplet/issues/51) | `std::span` array-conversion ctor template doesn't deduce |
| CB-50 | [#52](https://github.com/IvanPleshkov/cpplet/issues/52) | Array type `T[N]` in template arg or `using` alias doesn't parse |
| CB-51 | [#53](https://github.com/IvanPleshkov/cpplet/issues/53) | `remove_volatile` / `remove_cv` don't strip volatile |
| CB-52 | [#54](https://github.com/IvanPleshkov/cpplet/issues/54) | `make_signed_t` / `make_unsigned_t` don't swap sign |
| CB-53 | [#55](https://github.com/IvanPleshkov/cpplet/issues/55) | `enable_if_t<true, T>` alias-template doesn't resolve to `T` |
| CB-54 | [#56](https://github.com/IvanPleshkov/cpplet/issues/56) | Implicit conversion from `integral_constant{}` braced temp misses |
| CB-55 | [#57](https://github.com/IvanPleshkov/cpplet/issues/57) | `std::next` second arg doesn't bridge to `iterator_traits::difference_type` |
| CB-56 | [#58](https://github.com/IvanPleshkov/cpplet/issues/58) | `std::size` / `std::empty` raw-array overload not preferred |
| CB-57 | [#59](https://github.com/IvanPleshkov/cpplet/issues/59) | Unsigned shift overflow not truncated to T's bit-width |
| CB-58 | [#60](https://github.com/IvanPleshkov/cpplet/issues/60) | Static const member defined out-of-class doesn't resolve |
| CB-59 | [#61](https://github.com/IvanPleshkov/cpplet/issues/61) | Assign from `static_cast<T&&>(...)` yields zero |
| CB-60 | [#62](https://github.com/IvanPleshkov/cpplet/issues/62) | `std::to_underlying` (`static_cast<__underlying_type(T)>` template body) |
| CB-61 | [#63](https://github.com/IvanPleshkov/cpplet/issues/63) | `numeric_limits<unsigned int>::min()` doesn't return 0 |
| CB-62 | [#64](https://github.com/IvanPleshkov/cpplet/issues/64) | `remove_reference_t<const T&>` loses the `const` |
| CB-63 | [#65](https://github.com/IvanPleshkov/cpplet/issues/65) | `auto` local from iterator subtraction doesn't unify with templated `D` |
| CB-64 | [#66](https://github.com/IvanPleshkov/cpplet/issues/66) | Cross-instantiation state leak between overload bodies |
| CB-65 | [#67](https://github.com/IvanPleshkov/cpplet/issues/67) | `static_cast<__underlying_type(T)>(e)` in template body fails |
| CB-66 | [#68](https://github.com/IvanPleshkov/cpplet/issues/68) | Ctor-init from `&ref` doesn't bind member pointer |
| CB-67 | [#69](https://github.com/IvanPleshkov/cpplet/issues/69) | `reverse_iterator(iter)` ctor doesn't bind `current` |
| CB-68 | [#70](https://github.com/IvanPleshkov/cpplet/issues/70) | `make_unique<T>(args...)` pack expansion fails |
| CB-69 | [#71](https://github.com/IvanPleshkov/cpplet/issues/71) | Duplicate template declaration shadows the defined overload |
| CB-70 | [#72](https://github.com/IvanPleshkov/cpplet/issues/72) | Operator overload resolution fails when operand is typed via a `using` alias |
| CB-71 | [#73](https://github.com/IvanPleshkov/cpplet/issues/73) | Member compound-op / unary-op on `chrono::duration` corrupts struct slot |
| CB-72 | [#74](https://github.com/IvanPleshkov/cpplet/issues/74) | `reference_wrapper` templated forwarding-ref ctor yields null |
| CB-73 | [#75](https://github.com/IvanPleshkov/cpplet/issues/75) | `operator=` overload with template-dependent param type doesn't resolve |
| CB-74 | [#76](https://github.com/IvanPleshkov/cpplet/issues/76) | `priority_queue<T>` default via `typename C::value_type` doesn't parse |
| CB-75 | [#77](https://github.com/IvanPleshkov/cpplet/issues/77) | Nested struct returned from template-class method loses struct-ness |
| CB-76 | [#78](https://github.com/IvanPleshkov/cpplet/issues/78) | `*it = v` deref-then-assign doesn't dispatch op= chain |
| CB-77 | [#79](https://github.com/IvanPleshkov/cpplet/issues/79) | Built-in `<=>` for primitive operands |
| CB-78 | [#80](https://github.com/IvanPleshkov/cpplet/issues/80) | `__builtin_bit_cast(To, from)` |
| CB-79 | [#81](https://github.com/IvanPleshkov/cpplet/issues/81) | `ratio<N, D>::num` / `::den` don't normalise via gcd |
| CB-80 | [#82](https://github.com/IvanPleshkov/cpplet/issues/82) | Explicit-template-arg function call `Cls::tmpl<X>(arg)` parsed as comparison chain |
| CB-81 | [#83](https://github.com/IvanPleshkov/cpplet/issues/83) | Field compare inside `operator==` returns wrong result |
| CB-82 | [#84](https://github.com/IvanPleshkov/cpplet/issues/84) | `auto` deduction of nested struct loses struct-ness when outer template has template-typed second param |
| CB-83 | [#85](https://github.com/IvanPleshkov/cpplet/issues/85) | Template instantiation: key computation cost on repeated references |
| CB-84 | [#86](https://github.com/IvanPleshkov/cpplet/issues/86) | `friend operator==` inside class template doesn't dispatch on instance args |
| CB-85 | [#87](https://github.com/IvanPleshkov/cpplet/issues/87) | Pack expansion of `static_cast<Args&&>(args)...` through functional-cast / ctor call |
| CB-86 | [#88](https://github.com/IvanPleshkov/cpplet/issues/88) | `auto` from header-shipped container's `begin()` loses pointer typedef |
| CB-87 | [#89](https://github.com/IvanPleshkov/cpplet/issues/89) | Namespace-scope `constexpr` enum-class variable doesn't fold on qualified access |
| CB-88 | [#90](https://github.com/IvanPleshkov/cpplet/issues/90) | `const T&` + `T&&` ctor pair on primitive T loses struct identity |
| CB-89 | [#91](https://github.com/IvanPleshkov/cpplet/issues/91) | `numeric_limits<T>::max()` returns `INT_MAX` for non-int T |
| CB-90 | [#92](https://github.com/IvanPleshkov/cpplet/issues/92) | CPO invocation through `inline constexpr __fn{}` not callable |
| CB-91 | [#93](https://github.com/IvanPleshkov/cpplet/issues/93) | `destroy_at` on class with overloaded ctors fails lookup |
| CB-92 | [#94](https://github.com/IvanPleshkov/cpplet/issues/94) | Functional cast of `static_cast<int&&>(arg)` on primitive doesn't fold |
| CB-93 | [#95](https://github.com/IvanPleshkov/cpplet/issues/95) | `static_cast<size_type>(-1)` via decltype-alias chain doesn't wrap |
| CB-94 | [#96](https://github.com/IvanPleshkov/cpplet/issues/96) | `friend bool operator== = default` without `<=>` doesn't generate body |
| CB-95 | [#97](https://github.com/IvanPleshkov/cpplet/issues/97) | Local class `struct X {};` inside function body fails |
| CB-96 | [#98](https://github.com/IvanPleshkov/cpplet/issues/98) | Forwarding-ref `<=>` operands rejected as non-arith |
| CB-97 | [#99](https://github.com/IvanPleshkov/cpplet/issues/99) | `using T = iterator_traits<It>::value_type; T()` doesn't fold |
| CB-98 | [#100](https://github.com/IvanPleshkov/cpplet/issues/100) | Namespace-scoped CPO invocation `ns::func(args)` not callable |
| CB-99 | [#101](https://github.com/IvanPleshkov/cpplet/issues/101) | `auto` deduction over function-template return loses type |
| CB-100 | [#102](https://github.com/IvanPleshkov/cpplet/issues/102) | Unnamed-Type-param ctor (`Cls(Tag)` — the canonical `std::optional(nullopt_t)` / `std::expected(in_place_t)` shape) |
| CB-101 | [#2](https://github.com/IvanPleshkov/cpplet/issues/2) | `if (opt)` / `while (it)` etc. on a class with `explicit operator bool()` |
| CB-102 | [#103](https://github.com/IvanPleshkov/cpplet/issues/103) | Templated CPO `operator()` via qualified namespace name |
| CB-103 | [#104](https://github.com/IvanPleshkov/cpplet/issues/104) | Tag literal with extra args to ctor |
| CB-104 | [#105](https://github.com/IvanPleshkov/cpplet/issues/105) | Unnamed parameter pack in templated `operator()` doesn't resolve |
| CB-105 | [#106](https://github.com/IvanPleshkov/cpplet/issues/106) | `requires` clause disambiguation fails for 3-arg member overload |
| CB-106 | [#107](https://github.com/IvanPleshkov/cpplet/issues/107) | Variadic template member with pointer first arg not found |
| CB-107 | [#108](https://github.com/IvanPleshkov/cpplet/issues/108) | Templated member operator on class template corrupts receiver |
| CB-108 | [#109](https://github.com/IvanPleshkov/cpplet/issues/109) | Ref-qualified member method not found by picker |
| CB-109 | [#110](https://github.com/IvanPleshkov/cpplet/issues/110) | `reverse_iterator` namespace-scope `operator!=` shadows ADL |
| CB-110 | [#111](https://github.com/IvanPleshkov/cpplet/issues/111) | `auto` deduction from static method via using-alias loses class type |
| CB-111 | [#112](https://github.com/IvanPleshkov/cpplet/issues/112) | Brace-init second arg in multi-arg member call |
| CB-112 | [#113](https://github.com/IvanPleshkov/cpplet/issues/113) | Nested proxy class `operator=` assigned through subscript call |
| CB-124 | [#114](https://github.com/IvanPleshkov/cpplet/issues/114) | `(T)x` / unqualified-call combinations in template body |
| CB-125 | [#115](https://github.com/IvanPleshkov/cpplet/issues/115) | Pointer-indirect class-template member assign doesn't dispatch `operator=` |
| CB-126 | [#116](https://github.com/IvanPleshkov/cpplet/issues/116) | Copy-init body skipped for class-template ctor |
| CB-127 | [#117](https://github.com/IvanPleshkov/cpplet/issues/117) | `(bool)x` explicit cast doesn't dispatch class-template `operator bool` |
| CB-128 | [#118](https://github.com/IvanPleshkov/cpplet/issues/118) | Placement-new `::new (void*) T(args...)` not supported |
| CB-129 | [#119](https://github.com/IvanPleshkov/cpplet/issues/119) | Function-pointer / function-type as template type argument fails |
| CB-130 | [#120](https://github.com/IvanPleshkov/cpplet/issues/120) | Partial template specialization member ops not dispatched |
| CB-131 | [#121](https://github.com/IvanPleshkov/cpplet/issues/121) | Namespace-scope function template with enum-class first arg + explicit template arg doesn't resolve |
| CB-132 | [#122](https://github.com/IvanPleshkov/cpplet/issues/122) | Brace-init temporary as binary-op operand for enum class |
| CB-133 | [#123](https://github.com/IvanPleshkov/cpplet/issues/123) | Chained `static_cast` + bit-op + comparison in if-condition |
| CB-134 | [#124](https://github.com/IvanPleshkov/cpplet/issues/124) | `from_chars` with trailing enum-class arg doesn't dispatch |
| CB-135 | [#125](https://github.com/IvanPleshkov/cpplet/issues/125) | Member access via `this->` / unqualified on class template in nested template `operator()` |
| CB-136 | [#126](https://github.com/IvanPleshkov/cpplet/issues/126) | Placement-new zero-arg form doesn't default-init |
| CB-137 | [#127](https://github.com/IvanPleshkov/cpplet/issues/127) | Placement-new on class-template TemplateId doesn't find ctors |
| CB-138 | [#128](https://github.com/IvanPleshkov/cpplet/issues/128) | Explicit template arg on member template fn doesn't dispatch |
| CB-139 | [#129](https://github.com/IvanPleshkov/cpplet/issues/129) | Calling `operator()` on a class-template arg inside a template fn body |
| CB-140 | [#130](https://github.com/IvanPleshkov/cpplet/issues/130) | Namespace-scope template class + template member fn + member access |
| CB-141 | [#131](https://github.com/IvanPleshkov/cpplet/issues/131) | Variadic template fn with compound first param fails to parse — RESOLVED 2026-05-28 |
| CB-142 | [#132](https://github.com/IvanPleshkov/cpplet/issues/132) | Variadic template fn calling function-typed param via `args...` doesn't lower |
| CB-143 | [#133](https://github.com/IvanPleshkov/cpplet/issues/133) | Partial ordering of overlapping template ctors ✅ RESOLVED 2026-05-28 |
| CB-144 | [#134](https://github.com/IvanPleshkov/cpplet/issues/134) | Free fn template can't deduce class-template pack `tuple<Types...>` |
| CB-145 | [#135](https://github.com/IvanPleshkov/cpplet/issues/135) | No stable per-template-instantiation tag |
| CB-146 | [#136](https://github.com/IvanPleshkov/cpplet/issues/136) | Copy-init from a literal skipped the converting ctor ✅ RESOLVED 2026-05-28 |
| CB-147 | [#137](https://github.com/IvanPleshkov/cpplet/issues/137) | Mixed `*` `/` `+` `-` precedence evaluates incorrectly |
| CB-148 | [#138](https://github.com/IvanPleshkov/cpplet/issues/138) | Virtual `const` method override not dispatched ✅ RESOLVED 2026-05-27 |
| CB-149 | [#139](https://github.com/IvanPleshkov/cpplet/issues/139) | Templated `new` or placement-`new` of templated type from template body fails |
| CB-150 | [#140](https://github.com/IvanPleshkov/cpplet/issues/140) | `__is_convertible_to` doesn't handle arithmetic conversions |
| CB-151 | [#141](https://github.com/IvanPleshkov/cpplet/issues/141) | Recursive partial spec on array rank isn't selected |
| CB-152 | [#142](https://github.com/IvanPleshkov/cpplet/issues/142) | `decltype(call-expr)` in template body doesn't lower |
| CB-153 | [#143](https://github.com/IvanPleshkov/cpplet/issues/143) | Empty-pack fold expression doesn't lower |
| CB-154 | [#144](https://github.com/IvanPleshkov/cpplet/issues/144) | Unary `!` in template-arg fold doesn't lower |
| CB-155 | [#145](https://github.com/IvanPleshkov/cpplet/issues/145) | Per-T constant in template ctor bakes to first instantiation |
| CB-156 | [#146](https://github.com/IvanPleshkov/cpplet/issues/146) | Member template not found when called from free fn template |
| CB-157 | [#147](https://github.com/IvanPleshkov/cpplet/issues/147) | Explicit `(int)` cast on a reference operand dropped the conversion op ✅ RESOLVED 2026-05-28 |
| CB-158 | [#148](https://github.com/IvanPleshkov/cpplet/issues/148) | Paren-init fails when member fns shadow ctor param types — RESOLVED 2026-05-28 |
| CB-159 | [#149](https://github.com/IvanPleshkov/cpplet/issues/149) | Conversion operator `operator T()` not dispatched implicitly |
| CB-160 | [#150](https://github.com/IvanPleshkov/cpplet/issues/150) | `auto` deduces wrong type for class-method return value |
| CB-161 | [#151](https://github.com/IvanPleshkov/cpplet/issues/151) | Static template member fn not dispatched via class name |
| CB-162 | [#152](https://github.com/IvanPleshkov/cpplet/issues/152) | Ref-qualified member overload set dispatch ✅ RESOLVED 2026-05-28 |
| CB-163 | [#153](https://github.com/IvanPleshkov/cpplet/issues/153) | Template fn default arg & inline enum arg dispatch fail |
| CB-164 | [#154](https://github.com/IvanPleshkov/cpplet/issues/154) | `vector<TemplateStruct<const T>>` destructor fails |
| CB-165 | [#155](https://github.com/IvanPleshkov/cpplet/issues/155) | Non-template ctor preferred over a better-matching template ✅ RESOLVED 2026-05-28 |
| CB-166 | [#156](https://github.com/IvanPleshkov/cpplet/issues/156) | Dependent default template parameter + multi-arg paren ctor ✅ RESOLVED 2026-05-28 |
| CB-167 | [#157](https://github.com/IvanPleshkov/cpplet/issues/157) | `operator==` dispatch edge cases — RESOLVED 2026-05-28 |
| CB-168 | [#158](https://github.com/IvanPleshkov/cpplet/issues/158) | REGRESSION: field-access on rvalue returned from templated member fn |
| CB-169 | [#159](https://github.com/IvanPleshkov/cpplet/issues/159) | Templated ctor in partial specialization not dispatched |
| CB-170 | [#160](https://github.com/IvanPleshkov/cpplet/issues/160) | Templated `new TT<T>()` inside templated ctor body — RESOLVED 2026-05-28 |
| CB-171 | [#161](https://github.com/IvanPleshkov/cpplet/issues/161) | Namespaced class ctor with same-class param not resolved ✅ RESOLVED 2026-05-28 |
| CB-172 | [#162](https://github.com/IvanPleshkov/cpplet/issues/162) | Method call on variadic partial-spec instance ✅ RESOLVED 2026-05-28 |
| CB-173 | [#163](https://github.com/IvanPleshkov/cpplet/issues/163) | `const`-qualified receiver + template member call not resolved ✅ RESOLVED 2026-05-28 |
| CB-174 | [#164](https://github.com/IvanPleshkov/cpplet/issues/164) | Value category of a call-result receiver for ref-qualified dispatch ✅ RESOLVED 2026-05-28 |
| CB-175 | [#165](https://github.com/IvanPleshkov/cpplet/issues/165) | REGRESSION: forwarding-ref cast into const-ref ctor param ✅ RESOLVED 2026-05-28 |
| CB-176 | [#166](https://github.com/IvanPleshkov/cpplet/issues/166) | Parser: unnamed param with default refused (single-slot ambiguity guard) ✅ RESOLVED 2026-05-31 |
| CB-177 | [#167](https://github.com/IvanPleshkov/cpplet/issues/167) | Template class `operator=(T)` vs deleted `operator=(const A&)` — wrong overload picked ✅ RESOLVED 2026-05-31 |
| CB-178 | [#168](https://github.com/IvanPleshkov/cpplet/issues/168) | Class-template instantiator drops methods with multiple unnamed params ✅ WORKAROUND (named params) |
| CB-179 | [#169](https://github.com/IvanPleshkov/cpplet/issues/169) | Reference-typed field mem-init: rvalues the init expression instead of binding ✅ RESOLVED 2026-05-31 |
| CB-180 | [#170](https://github.com/IvanPleshkov/cpplet/issues/170) | Self-class ctor param + non-struct arg picks deleted copy ctor over template ✅ RESOLVED 2026-05-30 |
| CB-181 | [#171](https://github.com/IvanPleshkov/cpplet/issues/171) | `&fn<T>` / TemplateId in expression position doesn't lower to FuncAddr ✅ RESOLVED 2026-05-30 |
| CB-182 | [#172](https://github.com/IvanPleshkov/cpplet/issues/172) | Paren-less lambda `[]{ body }` + IIFE call on a LambdaExpr ✅ RESOLVED 2026-05-30 |
| CB-183 | [#173](https://github.com/IvanPleshkov/cpplet/issues/173) | Variadic `std::thread` ctor — pack-capture closure body not lowered |
| CB-184 | [#174](https://github.com/IvanPleshkov/cpplet/issues/174) | Glvalue ternary lowered to rvalue → ref-returning `std::min` returned dangling temp ✅ RESOLVED 2026-05-30 |
| CB-185 | [#175](https://github.com/IvanPleshkov/cpplet/issues/175) | TemplateId callee at direct-call site doesn't resolve to instance ✅ RESOLVED 2026-05-30 |
| CB-186 | [#176](https://github.com/IvanPleshkov/cpplet/issues/176) | `continue` inside `while`/`for` loop escapes function frame ✅ RESOLVED 2026-05-30 |
| CB-187 | [#177](https://github.com/IvanPleshkov/cpplet/issues/177) | Parser: TemplateId with FunctionType arg + reference suffix doesn't fold in expression position. |
| CB-188 | [#178](https://github.com/IvanPleshkov/cpplet/issues/178) | VarDecl init from Call returning Reference skips move/copy ctor. |
| CB-189 | [#179](https://github.com/IvanPleshkov/cpplet/issues/179) | Canonical variadic `std::thread` ctor — three compounding closure-typing blockers in templated callers. |
| CB-190 | [#180](https://github.com/IvanPleshkov/cpplet/issues/180) | Variadic ctor of a non-template class isn't instantiated at call sites. |
| CB-191 | [#181](https://github.com/IvanPleshkov/cpplet/issues/181) | Defaulted friend `operator==` (`friend bool operator==(T, T) = default;`) doesn't field-compare. |
| CB-192 | [#182](https://github.com/IvanPleshkov/cpplet/issues/182) | Nested-class member access from inside an explicit specialisation lowers to `Placeholder "member-access on non-class type"`. |
| CB-193 | [#183](https://github.com/IvanPleshkov/cpplet/issues/183) | `<` / `>` / `<=` / `>=` aren't auto-derived from a USER-DEFINED `operator<=>` — only `= default` <=> triggers the `derive_compa... |
| CB-194 | [#184](https://github.com/IvanPleshkov/cpplet/issues/184) | Pre-fold of `BinaryOp =(Type, Default)` blocks 2-param method declarations on partial specs whose FIRST param type is non-NameRef. |
| CB-195 | [#185](https://github.com/IvanPleshkov/cpplet/issues/185) | `T*&` (reference-to-pointer) parameter doesn't fold inside a partial-spec class body. |
| CB-196 | [#186](https://github.com/IvanPleshkov/cpplet/issues/186) | Conversion operator declarator with a pointer / reference-returning conversion type doesn't form a method declaration. |
| CB-197 | [#187](https://github.com/IvanPleshkov/cpplet/issues/187) | `make_any<T>(args...)` forwards through `any(in_place_type<T>, args...)` and broke in two coupled places: variable-template ins... |
| CB-198 | [#188](https://github.com/IvanPleshkov/cpplet/issues/188) | Operator-assignment picker prefers non-template `operator=(const T&)` over template `operator=(U)` when the RHS type `U` can im... |
| CB-199 | [#189](https://github.com/IvanPleshkov/cpplet/issues/189) | `auto* p = …` not deduced (`contains_auto_anchor` didn't descend through `PointerType` wrappers); blocked `std::any::emplace`'s... |
| CB-200 | [#190](https://github.com/IvanPleshkov/cpplet/issues/190) | Free-template overload resolution: `T*(any*)` pointer-form vs `T(any&)` reference-form picker mis-resolution AND lazily-materia... |
| CB-201 | [#191](https://github.com/IvanPleshkov/cpplet/issues/191) | default-filled args lose their mark across deep_copy |
| CB-202 | [#192](https://github.com/IvanPleshkov/cpplet/issues/192) | in-namespace name-lookup family |
| CB-203 | [#193](https://github.com/IvanPleshkov/cpplet/issues/193) | default-arg fill on a class-template-id used as another template's argument leaks across instance lookup |
| CB-204 | [#194](https://github.com/IvanPleshkov/cpplet/issues/194) | forwarding-ref deduction wraps the arg twice when the arg's type is a reference |
| CB-205 | [#195](https://github.com/IvanPleshkov/cpplet/issues/195) | `auto` inside a class with an inner-iterator having `operator*` plus callable-class fields called as `pred_(x)` lose implicit `... |
| CB-206 | [#196](https://github.com/IvanPleshkov/cpplet/issues/196) | an inner class template instantiated as a concrete specialization from inside an outer-class-template instance binds with the O... |
| CB-207 | [#197](https://github.com/IvanPleshkov/cpplet/issues/197) | `static_cast<T&&>(t)` in transparent-functor body lowers as `AddrOf(t)`, so the subsequent built-in `==` / `<` / `+` compares o... |
| CB-208 | [#198](https://github.com/IvanPleshkov/cpplet/issues/198) | parameter with a non-literal default-argument expression followed by another parameter dropped the whole declaration — function... |
| CB-209 | [#199](https://github.com/IvanPleshkov/cpplet/issues/199) | `iterator_t<conditional_t<bool, …>>` inside an outer-class-template instance scope — the substituted iterator body's `Base` ali... |
| CB-210 | [#200](https://github.com/IvanPleshkov/cpplet/issues/200) | callable-object dispatch went inert when a variable's type was deduced by `auto` from a function return whose return type is a... |
| CB-211 | [#201](https://github.com/IvanPleshkov/cpplet/issues/201) | CRTP-injected hidden friend `operator\|` declared inside a class template was unreachable via ADL on a derived class — `Derived... |
| CB-212 | [#202](https://github.com/IvanPleshkov/cpplet/issues/202) | alias-template TemplateIds in a friend operator\|'s return type don't reduce post-substitute; pipe form produces a duplicate `re... |
| CB-213 | [#203](https://github.com/IvanPleshkov/cpplet/issues/203) | ASan-found heap-use-after-free in `evaluate_constraint` reached through `pick_best`'s template- candidate ranking: `Declaration... |
| CB-214 | [#204](https://github.com/IvanPleshkov/cpplet/issues/204) | `v \| views::transform(lambda)` pipe form: the friend `operator\|`'s body produces a `static_cast<D&&>(closure)(static_cast<R&&>(... |
| CB-215 | [#205](https://github.com/IvanPleshkov/cpplet/issues/205) | non-deterministic `Placeholder "call target unresolved"` when several `template for` blocks iterate the same tuple-like type: t... |
| CB-216 | [#206](https://github.com/IvanPleshkov/cpplet/issues/206) | user `operator<=>` returning an ordering class crashes |
| CB-217 | [#207](https://github.com/IvanPleshkov/cpplet/issues/207) | `get<I>(t)` on a const tuple — really: deducing a class-template PACK through a `const X<Types...>&` parameter |
| CB-218 | [#208](https://github.com/IvanPleshkov/cpplet/issues/208) | recursive metafunction whose member value uses a ternary + a parameter pack |
| CB-219 | [#209](https://github.com/IvanPleshkov/cpplet/issues/209) | BARE dependent-member-typedef pack `typename Trait<A>::type...` is not reduced |
| CB-220 | [#210](https://github.com/IvanPleshkov/cpplet/issues/210) | comma fold expression `(expr, ...)` |
| CB-221 | [#211](https://github.com/IvanPleshkov/cpplet/issues/211) | pack forwarded into a recursive member's ctor / reference element storage |
| CB-222 | [#212](https://github.com/IvanPleshkov/cpplet/issues/212) | `tuple_element<I, tuple<…>>::type` and `tuple_size<tuple<…>>::value` reads Placeholder |
| CB-223 | [#213](https://github.com/IvanPleshkov/cpplet/issues/213) | deducing the SAME pack from two class-template-pack parameters re-accumulated instead of consistency-checking |
| CB-224 | [#214](https://github.com/IvanPleshkov/cpplet/issues/214) | multi-declarator paren-init mis-parses the second declarator |
| CB-225 | [#215](https://github.com/IvanPleshkov/cpplet/issues/215) | `std::string::operator+=(char |
| CB-226 | [#216](https://github.com/IvanPleshkov/cpplet/issues/216) | by-value return of a struct whose only field is a `std::string` aliases the caller's prior result's heap buffer once the SBO bo... |
| CB-227 | [#217](https://github.com/IvanPleshkov/cpplet/issues/217) | `it->method( |
| CB-229 | [#218](https://github.com/IvanPleshkov/cpplet/issues/218) | `operator=(const T&) = default` on a class whose only field is a `std::string` surfaces as "function 'operator=' has no body" a... |
| CB-230 | [#219](https://github.com/IvanPleshkov/cpplet/issues/219) | static method called from a non-static member function receives the caller's `this` as an extra leading argument |
| CB-231 | [#220](https://github.com/IvanPleshkov/cpplet/issues/220) | reading a `static constexpr` member from inside the SAME class's other member functions fails: `Placeholder "unsupported expres... |
| CB-232 | [#221](https://github.com/IvanPleshkov/cpplet/issues/221) | post-decrement in a `for`-loop condition `i-- > 0` lowers to `Placeholder "unsupported expression kind"` |
| CB-235 | [#222](https://github.com/IvanPleshkov/cpplet/issues/222) | constructor with a member-init list `: Base(args |
| CB-236 | [#223](https://github.com/IvanPleshkov/cpplet/issues/223) | member-value as an explicit NTTP arg to a function template that also deduces a pack |
| CB-237 | [#224](https://github.com/IvanPleshkov/cpplet/issues/224) | C++20 relational rewrite `a < b` → `(a <=> b) < 0` not synthesised |
| CB-238 | [#225](https://github.com/IvanPleshkov/cpplet/issues/225) | member-operator picker prefers a `(const T&)` overload reachable through a user-defined conversion to a `(CharT)` overload that... |
| CB-239 | [#3](https://github.com/IvanPleshkov/cpplet/issues/3) | class-scope `static constexpr int N = ...;` used as the bound of a sibling member-array zeroes out the array's declared length — every subsequent `... |
| CB-240 | [#226](https://github.com/IvanPleshkov/cpplet/issues/226) | a parenthesised assignment `(name = expr)` mis-parses as a one-parameter param-list |
