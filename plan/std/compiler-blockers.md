# Compiler blockers discovered while implementing `std/` — **archived**

> **STATUS: archived / closed for new entries.** This file is the
> historical log of compiler limitations that the std-implementation
> session encountered between CB-1 and CB-111. Resolved entries stay
> here for git-blame context; the still-open / partially-resolved
> subset has been moved into [**open-blockers.md**](open-blockers.md),
> which is the active tracker for new work. New CB IDs should be
> opened against `open-blockers.md`.
>
> If a test `.skip` file links to a `compiler-blockers.md#cb-N` anchor
> and the underlying issue is still open, the same anchor exists in
> `open-blockers.md` (the new file preserves the legacy CB IDs).

This file was the canonical list of tree-interp / resolver limitations
that the parallel std-implementation session hit while trying to write
**standard-compliant** bodies in `std/*` headers. Each entry has a
**minimal repro** that fails on the pinned binary
([`.work-std/cpplet`](../../.work-std/)) plus a list of std surface it
blocks.

Per the collaboration rules, the std side does NOT route around these
with workarounds — they're left as `throw 0;` or correct-but-blocked
code until the upstream compiler session lifts the limitation.

## Index

| ID | One-line | Severity |
|----|----------|----------|
| [CB-1](#cb-1--value-initialisation-of-a-primitive-via-a-using-alias) | ✅ ~~`T()` value-init for primitive through `using char_type = char;`~~ — landed | high |
| [CB-2](#cb-2--c-style-cast-around-a-member-call-on-a-class-template-instance) | ✅ ~~`(int)obj.method()` cast around member call~~ — landed (parser-side; `cast-builtin` now defers when a postfix operator follows `rhs`) | medium |
| [CB-3](#cb-3--static-method-on-explicit-class-template-specialisation-via-include) | ✅ ~~`S<T>::method()` when `S<T>` is an explicit spec reached through `#include`~~ — landed (alias-routed forms; direct `std::char_traits<char>::*` already worked) | high |
| [CB-4](#cb-4--numeric_limitstdigits-through-a-template-parameter-returns-the-primary-template-value) | ✅ ~~`numeric_limits<T>::digits` from inside a template fn returns the primary's `0`, not the specialisation's value~~ — landed | high |
| [CB-5](#cb-5--sizeoft-for-a-template-parameter-inside-a-function-body-is-unresolved) | ✅ ~~`sizeof(T)` inside a template fn body → "type unresolved"~~ — landed (parser-side; `sizeof(T)` now claims the parens before `cast-unary-ambig`) | high |
| [CB-6](#cb-6--t-1--1-loop-on-unsigned-template-parameter-hangs) | ✅ ~~`T(-1) >> 1` loop with unsigned template parameter hangs (sign-extension on the right shift?)~~ — landed | high |
| [CB-7](#cb-7--free-function-template-called-with-an-explicit-template-argument) | ✅ ~~`f<T>(args)` — explicit template arg in a function call — never dispatches~~ — landed | **critical** |
| [CB-8](#cb-8--forwarding-via-static_castt-loses-the-argument-value) | ✅ ~~`static_cast<T&&>(x)` in a forwarding template loses the actual value (returns 0)~~ — landed | **critical** |
| [CB-9](#cb-9--static_castt-on-an-lvalue-doesnt-pick-the-t-overload) | ✅ ~~`f(static_cast<X&&>(lvalue))` picks the `X&` overload instead of `X&&` — rvalue category not propagated to overload resolution~~ — landed | high |
| [CB-10](#cb-10--template-function-returning-t-doesnt-carry-xvalue-category-at-the-call-site) | ✅ ~~`f(my_move(x))` where `my_move` is a template returning `T&&` picks the `f(int&)` overload — concrete-return-type version picks `f(int&&)` correctly~~ — landed (`std::move` path; `std::forward` still gated on alias-template-in-param-type) | **critical** |
| [CB-11](#cb-11--trait-wrapped-rvalue-ref-return-doesnt-prefer-t-over-const-t-overload) | ✅ ~~`f(my_move(x))` returning `remove_reference_t<T>&&` picks `const int&` over `int&&` when both overloads exist — pure `T&&` return type works~~ — landed | **critical** |
| [CB-12](#cb-12--alias-template-in-parameter-position-blocks-call-dispatch) | ✅ ~~`my_forward<int>(x)` whose param type is `remove_reference_t<T>&` (or `typename remove_reference<T>::type&`) fails with "call target unresolved" — substituted alias-template in parameter position isn't matched against the argument~~ — landed | **critical** |
| [CB-13](#cb-13--c-style-cast-to-unsigned-char-in-a-comparison-expression) | ✅ ~~`(unsigned char)c1 < (unsigned char)c2` reports "unsupported pointer binary op" — char_traits<char>::lt body for std-conformant unsigned ordering~~ — landed | high |
| [CB-14](#cb-14--using-alias-to-template-instance-blocks-aliased-static-method-dispatch) | ✅ ~~`using T = std::char_traits<char>; T::length("hi")` fails ("call target unresolved") even though direct `std::char_traits<char>::length("hi")` works — type-alias-to-template-instance doesn't carry through to qualified static lookup~~ — landed (covered by [CB-3](#cb-3)'s path-based fallback in `alias_target_scope`) | medium |
| [CB-15](#cb-15--tinteger-functional-conversion-inside-template-control-flow) | ✅ ~~`T(1)` / `T(0)` inside a template fn's `if` / `while` condition: "unsupported statement kind"~~ — landed (parser-side; ref/ptr-type rules defer to expression interpretation for NameRef-typed bases inside non-multi-param ParenGroups) | high |
| [CB-16](#cb-16--wide-string-literals-l-not-supported-in-tree-interp) | ✅ ~~`L"abc"` wide string literals: any access on the pointed-to data trips "unsupported statement kind"~~ — landed (parser-side type-keyword family + element-width-aware StringConst materialiser) | medium |
| [CB-17](#cb-17--subscript-on-field-declared-via-using-alias-to-pointer-type) | ✅ ~~`const_pointer data_; … data_[pos];` where `using const_pointer = const value_type*;` reports "subscript: base has no type"~~ — landed | **critical** |
| [CB-18](#cb-18--member-overload-resolution-picks-by-name-only-ignoring-arg-count) | ✅ ~~`a.compare(b)` where the class has both `compare(sv)` and `compare(size_type, size_type, sv)` dispatches to the **3-arg** overload~~ — landed (lower-side `find_method` now narrows by user-arg count when multiple same-name candidates survive name + const-ness) | **critical** |
| [CB-19](#cb-19--copy-init-of-a-class-with-a-non-int-primitive-field-loses-class-type) | ✅ ~~`X b = a;` (or `X b(a);`) of a class whose only field is `unsigned long` / `long` / `unsigned int` / `short` / `char` / `bool` / `long long` returns a value that subsequent `b.member()` calls treat as **non-class**~~ — landed as a side-effect of [CB-17](#cb-17)'s `flatten_class_fields` scope-anchor fix | **critical** |
| [CB-20](#cb-20--ownfield-cmp-paramfield--member-call-parse-gap) | ✅ ~~`v_ >= o.v_ && method()` inside a member fn body trips "unsupported statement kind"~~ — landed (ref/ptr-type rules now defer when the previous sibling is `.` or `->`, leaving member-access to claim the RHS NameRef first) | medium |
| [CB-21](#cb-21--member-overload-class-vs-pointer-in-class-template) | ✅ ~~`X<T>::foo(X<T>)` vs `X<T>::foo(const T*)`: calling with an `X<T>` lvalue picks the pointer overload~~ — landed (`pick_by_const` no longer drops same-fallback-bucket ambiguity; lower-side tiebreak narrows by structural arg-vs-param type compatibility — class-or-scalar arg against a pointer param scores a hard penalty, exact struct / int match wins. 3-way `foo(X) + foo(T) + foo(const T*)` and 2-way `foo(X) + foo(T)` shapes also resolve) | **critical** |
| [CB-22](#cb-22--return-by-value-of-non-int-primitive-field-class-loses-class-type) | ✅ ~~`X b = a.method_returning_X();` where `X` has a non-`int` primitive field — `b.size()` afterwards faults as non-class~~ — landed (`lower_call_expr` now routes `target->is_constructor` through the Construct path with a fresh temp instead of threading the enclosing method's `this`) | **critical** |
| [CB-23](#cb-23--unary--on-a-call-whose-first-arg-is-subscript--member--deref-in-conditional-context) | ✅ ~~`if (!fn(arr[0], 0))` (or `while (!fn(s[n], …))`) fails with "call callee shape not yet lowered"~~ — landed (parser-side; `unary-logical-sign` now defers when the operand is followed by `(…)` / `[…]`, letting postfix `func-call` / `subscript-expr` claim the chain first) | high |
| [CB-24](#cb-24--unqualified-static-member-access-from-a-member-fn-body) | ✅ ~~`return npos;` inside a member fn body fails with "ambiguous or unresolved name" when `npos` is a `static constexpr` member of the same class~~ — landed (`lower_name_ref` mirrors `lower_qualified_name`'s literal-init fold; the fold helper now also recognises `T(literal)` / `static_cast<T>(literal)` / `~|-|+` shapes — covers `npos = size_type(-1)`. The `var-decl` parser rule was extended to synthesise the CallExpr for `Type Name = TypeName(arg);` inside ClassBody, where `func-call` is forbidden by design) | **critical** |
| [CB-25](#cb-25--return-by-value-of-multi-field-class-zeros-out-fields) | ✅ ~~CB-22 fixed the single-field crash; the multi-field shape no longer crashes but the returned class is **zero-initialised**~~ — landed (CB-22's Construct routing trusted the resolver-pinned `target` ctor; for multi-ctor classes this was the wrong overload — fix re-picks via `pick_constructor` by arg-type score) | **critical** |
| [CB-26](#cb-26--char-literal-deduces-to-int-in-template-arg-context-overload) | ✅ ~~`a.foo('h')` on `X<char>::foo(CharT)` + `X<char>::foo(X)` fails as "ambiguous member"~~ — landed (CB-21's structural tiebreak adds a "same-kind scalar conversion" tier scoring `Int↔Int` / `Float↔Float` / `Bool↔Bool` partial match above pure mismatch, plus a symmetric scalar-vs-Struct penalty so a matching-kind sibling wins outright) | **critical** |
| [CB-27](#cb-27--comma-operator-in-for-loop-post-iter) | ✅ ~~`for (; cond; ++i, ++j)` trips "unsupported statement kind"~~ — landed (for-stmt rule folds `Expr , Expr (, Expr)*` post-iter into a `CommaExpr`; lower routes Block-shaped iter through `run_stmt`; scope-builder ForStmt walks multi-decl init Block's children directly into the for-scope) | high |
| [CB-28](#cb-28--ternary-in-declarator-init-position) | ✅ ~~`int a = cond ? x : y;` trips "unsupported statement kind"~~ — landed (parser-side; `binary-op` defers assignment-class operators when the next slot is `?`, letting ternary-expr fold the conditional before var-decl claims the `= Expr ;` shape) | high |
| [CB-29](#cb-29--alias-template-id-as-functional-cast-r-x) ✅ | `R(m)` where `using R = common_type_t<M, N>;` (any alias-template-id) fails with "call target unresolved". Plain `int(m)` / `T(m)` (template-param) work; alias-template-id in functional-cast position doesn't resolve. Blocks `<numeric>::gcd` / `<numeric>::lcm` bodies that need explicit conversion to `common_type_t<M, N>` | medium |
| [CB-30](#cb-30--operator-resolution-depends-on-unrelated-includes) ✅ | `std::array<int, 3> a, b; a == b` fails with "function 'operator==' has no body" when only `<array>` is included. Adding `#include <string>` or `#include <vector>` (in either order) clears it. Likely a name-lookup ordering gap that consumes the wrong (declaration-only) `operator==` candidate from one of `<compare>` / `<iterator>` until a later header re-declares + defines a sibling that breaks the tie. Blocks `<array>` equality tests in isolation | high |
| [CB-31](#cb-31--member-overload-3-arg-narrowing-broken-by-unrelated-5-arg-sibling) | ✅ ~~3-way overload `foo(sz, sz, X)` + `foo(sz, sz, X, sz, sz)` + `foo(sz, sz, const T*)` with a 3-arg call reports "ambiguous member"~~ — landed (CB-21 tiebreak now mirrors `find_method::arity_matches` and enforces `args.size() ∈ [required, total]` derived from the source ParamList — the 5-arg sibling's `required=5` knocks it out of the tiebreak set) | **critical** |
| [CB-32](#cb-32--qualified-static-member-access-on-class-template-from-outside) | ✅ ~~`std::string_view::npos` (qualified access from outside the class) fails with "call target unresolved"~~ — landed (`fold_variable_templates::try_inline_class_member` now peels the post-substitute `CallExpr(NameRef alias, ArgList(literal))` shape down to the bare literal so the inlined value the consumer sees is a plain constant — class-scope alias names never escape into the consumer's lookup) | high |
| [CB-33](#cb-33--c-style-cast-on-void-pointer) ✅ | `(char*)v` where `v: void*` fails with "unsupported statement kind". Implicit `void* v = buf;` works; only the explicit C-style cast back trips. Blocks every `<cstring>` body that takes `void*` (`memcpy`, `memmove`, `memset`, `memchr`, `memcmp`). Also blocks `(const char*)"hello"` literal-cast forms | high |
| [CB-34](#cb-34--calling-template-deduced-function-pointer-callable-fails) ✅ | `template<class F> int call(int x, F f) { return f(x); }` invoked with a free function (`call(4, is_even)`) reports "call target unresolved" on `f(x)`. The callable is passed in but the body can't dispatch through it. Blocks every `<algorithm>` body that takes a `UnaryPredicate` / `Generator` / `BinaryOp` (`find_if`, `count_if`, `all_of`, `for_each`, `copy_if`, `generate`, `transform`, …) — the majority of `<algorithm>` | **critical** |
| [CB-35](#cb-35--field-access-on-same-obj-as-call-arg-and-as-trailing-arg) ✅ | `compare(0, sv.size_, sv)` faulted "FieldAccess parent is not a struct value" because the type-context lookup of `X` inside the class scope hit the ctor `X(...)` first, masking the class type. `infer_type` couldn't resolve `sv.size_`'s class, every candidate dropped, and the lowerer's by-name fallback took the first IR hit in source order — the 1-arg `compare(X)` overload. Two-part fix: `infer_type` MemberAccess prefers Type-kind candidates when the class name has both a Type and a Function candidate; `lower_call_expr`'s by-name fallback now arity-filters before picking. Test pinned: `member_call_same_obj_field_and_arg.in` | high |
| [CB-36](#cb-36--qualified-name-through-allocator_traits-typedef-chain-unresolved) ✅ | `allocator_traits<allocator<int>>::propagate_on_container_copy_assignment::value` raises "qualified-name: unresolved". The trait's typedef chains through a SFINAE detection idiom (`alloc_propagate_copy<A>::type` → `false_type` → `integral_constant<bool, false>`), and cpplet's `lower_type` / qualified-name lookup can't ground the second `::` step (the alias resolution succeeds but treating the result as a class for further `::member` lookup misses). Blocks `<vector>::operator=` POCCA branch — without honoring `propagate_on_container_copy_assignment`, custom-allocator containers won't propagate correctly | **critical** |
| [CB-40](#cb-40--member-operator-picker-rejects-copy-overload-for-lvalue-arg) ✅ | `b = a` on `std::vector<int>` picks the move overload because the picker's NameRef-vs-TemplateId compare (param uses injected class name) didn't match — copy ranked Incompat, so move won by being the only non-incompat. Body then did storage-transfer on the lvalue, corrupting `a`. Even after a successful pick, the lowerer's primary-method ast_node didn't map to the instance's clone, leaving the binary op as a raw struct copy. Fixed: picker NameRef-vs-TemplateId injected-name branch + lowerer find_method fallback + ref-kind/const tiebreak for ambiguous instance op= sets | **critical** |
| [CB-37](#cb-37--bool-to-int-implicit-conversion-yields-0) ✅ | `int x = true;` yields `x == 0`; `return true;` from an `int main()` exits with status 0; `(int)true` likewise yields 0. The IR carries the value as a `BoolConst true` with no `Convert` wrapper; the interp's `Assign` stuffs the bool payload into the int slot without integral promotion per [conv.prom]/6. Other bool contexts (ternary condition, `if`, `b + 0`) work because they read the bool through paths that don't widen the payload. Blocks `<vector>::operator=` POCCA / POCMA bool-condition tests in any form that needs the value to compare equal to 1, and trip-wires anywhere `bool` flows into an integral context | high |
| [CB-38](#cb-38--assigninputit-inputit-template-picks-over-size_type-const-t--with-integral-args) ✅ | `v.assign(3, 42)` was picking `template<class InputIt> assign(InputIt, InputIt)` instead of the `(size_type, const T&)` concrete overload. Resolved by using the C++20 `requires (!is_integral_v<InputIt>)` clause in `<vector>` — cpplet's picker already honors `requires` via `evaluate_constraint` on the template's `constraint_expr`. The C++17 default-template-arg `enable_if_t` form is still not probed by the picker — filed as CB-42 | **critical** |
| [CB-39](#cb-39--spec-picker-rejects-type-alias-requests) ✅ | `lim<UL>` against spec `lim<unsigned long>` (where `using UL = unsigned long`) silently picked the primary because `types_equal` compared `BuiltinType` against `NameRef` without alias-peeling. Same for `numeric_limits<std::size_t>` (where `size_t = decltype(sizeof(0))`). Surfaced as `max()` returning 0 or "method not found" in trait bodies. Fix: spec picker now peels using-alias / typedef hops on request args, and recognises `decltype(sizeof(...))` as `unsigned long`. Lower-side class lookup gets the same retry. The nested-trait member-alias case (`<vector>::max_size`) still pending | high |
| [CB-43](#cb-43--static-constexpr-member-init-via-nested-using-alias-fails) ✅ | `template<class R> struct radd { using type = rat<R::num>; static constexpr int num = type::num; };` — `radd<X>::num` faulted "qualified-name: unresolved". `try_inline_class_member` substituted primary params into `num`'s init but left in-class `using` aliases (`type`) unsubstituted (they aren't template params). Fix: after substituting primary params, walk the result and replace each in-class `using X = Y;` NameRef with `Y` re-substituted. Note: the canonical `<ratio>` shape `ratio<R1::num * R2::den + ..., ...>` still fails to parse (parser ambiguity on `<` in template args containing `::` + binary ops); filed separately as CB-44 | high |
| [CB-41](#cb-41--stdmovex-inlining-defeats-member-op-ref-binding-tie-break) ✅ | `dst = std::move(src)` ranked copy and move op= as a tie because the picker couldn't reduce `remove_reference_t<T>` past its alias body and fell back to `kRankConversion=30` for both candidates. Fix: `conversion_rank` now reduces well-known structural traits (`remove_reference_t`, `remove_cv_t`, `remove_const_t`, `remove_volatile_t`) at the top — per [meta.trans] these are purely structural ops on types. Tests pinned: unit `std_move_dispatch.in` + std `move_assign.in` (restored to canonical `std::move`) | high |
| [CB-42](#cb-42--c17-default-template-arg-sfinae-not-probed-by-picker) ✅ | C++17 SFINAE via unnamed default template arg (`class = enable_if_t<…>`) wasn't honored — picker didn't probe substitution failure into defaults. Fix: `rank_template_candidate` walks template params after deduction; for each `enable_if_t<X>` default it evaluates `X` via `evaluate_constraint` (var-templates / intrinsics / logical ops all fold via the same path). A literal `false` drops the candidate, matching the standard's substitution-failure semantics | low |
| [CB-44](#cb-44--parser-ambiguity-on--in-template-args-with--binary-ops) ✅ | Parser closed `<` as a comparison before the trailing `,` / `>` were seen when template args mixed `Cls::member` accesses with binary operators (`ratio<R1::num + R2::num, R1::den * R2::den>`). Fix: `binary-op` defers on `<` when a matching `>` with a `,` at depth 0 is reachable; `pointer-type` defers on `Cls::member * NameRef` inside template-arg context. `<ratio>::ratio_add` family now parses canonically; arithmetic test unskipped | low |
| [CB-45](#cb-45--free-templated-operator-syntax-loses-return-class-identity) | ✅ ~~`X<double> sum = a + b;` calling `template<class T> X<T> operator+(const X<T>&, const X<T>&)` returns a value whose subsequent member access faults with "FieldAccess parent is not a struct value"~~ — landed (parser + deduce). Root cause split across two phases: (1) `template-id-typed` didn't recognise an `OperatorName` trailing the `<args>`, so binary-op claimed `<` as a comparison and the FuncDef never folded (extend `unambig_trailing` to OperatorName + brace-init); (2) `deduce_template_args` collected NTTPs separately from type-param names and only merged them when at least one type param existed — for a pure-NTTP free operator template (`template<int N> operator&(const B<N>&, const B<N>&)`) the deduction loop ran with empty name set, returned `true` without binding `N`, and rank scored the unsubstituted `B<N>` pattern as incompatible. Fix in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp): always merge `deducible_nttp_names` into `type_param_names` | **critical** |
| [CB-46](#cb-46--two-arg-ctor-with-default-on-second-arg-binds-incorrectly) | ✅ ~~`X<double> z(5.0);` against `X(T r = 0, T i = 0)` didn't bind cleanly~~ — landed. Two converging fixes in `lower.cpp`: (1) `pick_constructor` now accepts ctors whose user-param count exceeds the supplied arg count when the trailing params carry default-init expressions; (2) `build_class_ctor_call_block` lowers each missing trailing param's default initializer and pushes it into the synth ctor `Call` so the callee doesn't read uninit storage | high |
| [CB-47](#cb-47--multi-element-brace-init-of-stdinitializer_list) | ✅ ~~`std::initializer_list<int> il{1, 2, 3};` reports "multi-element brace-init not yet supported"~~ — landed. Var-decl form via `build_il_var_init_block`; call-site form (`f({1, 2, 3})` against an `initializer_list<E>` parameter) via the new `IrKind::ExprBlock` (stmts + trailing expr) and `build_il_call_arg_block` in [`src/ir/lower.cpp`](../../src/ir/lower.cpp) — the helper synth's a hidden IL temp + backing array in the current function's locals and emits an ExprBlock whose trailing child is the temp's VarRef. Range-for over a brace-init (`for (int v : {7, 8, 9})`) is a separate gap — desugar emits `auto __range = {7,8,9};` and the IL-from-brace-auto rule isn't wired through `resolve_auto` | medium |
| [CB-48](#cb-48--member-method-lookup-via-class-template-instance-on-chrono-seconds) | ✅ ~~`std::chrono::seconds s(42); s.count();` reports "method not found"~~ — landed. Root cause: `<chrono>` splits `class duration` into a forward declaration (carrying the `Period = ratio<1>` default) and the body-bearing redeclaration. The instantiator's name-keyed template map kept the FIRST-seen TemplateDecl — the forward — so substitution produced a method-less ClassDecl. Fix in [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp): in `materialize_one`, when the picked primary's wrapped ClassDecl carries no ClassBody, walk sibling decls in the same scope and swap in the body-bearing one as the substitute source. Mapping stays keyed by template-param NAME (Rep / Period match across redecls), specs stay attached to whichever primary scope_builder linked them to | high |
| [CB-70](#cb-70--operator-overload-resolution-fails-when-operand-is-typed-via-using-alias) | ✅ ~~`a == b` where both vars are typed via a `using` alias (e.g. `std::chrono::seconds = duration<int64_t>`) falls through to primitive `BinaryOp Eq` on the struct payload instead of resolving to the ADL-found `operator==<Rep, Period>(duration&, duration&)` template~~ — landed. Two converging gaps: ADL didn't recurse into the alias's target when collecting associated namespaces (fixed in [`src/semantics/adl.cpp`](../../src/semantics/adl.cpp)), and template-arg deduction's structural patterns (TemplateId / PointerType / ReferenceType / etc.) didn't peel non-template using-aliases on the arg side (fixed in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)). `tests/std/chrono/duration_compare.in` unskipped | medium |
| [CB-49](#cb-49--span-array-conversion-ctor-template-doesnt-deduce) | ✅ ~~`std::span<int> s(a)` where `a: std::array<int, 4>` reports "function 'span<int, dynamic_extent>' has no body"~~ — landed. Not a deduction gap as originally diagnosed — `pick_constructor`'s `ctor_param_score` accepted the copy ctor `span(const span&)` against an unrelated-class `Struct` arg (score 60 via the `pt->kind == at->kind` fallback), pre-empting the template-ctor fallback. Fix: return -1 for Struct-vs-Struct different-class pairs in `ctor_param_score`. `try_instantiate_ctor_template` then deduces the matching `span(array<U,N>&)` ctor | medium |
| [CB-50](#cb-50--array-type-tn-in-template-arg-or-using-alias-doesnt-parse) | ✅ `int[N]` in template-arg / partial-spec head now parses. `array-type` rule extended to fire in `TemplateArgList` / `Root` / `NamespaceBody` / `ClassBody` parents (was ParenGroup-only) and to accept `Greater`/`RightShift` as terminators. `elaborated-type-spec` now refuses on `struct Foo<…>` (`<` follower) so the partial-spec head folds via `class-decl` instead of getting `struct` eaten. `spec_type_params` includes NTTPs so `T[N]`'s size slot is deducible. `select_specialization`'s default-pad helper fills the primary's defaults when the call site omits trailing args. `deduce_pattern`'s `ArrayType` branch made stricter in `strict_partial_spec` mode (unbounded pattern only matches unbounded arg; NTTP size matches opaque NameRef in partial-ordering). Regression test: [`tests/unit/tree_interp/cb50_array_template_arg.in`](../../tests/unit/tree_interp/cb50_array_template_arg.in) | resolved |
| [CB-51](#cb-51--remove_volatile-and-remove_cv-dont-strip-volatile) | ✅ ~~`std::remove_volatile_t<volatile int>` doesn't reduce to `int`~~ — landed (deduce_pattern's `const T` strip-and-match generalised to also cover `volatile T`). `remove_cv_t<const volatile int>` still gates on a separate parser issue: `const volatile T` doesn't fold to a nested QualifiedType — the leading `const` is left as a stray TokenKw | low |
| [CB-52](#cb-52--make_signed_t--make_unsigned_t-dont-swap-sign) | ✅ ~~`std::make_signed_t<unsigned int>` doesn't reduce to `int`~~ — landed. Root cause was `resolve_type_alias_head` / `inline_type_alias_target` only consulting `type_alias_classes`, which is populated when the PRIMARY class template carries `using type = X;` directly. For traits whose primary is an empty forward declaration and `using type` lives only in specs (`make_signed`, `make_unsigned`, `enable_if`), the lookup missed. Fix: fall back to the generic `class_templates` map; `select_specialization` then picks the spec and reads its `using type` | low |
| [CB-53](#cb-53--enable_if_t-alias-template-doesnt-resolve-to-t) | ✅ ~~`std::enable_if_t<true, int>` doesn't become `int`~~ — landed (shared fix with CB-52, see that entry for details) | medium |
| [CB-54](#cb-54--implicit-conversion-from-integral_constant-braced-temp-misses) | ✅ User-defined conversion T → primitive landed. (a) `conversion-op-decl` now folds the definition shape (`{ body }`), landed under CB-101; (b) `collect_one_function` spells conversion-op names from the FuncDef's RETURN type rather than the source `OperatorName.text` so post-substitute `operator T()` becomes `operator int()` (CB-101 partial) — extended here to handle alias-target returns (`operator value_type()` resolved to its target's primitive kind); (c) `lower_var_decl` now invokes a class's conversion operator when the init is class-typed and the var is a builtin (Int / Bool / Float) — iterates the class methods for any `operator <…>` whose return type matches the var's kind/width, materialises the init, and emits `Call(operator <…>, &temp)`. Regression test: [`tests/unit/tree_interp/cb54_user_conversion_to_primitive.in`](../../tests/unit/tree_interp/cb54_user_conversion_to_primitive.in) | resolved |
| [CB-55](#cb-55--stdnext-second-arg-doesnt-bridge-to-iterator_traitsdifference_type) | ✅ `std::next(it, 3)` — landed. `deduce_template_args`'s second-arg pattern was `typename iterator_traits<InputIt>::difference_type` — a non-deducible context per [temp.deduct.type]/5 that the deducer was treating as a structural mismatch, rejecting the candidate. Fix: accept QualifiedName patterns as wildcards in `deduce_pattern` (deduction skips the position; the post-deduction `rank_template_candidate` runs `conversion_rank` against the substituted concrete type for the real compatibility check). Companion fallback in `rank_template_candidate`: when the substituted param is still an unresolved trait-member QualifiedName, accept the arg with `kRankUserConversion` so the candidate stays viable | resolved |
| [CB-56](#cb-56--stdbeginend-raw-array-overload-not-preferred) | ✅ Partial — named array-ref form `T (&a)[N]` now parses via a `func-param-rescue` branch (ParenExpr-with-inner `SubscriptExpr(CallExpr(T, ArgList(UnaryOp&(a))), N)` → `ParamDecl(ReferenceType(ArrayType(T, N)), a)`). UNNAMED form `T (&)[N]` (parsed as ParenGroup with peer `[Type, ParenGroup{&}, BracketGroup{N}]`) now parses too via a second branch in the same rule. Both `std::end(arr) - std::begin(arr)` (named) and `test::my_size(arr)` (unnamed, no `const`) reach the picker. Remaining residual: const-qualified array binding — `const T (&)[N]` parameter doesn't deduce against a non-const `int[N]` arg, so the canonical `std::size(arr)` / `std::cbegin` overloads still don't pick. That's a deducer / candidate-rank issue, not parsing. Regression tests: [`tests/unit/tree_interp/cb56_array_iterator_overload.in`](../../tests/unit/tree_interp/cb56_array_iterator_overload.in), [`tests/unit/tree_interp/cb56_unnamed_array_ref_param.in`](../../tests/unit/tree_interp/cb56_unnamed_array_ref_param.in) | partial |
| [CB-57](#cb-57--unsigned-shift-overflow-not-truncated-to-ts-bit-width) | ✅ ~~`0x10u << 28` for `unsigned int` yields `0x1_0000_0000` instead of `0`~~ — landed (tree-interp `BitShl` now masks to LHS bit-width when the LHS slot type is unsigned; var-decl and call slots pin the declared type so the mask sees the right width; integer-literal suffixes `u`/`l`/`ll` now thread from lexer through AST through deduce / IR so `0x80000000u` round-trips as `unsigned int` and `std::rotl(0x80000000u, 1)` deduces `T = unsigned int`) | medium |
| [CB-58](#cb-58--static-const-member-defined-out-of-class-doesnt-resolve) | ✅ ~~`struct X { static const X less; }; inline constexpr X X::less{-1};` — qualified `X::less` access fails ("member-access on non-class type" / "qualified-name: unresolved"). The out-of-class `inline constexpr` definition doesn't bind to the in-class declaration. Blocks `<compare>::strong_ordering::less` / `weak_ordering::less` / `partial_ordering::less` etc. — every 3-way-ordering category constant~~ — landed. Out-of-line `Type Cls::name{...}` now parses into a `VarDecl` (var-decl / init-list / expr-stmt rule extensions for QualifiedName declarators), `register_var_decl` re-points the in-class Declaration at the out-of-line VarDecl so the initializer is reachable, `lookup()` prefers the body-bearing class scope over the forward, and IR `collect_globals_inner` + `resolve_class_decl` follow the same forward-vs-body preference | high |
| [CB-59](#cb-59--assign-from-static_castt-yields-zero) | ✅ ~~`a = static_cast<int&&>(b);` leaves `a == 0` instead of `a == 7`~~ — landed (tree-interp `Assign` and `VarDecl` now deref a Reference-typed rvalue payload when the destination slot isn't itself a reference; pre-fix the `bind_ref → AddrOf` IR shape was carrying a `Value*` payload that got copied verbatim into the primitive slot). `std::swap<T>` for primitives works | high |
| [CB-75](#cb-75--nested-struct-returned-from-template-class-method-loses-struct-ness) | ✅ ~~Nested struct returned by value from a class-template's method loses its struct identity at the call site (`auto n = o.make(&x); n.ptr` fails)~~ — landed. `injected.primary_class_scope` now walks past TemplateParams so the substitute()-time pin drop matches the primary's nested Decl, and `infer_type(CallExpr)` delegates to MemberAccess for the receiver-class return-type chase. Unblocks `forward_list::iterator` and family | high |
| [CB-77](#cb-77--built-in--for-primitive-operands) | ✅ Built-in `a <=> b` on primitives lowers to a Ternary chain producing int `-1` / `0` / `1` — landed | medium |
| [CB-78](#cb-78--__builtin_bit_castto-from) | ✅ `__builtin_bit_cast(To, from)` for IEEE-754 ↔ integer pairs via intrinsics fold + IR Convert with bit-cast marker + tree-interp `memcpy`-style copy — landed | medium |
| [CB-79](#cb-79--rationn-d-num--den-dont-normalise-via-gcd) | ✅ ~~`ratio<2, 4>::num != 1` because std/ratio didn't normalise~~ — landed. Parser fix enables `static constexpr T v = call(N, D) + lit;` inside ClassBody (func-call now fires in init context; binary-op recognises ParenExpr defer); `std/ratio` updated to compute num/den via `std::__ratio_gcd`. `ratio<2,4> == ratio<1,2>` now true | medium |
| [CB-80](#cb-80--explicit-template-arg-function-call-clstmpltargx-parsed-as-comparison-chain) | ✅ ~~`Cls::tmpl<X>(arg)` parsed as `(Cls::tmpl < X) > (arg)` comparison chain~~ — landed (parser-side; binary-op defers `>` followed by ParenExpr when a matching `<` after a QualifiedName/NameRef is found; template-id-typed accepts ParenExpr trailing for QualifiedName heads). `duration_cast<T>(d)` parses; deeper trait-member fold still gated as the CB-48 follow-on | medium |
| [CB-81](#cb-81--field-compare-inside-operator-returns-wrong-result) | ✅ Field-compare inside member `operator==` body — landed | **critical** |
| [CB-82](#cb-82--auto-deduction-of-nested-struct-loses-struct-ness-when-outer-template-has-template-typed-second-param) | ✅ `auto b = c.begin()` for a class template whose second template arg is a nested TemplateId — landed. `deduce.cpp`'s MemberAccess canonical-name builder bailed on a nested TemplateId arg (e.g. `myalloc<int>`); first-pass `infer_type` returned null and the second pass deep-copied the primary's begin return type whose `NameRef iter` pointed at the primary's nested iter Decl (absent from `class_ast_to_ir_`). Fix: make the canonical-name builder recursive so nested TemplateIds spell to their own canonical form, letting the first pass land on the instance's begin and inherit its re-resolved nested-iter pin | resolved |
| [CB-83](#cb-83--template-instantiation-key-computation-cost-on-repeated-references) | ✅ Template-instantiation cache key was computed by `synth_template_id` (deep_copy of every arg + Node-tree allocation) on every call including cache hits. Added `spell_canonical` fast path that writes the canonical name directly to a string with no Node allocations. Was a critical wall-clock blocker before the parser-composer merge; the parser merge has since reduced overall instantiation pressure so the residual benefit is now within measurement noise, but the optimisation remains in place | resolved |
| [CB-84](#cb-84--friend-operator-inside-class-template-doesnt-dispatch-on-instance-args) | ✅ Friend `operator==` inside class template dispatching to the instance — landed. `resolve_binary_op_target` had a Class-scope fallback for picker pins of primary member operators, but no equivalent for friend operators that are collected as FREE functions from the instance body. Fix: when the `fn_ast_to_ir_` lookup misses for a pinned `BinaryOp.resolved_decl`, search `module_->functions` for a free function whose name matches and whose first param's class type matches the LHS receiver — picks up the instantiated friend | resolved |
| [CB-85](#cb-85--pack-expansion-of-static_castargs--throws-from-functional-cast-or-ctor-call) | ✅ Pack expansion of `static_cast<Args&&>(args)...` — landed. `expand_pack` in `substitute.cpp` drove expansion off the FIRST pack-name found by `find_pack_name_in_pattern`, binding only that pack per iteration. A pattern referencing two sibling packs (`Args` and `args`) left the second pack unsubstituted; cloned `static_cast<int&&>(args)` ended up with bare `(NameRef args)` in every clone. Fix: collect every distinct pack name in the pattern via `collect_pack_names_in_pattern`, enforce equal lengths, and bind ALL of them to their i-th element per iteration | resolved |
| [CB-86](#cb-86--auto-from-headerized-container-begin-loses-pointer-typedef) | ✅ `auto b = v.begin()` on a header-shipped container whose primary lives in a namespace — landed. The MemberAccess canonical builder ran an UNQUALIFIED lookup, which from `main`'s block scope never walked into the primary's namespace where the instantiator parks the spec. Fix: on unqualified-lookup miss for a namespaced TemplateId head, retry with a qualified path `[ns..., name<args>]`. The fix also tightened the overload-set picker for the no-call-arg MemberAccess case: drop function-template Decls, dispatch on receiver const-ness to pick between `begin()` / `begin() const`, and bail otherwise so a later `resolve_overloads` pass can pin the correct overload | resolved |
| [CB-87](#cb-87--namespace-scope-constexpr-enum-class-variable-doesnt-fold-on-qualified-access) | ✅ ~~`namespace ns { constexpr E e_a = E::A; }` then `ns::e_a` reports "qualified-name expression: unsupported decl kind"~~ — landed. `eval_int_constexpr`'s QualifiedName case only handled `DeclKind::Variable` leaves, so an enumerator-leaf qname like `E::A` returned `nullopt` and the fold gave up. Fix: also recognise `DeclKind::Enumerator`, returning the declared `enumerator_value`. Unblocks `inline constexpr memory_order memory_order_relaxed = memory_order::relaxed;` and any enum-class-typed namespace-scope constant | low |
| [CB-88](#cb-88--const-t-vs-t-ctor-pair-on-primitive-t-loses-struct-identity) | ✅ T1.3 — `H(const T&)` + `H(T&&)` ctor pair on primitive T landed. `ctor_param_score` returned the same score (60) for both ctors against a primitive arg, so the picker flagged the pair as ambiguous and `build_class_ctor_call_block` fell through to the broken fallback that stuffed an IntConst into the struct slot. Fix: tie-break primitive same-kind matches in favour of the `&&`-form ctor (param-decl AST has ReferenceType.punct_id == LogicalAnd). Both bodies are observationally equivalent for primitives so the deterministic pick lands a working ctor without semantic change. Regression test: [`tests/unit/tree_interp/cb88_dual_ctor_primitive.in`](../../tests/unit/tree_interp/cb88_dual_ctor_primitive.in) | resolved |
| [CB-89](#cb-89--numeric_limitstmax-returns-int_max-for-non-int-t) | ✅ T1.1 — `numeric_limits<long>::max()` etc. landed. `spell_tid_canonical` in `overload.cpp` (used by `callee_path` to build the QN-lookup key) dropped `type_modifiers` on `BuiltinType`, so `long` (= `BuiltinType(Int, +Long)`) spelled as `"int"` and the call routed into `numeric_limits<int>::max`. Fix: mirror `instantiate.cpp`'s `spell` and `resolver.cpp`'s `spell_canonical` — emit `unsigned` / `signed` / `short` / `long` / `long long` around the primary keyword so `long` spells as `"long int"`. Unblocks saturation arithmetic / chrono bounds / generic numeric paths for non-int T | resolved |
| [CB-90](#cb-90--cpo-invocation-through-inline-constexpr-fn-not-callable) | ✅ T1.2 — CPO invocation `inline constexpr __fn func{}; func(args);` landed. The resolver pinned the call's target to `__fn::operator()` directly, so `lower_call_expr` skipped its `!target` callable-object dispatch and emitted `Call(operator(), args)` with NO `this` arg — the interpreter then read `args[0]` as `this`. Fix: after the implicit-`this` (same-class) branch, when target's name carries an `operator()` (or `operator()<...>`) marker, walk the scope chain for a variable / global with the callee's name whose class matches the target's `owning_class`, synthesise `&recv` as the `this` arg. Unblocks the entire `std::ranges::*` CPO surface | resolved |
| [CB-91](#cb-91--destroy_at-on-class-with-overloaded-ctors-fails-lookup) | ✅ T2.1 — pseudo-destructor lookup landed. `lower_call_expr`'s member-call branch called `find_method(cls, method_ast.text, …)` with the bare class name `P` (parser stores `~P` as a NameRef whose text is `P` with `is_destructor_name=true`), which matched every same-name ctor entry and reported ambiguity. Fix: when `is_dtor_call`, prepend `~` to the lookup name so the destructor's synthetic `~ClassName` slot matches directly. Regression test: [`tests/unit/tree_interp/cb91_destroy_at_overloaded_ctors.in`](../../tests/unit/tree_interp/cb91_destroy_at_overloaded_ctors.in) | resolved |
| [CB-92](#cb-92--functional-cast-of-static_castintarg-on-primitive-doesnt-fold) | ✅ T2.2 — functional-cast of `static_cast<int&&>` on primitive landed. Two combined gaps: (a) parser had no rule for `BuiltinType (args)` in expression position so the fold never produced a `CallExpr(BuiltinType, ArgList)`; (b) the existing BuiltinType-cast branch in `lower_call_expr` blindly overrode the inner's type with the cast target, masking the Reference type that downstream VarDecl / Assign / call-arg-binding handlers use to know "deref the Value*  before storing into a non-reference slot." Fix: new `builtin-functional-cast` parser rule + preserve the Reference type when inner is reference-typed (existing deref-on-store paths then fire). Regression test: [`tests/unit/tree_interp/cb92_functional_cast_static_cast.in`](../../tests/unit/tree_interp/cb92_functional_cast_static_cast.in) | resolved |
| [CB-93](#cb-93--static_castunsignedt-1-doesnt-wrap-to-all-ones) | ✅ Resolved. `static_cast<size_type>(-1)` now wraps to all-ones even through the canonical `using size_t = decltype(sizeof(0));` alias chain. `lower_type` got a `case NodeKind::DecltypeExpr` that recognises the `decltype(sizeof(…))` body shape and returns `unsigned long` (`a.int_t(64, /*is_signed=*/false)`) — without it, the DecltypeExpr leaf returned null, the cast's target type stayed unknown, and the `-1` literal stored as the signed value with no `Convert` to flip its bits. Regression test: [`tests/unit/tree_interp/cb93_decltype_alias_cast.in`](../../tests/unit/tree_interp/cb93_decltype_alias_cast.in) | resolved |
| [CB-94](#cb-94--friend-bool-operator--default-without--doesnt-generate-body) | ✅ Defaulted `==` without sibling `<=>` landed. The existing `derive_comparison_ops` pass only triggered on a defaulted `<=>` and synthesised all six relational / equality bodies from it. Fix: `is_equality_default_decl` recognises the standalone `==` shape; `process_class_body` synthesises `==` + `!=` bodies for each equality-only position (`build_equality_body` already handles the field-wise pairwise compare). The first synth REPLACES the original defaulted FuncDecl in place (otherwise the body-less original would coexist with the synthesised body and the picker could land on the empty one); `!=` inserts after. The source FuncDecl is deep-copied before the splice so the `!=` synth sees a stable reference even after the `==` splice mutates the slot. Regression test: [`tests/unit/tree_interp/cb94_defaulted_equality_only.in`](../../tests/unit/tree_interp/cb94_defaulted_equality_only.in) | resolved |
| [CB-95](#cb-95--local-class-struct-x--inside-function-body-fails) | ✅ Local `struct` / `enum` decls inside a function body land. The class itself was already collected by the walker; the local decl AST just needed a no-op `lower_stmt` branch instead of the "unsupported statement kind" placeholder (`lower_stmt.cpp`'s ClassDecl/EnumDecl cases now emit an empty Block). The enum case additionally needed `enum-decl`'s parent-kind list to include `Block` (previously Root / NamespaceBody / ClassBody only); a separate refuse-on-`using` guard keeps `using enum Suit;` parsing as a using-enum-declaration. Regression test: [`tests/unit/tree_interp/cb95_local_class.in`](../../tests/unit/tree_interp/cb95_local_class.in) | resolved |
| [CB-96](#cb-96--forwarding-ref--operands-rejected-as-non-arith) | ✅ Forwarding-ref `<=>` operands landed. `lower_binary_op`'s spaceship branch classified the operand types by their raw `kind` — for a forwarding-reference body the operand kind was `Reference`, not in the arith / pointer set, so the lowering bailed to a "non-arith operands" placeholder. Fix: peel one level of Reference before classifying. The `to_rvalue` wrap that follows reads the referent's value at runtime, so the IR shape is correct once we accept the operand types. Unblocks the canonical `compare_three_way::operator()` body. Regression test: [`tests/unit/tree_interp/cb96_forwarding_ref_spaceship.in`](../../tests/unit/tree_interp/cb96_forwarding_ref_spaceship.in) | resolved |
| [CB-97](#cb-97--using-talias-from-iterator_traits--t-in-template-body-doesnt-fold) | `template<class It> void f(It first) { using T = typename iterator_traits<It>::value_type; *first = T(); }` reports "call target unresolved" at the `T()` value-init. Same shape with `using T = X;` where X is a concrete builtin type works. Affects all generic uninitialized_* and meta-aware algorithm bodies. Worked around via a `__init(T*)` helper that deduces T from the pointee | medium |
| [CB-98](#cb-98--namespace-scoped-cpo-invocation-nsfuncargs-not-callable) | ✅ Qualified CPO call `ns::func(args)` landed. CB-90's callable-object dispatch in `lower_call_expr` gated on `callee.kind == NodeKind::NameRef`; the QualifiedName-callee path fell through to "call target unresolved." Fix: alongside the NameRef branch, handle QualifiedName callees — lower the QN to its `VarRef` / `GlobalRef`, peek its class type for `operator()`, and emit the implicit-`this` member call with `&recv` as the first arg. Residual: the `using ns::func; func(5);` using-declaration form still fails (different lookup path). Regression test: [`tests/unit/tree_interp/cb98_namespace_scoped_cpo.in`](../../tests/unit/tree_interp/cb98_namespace_scoped_cpo.in) | resolved |
| [CB-99](#cb-99--auto-deduction-over-function-template-return-loses-type) | ✅ Auto over function-template return landed. Two converging gaps in `infer_type` for CallExpr: (a) every `TemplateId(...)`-callee was treated as a class-construction value-init prvalue (returning the TemplateId itself as the inferred type), so function-template calls' `auto` slots got filled with the function-template id; (b) the function-template deduction path skipped explicit template args, so calls whose only template-param appears in the return type left the substitution as a dependent NameRef. Fix: discriminate TemplateId callees by the leaf's `resolved_decl` kind (only class / type-alias heads count as type construction), and seed the substitution map with explicit template args from the TemplateId callee before deducing from call args. Unblocks the canonical `auto in_ms = duration_cast<…>(…)` shape; the `tests/std/chrono/duration_cast.in` skip is removed. Regression test: [`tests/unit/tree_interp/cb99_auto_func_template_return.in`](../../tests/unit/tree_interp/cb99_auto_func_template_return.in) | resolved |
| [CB-100](#cb-100--unnamed-type-param-ctor-and-mem-init-list-cascade) | ✅ Unnamed-Type-param ctor (`Cls(Tag)` — the canonical `std::optional(nullopt_t)` / `std::expected(in_place_t)` shape) landed. `paren-expr` lifted `(Tag)` to `ParenExpr{NameRef Tag}` before `ctor-def` could claim it, the ctor stayed loose, the trailing `: f1(...), f2(...)` mem-init-list captured only the first entry, and `ctor-def` then mis-claimed subsequent mem-inits as inner ctors. Lookup of fields the fake ctors shadowed (`storage_` on `optional`) came back ambiguous. Fix: `func-param-rescue` grew a NameRef-branch rescue (mirrors the vexing-parse `Cls(Box& y)` shape); `ctor-def` defends against a stray `,` to its left. Regression test: [`tests/unit/tree_interp/cb100_unnamed_param_ctor.in`](../../tests/unit/tree_interp/cb100_unnamed_param_ctor.in) | resolved |
| [CB-101](#cb-101--explicit-operator-bool-in-bool-context-doesnt-invoke) | ✅ `if (opt)` / `while (it)` etc. on a class with `explicit operator bool()` landed. `conversion-op-decl` only handled the decl form (`operator bool() const;`); the canonical definition shape (`operator bool() const { … }`) fell through. `collect_one_function`'s OperatorName branch routed only operators with a `punct_id` — `keyword_id`-bearing conversion operators (`operator bool`, `operator int`) never registered. And `lower_if` fed the raw struct value into `to_bool`, which silently returns false for any ValueList payload. Fix: (a) extend `conversion-op-decl` to also emit FuncDef for the body form; (b) extend `collect_one_function` to spell `operator <kw>` / `operator <name>` for conversion ops; (c) new `contextual_to_bool` helper synthesises `Call(operator bool, &cond)` when an `if` condition's type carries one. Regression test: [`tests/unit/tree_interp/cb101_explicit_operator_bool.in`](../../tests/unit/tree_interp/cb101_explicit_operator_bool.in) | resolved |
| [CB-102](#cb-102--templated-cpo-operator-via-qualified-namespace-name) | ✅ `ns::func(5)` where `func` is `constexpr fn{}` with templated `operator()` lands. `resolve_callee` dropped the `path.size() == 1` gate on the callable-object dispatch path so qualified-name CPOs now reach `pick_best` and the template gets instantiated. The type lookup uses the variable's own owning scope (was caller's scope, which missed `fn` inside `ns`). The QualifiedName leaf stays unbound when the picked target came via callable-object dispatch so `lower_call_expr` can recover `&func` as the implicit `this` arg — extended that branch to handle QualifiedName callees and `global_var_map_` lookups alongside the existing NameRef + `var_map_` shape. Regression test: [`tests/unit/tree_interp/cb102_qualified_templated_cpo.in`](../../tests/unit/tree_interp/cb102_qualified_templated_cpo.in) | resolved |
| [CB-103](#cb-103--tag-literal-with-extra-args-to-ctor-or-fn-fails) | ✅ Partial — free-function form `void f(std::in_place_t)` now parses. `func-param-rescue` got a branch: in the func-decl-shape (Type-Name-ParenExpr at Root / NamespaceBody / ClassBody), an unnamed bare NameRef / QualifiedName inside the ParenExpr rewrites into `ParamDecl(NameRef/QualifiedName)` so the func-def folds and the call resolves. The `optional<int>(in_place, 42)` / `expected<int,int>(in_place, 42)` variants remain blocked but the residual is COMPILER-SIDE, not std-side: `<expected>` already declares the `template<class... Args> expected(in_place_t, Args&&...)` ctor and it still fails. The picker can't deduce a templated callable whose first param is a NON-deduced tag (`in_place_t`) followed by a deduced pack — call resolves only when the leading tag is the SOLE arg. Same shape applies to free functions (`sum(tag, 20, 22)` also fails). Regression test: [`tests/unit/tree_interp/cb103_unnamed_tag_param.in`](../../tests/unit/tree_interp/cb103_unnamed_tag_param.in) | partial |
| [CB-104](#cb-104--unnamed-parameter-pack-in-templated-operator-doesnt-resolve) | Unnamed pack `operator()(A&&...)` on CPO struct → `ns::cpo(args)` reports unresolved. Naming the pack (`A&&... args`) makes it resolve. Blocks the canonical `std::ranges::*` stub shape | high |
| [CB-105](#cb-105--requires-clause-disambiguation-fails-for-3-arg-member-overload) | `insert(pos, size_t, T&)` vs `template<In> requires !is_integral_v<In> insert(pos, In, In)` — picker picks size_t even when args are `int*`. CB-38's identical 2-arg shape (`assign`) works. Blocks canonical `vector::insert(pos, InputIt, InputIt)` | high |
| [CB-106](#cb-106--variadic-template-member-with-pointer-first-arg-not-found) | `template<class... Args> R emplace(T* pos, Args&&... args)` on a class template → `v.emplace(ptr, x)` reports "method not found". Same shape with `int pos` (non-pointer) works. Blocks `vector::emplace(const_iterator, Args...)` and any container `emplace(iter, args)` | high |
| [CB-107](#cb-107--templated-member-operator-on-class-template-corrupts-receiver) | `a += b` where both are `C<int>` and only overload is `template<class X> C& operator+=(const C<X>&)` — call lowers but receiver gets corrupted (subsequent `a.v` faults "FieldAccess parent is not a struct value"). Blocks `std::complex<T>` cross-precision compound assignment | medium |
| [CB-108](#cb-108--ref-qualified-member-method-not-found-by-picker) | `template<class F> auto and_then(F&& f) &` — member method with `&` (or `&&`) ref-qualifier reports "method not found" at the call site. Removing the qualifier makes it resolve. Blocks `optional::and_then`/`transform`/`or_else` (and the matching `expected::*` family) which spec ALL versions per ref-qualifier | medium |
| [CB-109](#cb-109--reverse_iterator-namespace-scope-operator-shadows-adl) | Adding free `template<class I1, class I2> bool operator!=(const reverse_iterator<I1>&, const reverse_iterator<I2>&)` at namespace `std` scope breaks `array != array` / `vector != vector` / `optional != optional` / `complex != complex` — picker matches the reverse_iterator overload for unrelated TemplateId args. Only `==` can safely be free. Blocks idiomatic `for (auto it = v.rbegin(); it != v.rend(); ++it)` | high |
| [CB-110](#cb-110--auto-deduction-from-static-method-via-using-alias-loses-class-type) | `auto z = std::chrono::seconds::min();` followed by `z.count()` faults "member-call on non-class type". Spelling the type explicitly (`std::chrono::seconds z = …`) works. Affects every duration / time_point static factory through their using-alias spelling | high |
| [CB-111](#cb-111--brace-init-second-arg-in-multi-arg-member-call) | `v.insert(pos, {1, 2, 3})` reports "multi-element brace-init not yet supported." CB-47 fixed the single-arg call form `f({1,2,3})`; the multi-arg member-call shape with init_list as a non-first parameter still hits the placeholder | medium |
| T4.5 — chrono::seconds::zero() through using-alias chain | ✅ Static-method call through a `using` alias to a class-template instance whose canonical name uses BuiltinType modifiers (`long long int`) AND a nested-TemplateId default arg (`ratio<1, 1>` filled from `Period = ratio<1>`). Two fixes in `lookup.cpp`: (a) `spell_type_canonical` now emits BuiltinType modifiers (was bare keyword, so `Cls<long long>` keyed as `Cls<int>` and missed the registered instance); (b) new `spell_type_canonical_with_defaults` recursively fills nested-TemplateId defaults during the alias-target scope chase, so `duration<int64_t>` lookups land on the registered `duration<int64_t, ratio<1, 1>>` rather than the partially-default-filled `duration<int64_t, ratio<1>>`. Regression test: [`tests/unit/tree_interp/cb_t45_chrono_seconds_zero.in`](../../tests/unit/tree_interp/cb_t45_chrono_seconds_zero.in) | resolved |

## CB-1 — Value-initialisation of a primitive via a `using` alias

**Status: ✅ landed.** [`src/ir/lower.cpp`](../../src/ir/lower.cpp)
`lower_call_expr`'s NameRef-callee branch used to return "call target
unresolved" once the standard function-target / indirect-call /
class-construct fallbacks all missed. The `BuiltinType()` value-init
handler downstream (already a separate branch for the direct form
`int()`) was never reached because the NameRef path returned the
placeholder first.

Fix adds a fallback inside the NameRef-callee branch's `!target` arm:
when `lower_type(callee)` resolves to a builtin scalar (Int / Float /
Bool) — which it does via the existing `using` / `typedef` alias chase
— route through the same value-init (0 / 0.0 / false) and one-arg
functional-cast logic the direct BuiltinType branch uses. Local
`using`, namespace-scope `using` / `typedef`, and qualified-name
aliases are covered uniformly by `lower_type`'s built-in alias peel.

Pinned by
[`tests/unit/tree_interp/alias_value_init.in`](../../tests/unit/tree_interp/alias_value_init.in).

**Repro (now passes):**

```cpp
int main() {
    using char_type = char;
    char_type c = char_type();        // returns '\0'
    return c == 0 ? 0 : 1;
}
```

CB-1 unblocked `lower_call_expr` for alias-routed builtin value-init,
but `string_view`'s ctor still fails downstream on a different gap
(`subscript: base has no type` inside `operator[]`'s `data_[pos]` —
member-access type-resolution inside a class template body). Tracked
separately. The `char_traits` family of std tests still gates on
[CB-3](#cb-3) — direct user-side `std::char_traits<char>::*` access
via `#include`.

## CB-2 — C-style cast around a member call on a class-template instance

**Status: ✅ landed.** Parser-side fix in
[`src/parser/rules/cast_builtin.cpp`](../../src/parser/rules/cast_builtin.cpp).

Root cause: the `cast-builtin` rule greedily folded
`[ParenGroup{BuiltinType}, Expr]` into a `CastExpr(Type, Expr)`
without checking what came after `Expr`. For `(int)sv.size()` it
fired on `[ParenGroup{int}, NameRef sv]` and produced
`CastExpr(int, sv)`, leaving `.size()` to bind to the cast's
result — `((int)sv).size()`. C++ precedence rules put postfix
(member access, call, subscript, postfix `++`/`--`) above the unary
C-style cast: `(int)x.y()` is `(int)(x.y())`.

Fix adds a guard: defer when the slot following `rhs` is `.`,
`->`, `++`, `--`, or an already-formed ParenGroup / ParenExpr /
BracketGroup (call / subscript). The postfix rules fold first; the
cast then claims the resulting expression on the next pass. The
`ParenExpr` variant of the guard is load-bearing — `paren-expr`
fires later than `cast-builtin`, so by the second scan the call's
argument list has already been lifted from ParenGroup to ParenExpr,
and without that branch `(int)f(arg)` still slips through.

Pinned by
[`tests/unit/tree_interp/cast_around_postfix.in`](../../tests/unit/tree_interp/cast_around_postfix.in)
covering all four postfix shapes: member call, free function call,
member access chained to call, and postfix increment.

**Repro (now passes — returns 0):**

```cpp
template<class C>
class BSV {
public:
    constexpr BSV() noexcept : data_(nullptr), size_(0) {}
    constexpr int size() const noexcept { return size_; }
private:
    const C* data_;
    int size_;
};
int main() {
    BSV<char> sv;
    return (int)sv.size();  // (int)(sv.size()) == 0
}
```

## CB-3 — Static method on explicit class-template specialisation via `#include`

**Status: ✅ landed.** The direct form
`std::char_traits<char>::length("ab")` already worked at HEAD — the
reported failure was specifically the **alias-routed** shape
`using T = std::char_traits<char>; T::length(s)` used inside the
char-traits std tests.

Root cause:
[`src/semantics/lookup.cpp`](../../src/semantics/lookup.cpp)'s
`alias_target_scope` chases a using-alias's body to find the underlying
class scope. For a TemplateId target, the existing chase relied on a
resolver-pinned `resolved_decl` on the head NameRef. In std headers
the primary `char_traits` template and every explicit
specialisation share the bare name, so the multi-candidate lookup
leaves the QualifiedName head's leaf unbound — and the chase gave up.

Fix adds a path-based fallback: when the head wasn't pinned, walk the
alias's own `owning_scope` chain manually — `walk_chain` for the
first path component (the namespace), then `find_direct` for each
subsequent component, picking the first class-template Type
Declaration. Downstream's existing canonical-instance-name re-lookup
then lands on the materialised spec's class body, so member lookup
of `length` (or any other static method) reaches the right
Declaration.

**Unblocked:** `tests/std/string/char_traits_copy_move.in`,
`char_traits_eq_lt.in`, `char_traits_length.in` (three of six
`char_traits_*` tests previously skipped). The remaining three
fail on different gaps:
- `char_traits_compare.in` — pointer binary op inside the body
  ("unsupported pointer binary op at 92:16").
- `char_traits_find.in` — test logic exit 1 (no placeholder; needs
  debugging).
- `char_traits_wchar.in` — "unsupported statement kind at 9:5"
  (`wchar_t` literal handling).

Pinned by
[`tests/unit/tree_interp/alias_to_template_static_call.in`](../../tests/unit/tree_interp/alias_to_template_static_call.in).

**Repro (now passes):**

```cpp
#include <string>
int main() {
    using T = std::char_traits<char>;
    return T::length("ab") == 2 ? 0 : 1;
}
```

**Known limitation** — nested aliasing (`using V = T;`) doesn't
peel through the second alias. The chase resolves T's body
(class instance) but `V::method` first finds V, then
`alias_target_scope` on V's body (which is a bare NameRef to T)
doesn't re-chase. Tracked separately; not blocking the std tests
the user actually has.

## CB-4 — `numeric_limits<T>::digits` through a template parameter returns the primary template value

**Status: ✅ landed.** Root cause was in
[`src/semantics/resolver.cpp`](../../src/semantics/resolver.cpp)'s
`spell_canonical` for `BuiltinType`: it dropped the
`type_modifiers` bitmask, so a `TemplateId` head
`numeric_limits<unsigned int>` and `numeric_limits<int>` both spelled
as `"numeric_limits<int>"`. The QualifiedName lookup against the
namespace scope (where the instantiator registers each instance under
its full canonical name — `instantiate.cpp`'s `spell` *does* honour
the modifier bits) then collapsed onto whichever int-keyword instance
the registry was holding first, and `::digits` resolved to the wrong
specialisation's `static constexpr int`.

Fix aligns `spell_canonical` with the instantiator's `spell`: emit
`unsigned`/`signed`/`short`/`long`/`long long` ahead of the base
keyword when the corresponding bit is set. Char-family extended
types (`char8_t`, `char16_t`, `char32_t`, `wchar_t`) get their
spellings too so the same trap can't bite for `numeric_limits<char32_t>`
vs `numeric_limits<unsigned int>` lookups going forward.

Pinned by
[`tests/std/limits/digits_via_template_param.in`](../../tests/std/limits/digits_via_template_param.in)
which checks the signed/unsigned int + signed/unsigned short +
signed/unsigned long long pairs all resolve to their respective
specialisations' values.

**Repro (now passes):**

```cpp
#include <limits>
template<class T>
int width() {
    return std::numeric_limits<T>::digits;
}
int main() {
    // numeric_limits<unsigned>::digits is 32 per <limits>; pre-fix
    // this returned 31 (the int specialisation, picked up via the
    // canonical-spelling collision).
    return width<unsigned>();
}
```

## CB-5 — `sizeof(T)` for a template parameter inside a function body is unresolved

**Status: ✅ landed.** Parser-side fix in
[`src/parser/rules/sizeof_expr.cpp`](../../src/parser/rules/sizeof_expr.cpp)
plus a rule-order tweak in
[`src/parser/spike_rules.cpp`](../../src/parser/spike_rules.cpp).

Root cause: `sizeof(T) * 8` parsed as `sizeof( (T) * 8 )`. The
`cast-unary-ambig` rule ran *before* `sizeof` in the priority list
and matched `[ParenGroup{NameRef}, *, expr]` greedily, folding
`(T) * 8` into an `Ambiguous { CastExpr, BinaryOp }`. `sizeof` then
saw `sizeof <Ambiguous>` and consumed it as the unary-operand form,
leaving the operand's type unresolved at lower time.

Fix bumps the `sizeof` rule's priority *above* `cast-unary-ambig` and
extends it to claim `sizeof(NameRef)` as a `SizeofExpr` over the inner
NameRef — the standard reading regardless of whether the name denotes
a type or a value. The trailing `*` / `&` then folds as a normal
binary operator on the `SizeofExpr` result.

Pinned by
[`tests/unit/tree_interp/sizeof_template_param_times_lit.in`](../../tests/unit/tree_interp/sizeof_template_param_times_lit.in)
(named-parameter form — the unnamed-parameter deduction caveat from
CB-6 still applies).

**Repro (now passes — returns 32):**

```cpp
template<class T>
constexpr int compute(T x) noexcept {
    constexpr int width = sizeof(T) * 8;
    return width;
}
int main() {
    unsigned v = 0;
    return compute(v);
}
```

## CB-6 — `T(-1) >> 1` loop on unsigned template parameter hangs

**Status: ✅ landed.** Root cause was the tree-interp's `BitShr`
handler in
[`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp):
every integer Value's payload is `std::int64_t`, and `li >> ri` over
that compiles to a host arithmetic right shift. `unsigned int(-1)`
stored as `-1` then arithmetic-shifted produces `-1` forever, hanging
any `while (mask) mask >>= 1` bit-width loop on an unsigned `T`.

Fix reads the LHS operand's type. When it's an unsigned Int, the
handler now (a) masks the int64 payload into the type's declared bit-
width (so `unsigned int -1` becomes `0xFFFFFFFF` instead of
`0xFFFFFFFFFFFFFFFF`), (b) runs a logical `uint64` shift, (c) re-masks
the result so storage stays inside the type. Signed types keep the
host int64 arithmetic-shift behaviour (the language leaves it
implementation-defined; cpplet picks arithmetic to match GCC / clang).

Pinned by
[`tests/unit/tree_interp/unsigned_right_shift.in`](../../tests/unit/tree_interp/unsigned_right_shift.in).

**Repro (now passes, returns 32 for `unsigned int`, 64 for
`unsigned long long`):**

```cpp
template<class T>
constexpr int compute_width(T x) noexcept {
    T mask = T(-1);
    int n = 0;
    while (mask) { ++n; mask = mask >> 1; }
    return n;
}
int main() {
    unsigned int v = 0;
    return compute_width(v);   // returns 32
}
```

The "compute bit width by shifting `-1`" idiom is now usable as a
fallback for `<bit>` functions. As of CB-4 ✅ and CB-5 ✅ the direct
`numeric_limits<T>::digits` and `sizeof(T) * CHAR_BIT` paths also
work, so the `-1`-shift idiom is no longer the only option.
**Caveat:** the repro requires the template's param to be named
(`T x`, not `T)`) — unnamed-parameter function templates currently
don't deduce; that's a separate parser / picker gap.

## CB-7 — Free function template called with an explicit template argument

**Status: ✅ landed.** Three converging fixes in
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp):

1. `callee_path` previously bailed on `TemplateId(QualifiedName, ArgList)`
   callees — it only knew how to walk `TemplateId(NameRef, ArgList)`.
   Extended to also accept `QualifiedName` heads and emit each
   component as a path entry so `resolve_callee`'s `lookup` descends
   namespaces before searching for the function template by its bare
   name.

2. `conversion_rank`'s `TemplateId`-vs-`TemplateId` comparison branch
   used to return `kRankCvAdjust` unconditionally — exact-spelling and
   cv-different matches both bucketed to the same rank. Now compares
   the OUTER (pre-strip) cv-qualification of both sides: equal const-
   ness returns `kRankExact`, otherwise `kRankCvAdjust`. Without this,
   `n::at<0>(p)` against the (`pair&`, `const pair&`) overload pair
   tied at the rank tier and the picker bailed on partial-ordering
   ambiguity.

3. `rank_template_candidate`'s explicit-template-arg pre-seed now
   rejects candidates whose param-kind doesn't match the arg-kind
   (`f<0>` against `template<class T>` — IntegerLit-into-TypeParam) by
   returning `kRankIncompat` up front. Without this, every by-type
   `get<T, U, V>` overload stayed viable for `get<0>(p)` and tied
   with the by-index ones at the best rank.

**Unblocked tests:** `tests/std/utility/get_by_index_basic.in`,
`get_by_index_const.in`, `get_by_type_basic.in`, `get_by_type_const.in`
(four tests previously gated by a `.skip` marker). Pinned by
[`tests/unit/tree_interp/explicit_template_args_callee.in`](../../tests/unit/tree_interp/explicit_template_args_callee.in).

**Repro (now passes):**

```cpp
namespace n {
template<class T> constexpr T identity(T x) noexcept { return x; }
}
int main() {
    int x = 7;
    return n::identity<int>(x);   // returns 7
}
```

**Still gated on rvalue-forwarding / CB-8:**
`tests/std/utility/get_by_index_rvalue.in` still requires
`static_cast<T&&>` perfect-forwarding to work end-to-end.

This single blocker prevents writing tests for **most** std features.
Highest-impact item on the list.

## CB-8 — Forwarding via `static_cast<T&&>(x)` loses the argument value

**Status: ✅ landed.** Root cause was the lowering of `T(args)` in
expression position. Two convergent fixes:

1. [`src/ir/lower.cpp`](../../src/ir/lower.cpp): `lower_call_expr`'s
   class-construct branch (`T{args}` / `T(args)` callee names a class
   type) always routed through `lower_class_construct` (aggregate-
   init), which stuffs each lowered arg directly into the
   corresponding field slot. With forwarding args of type
   `Reference(int)` (the `static_cast<int&&>(t)` result is an
   `AddrOf(VarRef t)` carrying a Reference type) the int field ended
   up with a `Value*` payload — `p.first` read back as 0.
   The branch now probes for a viable user-declared ctor via
   `pick_constructor(cls, arg_types)`. When found AND the ctor's
   `ast_back` is a `CtorDef` (not a `= default` / `CtorDecl`), it
   emits a `Construct` carrying `class_ref`, the picked ctor as
   `callee`, and a fresh temp `var_ref`. The implicit / defaulted
   ctor case (e.g. `allocator<T>()`) falls through to aggregate-init
   to avoid a "no body" trap.

2. [`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp):
   `IrKind::Construct` evaluator now branches on `callee != nullptr`.
   The new ctor-init path default-inits the temp slot, builds a
   `this`-pointer Value from `&slot`, evaluates each child as a Value
   and calls the ctor, then yields the (now-initialised) slot value.
   Aggregate-init keeps the existing field-zip behaviour.

The arg-passing into a non-Reference ctor param also gets a one-step
Reference-peel: a `Reference`-typed `AddrOf(lvalue)` arg unwraps to
the inner lvalue before `to_rvalue` so the by-value ctor param sees
an int, not a `Value*` payload.

**Unblocked:** `tests/std/utility/get_by_index_basic.in`,
`get_by_index_const.in`, `get_by_type_basic.in`,
`get_by_type_const.in` continue to pass (CB-7 + CB-8 jointly).
`get_by_index_rvalue.in` still gated on CB-9 (rvalue category on
`static_cast<X&&>(lvalue)` not propagated through overload picker).
Pinned by
[`tests/unit/tree_interp/forwarding_ctor_construct.in`](../../tests/unit/tree_interp/forwarding_ctor_construct.in).

## CB-9 — `static_cast<T&&>` on an lvalue doesn't pick the `T&&` overload

**Status: ✅ landed.** Root cause:
[`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp) `infer_type`
had no `NamedCast` / `CastExpr` case, so `static_cast<S&&>(s)` returned
a null inferred type. The per-arg ranker (`rank_args_vec` for concrete
candidates, `rank_template_candidate` for templates) then skipped the
position entirely — both overloads tied at rank 0 and the picker
resolved by source order, silently picking `f(S&)` for the xvalue.

Fix adds a `NamedCast` / `CastExpr` case that returns a deep-copy of
the cast's target type, peeling one outer `ReferenceType` wrapper so
the expression's TYPE is `S` rather than `S&&`. The peel matters:
- `is_lvalue_arg(NamedCast)` already returns false (xvalue / prvalue),
  which `conversion_rank`'s ref-binding branch uses to charge
  `kSubRefBindInvalid` on a non-const lvalue-ref param.
- Without the peel, the arg type stays `ReferenceType(S, &&)` and
  `deduce_pattern` rejects it against any non-ref param pattern
  (`get(pair<T1,T2>&)`'s peeled-pointee `pair<T1,T2>` vs the still-
  wrapped ref arg type) — all template candidates incompat,
  picker bails on "no candidate".

After the fix, `rank_template_candidate` for the four by-index
`std::get<I, T1, T2>(...)` overloads ranks 100 / 10 / 0 / 10 (lref /
const lref / rref / const rref) — the rref overload wins cleanly.

**Unblocked:** `tests/std/utility/get_by_index_rvalue.in`. Pinned by
[`tests/unit/tree_interp/static_cast_rvalue_overload.in`](../../tests/unit/tree_interp/static_cast_rvalue_overload.in).

**Repro (now passes):**

```cpp
struct S { int x; };
int f(S&)        { return 1; }
int f(S&&)       { return 3; }
int main() {
    S s{42};
    return f(static_cast<S&&>(s));   // returns 3
}
```

## CB-10 — Template function returning `T&&` doesn't carry xvalue category at the call site

**Status: ✅ landed (partial).** The first symptom (`f(as_rv_t<int>(x))`
picking the lvalue overload) was already fixed by [CB-9](#cb-9)'s
`NamedCast` case in `infer_type` — the cast inside the template body
propagates through the call's inferred type cleanly.

The deeper `std::move` shape required an additional fix:
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)
`conversion_rank` now handles alias-template TemplateIds. When either
side is a `TemplateId(NameRef, args)` whose head NameRef is a
`UsingAliasDecl` with a bound `template_decl_node`, substitute the
alias body with the TemplateId's args bound to the alias's params and
recurse. When the recursion still can't fully resolve — cpplet's
instantiator doesn't eagerly materialise classes referenced ONLY
through alias bodies (e.g. `remove_reference<int&>` isn't reached from
the source if all uses are through `remove_reference_t<int&>`) — the
peel falls back to `kRankConversion` rather than `kRankIncompat`. The
candidate stays viable and the ref-binding penalty above
(`kSubRefBindInvalid` for an lvref param binding to a non-lvalue arg)
drives the selection.

After the fix, `f(std::move(x))` correctly picks `f(int&&)` because
`is_lvalue_arg(CallExpr)` returns false → the std::move call is a
non-lvalue → only the rvalue-ref overload has zero ref-binding
penalty.

Pinned by
[`tests/unit/tree_interp/template_rref_return_overload.in`](../../tests/unit/tree_interp/template_rref_return_overload.in).

**Still gated:** `std::forward<T>(x)` inside another function template
— the param-type `remove_reference_t<T>&` makes `deduce_pattern`
compare a TemplateId pattern against the arg's concrete type before
the alias body can be substituted. Symptom: "call target unresolved"
inside the forwarding template body. Tracked as a separate item that
the forwarding-side `deduce_pattern` needs to learn the same alias-
template peel.

```cpp
// Non-template variant — picks the rvalue overload correctly:
int&& as_rv(int& t) noexcept { return static_cast<int&&>(t); }

// Template variant — picks the lvalue overload (wrong):
template<class T> T&& as_rv_t(T& t) noexcept { return static_cast<T&&>(t); }

int f(int&)  { return 1; }
int f(int&&) { return 3; }

int main() {
    int x = 7;
    // f(as_rv(x))         → 3 (rvalue overload) ✅
    // f(as_rv_t<int>(x))  → 1 (lvalue overload) ❌
    return f(as_rv_t<int>(x));
}
```

When the return type is a concrete `int&&`, the call expression IS an
xvalue at the use site and the picker routes to `f(int&&)`. When the
return type is `T&&` for a template parameter `T` (even with `T` fully
fixed by an explicit template argument), the call is treated as an
lvalue and the picker routes to `f(int&)`.

This is the actual blocker behind `std::move(x)` / `std::forward<T>(x)`
not driving rvalue-overload selection. Both functions reduce to a
single `static_cast<...&&>(t)` — CB-9 confirms the cast itself is fine
— but the function call wrapping them loses the xvalue category.

Empirical: `std::move(42)` mis-routes to `f(int&)` even though the
argument is already an rvalue, confirming the loss happens at the
return of `std::move` rather than at any earlier step.

A second symptom appears when `std::forward<T>(x)` is called from
inside another function template — the call fails to dispatch entirely
("call target unresolved"). Likely the same xvalue-category lookup
gap, here surfacing as no viable overload rather than wrong overload
because both `forward` overloads' parameter type
`remove_reference_t<T>&` / `remove_reference_t<T>&&` rely on the
overload picker correctly modelling the post-call category.

**Blocks (critical):**

- `std::move(x)` → every move-vs-copy overload pick
- `std::forward<T>(x)` → every perfect-forwarding decision
- `std::get<I>(pair&&)` chains — the `T&&` return propagates to
  whatever consumes the call result
- Any custom `move`-equivalent / xvalue-producing template helper
  (the most common pattern in modern C++ libraries).

## CB-11 — Trait-wrapped rvalue-ref return doesn't prefer `T&&` over `const T&` overload

**Status: ✅ landed.** Root cause:
[CB-10](#cb-10)'s alias-template TemplateId fallback in
`conversion_rank` returns `kRankConversion` uniformly when the
underlying class instance (`remove_reference<int&>`) can't be
resolved. For `f(my_move(x))` with overloads `f(const int&)` and
`f(int&&)`, both candidates take the inner fallback rank — and the
ref-binding penalty above is zero for both (const-lref accepts
rvalues with no penalty per the existing model). They tie at 30 and
source order picks the wrong `f(const int&)`.

Fix in
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)'s
ReferenceType-param branch: when the inner `conversion_rank` returns
**exactly** `kRankConversion` (the alias-template fallback signal),
charge a 1-tick extra on `const T&` binding a non-lvalue arg. This
restores [over.ics.rank]/3.3's preference for direct `T&&` bind on
xvalue without affecting concrete-typed overload pairs — a wider
const-lref penalty broke
`tests/unit/tree_interp/iostream_cout_basic.in` and the std-array
tests by promoting body-less synth operators (e.g. `<compare>`'s
defaulted `operator==(weak_ordering, weak_ordering)`) over body-
having `const T&` overloads. Gating the penalty to the
fallback-rank case keeps that class of tests intact.

Also extends `try_alias_template_expand` to recognise
`QualifiedName`-headed alias TemplateIds (`std::remove_reference_t<...>`,
the canonical std spelling) in addition to bare NameRef.

**Unblocked:** `tests/std/utility/move_dispatch.in`. Pinned by
[`tests/unit/tree_interp/trait_rref_return_overload.in`](../../tests/unit/tree_interp/trait_rref_return_overload.in).

**Repro (now returns 3):**

```cpp
#include <type_traits>
template<class T>
std::remove_reference_t<T>&& my_move(T&& t) noexcept {
    return static_cast<std::remove_reference_t<T>&&>(t);
}
int f(const int&) { return 2; }
int f(int&&)      { return 3; }
int main() {
    int x = 0;
    return f(my_move(x));   // returns 3
}
```

`std::forward<T>(x)` inside another template body still fails with
"call target unresolved" — that symptom is the param-side
`remove_reference_t<T>&` (an alias TemplateId in PARAM position,
not return) which `deduce_pattern` rejects before any conversion-
rank tier is consulted. Same alias-template peel needs to land on
the deduce side; tracked separately as [CB-12](#cb-12).

## CB-12 — Alias-template in parameter position blocks call dispatch

**Status: ✅ landed.** Root cause: [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
`deduce_pattern` walks the param pattern and the inferred arg type
structurally. For `remove_reference_t<T>&` vs `int&` (after T pre-
seeded), the recursion reached `TemplateId(remove_reference_t, T)`
vs `BuiltinType int` and fell through to `types_equal` → false.
The candidate was hard-rejected before any rank tier ran.
Materialising the underlying class instance
(`remove_reference<int>`) at deduce time would need the spec matcher
and the `using type = T;` chain — too invasive.

Fix: in `deduce_pattern`'s structural-mismatch tail, accept the
pattern as a wildcard when it's a TemplateId whose head NameRef
(or QualifiedName leaf) resolves to a `UsingAliasDecl` with a
`template_decl_node`. The candidate is no longer rejected at
deduction; downstream `rank_template_candidate` runs
`conversion_rank` on the substituted pattern, where the existing
CB-10 / CB-11 alias-template peel + fallback validates the type
compatibility and drives overload selection.

**Unblocked:** `tests/std/utility/forward_basic.in` (skip file
removed). The user's parallel session also added more tests
exercising `std::forward` and friends — std test count jumped
from 35 → 45 with this single fix. Pinned by
[`tests/unit/tree_interp/alias_template_param.in`](../../tests/unit/tree_interp/alias_template_param.in)
(both the bare `my_forward<int>(a)` repro and `std::forward<T>(x)`
inside another template body, lvalue / rvalue / const-lvalue
dispatch).

**Repro (now passes, returns 5):**

```cpp
#include <type_traits>
template<class T>
constexpr T&& my_forward(std::remove_reference_t<T>& t) noexcept {
    return static_cast<T&&>(t);
}
int main() {
    int a = 5;
    return my_forward<int>(a);   // returns 5
}
```

---

## Severity grouping

**Critical (blocks majority of std):**
- CB-7 ✅ landed
- CB-8 ✅ landed
- CB-10 ✅ landed
- CB-11 ✅ landed
- CB-12 ✅ landed
- CB-17 ✅ landed
- CB-18 ✅ landed
- CB-19 ✅ landed
- CB-21 ✅ landed
- CB-22 ✅ landed
- CB-24 ✅ landed
- CB-25 ✅ landed
- CB-26 ✅ landed
- CB-31 ✅ landed
- CB-32 ✅ landed
- CB-34 ✅ landed

**High (blocks specific large surfaces):**
- CB-1 ✅ landed
- CB-3 ✅ landed
- CB-4 ✅ landed
- CB-5 ✅ landed
- CB-6 ✅ landed
- CB-9 ✅ landed
- CB-15 ✅ landed
- CB-23 ✅ landed
- CB-27 ✅ landed
- CB-28 ✅ landed
- CB-33 ✅ landed
- CB-30 ✅ landed
- CB-37 ✅ landed
- CB-39 ✅ landed (partial)
- CB-36 ✅ landed

**Medium (idiomatic test-side, workaround via local var possible):**
- CB-2 ✅ landed
- CB-29 ✅ landed
- CB-16 ✅ landed
- CB-20 ✅ landed

## Per-header impact (cross-reference)

| Header | Blocked by |
|--------|-----------|
| `<string_view>` | CB-1 (Traits::length body), CB-3 (direct Traits use) — see [string_view.md](string_view.md) |
| `<bit>` | CB-4 ✅ + CB-5 ✅ + CB-6 ✅ — bit-width-of-T idiom fully unblocked; see [bit.md](bit.md) |
| `<utility>` | CB-7 ✅, CB-8 ✅, CB-9 ✅; CB-10 still blocks `std::move` / `std::forward` based dispatch tests — see [utility.md](utility.md) |
| `<memory>` (smart pointers) | CB-7 ✅; CB-10 blocks emplace / forward chains |
| `<vector>::emplace_back` / `<vector>::push_back(T&&)` | CB-10 (move-overload pick after `std::move`) |
| `<tuple>`, `<variant>`, `<array>` | CB-7 ✅ (`get<I>`) |

After CB-10, the remaining critical work is the new CB-20 / CB-21 /
CB-22 surface (member-body parse gap, class-vs-pointer member
overload tie, return-by-value of non-`int` primitive field class).
CB-1 ✅, CB-2 ✅, CB-4 ✅, CB-5 ✅, CB-6 ✅, CB-15 ✅, CB-16 ✅,
CB-17 ✅, CB-18 ✅, CB-19 ✅ have all landed, so `<string_view>`
copy semantics, alias-typed-pointer container reads, overloaded-
member dispatch, wide-char string-literal indexing, and the `<bit>`
body shapes are unblocked on the compiler side. CB-3 (direct
`char_traits` testing) is still open as a high-severity item but no
longer on the critical path.

## CB-13 — C-style cast to `unsigned char` in a comparison expression

**Status: ✅ landed.** Three converging fixes:

1. [`src/ir/lower.cpp`](../../src/ir/lower.cpp) CastExpr / NamedCast
   branch now emits an `IrKind::Convert` for int-to-int casts that
   change bit-width or signedness (previously only int↔float emitted
   `Convert`; same-int-width cast was a no-op type-restamp). The
   "lossy comparison" symptom — `(unsigned char)(-1) < 100` evaluating
   under the int64 signed payload — disappears.

2. [`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp)
   `IrKind::Convert` handler now masks the int64 payload into the
   target's bit-width and sign-extends back for signed targets.
   `(unsigned char)(-1)` lands as `255`.

3. [`src/semantics/substitute.cpp`](../../src/semantics/substitute.cpp)
   walker now copies `Node::type_modifiers` through. The bitmask
   carries `unsigned` / `long` / `short` on `BuiltinType` leaves —
   without the copy, substituting a template body that mentions
   `unsigned char` silently downgraded the modifier inside the
   instance, so the SUBSTITUTED `(unsigned char)c1` cast had a
   plain-signed `char` target and the new Convert path didn't fire.

**Drive-by fix** in `lower_bodies` (same surface — needed to surface
the substituted lt body in a usable shape): `this_var_` is no longer
set on static member functions. Without the guard, an unqualified
call to a sibling static method inside a static method's body (e.g.
`compare`'s `lt(s1[i], s2[i])` inside `char_traits<char>`) treated
the first SOURCE param as `this` and prepended it as a spurious
extra arg — the call then tripped "unsupported pointer binary op" in
the interp. This was the symptom the original CB-13 row described;
the unsigned-char semantic became visible only after the spurious-
arg shape was unblocked.

**Unblocked:** `tests/std/string/char_traits_compare.in`,
`char_traits_find.in` (skip files removed). Combined with the
existing `char_traits_eq_lt.in` (also unblocked via this fix's
unsigned-char path). Pinned by
[`tests/unit/tree_interp/int_signedness_cast.in`](../../tests/unit/tree_interp/int_signedness_cast.in).

**Repro (now passes):**

```cpp
char c1 = -1, c2 = 1;
return ((unsigned char)c1 < (unsigned char)c2) ? 1 : 0;
// returns 0 — 255 < 1 is false, matching std's unsigned-byte order
```

## CB-14 — `using` alias to template-instance blocks aliased static-method dispatch

**Status: ✅ landed.** This was the same gap as CB-3, just split into a
separate row when CB-3 was originally landed for the direct form only.
The `alias_target_scope` path-based fallback that landed for CB-3
handles `using T = std::char_traits<char>; T::length("hi")` because
the alias's body is `TemplateId(QualifiedName(std, char_traits),
<char>)` and the same multi-component lookup against the alias's
`owning_scope` chain finds the primary template and steps into the
materialised specialisation. Covered by the existing
[`tests/unit/tree_interp/alias_to_template_static_call.in`](../../tests/unit/tree_interp/alias_to_template_static_call.in)
case.

## CB-15 — `T(integer)` functional conversion inside template control flow

**Status: ✅ landed.** Root cause was parser-side, not lowering: the
reference-type
([`src/parser/rules/reference_type.cpp`](../../src/parser/rules/reference_type.cpp))
and pointer-type
([`src/parser/rules/pointer_type.cpp`](../../src/parser/rules/pointer_type.cpp))
rules' "function-declarator return type" branch (`[Type, &|*, Name,
ParenGroup]`) fired unconditionally whenever `term` was a ParenGroup,
including for shapes like `[NameRef x, &, NameRef T, ParenGroup(1)]`
inside an `if (…)` ParenGroup. That folded `x &` into
`ReferenceType(x)` and left `T (1)` as orphan children, so the
if-stmt rule never matched its condition slot and the whole
statement bubbled up as "unsupported statement kind" at lower time.

Both fixes guard the function-declarator branch with: when `t` is a
NameRef (the only ambiguous head — BuiltinType / PointerType etc.
stay unambiguous) AND we're inside another ParenGroup AND no later
`,` confirms a multi-param shape, defer. Expression-context
`(a & fn(args))` / `(a * fn(args))` then folds normally via
`func-call` + `binary-op`. The deferred case (function-typed parameter
with a NameRef return type, e.g. `void g(SomeType& f(int))`) stays
recoverable via the comma-anchored multi-param branch.

Pinned by
[`tests/unit/tree_interp/t_functional_cast_in_condition.in`](../../tests/unit/tree_interp/t_functional_cast_in_condition.in)
covering `if (x & T(1))`, `if (x * T(2) > N)`, and
`while (!(x & T(1)))`.

**Repro (now passes — returns 5):**

```cpp
template<class T> int f(T x) {
    while (!(x & T(1))) { ++x; }
    return x;
}
int main() {
    unsigned int v = 4;
    return f(v);   // 4→5 (5 & 1 == 1)
}
```

## CB-16 — Wide string literals `L"..."` not supported in tree-interp

**Status: ✅ landed.** Two converging gaps:

1. **Type-keyword family:**
   [`src/parser/rule_helpers.h`](../../src/parser/rule_helpers.h)'s
   `is_type_kw` / `is_primary_type_kw` didn't list `wchar_t` /
   `char8_t` / `char16_t` / `char32_t`. So `const wchar_t* s = …`
   never folded into a `BuiltinType wchar_t`; the parser left
   `TokenKw const` + `TokenKw wchar_t` as orphan children and the
   surrounding decl rules failed to form a VarDecl, surfacing as
   "unsupported statement kind" at lower time. Fix adds the four
   extended-char keywords to both helpers.

2. **Element-width-aware StringConst materialisation:**
   `wrap_token_as_node`
   ([`src/parser/ast.cpp`](../../src/parser/ast.cpp)) and the
   `string-literal` rule
   ([`src/parser/rules/string_literal.cpp`](../../src/parser/rules/string_literal.cpp))
   now stash the source-level prefix on the StringLit's `keyword_id`
   slot (one of `Char` / `Char8T` / `Char16T` / `Char32T` /
   `WCharT`). `lower_type`'s StringLit case
   ([`src/ir/lower.cpp`](../../src/ir/lower.cpp)) picks an int width
   from that keyword (8 / 16 / 32 bits) and stashes the bit-width on
   the IR node's `field_index`. The tree-interp's `StringConst`
   handler
   ([`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp))
   folds `bits/8` lex-bytes into each cell payload (little-endian,
   matching the lexer's `append_le` encoding) instead of allocating
   one cell per byte. Subscripts on a `L"…"` / `u"…"` / `U"…"`
   literal now step through code units, not zero-padding bytes.

Pinned by
[`tests/unit/tree_interp/wide_string_literal.in`](../../tests/unit/tree_interp/wide_string_literal.in)
covering all four prefix families.
The previously-skipped golden
[`tests/unit/parser/raw_string_variants.expected`](../../tests/unit/parser/raw_string_variants.expected)
was regenerated — `uR"(…)"` / `UR"(…)"` / `LR"(…)"` / `u8R"(…)"`
now bind to their proper char-element pointer types instead of
falling apart into orphan tokens.

**Repro (now returns 3):**

```cpp
int main() {
    const wchar_t* s = L"abc";
    int n = 0;
    while (s[n]) ++n;
    return n;
}
```

## CB-17 — Subscript on field declared via using-alias to pointer type

**Status: ✅ landed.** Two converging fixes in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp):

1. `flatten_class_fields` now anchors `current_scope_` to the class's
   own scope while it walks the body to lower each field's declared
   type. Pre-fix it ran with `current_scope_` unset (or pointing at
   wherever the prior pass left it), so when `lower_type` saw the
   alias name `const_pointer` it ran the multi-component lookup from
   root, found nothing in scope, fell through to `resolve_class_decl`,
   and returned a null type. The null field type then propagated to
   `data_[pos]` and tripped "subscript: base has no type".

2. `tree_has_dependent_name_ref` (the gate `alias_scope_eligible`
   uses to refuse peeling primary-template-body aliases) now trusts
   `resolved_decl` when present: only a NameRef pinned at a
   `TemplateParam` is genuinely dependent at lowering time. The
   `is_dependent` flag survives `substitute()` verbatim, so a NameRef
   that was dependent in the primary's body (`value_type` ≡ `C`)
   still reports `is_dependent=true` even after substitute rewrites it
   to point at the instance's concrete alias (`value_type` ≡ `char`
   inside `V<char>`). Without that refinement, the chase bailed on
   the FIRST class-scope alias whose body referenced ANY further alias
   — `const_pointer = const value_type*` couldn't be peeled because
   the stale-dependent `value_type` NameRef tripped the gate.

Pinned by
[`tests/unit/tree_interp/subscript_alias_pointer_field.in`](../../tests/unit/tree_interp/subscript_alias_pointer_field.in).

**Repro (now passes — returns 0 with `at(0) == 'h'`, `at(1) == 'i'`):**

```cpp
template<class C>
class Buf {
public:
    using value_type = C;
    using const_pointer = const value_type*;
private:
    const_pointer data_;
public:
    constexpr Buf(const C* s) : data_(s) {}
    constexpr const C& at(unsigned long pos) const {
        return data_[pos];
    }
};
int main() {
    Buf<char> b("hi");
    return (b.at(0) == 'h' && b.at(1) == 'i') ? 0 : 1;
}
```


## CB-18 — Member overload resolution picks by name only, ignoring arg count

**Status: ✅ landed.** Lower-side fix in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)'s `find_method`.

Root cause: the resolver's `resolve_member_call` correctly ran
`pick_best` over the primary template's overload set and pinned the
right Declaration onto `method_ast.resolved_decl`. But in lowering,
`fn_ast_to_ir_.find(resolved_decl->ast_node)` always missed — the
map is keyed by *instance* method ast_nodes (deep-copies of the
primary's), so the primary-pinned key never landed. The code then
fell back to `find_method`, which filtered candidates by name +
const-ness only and returned whichever overload sorted last in
`cls->methods` — the 3-arg `compare` for `a.compare(b)`.

Fix narrows the candidate set by user-arg count when multiple
same-name (+ same-const-ness) candidates survive. Arity comes from
the method's source-AST ParamList (not `m->params.size()`, which
under-counts because unnamed parameters are skipped during IR param
lowering — `find_method` would otherwise reject `at(int)`-style
methods with unnamed params). Trailing default arguments are
accepted: any `call_arg_count ∈ [required, total]` matches.

The arity filter is gated on "leaves at least one survivor" —
inherited / synthesised methods whose `ast_back` doesn't expose a
readable ParamList stay in the running rather than dropping the
candidate set to empty (which would surface as a hard
"method not found" — worse than the pre-fix wrong-overload
dispatch).

Pinned by
[`tests/unit/tree_interp/member_overload_by_arity.in`](../../tests/unit/tree_interp/member_overload_by_arity.in)
covering pure-arity split, default-argument tolerance, and the
inherited / shadow-method shape.

**Repro (now returns 7):**

```cpp
template<class CharT, class Traits>
class my_sv {
public:
    using size_type = int;
    constexpr my_sv() : data_(nullptr), size_(0) {}
    constexpr my_sv(const CharT* s, size_type c) : data_(s), size_(c) {}
    constexpr int compare(my_sv s) const { return 7; }
    constexpr int compare(size_type p1, size_type n1, my_sv s) const { return 99; }
private:
    const CharT* data_;
    size_type size_;
};
template<class C> struct ct { };
int main() {
    my_sv<char, ct<char>> a("hello", 5);
    my_sv<char, ct<char>> b("hello", 5);
    return a.compare(b);   // returns 7
}
```


## CB-19 — Copy-init of a class with a non-`int` primitive field loses class type

**Status: ✅ landed as a side-effect of CB-17.** No separate fix was
needed — the same `flatten_class_fields` `current_scope_` anchor that
unblocked alias-typed pointer fields also fixed primitive-field
lowering for `unsigned long` / `long` / `short` / `char` / `bool` /
`long long` / `unsigned long long` / `unsigned short` /
`unsigned char` / `unsigned int`. Pre-fix, those multi-keyword
builtin types failed to resolve at field-layout time because
`lower_type` was called without a scope anchor; the field's IR type
came back null, and the copy-ctor's argument binding then lost the
class identity. Plain `int` was the only primitive that escaped the
trap (the BuiltinType→type lowering hit a fast path that doesn't
consult `current_scope_`).

The downstream symptom — `b.size()` reporting
"member-call on non-class type" after `X b = a;` — disappears
because `b`'s IR type is now `Struct(X)` instead of null.

Pinned by
[`tests/unit/tree_interp/copy_init_non_int_primitive_field.in`](../../tests/unit/tree_interp/copy_init_non_int_primitive_field.in)
covering all 10 primitive field types listed in the original spec, in
both `T b = a;` and `T b(a);` shapes.

**Repro (now returns 0):**

```cpp
class X {
public:
    constexpr X(unsigned long c) : size_(c) {}
    constexpr unsigned long size() const { return size_; }
private:
    unsigned long size_;
};
int main() {
    X a(7);
    X b = a;
    return (int)b.size() == 7 ? 0 : 1;
}
```

This unblocks `<string_view>` copy semantics directly (`size_type =
size_t = unsigned long`).


## CB-20 — `own_field <cmp> param_field && member-call` parse gap

**Status: ✅ landed.** Parser-side fix in
[`src/parser/rules/reference_type.cpp`](../../src/parser/rules/reference_type.cpp)
and
[`src/parser/rules/pointer_type.cpp`](../../src/parser/rules/pointer_type.cpp).

Root cause: same family as CB-15. The ReferenceType / PointerType
rules fired on `[NameRef, &|&&|*, NameRef, ParenGroup]` whenever
the AST shape happened to match a function-typed-declarator
silhouette — including in the middle of an expression like
`o.v_ && helper()`. ReferenceType (priority 87) sat ahead of
member-access (priority 153), so it consumed `[v_, &&]` from the
slice `[o, ., v_, &&, helper, ParenGroup]` and turned `v_ &&` into
`ReferenceType(v_)` with rvalue-ref shape. Member-access then
couldn't match its `[NameRef, ., NameRef]` pattern (the RHS slot
was now a ReferenceType), and the surrounding `return` failed to
form an expression — surfacing as "unsupported statement kind".

Fix extends both rules' left-context guard: when `t` is a NameRef
and the previous sibling is `.` or `->`, defer. Postfix member-
access is always expression context, never a declarator, so this
is a hard "let member-access claim the RHS first" signal. After the
defer member-access folds `o.v_` into MemberAccess, then binary-op
folds `&&` / `&` / `*` against the result.

Pinned by
[`tests/unit/tree_interp/member_access_then_logical_op.in`](../../tests/unit/tree_interp/member_access_then_logical_op.in)
covering the `&&`, `&`, and `*` continuations of a postfix
member-access RHS.

**Repro (now returns 22 — body executes; the `helper() == 0` arm
short-circuits because `helper()` returns the field value 5; the
parse no longer fails):**

```cpp
class X {
public:
    int v_;
    constexpr int helper() const { return v_; }
    constexpr bool starts_with(X o) const noexcept {
        return v_ >= o.v_ && helper() == 0;
    }
};
int main() {
    X a{5};
    X b{5};
    return a.starts_with(b) ? 11 : 22;
}
```


## CB-21 — Member overload: class vs pointer in class template

**Status: ✅ landed.** Two converging lower-side fixes in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp):

1. **`pick_by_const` ambiguity bookkeeping.** For a non-const
   receiver with same-name overloads where *every* candidate is
   `const`, all candidates landed in the picker's "fallback" bucket
   (matching const-method-as-fallback rule). The original loop just
   overwrote `fallback` on each iteration and returned the last
   one — no ambiguity recorded, the tiebreak never fired. Fix
   tracks `fallback_ambig` symmetrically with `match_ambig`: two
   fallback candidates is a genuine ambiguity, hand off to the
   tiebreak.

2. **Structural arg-vs-param scoring in the ambig tiebreak.** The
   existing tiebreak only scored by ref-kind (`&` vs `&&`) and
   user-arg arity. CB-21's overloads tie on both dimensions. The
   tiebreak now pre-lowers each AST arg once to read its IR type,
   then scores each candidate by structural compatibility of param
   types against arg types:
     - exact `Struct(X) == Struct(X)` / `Int(bits, sgn)` match: +40
     - class-or-scalar arg against pointer-typed param: -20
     - pointer arg against non-pointer param: -20
   The `(X)` overload now wins against `(const CharT*)` for an
   `X<char>` arg, and `(CharT)` wins against `(const CharT*)` for a
   `char` arg. Default-argument tolerance is preserved: candidates
   with more declared params than the call provides still match
   (trailing defaults fill the gap).

   Additionally widened `find_method`'s `call_arg_count` plumbing to
   the lambda / callable-object dispatch sites (`Add{}(7, 8)` and
   `recv_var(args)` style call paths) — both now narrow on arity
   when there are multiple `operator()` overloads.

Pinned by
[`tests/unit/tree_interp/member_overload_class_vs_pointer.in`](../../tests/unit/tree_interp/member_overload_class_vs_pointer.in)
covering 2-way `X` vs `const T*`, `CharT` vs `const CharT*` with
default args, and the 3-way `X` + `T` + `const T*` shape.

**Repro (now returns 1):**

```cpp
template<class CharT>
class X {
public:
    constexpr X() {}
    constexpr int foo(X o) const { return 1; }
    constexpr int foo(const CharT* s) const { return 2; }
};
int main() {
    X<char> a;
    X<char> b;
    return a.foo(b);
}
```


## CB-22 — Return-by-value of non-`int`-primitive-field class loses class type

**Status: ✅ landed.** Lower-side fix in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)'s `lower_call_expr`.

Root cause: when the resolver pinned `T(args)` (a functional-cast
ctor call inside `T::method()`) to the ctor Declaration, the lookup
in `fn_ast_to_ir_` succeeded and the post-target code reached the
"implicit-`this` call from inside another method body" branch
(intended for `m()` resolving to a sibling method when no shadow
variable exists). That branch threaded the enclosing method's
`this_var_` into the Call's first child — so the ctor wrote
through the *caller's* object instead of allocating a fresh temp.
The bogus value flowed back out via the `return`, and the
receiver of `T b = a.method();` ended up with a non-struct payload
that subsequent `b.member()` calls couldn't unpack
("FieldAccess parent is not a struct value").

Fix detects `target->is_constructor` before the implicit-`this`
branch and emits an `IrKind::Construct` node here (same shape as
the no-target Construct path further down):
allocates a fresh `__tmp_N` local, attaches the ctor as `callee`
with `var_ref = tmp`, then walks the AST args (peeling reference
parameters through `bind_ref`). The original CB-19 fix took care
of the lvalue copy-init half; CB-22 closes the return-by-value /
direct-init facet — confirmed against both `int` and
`unsigned long` field forms (the spec's claim that `int` "worked"
was a happy accident — the underlying gap was identical, the
broken value just didn't surface in the simpler test).

Pinned by
[`tests/unit/tree_interp/return_by_value_ctor_call.in`](../../tests/unit/tree_interp/return_by_value_ctor_call.in)
asserting that both the returned value AND the original receiver
survive the call.

**Repro (now returns 5):**

```cpp
class X {
public:
    constexpr X(unsigned long c) : size_(c) {}
    constexpr unsigned long size() const { return size_; }
    constexpr X half() const { return X(size_ / 2); }
private:
    unsigned long size_;
};
int main() {
    X a(10);
    X b = a.half();
    return (int)b.size();
}
```


## CB-23 — Unary `!` on a call whose first arg is subscript / member / deref in conditional context

**Status: ✅ landed.** Parser-side fix in
[`src/parser/rules/unary_logical_sign.cpp`](../../src/parser/rules/unary_logical_sign.cpp).

Root cause was a parser-precedence inversion, not a lower-time gap.
For `!eq(arr[0], 0)`, the token stream after `paren-group` /
`bracket-group` is `[!, eq, ParenGroup{arr, BracketGroup{0}, comma,
0}]`. `func-call` is the higher-priority rule but it requires the
trailing `ParenGroup` to be either empty or a single `ArgList`
child — and the contents here are still composite until
`subscript-expr` + `arg-list` fold the inner `arr[0]` and the comma
list. While those inner rules run, the outer-level
`unary-logical-sign` happily matches `[!, eq]` (operand is an Expr,
no left-context blocker) and fires — producing `UnaryOp(!, eq)`.
On the next pass `func-call` then sees `[UnaryOp, ParenGroup{…}]`
and emits `CallExpr(UnaryOp(!, eq), …)`, which the IR lowerer
rightly rejects as "call callee shape not yet lowered" — you can't
*call* a `!eq` value.

Fix: `unary-logical-sign` now peeks the slot after `operand`. If
it's a `ParenGroup` / `ParenExpr` / `BracketGroup`, defer so the
postfix rule (call / subscript) folds first and the unary fires on
the resulting CallExpr / SubscriptExpr on the next pass. Same
precedence rule that `cast-builtin` already applies for CB-2.

Pinned by
[`tests/unit/tree_interp/unary_not_call_postfix_arg.in`](../../tests/unit/tree_interp/unary_not_call_postfix_arg.in)
covering `!fn(arr[i], …)`, `!arr[i]`, `!(parenthesised)`, and the
`while (!fn(s[n], …)) ++n;` shape that the wide-char
`char_traits::length` body uses.

**Repro (now exits 2 — `eq(5, 0)` is false, `!false` is true, the
test's `return 2` arm fires; pre-fix the parse failed outright):**

```cpp
constexpr bool eq(int a, int b) { return a == b; }
int main() {
    int arr[] = {5};
    if (!eq(arr[0], 5)) return 1;
    if (!eq(arr[0], 0)) return 2;
    return 0;
}
```


## CB-24 — Unqualified static-member access from a member fn body

**Status: ✅ landed.** Lower-side fix in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)'s `lower_name_ref`.

Root cause: the unqualified `NameRef` handler's `DeclKind::Variable`
branch covered (a) local variables (`var_map_`), (b) namespace-scope
globals (`global_var_map_`), and (c) instance fields of the
enclosing class (via `find_field` + `synthesize_this_field_access`).
A `static constexpr` (or `static const`) class member fits none of
those: no per-instance storage, no namespace-level
`GlobalVar`, and `find_field` skips statics because they occupy no
field slot in the class layout. The lookup landed on the Declaration
but the lowering path bottomed out at "ambiguous or unresolved
name". The qualified `X::npos` form already worked because
`lower_qualified_name` had its own literal-init fold for
`is_constexpr` Variables.

Fix mirrors that fold inside `lower_name_ref`: when the
`DeclKind::Variable` lookup leaves a `is_constexpr` Declaration
whose `VarDecl` has a literal initialiser (`IntegerLit` /
`BoolLit` / `FloatLit`), emit the corresponding IR constant
directly. Works for both non-template and class-template members
(no template-specific code path needed — same `lookup` already
resolves the right Declaration in either case).

Pinned by
[`tests/unit/tree_interp/unqualified_static_member.in`](../../tests/unit/tree_interp/unqualified_static_member.in)
covering int / bool / float literal kinds, in both non-template
and class-template shapes.

Regenerated golden:
[`tests/unit/tree_ir/coroutine_template_promise.expected`](../../tests/unit/tree_ir/coroutine_template_promise.expected)
no longer captures the pre-fix `(Placeholder "ambiguous or
unresolved name")` placeholders for `<coroutine>` helper bodies
that referenced static-constexpr members unqualified — those now
fold to their literal values.

**Repro (now returns 99):**

```cpp
class X {
public:
    using size_type = unsigned long;
    static constexpr size_type npos = 99;
    constexpr size_type ret_npos() const { return npos; }
};
int main() {
    X a;
    return (int)a.ret_npos();
}
```


## CB-25 — Return-by-value of multi-field class zeros out fields

**Status: ✅ landed.** Lower-side fix in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp), tightening the CB-22
`is_constructor` routing.

Root cause: CB-22 added a branch that recognised
`target->is_constructor` inside `lower_call_expr` and emitted a
`Construct` node with `target` as the ctor. For classes with a
single user-declared ctor (CB-22's repro) `target` happened to be
right. For classes with **multiple ctors** (the canonical
default-ctor `X()` + parametrised `X(args)` pairing — every
container in std follows this shape), the resolver-pinned `target`
arrived from the bare `NameRef X` callee lookup BEFORE the arg
list disambiguated the overload. The pin landed on the default
`X()` (1 param: `this`). CB-22's branch then built a `Construct`
node with that wrong ctor as `callee` AND with all the source-level
args attached. At runtime the default ctor was called with `nargs=3`
and `nparams=1`; only `this` got consumed, the extra args were
silently discarded, the temp stayed in its default-zero state, and
return-by-value yielded a zero-filled object — `b.size()` returned
`0`.

Fix re-picks the ctor at lower time: pre-lower the args once to get
their IR types, then call `pick_constructor(cls, arg_types)` (the
same arity- + type-scoring helper the `!target` Construct path uses)
to find the matching ctor. Falls through to the generic path when
no candidate fits so the failure stays loud rather than silently
miscompiling.

Pinned by
[`tests/unit/tree_interp/return_by_value_multi_field_ctor.in`](../../tests/unit/tree_interp/return_by_value_multi_field_ctor.in)
covering int / pointer + integer field shapes with both `default +
parametrised` and `default + parametrised + copy_self` member-
method-returning-prvalue shapes.

**Repro (now returns 2):**

```cpp
class X {
public:
    const char* data_;
    unsigned long size_;
    constexpr X() : data_(nullptr), size_(0) {}
    constexpr X(const char* d, unsigned long s) : data_(d), size_(s) {}
    constexpr unsigned long size() const { return size_; }
    constexpr X take(unsigned long n) const { return X(data_, n); }
};
int main() {
    X a("hello", 5);
    X b = a.take(2);
    return (int)b.size();
}
```


## CB-26 — Char literal deduces to `int` in template-arg-context overload

**Status: ✅ landed.** Lower-side fix in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)'s CB-21 structural
tiebreak.

Root cause: CB-21's tiebreak only scored `Type-exact match` (+40)
or `kind-incompatible penalty` (-20). A `char`-literal `'h'`
deduces to `Int(32, signed)` in cpplet. The candidates score:
  - `foo(CharT)` where `CharT = char`: param is `Int(8, signed)`
    — same kind but different bits → fell into the "no match, no
    penalty" middle case → +0.
  - `foo(X)`: param is `Struct(X<char>)` — different kind → also
    +0.
The candidates tied at zero, `best_ambig=true`, and the call was
flagged "ambiguous member".

Fix adds two more tiers between exact-match and the
struct/pointer penalty:
  - **Same-kind scalar conversion** (`Int↔Int`, `Float↔Float`,
    `Bool↔Bool` with different width / signedness) → +15. Lets
    `int → char` / `unsigned → size_t` etc. score positive while
    keeping the exact match preferred.
  - **Scalar-vs-Struct penalty** (`Int/Float/Bool` arg against
    `Struct` param, OR `Struct` arg against non-`Struct` param)
    → -20. Symmetric to the existing scalar-vs-Pointer rule.
For `foo(CharT)` vs `foo(X)` with an int arg, the new scores are
`+15` vs `-20`, and `foo(CharT)` wins.

Pinned by
[`tests/unit/tree_interp/char_literal_overload_narrow.in`](../../tests/unit/tree_interp/char_literal_overload_narrow.in)
covering 3-way `foo(T) + foo(X) + foo(const T*)` with char-literal,
struct-lvalue, and string-literal args.

**Repro (now returns 1):**

```cpp
template<class T>
struct X {
    constexpr X() {}
    constexpr int foo(T c) const { return 1; }
    constexpr int foo(X o) const { return 2; }
};
int main() {
    X<char> a;
    return a.foo('h');
}
```


## CB-27 — Comma operator in for-loop post-iter

`for (; cond; ++i, ++j)` (any comma-separated post-iter expression)
fails with "unsupported statement kind" on the `for` statement. Comma
operator in other positions (function arg list — separator, not
operator) is unrelated and works.

Most `<numeric>` and `<algorithm>` reference implementations walk
two iterators in lock-step via the comma form. Without it, every
body needs an in-body `++` on the second iterator, which is verbose
and divergent from cppreference.

**Repro (fails — expected exit 17):**

```cpp
int main() {
    int a = 0, b = 10;
    for (int i = 0; i < 5; ++i, --b) a = a + i;
    return a + b;             // ❌ "unsupported statement kind"
}
```

**Counter (passes):**

```cpp
int main() {
    int a = 0, b = 10;
    for (int i = 0; i < 5; ++i) { a = a + i; --b; }
    return a + b;             // ✅ returns 17
}
```

Blocks `<numeric>` `inner_product`, `partial_sum`,
`adjacent_difference`, `iota` (canonical body shape). Surfaces in
every parallel-iter walk; `<algorithm>` (`transform`, `copy`, …)
will hit it next.


## CB-28 — Ternary in declarator-init position

`int a = cond ? x : y;` fails with "unsupported statement kind".
`return cond ? x : y;` works. `int a; a = cond ? x : y;` parses
without error but yields the wrong runtime value — the assignment
seems to bind `a = x` first and then ignore the ternary, or
similar mis-precedence in the AST.

**Repro (fails — expected exit 7):**

```cpp
int main() {
    int m = -7;
    int a = m < 0 ? -m : m;   // ❌ "unsupported statement kind"
    return a;
}
```

**Counters:**

```cpp
int main() {
    int m = -7;
    return m < 0 ? -m : m;    // ✅ exit 7
}
```

```cpp
int main() {
    int m = -7;
    int a;
    a = m < 0 ? -m : m;       // ⚠ no parse error, but exit 0 (wrong)
    return a;
}
```

The wrong-runtime-value variant is the more interesting facet — it
suggests the rule-rewriting parser is mis-classifying part of the
ternary as something else (perhaps `a = m` is a complete statement,
with the rest dangling).

Blocks `<numeric>::gcd`'s canonical `R a = m < 0 ? R(-m) : R(m);`
absolute-value setup, every cppreference body shape using
init-from-ternary.


## CB-29 — Alias-template-id as functional cast `R(x)`

`R(m)` where `using R = common_type_t<M, N>;` (any alias-template-id
in functional-cast position) fails with "call target unresolved".

Direct functional casts work — `int(m)` and `T(m)` (`T` a template
parameter) both resolve. Only the alias-template-id form misses.
The alias is presumably recognised as a typedef-name for type
lookup but not for the `Name(args)` construction shape.

**Repro (fails):**

```cpp
#include "type_traits"
template<class M, class N>
constexpr std::common_type_t<M, N> mk(M m, N n) {
    using R = std::common_type_t<M, N>;
    R a = R(m);                  // ❌ "call target unresolved" on R(m)
    return a;
}
int main() { return mk(12, 18); }
```

**Counter:**

```cpp
template<class T>
constexpr T mk(T m) {
    T a = T(m);                  // ✅ T (template param) works
    return a;
}
int main() { return mk(7); }
```

Blocks `<numeric>::gcd` / `<numeric>::lcm` bodies that need
explicit narrowing to the `common_type_t<M, N>` result type.

**Status: ✅ landed.** Root cause in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp) `lower_type` for
`QualifiedName` with `TemplateId` head (CB-29). The path at line
2152 only resolved `Cls<args>::member` when `Cls<args>` was
already an instantiated class in `module_->classes` — fine for
direct member-typedef uses that the eager instantiator picks up,
but a trait that's reached ONLY through a using-alias chain
(`using R = common_type_t<M, N>;` → `using common_type_t<M, N> =
typename common_type<M, N>::type;` → never directly touches
`common_type<int, int>`) leaves the class unmaterialised. The
lookup then returned null and `R(m)`'s callee lowering hit
"call target unresolved" because `lower_type(R)` couldn't ground
the alias chain.

Added a primary-template fallback after the instance-scope path:
when no instance is found, reach into the primary class template
via the head NameRef's `resolved_decl`, walk its `ClassBody` for
a `UsingAliasDecl` (or `TypedefDecl`) whose leaf name matches,
build a substitution map from primary params → TemplateId args,
and `substitute + lower_type` the member-alias target. Mirrors
the alias-template fallback further down in the TemplateId
branch (~L2350), but on the QualifiedName-with-TemplateId path
that was missing it.

Two guards keep the fallback from over-firing:

1. **Partial-spec gate** — when the primary has any user-written
   partial specialisations (detected via lookup on the primary's
   name + `is_specialization`/`specialization_of`), bail out.
   Picking the right partial-spec for the TemplateId args is the
   overload picker's job; walking only the primary body would
   yield the wrong member-alias target (e.g.
   `remove_reference<int&>::type` would chase through the
   primary's identity `using type = T;` and return `int&` instead
   of letting the `<T&>` partial spec strip the reference).

2. **Identity-stub gate** — when the member-alias body is just a
   `NameRef` to one of the primary's template params (an
   incomplete-trait stub like `decay`'s `using type = T;`), AND
   the bound TemplateId arg has a reference or cv-qualifier at
   the top, bail. The fallback would produce a literal ref/cv
   type — semantically wrong for a trait that's supposed to
   strip those qualifiers. The pre-fix behaviour was for those
   cases to return null and let the partial-spec body's field-
   typing produce `?` fields, which the interp tolerates; the
   gate preserves that masking until a deeper alias-resolution
   pass lands. Doesn't affect CB-29's CTBase case because there
   the bound arg is a plain `int` (no ref/cv).

Side-effect: the test golden for `coroutine_template_promise`
captured a pre-fix set of class instantiations that the
instantiator pulled in because the alias-chain resolution
forced them. With the fallback, fewer classes need to be
materialised; the new dump has a shorter class list. The test
checks for clean compilation, not the exact class list, so
regenerated.

Regression: [`tests/unit/tree_interp/alias_template_id_functional_cast.in`](../../tests/unit/tree_interp/alias_template_id_functional_cast.in)
— two-stage alias chain `R = CT<M, N>` → `CT<M, N> = typename
CTBase<M, N>::type` with `CTBase` never directly instantiated.


## CB-30 — Operator-resolution depends on unrelated includes

`std::array<int, 3> a, b; a == b;` fails with "function 'operator==' has no body" when only `<array>` is included. Adding `<string>` or `<vector>` clears it. Order of includes doesn't matter — either before or after `<array>` works.

The `<array>` header itself declares the templated `operator==` with a real body. None of its transitive includes (`<cstddef>`, `<iterator>`, `<type_traits>`, `<utility>`, `<tuple>`, `<compare>`, `<initializer_list>`, `<algorithm>`) unblock it. Only headers that themselves *contain a same-name operator== template body* (`<string>` has several with `throw 0;` bodies for `basic_string`; `<vector>` has the spec-correct body) seem to.

This points at name lookup picking the wrong (declaration-only) operator== candidate from one of the deps when a later header doesn't re-introduce a candidate that pushes the picker toward the right body.

**Repro (fails):**

```cpp
#include "array"
int main() {
    std::array<int, 3> a{1, 2, 3};
    std::array<int, 3> b{1, 2, 3};
    return (a == b) ? 0 : 1;     // ❌ "function 'operator==' has no body"
}
```

**Counter (passes):**

```cpp
#include "array"
#include "string"      // or "vector"
int main() {
    std::array<int, 3> a{1, 2, 3};
    std::array<int, 3> b{1, 2, 3};
    return (a == b) ? 0 : 1;     // ✅ exit 0
}
```

The standalone `<array>` user should not need to also include
`<string>`. Blocks `tests/std/array/equality` in isolation.

**Status: ✅ landed.** Root cause not actually about include
order: the `<array>::operator==` template body's inner
`x[i] == y[i]` was resolving against the WRONG concrete
`operator==` candidate during the primary-template walk (where
`x[i]` and `y[i]` are still dependent `T&`). The concrete that
won the score was the defaulted-friend
`operator==(const exception_ptr&, const exception_ptr&)
noexcept = default;` from `<exception>` — its IR Function has
no params and no body (defaulted-comparison lowering is
incomplete for `= default` friends), and at interp time the
"function 'operator==' has no body" diagnostic fired. Adding
`<string>` shifted candidate counts so the wrong-pin didn't
survive (just incidentally — not a name-lookup ordering issue).

Real bug in [`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)
`rank_args_vec` (CB-30): the loop silently skipped args whose
type couldn't be inferred (`if (!inferred) continue;`). A
concrete candidate (`rank_args_vec` only ranks concretes;
templates route through `rank_template_candidate`) with
concrete param types should NOT match an unknown-typed arg —
that's a partial-deduction state and rejecting is correct per
the standard. The skip let the defaulted-friend rank as 0
("no work to do for either arg") and beat every other
candidate. Replaced `continue` with `return kRankIncompat`.

Side-effect: `tests/unit/tree_ir/coroutine_template_promise`
golden had captured the pre-fix IR where some BinaryOp Eqs in
`<coroutine>` headers lowered to `Call operator==` (wrong-pin).
With the gate, those revert to the builtin `BinaryOp Eq`.
Regenerated.

Regression: [`tests/unit/tree_interp/array_equality_isolated.in`](../../tests/unit/tree_interp/array_equality_isolated.in)
— `std::array<int,3>` equality with only `<array>` included.


## CB-31 — Member overload 3-arg narrowing broken by unrelated 5-arg sibling

CB-18 added arg-count narrowing; CB-21 added structural arg-type
narrowing. When 3 same-name member overloads exist where two of the
three share both arity (3) and `X` parameter shape — the canonical
`<string_view>::compare` set is the trigger — the picker fails to
narrow and reports "ambiguous member".

The disruptor is the 5-arg `compare(p, n, X, p2, n2)` sibling. With
just the two 3-arg overloads (X variant + const-T* variant) the pick
is clean; adding the 5-arg X variant tips the picker into
ambiguity. The picker likely sees the 5-arg X as a "better arity-X
match" candidate and abstains.

**Repro (fails — expected exit 30):**

```cpp
template<class T>
struct X {
    using sz = unsigned long;
    constexpr X() {}
    constexpr int foo(sz a, sz b, X s) const { return 30; }
    constexpr int foo(sz a, sz b, X s, sz c, sz d) const { return 50; }
    constexpr int foo(sz a, sz b, const T* s) const { return 31; }
};
int main() {
    X<char> a;
    X<char> b;
    return a.foo(0, 0, b);   // ❌ "ambiguous member 'foo'"
}
```

**Counter (passes — exit 30):**

Drop the 5-arg overload and the 3-arg pair resolves cleanly.

Blocks `<string_view>::compare(p, n, sv)` overload picks (the 5-arg
`compare(p, n, sv, p2, n2)` sibling is the disruptor), and by
extension `<string_view>::starts_with(sv)` / `ends_with(sv)` whose
canonical bodies call the 3-arg compare.


## CB-32 — Qualified static-member access on class template from outside

`std::string_view::npos` (qualified access from outside the class)
fails with "call target unresolved" — even just reading the value
into a local — when `npos = size_type(-1)` initialiser routes
through a `using size_type = ...;` alias inside a **class template**
specialisation.

Non-template class with the same shape (alias + functional cast
init) works.

**Repro (fails):**

```cpp
template<class T>
struct X {
    using size_type = unsigned long;
    static constexpr size_type npos = size_type(-1);
};
int main() {
    unsigned long n = X<int>::npos;   // ❌ "call target unresolved"
    return n == 0 ? 1 : 0;
}
```

**Counter (passes):**

```cpp
struct X {                            // non-template
    using sz = unsigned long;
    static constexpr sz npos = sz(-1);
};
int main() {
    unsigned long n = X::npos;        // ✅ returns 0 (npos is huge ≠ 0)
    return n == 0 ? 1 : 0;
}
```

Blocks `<string_view>::npos` consumer code — every
`if (sv.find(c) != std::string_view::npos)` style line.


## CB-33 — C-style cast on void pointer

`(char*)v` where `v: void*` (explicit C-style cast from void
pointer to typed pointer) fails with "unsupported statement kind".
Implicit `void* v = buf;` works; only the explicit cast back trips.

`(const char*)"hello"` (string literal to const char* via C-style
cast) hits the same path — also reports the error.

**Repro (fails):**

```cpp
int main() {
    char buf[4] = {1, 2, 3, 4};
    void* v = (void*)buf;        // ❌ "unsupported statement kind"
    char* c = (char*)v;
    return c[1];
}
```

**Counter (passes):**

```cpp
int main() {
    char buf[4] = {1, 2, 3, 4};
    void* v = buf;               // ✅ implicit conversion works
    return 0;
}
```

Blocks every `<cstring>` body taking `void*` (`memcpy`, `memmove`,
`memset`, `memchr`, `memcmp`) — the canonical libc shape needs
`char* d = (char*)dest;` to walk the bytes.

**Status: ✅ landed.** Two converging fixes:

1. [`src/parser/rules/pointer_type.cpp`](../../src/parser/rules/pointer_type.cpp)
   — name-less pointer type at ParenGroup tail. Pre-fix the rule's
   name-less branch (line 59) required a TokenPunct slot AFTER `*`
   to commit, but inside `(void*)` the `*` is the last child of
   the ParenGroup so `peek(p, i, 2)` returns nullptr. Added a new
   branch: when `name == nullptr && p.kind == ParenGroup`, fold
   the trailing `[Type, *]` into a `PointerType`. Covers `(void*)`
   / `(const char*)` / `(int*)` casts and also fixes unnamed
   pointer parameters `void f(int*)` as a side-effect.

2. [`src/parser/rules/cast_builtin.cpp`](../../src/parser/rules/cast_builtin.cpp)
   — was restricted to a single BuiltinType inside the ParenGroup.
   Widened with `is_pure_builtin_type_spec` helper that walks the
   type spec and accepts BuiltinType / QualifiedType / PointerType
   / ArrayType chains with no NameRef anywhere — `(void*)`,
   `(const char*)`, `(int*)`, `(unsigned char*)`, `(int[N])` all
   qualify. NameRef-based shapes like `(MyClass*)p` still defer to
   `cast-unary-ambig` / `named-cast` because they're ambiguous
   with `(func)(args)` calls.

Side-effects: two existing parser goldens
(`expr_sizeof_noexcept.expected`, `operator_overload_full.expected`)
were capturing the pre-fix broken state — `sizeof(int*)` now
correctly folds to `SizeofType(PointerType(int))`, and
`void operator delete(void*);` now folds to a full `FuncDecl`.
Both regenerated. A third
(`structured_bindings_variants.expected`) pulled `<utility>` via
`-I std` and similarly improved — the `is_within_lifetime`
template body now folds cleanly because its unnamed `const T*`
param folds. Regenerated.

Regression: [`tests/unit/tree_interp/c_style_cast_void_ptr.in`](../../tests/unit/tree_interp/c_style_cast_void_ptr.in)
— exercises both `(void*)` ↔ `(char*)` ping-pong on an array and
`(const char*)"literal"` cast on a string literal.


## CB-34 — Calling template-deduced function-pointer callable fails

When a template fn takes a callable `F` and calls it inside the
body, the call fails with "call target unresolved" if `F` was
deduced from a free function passed by value (the usual `<algorithm>`
shape).

The same body works with a lambda or function-object class — only
function-pointer deduction misses.

**Repro (fails):**

```cpp
template<class F>
int call(int x, F f) { return f(x); }
bool is_even(int x) { return (x & 1) == 0; }
int main() {
    return call(4, is_even) ? 1 : 0;   // ❌ "call target unresolved" inside call's body
}
```

Blocks the bulk of `<algorithm>` — `find_if`, `find_if_not`,
`count_if`, `all_of`, `any_of`, `none_of`, `for_each`,
`for_each_n`, `copy_if`, `remove_if`, `replace_if`, `transform`,
`generate`, `generate_n`, every `*_if` variant, etc. — every
`<numeric>` body that takes a `BinaryOp` / `UnaryOp` similarly.

**Status: ✅ landed.** Root cause in
[`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
`deduce_pattern`'s bare-T case (CB-34). `infer_type` for a free-
function NameRef returns bare `FunctionType(ret, params)` — this
is intentional so `auto fp = freefunc;` can be decayed in
`resolve_auto`. But the same value-shape was flowing through to
template deduction: a `template<class F> void call(int, F f)`
invoked with `is_even` bound `F = FunctionType(Bool, Int32)`, the
substituted Param ended up as a bare FunctionType, and the body's
`f(x)` raised "call target unresolved" — the lowerer's call-target
chase only understands `Pointer(Function(...))`, not a bare
function type. Per [temp.deduct.call]/4 + [conv.func], function-
to-pointer decay must apply in deduction context (mirroring the
array-to-pointer decay the `T*`-pattern branch already had at
L825-829 of `deduce.cpp`).

Fix in `deduce_pattern`'s bare-T branch: when first binding T,
check if `arg` is `FunctionType` or `ArrayType`; if so, synthesise
a `PointerType` wrapper (for arrays, point to the element type;
for functions, point to the function type itself) and bind T to
that decayed type. The substituted Param now lowers as a function
pointer, and the body's `f(x)` call routes through the standard
fn-ptr-call path.

Strict partial-spec deduction skips this decay (per
[temp.deduct.partial], specialisations compare literal shapes),
matching how the existing array-to-pointer decay on `T*` patterns
is gated by `!strict_partial_spec`.

Regression: [`tests/unit/tree_interp/template_deduce_fn_to_ptr.in`](../../tests/unit/tree_interp/template_deduce_fn_to_ptr.in)
— two distinct free-function callables (`is_even` returning bool,
`doubled` returning int) deduced into a `template<class F> int
call(int, F f)` and invoked inside the body.


## CB-35 ✅ — Field access on same-obj as call arg AND as trailing arg

`f(0, sv.size_, sv)` (passing `sv.size_` as one arg AND `sv` itself
as a later arg) — where `f`'s body builds a temp and chains a
sub-call (`tmp.compare(s)`) — faulted with "FieldAccess parent is
not a struct value" two frames in.

**Root cause** (two converging issues):
1. Inside a class body, lookup of the class's own name `X` (in
   type-slot positions like `X sv`, `compare(X o)`) hits the ctor
   `X(...)` first via `walk_chain`. `infer_type` for MemberAccess
   then refuses to ground `sv.size_` because the lookup returned a
   Function decl rather than a Type. With that arg's type missing,
   `rank_args_vec` returns Incompat for every candidate, and
   `resolve_callee` bails without pinning `resolved_decl`.
2. `lower_call_expr`'s by-name fallback (for unqualified
   `compare(...)` inside a method body with no pinned
   `resolved_decl`) took the FIRST `fn_ast_to_ir_` hit in source
   order, regardless of arity — for a class with overloads,
   `compare(X)` (the 1-arg form, declared first) won over the
   intended `compare(int, X)`. The 2-arg call's second slot then
   carried an `int` (the `sv.size_` value) instead of a struct;
   later `o.size_` faulted.

**Fix**:
- [`src/semantics/deduce.cpp`](src/semantics/deduce.cpp): MemberAccess
  `infer_type` now picks the Type-kind candidate when ordinary
  lookup surfaces both a Type and a Function with the same name
  (ctor shadowing class name).
- [`src/ir/lower.cpp`](src/ir/lower.cpp): `lower_call_expr`'s
  by-name fallback now arity-filters candidates so a class with
  overloads doesn't always route to whichever overload sorted
  first in the IR map.

Test pinned:
[`tests/unit/tree_interp/member_call_same_obj_field_and_arg.in`](../../tests/unit/tree_interp/member_call_same_obj_field_and_arg.in).

**Repro (fails):**

```cpp
template<class T>
struct X {
    using sz = unsigned long;
    sz size_;
    T* data_;
    constexpr X() : size_(0), data_(nullptr) {}
    constexpr X(T* d, sz s) : size_(s), data_(d) {}
    constexpr int compare(X o) const {
        if (o.size_ < size_) return 1;     // ❌ fault inside this frame
        return 0;
    }
    constexpr int compare(sz a, sz b, X o) const {
        X sub{data_ + a, b};
        return sub.compare(o);
    }
    constexpr bool starts_with(X sv) const {
        return size_ >= sv.size_ && compare(0, sv.size_, sv) == 0;
    }
};
int main() {
    int arr[] = {1, 2, 3, 4, 5};
    X<int> a{arr, 5};
    X<int> b{arr, 2};
    return a.starts_with(b) ? 0 : 1;
}
```

**Counter (passes):**

Hoist `sv.size_` into a local `n` first:

```cpp
constexpr bool starts_with(X sv) const {
    sz n = sv.size_;
    return size_ >= n && compare(0, n, sv) == 0;
}
```

Blocks `<string_view>::starts_with(basic_string_view)` and
`ends_with(basic_string_view)` canonical bodies per cppreference.


## CB-36 — Qualified-name through `allocator_traits` typedef chain unresolved

`allocator_traits<allocator<int>>::propagate_on_container_copy_assignment::value`
raises a runtime "qualified-name: unresolved" placeholder. The
trait's typedef chains through a SFINAE detection idiom in
`<memory>`:

```cpp
template<class A, class = void>
struct alloc_propagate_copy { using type = false_type; };
template<class A>
struct alloc_propagate_copy<A,
        void_t<typename A::propagate_on_container_copy_assignment>> {
    using type = typename A::propagate_on_container_copy_assignment;
};
// then inside allocator_traits<Alloc>:
using propagate_on_container_copy_assignment =
    typename __detail::alloc_propagate_copy<Alloc>::type;
```

`lower_type`'s alias-chase reaches the `false_type` (=
`integral_constant<bool, false>`) target one level in, but the
trailing `::value` access against that lowered type misses — the
chase produces a `TypePtr` that doesn't carry a class scope the
qualified-name lookup can ask `find_direct("value")` against.

**Repro (fails):**

```cpp
#include <memory>
int main() {
    return std::allocator_traits<std::allocator<int>>::
        propagate_on_container_copy_assignment::value ? 1 : 0;
}
```

Stripping a layer doesn't help — even a single intermediate
typedef triggers the same failure when the leaf is a bool-typed
`integral_constant::value`:

```cpp
template<class B, B v> struct ic { static constexpr B value = v; };
template<class T> struct W { using type = ic<bool, true>; };
int main() { return W<int>::type::value ? 1 : 0; }  // ❌ returns 0
```

Direct (non-aliased) access works:
`ic<bool, true>::value ? 1 : 0` → 1.

Blocks `<vector>::operator=(const vector&)` /
`operator=(vector&&)` POCCA / POCMA branches per
[container.alloc.reqmts.general] — without resolving the trait
chain, custom allocators (e.g. `pmr::polymorphic_allocator`)
can't drive the container's allocator-propagation decision.

**Status: ✅ landed.** Five converging fixes landed; the full
POCCA / POCMA chain through `allocator_traits` now resolves
end-to-end (`allocator_traits<allocator<int>>::
propagate_on_container_copy_assignment::value` correctly
evaluates to `false`):

1. [`src/parser/rules/typename_prefix.cpp`](../../src/parser/rules/typename_prefix.cpp)
   — extended to handle the function-body `Block` context where
   `typename X::Y name = init;` is unambiguously a var-decl (the
   slot after the type is a NameRef). Previously, the
   `typename` keyword survived as a `TokenKw` sibling of the
   VarDecl and the lowerer reported "unsupported statement
   kind". Required for the inner step of any
   `lower_qualified_name` walk that lowers a typename-qualified
   member type in a function body.

2. [`src/ir/lower.cpp`](../../src/ir/lower.cpp)
   `canonicalize_template_id` — new `preserve_ns` mode that
   spells the namespace prefix on a TemplateId head's
   QualifiedName. Used by `spell_arg`'s TemplateId branch so
   nested args spell consistently with the instantiator's
   `synth_template_id` naming (`allocator_traits<std::allocator
   <int>>` finds the registered class instead of building the
   namespace-stripped `allocator_traits<allocator<int>>` and
   missing).

3. [`src/ir/lower.cpp`](../../src/ir/lower.cpp)
   `lower_qualified_name` — added a multi-step fallback when
   `resolved_decl` is null. Walks the QualifiedName components
   left-to-right, accumulating a class scope at each step:
   bootstrap via `lower_type(head)`, then for each intermediate
   component, look it up in the current class scope and
   substitute through the alias chain via `lower_type` on the
   target body. The leaf gets a direct `find_direct(name)` so
   static constexpr members (`value`) pin a Declaration the
   existing constexpr-fold path consumes.

Closed simpler shapes:

  * `traits<int>::flag::value` where `flag = ic<bool, true>`
    (direct member-alias) — now exits 1.
  * `traits<int>::flag::value` where `flag = typename
    test_struct<int>::type` (single-typename indirection) —
    now exits 1.
  * `typename trait<int>::nested name = init;` var-decls in
    function bodies.

Still failing — deferred to a future slice:

Two additional fixes landed this session that closed the full
chain:

4. [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
   `collect_alias_templates` + `scan_for_requests` alias-template
   expansion. cpplet's `scan_for_requests` only enqueued
   instantiations for class / func templates registered in the
   `templates` map. Alias templates (`bool_constant<B> =
   integral_constant<bool, B>`) were skipped, so the underlying
   class instance (`integral_constant<bool, false>` =
   `false_type`'s actual class) never materialised. Added a
   parallel `alias_templates` map and a body-expansion path
   that substitutes the alias body with the TemplateId's args
   and re-scans the expansion, queuing nested class TemplateIds
   for instantiation. Restricted to TemplateId-shaped bodies to
   avoid pulling in identity-stub `decay<T>::type = T` chains
   that re-create the make_pair reference-field issue.

5. [`src/ir/lower.cpp`](../../src/ir/lower.cpp) alias chase
   `resolved_decl` fallback. The chase loop (line 2226+) does
   path-based `lookup` from `current_scope_`. When the recursive
   `lower_type` call lowers a substituted-body NameRef
   (`false_type`) whose namespace isn't reachable from
   `current_scope_` (e.g. lowering from main's scope), the
   lookup misses. Falls back to the NameRef's resolver-pinned
   `resolved_decl` (phase-1 binding stable across instantiation)
   when name-based lookup misses. Without this, the chain
   `POCCA → typename alloc_propagate_copy<…>::type → false_type
   → bool_constant<false> → integral_constant<bool, false>`
   bailed at `false_type` because that NameRef in main's scope
   couldn't be looked up. With the fallback, the resolver-pinned
   `std::false_type` alias decl is consulted directly.

End-to-end the chain now grounds to `BoolConst false` (or
`true` for POCMA on the default `std::allocator`). Pin:
[`tests/std/limits/numeric_limits_size_t.in`](../../tests/std/limits/numeric_limits_size_t.in)
exercises a related alias-chain shape (decltype(sizeof) →
unsigned long spec).


## CB-37 — `bool` → `int` implicit conversion yields 0

`bool` promotes to `int` per [conv.prom]/6: `true` → 1, `false`
→ 0. cpplet's lowerer emits a bare `BoolConst` / `BoolValue` and
the interp's `Assign` (and Return) writes the bool payload into
the int slot without integral promotion. The result is that
`return true;` exits 0, `int x = true; return x;` exits 0, and
any path that reads a bool value into a non-bool slot loses the
value.

**Repro (fails):**

```cpp
int main() { return true; }           // ❌ exits 0
int main() { return (int)true; }      // ❌ exits 0
int main() { bool b = true; return b; }   // ❌ exits 0
int main() { bool b = true; int x = b; return x; }  // ❌ exits 0
```

**Counter (passes):**

```cpp
int main() { return true ? 1 : 0; }   // ✅ exits 1
int main() { bool b = true; return b ? 1 : 0; }  // ✅ exits 1
int main() { bool b = true; return b + 0; }      // ✅ exits 1
int main() { bool b = true; if (b) return 1; return 0; }  // ✅ exits 1
```

Distinguishing factor: the bool→int conversion fails when the
target context is an `int` storage slot. Ternary / `if` /
arithmetic paths consume the bool as a condition (where the
truthy/falsy mapping is read correctly) and produce an `int`
result through a different code path.

Fix likely lives in `src/ir/lower.cpp`'s `lower_return` /
`lower_var_decl` / `lower_assign`: when the LHS / return-type is
a non-bool integral and the RHS is `Bool`-typed, wrap with a
`Convert(Int, …)` node so the interp promotes the payload.

Blocks any `bool`-yielding trait whose value flows into an
integral context — including the eventual `<vector>::operator=`
POCCA / POCMA bool-conditioned branches (compounding with
[CB-36](#cb-36--qualified-name-through-allocator_traits-typedef-chain-unresolved)).

**Status: ✅ landed.** New helper
`promote_integral_if_needed(target_t, expr, src)` in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp) wraps the expression
in `IrKind::Convert(target_t, expr)` when the target storage is
`Int` and the expression payload is `Bool` (or vice-versa).
Called from three sites that previously dropped the conversion:

1. `lower_return` — wraps against `current_fn_->return_type` so
   `int main() { return true; }` exits 1 instead of 0.
2. `lower_var_decl` — wraps the init against the local's type,
   so `int x = true;` lands as 1.
3. `lower_binary_op`'s `Assign` branch — wraps the RHS against
   the LHS's type, so `int x; bool b = true; x = b;` lands as 1.

CastExpr / NamedCast also needed the fix: the existing
"target_is_int" branch grouped `Bool` under `Int`, so the
strict-mismatch Convert never fired for `(int)true`. Added a
strict Bool ↔ Int crossing branch alongside the existing fp ↔
int / int-width-change Convert tiers.

The interp's `IrKind::Convert` handler already supported Bool
→ Int correctly (`static_cast<int64_t>(*b ? 1 : 0)`), so no
backend changes needed.

Regression: [`tests/unit/tree_interp/bool_to_int_promotion.in`](../../tests/unit/tree_interp/bool_to_int_promotion.in)
— covers all four affected paths (return, var-decl, cast,
assign) plus fn-return-of-bool composed into int storage.


## CB-38 ✅ — `assign(InputIt, InputIt)` template picks over `(size_type, const T&)` with integral args

`v.assign(3, 42)` on `std::vector<int>` was picking the
`template<class InputIt> assign(InputIt, InputIt)` overload
instead of the concrete `(size_type, const T&)` overload —
template ranked perfect on `(int, int)` and beat the concrete
candidate (which needs an `int→size_t` adjust and an
`int→const-int&` bind). Body was `throw 0;`, so the program
terminated with an uncaught int.

Per [sequence.reqmts.general] the integral-pair form
unambiguously refers to the `(n, value)` overload. The three
canonical disambiguation forms are:

- C++17 SFINAE: `template<class InputIt, class =
  enable_if_t<!is_integral_v<InputIt>>> assign(...)`.
- C++20 concepts: `template<class InputIt>
  requires (!is_integral_v<InputIt>) assign(...)`.
- Iterator-concept constraint (`input_iterator<InputIt>`).

cpplet's picker already evaluates C++20 `requires` clauses via
`evaluate_constraint` on `Declaration::constraint_expr`. The
fix is to use the C++20 form in `<vector>`'s iterator-pair
template — picker drops the template for integral `InputIt` and
the concrete overload wins cleanly.

The C++17 default-template-arg SFINAE form (extra `class =
enable_if_t<...>` param) is *not* yet honored — cpplet's
picker doesn't probe substitution failure into default template
args. Filed as CB-42 for the case when std code can't use C++20
constraints. C++20 `requires` is the canonical form in modern
libstdc++/libc++ headers and is strictly standard-conformant.

**Repro (now passes — picks concrete, runs body):**

```cpp
#include <vector>
int main() {
    std::vector<int> v;
    v.assign(3, 42);
    return v.size() == 3 && v[0] == 42 ? 0 : 1;
}
```

Tests pinned: [`tests/std/vector/assign_n_value.in`](../../tests/std/vector/assign_n_value.in)
— exercises `assign(n, value)` end-to-end (grow / shrink / zero).


## CB-39 — Spec picker rejects type-alias requests

Cpplet's spec picker (`select_specialization` →
`try_match_spec`) compares request args to the spec's args via
`types_equal`, a strict structural-equality check. Aliases on
the request side (`numeric_limits<size_t>` against spec
`numeric_limits<unsigned long>` where `size_t` is a using-alias
to `unsigned long`) never matched — the picker silently fell
back to the primary template (which has `T() = 0` etc.). Same
issue for `decltype(sizeof(0))`-typed aliases that the standard
defines `size_t` as.

**Repro (pre-fix returned 0; post-fix returns 99 / actual
ULONG_MAX):**

```cpp
template<class T> struct lim { static constexpr int v = 0; };
template<> struct lim<unsigned long> { static constexpr int v = 99; };
using UL = unsigned long;
int main() { return lim<UL>::v; }    // pre-fix 0, post-fix 99
```

```cpp
#include <limits>
#include <cstddef>
int main() {
    return std::numeric_limits<std::size_t>::max() == 0 ? 1 : 0;
}                                     // pre-fix exit 1, post-fix exit 0
```

**Status: ✅ landed (partial).** Two converging fixes:

1. [`src/semantics/specialize.cpp`](../../src/semantics/specialize.cpp)
   `try_match_spec` — when `types_equal(pattern, arg)` returns
   false for an explicit spec, peel the request arg through its
   resolver-pinned using-alias / typedef target (bounded depth-4)
   and re-compare. Mirrors the typedef-equivalence rule of
   [basic.fundamental]/3. Plus a special case for
   `decltype(sizeof(...))` which synthesises a `BuiltinType
   unsigned long int` — covers `cstddef`'s `size_t = decltype(
   sizeof(0))` shape.

2. [`src/ir/lower.cpp`](../../src/ir/lower.cpp) `lower_type` for
   `TemplateId` — when the literal canonical doesn't match a
   registered class instance AND the with-defaults canonical
   doesn't either, peel each NameRef / QualifiedName arg through
   the same alias chain and retry. Required because the class
   registry is keyed by canonical name (`numeric_limits<unsigned
   long int>`) and a use-site `numeric_limits<size_t>` would
   otherwise miss.

Regression: [`tests/unit/tree_interp/spec_picker_alias_peel.in`](../../tests/unit/tree_interp/spec_picker_alias_peel.in)
(direct typedef aliases) and [`tests/std/limits/numeric_limits_size_t.in`](../../tests/std/limits/numeric_limits_size_t.in)
(decltype(sizeof) chain through `<cstddef>`).

Pending: the nested-trait case where `size_type` itself is a
class-template member alias chain (`allocator_traits<Alloc>::
size_type = alloc_size_type<Alloc>::type = Alloc::size_type =
size_t`). The substitute step at instantiation time doesn't
unwrap the trait member-alias chain to a concrete type — leaves
the synthesised IR with `(Call max)` whose callee can't be
resolved. Blocks `<vector>::max_size` body until the trait-side
chase grounds out.


## CB-43 ✅ — Static constexpr member init via nested using-alias fails

A class template whose static constexpr member is initialised from
an in-class `using` alias's static member — the `<ratio>` shape —
had its qualified-name lookup miss when the consumer accessed the
re-exported member.

**Root cause**: `try_inline_class_member`
([src/semantics/fold_variable_templates.cpp](src/semantics/fold_variable_templates.cpp))
substituted the primary template's params into the static member's
init expression, but left in-class `using` aliases (`type`)
unsubstituted — `substitute()` only fires on dependent NameRefs,
and `type` is a member-scope name, not a template param. The
lowerer then saw `type::num` outside the class scope and bailed
with "qualified-name: unresolved".

**Fix**: After substituting primary params, walk the result and
replace each in-class `using X = Y;` NameRef with `Y` re-
substituted under the same primary-param mapping. Subsequent
fold passes then reduce the now-concrete `Cls<...>::member` chain
to the literal.

**Repro (now passes — returns 7):**

```cpp
template<int N> struct rat {
    static constexpr int num = N;
};
template<class R> struct radd {
    using type = rat<R::num>;
    static constexpr int num = type::num;
};
int main() {
    return radd<rat<7>>::num;       // → 7
}
```

Test pinned:
[`tests/unit/tree_interp/in_class_alias_static_member.in`](../../tests/unit/tree_interp/in_class_alias_static_member.in).

The canonical `<ratio>` shape
(`ratio<R1::num * R2::den + R2::num * R1::den, R1::den * R2::den>`)
still fails — the parser closes `<` as comparison before the
trailing `,` is seen, so the alias body lands malformed. Filed
separately as CB-44. With parens (`ratio<(...), (...)>`) the
fold works; the std/ratio header would need parens to enable the
arithmetic tests.


## CB-40 ✅ — Member `operator=` picker rejects copy overload for lvalue arg

`b = a` on `std::vector<int>` (with `a` an lvalue) reaches the
overload picker for `operator=` with 3 candidates: `(const
vector&)`, `(vector&&)`, `(initializer_list<T>)`. The picker
ranked copy as `kRankIncompat`, move as the only viable
candidate (penalty applied) — and its body did storage-transfer
on the lvalue, leaving the source corrupted.

Root cause in `conversion_rank`: when picking among primary
class member operator= candidates, the args use the bare
injected class name (`vector` as `NameRef`) for the param type
while the receiver's TemplateId is fully-spelled
(`vector<int, allocator<int>>`). The picker's TemplateId branch
didn't handle the NameRef-vs-TemplateId combination and
returned incompat. Even after a successful pick, the lowerer's
`fn_ast_to_ir_` lookup missed because the picked decl points
at the primary's `FuncDef` while the instance carries a
substituted clone — so the lowered `BinaryOp Assign` fell back
to a raw struct copy.

Fix has three converging pieces:

1. `conversion_rank` adds a NameRef-vs-TemplateId branch that
   matches when both sides resolve to the same class-template
   primary Declaration. Resolution walks scope parents looking
   for a class scope whose `owning_decl` ast_node matches the
   TemplateId's head — this handles the injected class name
   form. ([src/semantics/overload.cpp:1042](src/semantics/overload.cpp#L1042))

2. `lower_binary_op` adds a `find_method` fallback for member
   operators: when `fn_ast_to_ir_` misses on a primary-method
   decl, infer the receiver's instance class and locate the
   instance's clone by name. Mirrors `lower_call_expr`'s
   member-call path. ([src/ir/lower.cpp:6660](src/ir/lower.cpp#L6660))

3. The `find_method` fallback gets a ref-kind / const tiebreak
   when name-only lookup is ambiguous (vector has 3 op= —
   copy / move / IL): match the primary's chosen first user-
   param's reference kind (lvalue vs rvalue) and const
   qualifier against each instance candidate's first param.

Tests pinned: [`tests/std/vector/copy_assign.in`](../../tests/std/vector/copy_assign.in),
[`tests/std/vector/move_assign.in`](../../tests/std/vector/move_assign.in).

`std::move` inlining initially defeated the ref-binding tie-break
because the picker couldn't reduce `remove_reference_t<T>`; that
follow-up was fixed under CB-41.

## CB-41 ✅ — `std::move(x)` inlining defeats member-op= ref-binding tie-break

`dst = std::move(src)` where both are `std::vector<int>` should
pick `operator=(vector&&)`. cpplet's substitute pass leaves
`std::move`'s return type as `remove_reference_t<T>&&` — neither
the alias-template expansion nor the spec-picker chain on
`remove_reference<T>::type` ground the inner type at picker time.



Trace pre-fix: pick_best on the 3-candidate set ranked survivors as
`{31, 30, 30}` — copy const-lref + IL both fell back to the alias-
peel `kRankConversion=30` because the picker couldn't reduce
`remove_reference_t<vec<int>&>&&` (return type of `std::move(src)`)
past its alias-template body `typename remove_reference<U>::type`.
Two candidates tied → picker bailed as ambiguous → BinaryOp lowered
as a raw struct-copy Assign.

Fix: `conversion_rank` now reduces well-known structural traits
from `<type_traits>` at the top before any other matching:
- `remove_reference_t<U>` → U with one `ReferenceType` layer peeled
- `remove_cv_t<U>` / `remove_const_t<U>` / `remove_volatile_t<U>` → U
  with one `QualifiedType` layer peeled

This is what real implementations get for free because their
trait aliases are intrinsic. Per [meta.trans.ref] the result is
purely structural — peeling is correct, not heuristic.

With the reduction, `std::move(src)`'s return-type-as-arg becomes
`vec<int>&&` directly, the rank ladder sees move-to-rvref-on-rvalue
vs copy-to-const-lref-on-rvalue, and move wins per
[over.ics.rank]/3.3.3.

Tests pinned:
- [`tests/unit/tree_interp/std_move_dispatch.in`](../../tests/unit/tree_interp/std_move_dispatch.in)
  — minimal class with `Tag&` / `Tag&&` op= overloads, asserts
  `b = std::move(a)` invokes move op=.
- [`tests/std/vector/move_assign.in`](../../tests/std/vector/move_assign.in)
  reverted to the canonical `std::move(src)` form.

```cpp
#include <vector>
#include <utility>
int main() {
    std::vector<int> src{1, 2, 3};
    std::vector<int> dst;
    dst = std::move(src);
    return src.size() == 0 ? 0 : 1;
}
```

## CB-42 ✅ — C++17 default-template-arg SFINAE not probed by picker

`template<class T, class = enable_if_t<!is_integral_v<T>>> void f(T)`
— cpplet's picker bound `T = int` into the deduced mapping but
did not probe the default template arg of the trailing unnamed
param. The substitution `enable_if_t<false>` should fail (no
`type` member on the primary `enable_if<false>`), the SFINAE
signal the standard expects.

**Fix** ([src/semantics/overload.cpp](src/semantics/overload.cpp), `rank_template_candidate`):
after `deduce_template_args` succeeds, walk the template's params.
For each `TemplateTypeParam` whose default is an `enable_if_t<X>`
(unqualified or `std::enable_if_t<X>`), feed `X` to the existing
`evaluate_constraint` machinery — concept-ids, var-templates
(`is_integral_v<T>`), intrinsics (`__is_integral`), and logical
ops all fold via the same per-atom substitute path. A satisfied
result (X evaluates to `true`) keeps the candidate; an
unsatisfied result drops it via `kRankIncompat`, matching the
substitution-failure shape the standard prescribes.

Per [meta.trans] / [meta.help] both `enable_if_t<X>` and
`enable_if<X, T>::type` are pure structural ops on `X`; the
bool-predicate evaluation is sufficient to detect failure
without materialising the full `enable_if<false, T>` instance
chain.

**Repro (now passes — picks concrete = 2 for integer args, picks
template = 1 for float args):**

```cpp
#include <type_traits>
template<class T,
         class = std::enable_if_t<!std::is_integral_v<T>>>
int g(T a, T b) { return 1; }
int g(unsigned long n, const int& v) { return 2; }
int main() {
    if (g(3, 42) != 2) return 1;          // integer → concrete
    if (g(1.5f, 2.5f) != 1) return 2;     // float   → template
    return 0;
}
```

Test pinned:
[`tests/unit/tree_interp/sfinae_enable_if_t_default.in`](../../tests/unit/tree_interp/sfinae_enable_if_t_default.in).

## CB-44 ✅ — Parser ambiguity on `<` in template args with `::` + binary ops

`using type = ratio<R1::num * R2::den + R2::num * R1::den,
R1::den * R2::den>;` — cpplet's parser closed the `<` as a less-
than comparison before the trailing `,` and `>` were seen, so
the `using` decl landed malformed. The `using` keyword, name,
and `=` got separated from the rest as raw tokens; what should
have been a TemplateId arg-list came out as a chain of
`BinaryOp <`, `BinaryOp +`, `BinaryOp *`, comma-tokens, etc.

**Two-part fix** (both in the parser rules):

1. [`src/parser/rules/binary_op.cpp`](src/parser/rules/binary_op.cpp):
   `BinaryOp` defers on `Name < ...` when a matching `>` at depth
   0 with a `,` at depth 0 is reachable before any statement
   terminator. The presence of a depth-0 comma proves the `<`
   opens a template-arg list — no binary form admits a top-level
   comma there. Inner ops (`R1::num + R2::num`, etc.) then ripen
   into BinaryOp nodes and `template-id-typed` folds the outer
   `<…>` on a later pass.

2. [`src/parser/rules/pointer_type.cpp`](src/parser/rules/pointer_type.cpp):
   `PointerType`'s ScopeResolution branch (`Cls * Name::Name`)
   defers when inside an unfolded template-arg list — `A::x *
   B::y` there is always multiplication, never a pointer-
   declarator with a qualified name. Without this, the partial
   `R1::den * R2::den` got mis-parsed as `PointerType(R1::den) +
   QualifiedName(R2, den)` and the surrounding TemplateId never
   formed.

**Companion fix in `fold_variable_templates`**: chain-aliases
(`using Sum = ratio_add<A,B>::type;`) now register their
QualifiedName-of-TemplateId target in `type_aliases` and
`try_inline_class_member` inlines that step before doing its
own class-member lookup. Required so `Sum::num` after the
ratio chain folds end-to-end.

**Repro (now passes — `ratio_add<A,B>::num` folds to 5):**

```cpp
#include <ratio>
int main() {
    using A = std::ratio<1, 2>;
    using B = std::ratio<1, 3>;
    using Sum = std::ratio_add<A, B>::type;
    return Sum::num;        // → 5
}
```

Tests pinned:
- Unit:
  [`tests/unit/parser/template_id_in_class_member_alias.in`](../../tests/unit/parser/template_id_in_class_member_alias.in)
  pins the parser side.
- Std:
  [`tests/std/ratio/arithmetic.in`](../../tests/std/ratio/arithmetic.in)
  now passes end-to-end (skip removed).

Remaining limitation: `Tmpl<T[], X>` shapes — `T[]` inside
template-args doesn't fold into ArrayType before
`template-id-typed` runs. The expected parse for `extent<T[], 0>`
partial specs still leaks raw `<`/`>`/brackets. Filed as a
known parser corner; doesn't block any current consumer.


## CB-45 — Free templated operator+ syntax loses return-class identity

**Status: ✅ landed.** Root cause turned out to be **parser-side**,
not operator-dispatch.

The reported symptom — `a + b` falling through to a raw struct
`BinaryOp(Add)` with a misaligned result — was just downstream
evidence that the free templated `operator+` had never been
registered as a Declaration. A `--dump-symbols` showed the global
scope held only `X` and `main`; the templated operator was
**entirely missing** from the symbol table.

Reason: the parser's
[`src/parser/rules/template_id_typed.cpp`](../../src/parser/rules/template_id_typed.cpp)
considers a `<args>` slot "unambiguously a TemplateId" when the
trailing context narrows the `<` to a template-arg list (NameRef
declarator, `::`, `;`, `=`, `,`, `)`, …). The list was missing
`OperatorName`. For `template<class T> X<T> operator+(...)` the
`<T>` is followed by `operator+` — without OperatorName in the
unambig set, `template-id-typed` deferred, `binary-op` then
claimed the bare `<` as less-than, the outer `func-def` rule
never saw a clean `[Type, OperatorName, ParamList, Block]` shape,
the FuncDef never folded, and the symbol table missed the
operator entirely.

Fix adds `OperatorName` to `unambig_trailing`. After the fix the
free templated operator parses, `resolve_operator` finds it via
ADL (operand is `X<int>`, associated namespace is global), and
the existing operator-dispatch path in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp) `lower_binary_op`
routes through the picked instantiation correctly.

**Author's note on the body shape.** Brace-init prvalue `X<T>{...}`
inside the operator body — `return X<T>{a.re + b.re};` — still
doesn't fold cleanly: `template-id-typed` would need to also
accept `Block`/`InitList` as `unambig_trailing`, but doing so
collides with the function-definition shape `template<...> T fn(...) { body }`
where the body's `{` is mistaken for a brace-init for a nearby
templated trait. Workaround: use functional-cast `X<T>(...)` —
ParenGroup/ParenExpr are already in `unambig_trailing`. The
canonical `<complex>` body uses `complex<T>(...)` form, so this
isn't blocking.

The shape applies uniformly to every overloadable binary operator
since the AST representation is uniform — `OperatorName` carries
the punctuator on `punct_id`. Verified for `+`/`-`/`*`/`/`/`%`/
`==`/`!=`/`<`/`>`/`<=`/`>=`/`<<`/`>>`/`&`/`|`/`^`/`&&`/`||`.

Tests pinned:
[`tests/unit/tree_interp/templated_free_operator.in`](../../tests/unit/tree_interp/templated_free_operator.in).
Unblocks `<complex>::operator+` / `-` / `*` / `/` consumers (the
`tests/std/complex/arithmetic.in` / `equality.in` / `div_neg.in`
tests remain gated on other CBs in their bodies — CB-46 covers the
single-arg-ctor-with-default for `complex<T>(re)`).

**Leftover landed (NTTP-only free operator):** the pure-NTTP shape
`template<int N> operator&(const B<N>&, const B<N>&)` — same
syntactic family as the parser fix above but a different deduce-
side trip wire — would still leave `a & b` unresolved because
`deduce_template_args` only merged `deducible_nttp_names` into the
deduction name set when at least one TemplateTypeParam was
present. Pure-NTTP templates ran with an empty `type_param_names`,
the TemplateId-vs-TemplateId branch never recorded `N → 8`, and
substitution then handed an unsubstituted `B<N>` pattern to the
rank phase — conversion_rank scored it as `kRankIncompat` and
pick_best dropped the candidate. The IR fell through to a primitive
`BinaryOp &` on the struct payload and the next field access
fired "FieldAccess parent is not a struct value".

Fix in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
`deduce_template_args`: always merge `deducible_nttp_names` into
`type_param_names` (regardless of whether the template also has
type params). Regression pinned in
[`tests/unit/tree_interp/binop_pure_nttp_template.in`](../../tests/unit/tree_interp/binop_pure_nttp_template.in).

**Repro (now passes — returns 4):**

```cpp
template<class T>
class X {
public:
    T re, im;
    constexpr X(T r, T i) : re(r), im(i) {}
    constexpr T real() const { return re; }
    constexpr T imag() const { return im; }
};
template<class T> constexpr X<T> operator+(const X<T>& a, const X<T>& b) {
    return X<T>(a.real() + b.real(), a.imag() + b.imag());
}
int main() {
    X<double> a(1.0, 2.0);
    X<double> b(3.0, 4.0);
    X<double> sum = a + b;
    return (int)sum.real();
}
```

**Known related-but-separate caveat:** chained dispatch through a
templated free operator that returns a reference — `s << 1 << 2`
where `operator<<` returns `Stream<T>&` — still mis-binds on the
second call. The receiver of the second `<<` is the CallExpr result
(reference-typed); ADL on a Reference receiver doesn't surface the
free operator. Pre-existing; not caused by this fix. Tracked
separately if it ever blocks a std consumer.


## CB-46 — Two-arg ctor with default on second arg binds incorrectly

**Status: ✅ landed.** Two converging bugs in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp):

1. `pick_constructor` (the ctor-picker used by `var-decl` paren-init
   and a few other paths) required **exact arity** between supplied
   args and the ctor's user-param count. `X(T r = 0, T i = 0)`
   invoked as `X<double> z(5.0)` had `user_params=2 ≠ arg_types.size()=1`
   and the picker silently rejected it. `lower_var_decl` then fell
   through to the generic init path, which (lacking a class-typed
   init expression) lowered the bare `FloatConst 5.0` straight into
   the struct slot — leaving `z`'s fields uninitialised storage and
   any later member access tripping "FieldAccess parent is not a
   struct value".

   Fix: new helper `ctor_trailing_defaults` walks the ctor's
   `CtorDef`/`CtorDecl` AST counting the suffix of `ParamDecl`s with
   default-init children (children.size() ≥ 3). The picker now
   accepts call shapes where `arg_count ∈ [user_params - defaults,
   user_params]`. Exact-arity matches retain a +1 tiebreak so the
   more specialised overload still wins when both `X(T)` and `X(T,
   T=0)` are viable for a 1-arg call ([over.match]).

2. Even with the picker accepting a default-padded ctor,
   `build_class_ctor_call_block` only emitted as many `Call` args as
   the caller supplied. The callee then read uninit storage for the
   missing trailing params — masked when the default expression
   happened to be `= 0` (matching `default_value`'s zero-init for
   structs), but a non-zero default like `T i = 77` exposed it.

   Fix: after copying supplied args, walk the ctor's `ParamList`
   from index `arg_irs.size()` to the end, lower each `ParamDecl`'s
   default-init child, and push the result with the same
   `bind_ref`/`to_rvalue` discipline as user-supplied args.

Tests pinned:
[`tests/unit/tree_interp/ctor_default_trailing_args.in`](../../tests/unit/tree_interp/ctor_default_trailing_args.in)
— covers 1-arg-of-2 and 1-arg-of-3 and 2-arg-of-3 shapes with
non-zero default values, on both `double` and `int` element types.

**Repro (now passes — returns 5):**

```cpp
template<class T>
class X {
public:
    T re_;
    T im_;
    constexpr X(T re = 0, T im = 0) : re_(re), im_(im) {}
    constexpr T real() const { return re_; }
};
int main() {
    X<double> z(5.0);
    return (int)z.real();
}
```

**Related-but-separate caveat:** `tests/std/complex/equality.in`
still fails (different bug downstream): `real_only == 7.0` against
`operator==(complex<T>, T)` mis-picks `operator==(complex<T>,
complex<T>)` and implicitly-converts `7.0` via the 1-arg `complex`
ctor — but lowering of the implicit conversion at the **call site**
just `Materialize`s the FloatConst into a `complex<double>` slot
without invoking the ctor. That's a CallExpr-arg implicit
conversion gap, not a var-decl one. Tracked separately if any std
consumer hits it; not the same surface as CB-46.


## CB-47 — Multi-element brace-init of `std::initializer_list<T>`

**Status: ✅ landed (var-decl form).** The "vector/array IL-ctor"
path already had a private helper `build_il_ctor_call_block`
([`src/ir/lower.cpp`](../../src/ir/lower.cpp)) that synthesises a
hidden backing array, materialises a `std::initializer_list<E>`
temp, and feeds it to the consumer's ctor. CB-47's gap was the
**standalone case**: `std::initializer_list<E> il{e0, e1, …};` — no
consumer ctor in the picture, the IL is the user's variable
itself. Lowering bailed to a bare default-init VarDecl
(`begin_=nullptr, size_=0`); any later `il.size()` /
`il.begin()` read back the default zeros.

Fix adds a sibling helper `build_il_var_init_block` that mirrors
the array-and-IL setup, then binds the IL view to the user's
variable directly (no consumer-ctor call):

```
Block {
  E[N] __il_arr;
  __il_arr[k] = e_k       ← per-element
  initializer_list<E> il;
  il.begin_ = &__il_arr[0];
  il.size_  = N;
}
```

The IL-class type lookup uses `template_head_leaf` (handles both
bare `initializer_list<E>` and qualified `std::initializer_list<E>`),
combined with the class's IR name prefix check. Single-element
brace-init `{42}` is now also routed through the helper —
previously the surrounding generic single-element InitList path
lowered the bare `42` straight into the struct slot, which
silently corrupted the IL.

Tests pinned:
[`tests/unit/tree_interp/initializer_list_brace_init.in`](../../tests/unit/tree_interp/initializer_list_brace_init.in)
— size, begin/end iteration, range-for, single-element, empty.
Unblocks `tests/std/initializer_list/free_begin_end.in`.

**Call-site form landed.** The companion shape

```cpp
int sum(std::initializer_list<int> il);
sum({1, 2, 3, 4, 5});
```

now works via a new IR primitive — `IrKind::ExprBlock` (stmts + a
trailing expression whose value is the node's result) — and a
sibling helper `build_il_call_arg_block` in
[`src/ir/lower.cpp`](../../src/ir/lower.cpp). `lower_call_args`
detects an InitList arg whose corresponding callee param's type
unwraps (reference-peeled) to `Struct(initializer_list<E>)`,
synthesises BOTH the IL temp and the backing array in the current
function's `locals`, builds the field-init setup, and emits an
`ExprBlock` whose trailing child is a `VarRef` to the IL temp. The
tree-interp gains rvalue + lvalue handlers for `ExprBlock` — both
evaluate every child but the last as a statement, then dispatch
the trailing child through the matching expression evaluator. The
arg flows naturally into the call's child slot through the usual
`to_rvalue` / `bind_ref` adapters.

Test pinned:
[`tests/unit/tree_interp/initializer_list_call_arg.in`](../../tests/unit/tree_interp/initializer_list_call_arg.in)
— exercises value param, const-ref param, empty list, single-element
list, multi-element list.

**Range-for-over-brace-init still gated.** `for (int v : {7, 8, 9})`
desugars to `auto __range = {7, 8, 9};` and the `auto`-from-brace-
init rule that's supposed to bind `__range` as `initializer_list<int>`
(per [dcl.spec.auto]/7) isn't wired through `resolve_auto`. Filed
as a follow-on; the `<algorithm>` consumers that *take* an IL by
parameter work end-to-end via the call-site fix above.

**Repro (now passes):**

```cpp
#include <initializer_list>
int main() {
    std::initializer_list<int> il{10, 20, 30, 40};
    int sum = 0;
    for (auto x : il) sum += x;
    return sum == 100 ? 0 : 1;
}
```


## CB-48 — Member-method lookup via class-template instance on `<chrono>::seconds`

**Status: ✅ landed.**
[`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)

```cpp
#include <chrono>
int main() {
    std::chrono::seconds s(42);
    return (int)s.count();           // now returns 42
}
```

Root cause: `<chrono>` splits the `duration` class template into a
forward declaration (which carries the user-visible default
`template<class Rep, class Period = ratio<1>> class duration;`)
and the body-bearing redeclaration that follows it to break the
`time_point<duration<…>>` cycle. `scope_builder` registers a
SEPARATE Declaration per AST TemplateDecl, and the instantiator's
`collect_templates` keyed the template-name map by first-seen
wins. The forward arrived first, so substitution operated on a
body-less ClassDecl — the resulting instance had no fields and
no methods. `s.count()` then failed at IR lookup because the
`duration<int64_t, ratio<1>>` instance was empty.

Fix: in `materialize_one`, after `body_source =
template_wrapped_decl(template_decl)`, detect the class-template-
forward shape (`ClassDecl` with no `ClassBody` child) and walk
sibling Declarations in the same scope to find one whose wrapped
ClassDecl actually carries a body. Use that wrapped ClassDecl as
the substitute source while leaving the original primary's
identity intact — `mapping` is keyed by template-param NAME, which
matches across redeclarations of the same template (chrono's
forward and body both use `Rep, Period`), and user-written
specializations stay attached to whichever primary scope_builder
linked them to (typically the first one — the forward).

Test pinned:
[`tests/unit/tree_interp/chrono_seconds_count.in`](../../tests/unit/tree_interp/chrono_seconds_count.in)
— `std::chrono::seconds s(42); s.count()` returns 42.

**Repro (now passes):**

```cpp
#include <chrono>
int main() {
    std::chrono::seconds s(42);
    return static_cast<int>(s.count());
}
```

**Related-but-separate caveat:** `tests/std/chrono/duration_compare.in`
remains skipped behind [CB-70](#cb-70--operator-overload-resolution-fails-when-operand-is-typed-via-using-alias) —
operator overload resolution for `a == b` when both vars are
typed via the `using seconds = duration<int64_t>;` alias falls
through to primitive struct comparison instead of dispatching
through the ADL-found `operator==<Rep, Period>` template. The
pre-CB-48 state of the test was passing for the wrong reasons
(empty `seconds` ctor stored the int arg directly into the
`a`/`b` slots, so `BinaryOp Eq` compared 5 vs 7 and returned
false). With the body fix, primitive `Eq` on full struct values
returns true (via `to_int(ValueList) == 0` on both operands), so
the test surfaces the latent operator-resolution gap.

### CB-48 deeper-half — trait constexpr fold + multi-step QualifiedName chains

**Status: ✅ landed (T2.3 follow-on cleared the QN-leaf shadow path; full chrono `duration_cast` end-to-end now blocked only on auto-deduction over function-template returns — tracked as CB-99).**

Two converging fixes in [`src/ir/lower.cpp`](../../src/ir/lower.cpp):

1. **Recursive integral constexpr evaluator** (`eval_int_constexpr`).
   `fold_constexpr_init` previously only handled literals /
   unary-of-literals / cast-of-literals. Reading `R::v` for any
   `static constexpr T v = (cond) ? -A : A * fn(B);` shape inside a
   class template (e.g. `ratio<N,D>::num`'s gcd-normalisation
   formula) failed with "qualified-name expression: unsupported
   decl kind". The new recursive evaluator handles BinaryOp,
   TernaryExpr, ParenExpr, UnaryOp, IntegerLit / BoolLit,
   NameRef-to-param (call-frame bindings), CallExpr-to-constexpr-
   function (substitutes args by name, recurses into the function's
   `return EXPR;` body), NameRef / QualifiedName to another
   constexpr Variable (recurses on its init), and CastExpr /
   NamedCast (peel + return inner value). Depth-capped at 64 to
   bound runaway constexpr recursion.

2. **Manual chain walk in `lower_type`** for `QualifiedName`s whose
   head is itself a using-alias (or a TemplateId / QualifiedName).
   The existing flat `walk_chain` lookup can't traverse using-alias
   bodies, so chains like `std::chrono::milliseconds::period::num`
   (where `milliseconds` is a using-alias to a duration TemplateId
   and `period` is another using-alias inside that duration) needed
   per-component manual walking: at each step, `find_direct` the
   name in the accumulated class / namespace scope; if the picked
   Declaration is a using-alias or typedef, recursively `lower_type`
   the alias target to land on the next class scope. The walk fires
   only when the head is compound (`TemplateId` / `QualifiedName`)
   or when the head NameRef's `resolved_decl` points to a using-
   alias — single-step `n::size_type` shapes continue through the
   regular alias chase.

Tests pinned:
- [`tests/unit/tree_interp/trait_member_constexpr_eval.in`](../../tests/unit/tree_interp/trait_member_constexpr_eval.in)
  exercises `my_ratio<N,D>::num` reads with the gcd normalisation
  formula across positive, negative-numerator, negative-denominator,
  and default-D cases.
- [`tests/unit/tree_interp/qualified_name_alias_chain.in`](../../tests/unit/tree_interp/qualified_name_alias_chain.in)
  exercises `using D = duration<…>; using P = D::period; P::num`
  through the multi-step alias chain.

**T2.3 follow-on landed.** Two-line fix in
[`src/semantics/resolver.cpp`](../../src/semantics/resolver.cpp):

1. `is_defining_name_slot` now treats `QualifiedName` children at
   `idx > 0` as defining (mirrors the existing `MemberAccess` idx==1
   skip), so the recursive `mark_walk` no longer ordinary-looks-up
   the QN leaf against the surrounding block. The QN-level walk
   above pins the leaf when the chain resolves; when the chain is
   left dependent (a template-param head), the leaf stays unbound
   until post-substitute `mark_walk` re-fires with the head made
   concrete.
2. The QN-leaf pin at line ~580 now fires for any successful QN
   walk (was previously guarded behind `any_template_id`), so the
   IR's downstream consumers can read `resolved_decl` off the leaf
   uniformly.

The earlier-regressed `alias_value_init` / `cstdint` cases stay
green because the QN-level walk DOES bind the leaf for the non-
template-arg chains those tests exercise. Regression test:
[`tests/unit/tree_interp/cb48_followon_qn_leaf_shadow.in`](../../tests/unit/tree_interp/cb48_followon_qn_leaf_shadow.in).

`tests/std/chrono/duration_cast.in` still skipped, but for a
DIFFERENT reason now: the substituted body works end-to-end with
explicit-type destinations
(`std::chrono::milliseconds in_ms = std::chrono::duration_cast<…>(…)`);
the canonical `auto in_ms = …` shape fails on auto-deduction over
the function-template return type. Tracked as CB-99.


## CB-49 — `std::span` array-conversion ctor template doesn't deduce

**Status: ✅ landed.**
[`src/ir/lower_stmt.cpp`](../../src/ir/lower_stmt.cpp)

```cpp
#include <span>
#include <array>
int main() {
    std::array<int, 4> a{11, 22, 33, 44};
    std::span<int> s(a);              // now picks span(array<U,N>&) ctor
    return (int)s.size();              // returns 4
}
```

Misdiagnosed in the original report — not actually a deduction
gap. The matching ctor template
`template<class U, size_t N> span(array<U,N>&)` deduces fine when
reached. The reason it wasn't reached: `pick_constructor` walks
concrete (non-template) ctors first; for `span<int>`'s
concrete copy ctor `span(const span&)` against an
`array<int,4>&` arg, both sides peel to `Struct` kind in
`ctor_param_score`. The Struct-vs-Struct branch returned `60`
(via the final fallback `pt->kind == at->kind`) when the
classes DIDN'T match — treating the unrelated copy ctor as a
viable candidate. With copy ctor selected,
`try_instantiate_ctor_template` (the template-ctor fallback in
`build_class_ctor_call_block`) never ran.

Fix: `ctor_param_score` now returns `-1` (incompatible) for the
Struct-vs-Struct different-class case. The earlier same-class
branch (line 1038-1072) keeps handling legitimate copy/move
matches and the `is_rvalue_ref` / `arg_is_rref` overload
disambiguation; only the previously-overly-permissive fall-through
path is tightened.

`tests/std/span/from_array.in` (skip file removed) now passes.

Test pinned:
[`tests/unit/tree_interp/span_array_ctor_template_deduction.in`](../../tests/unit/tree_interp/span_array_ctor_template_deduction.in).


## CB-50 — Array type `T[N]` in template arg or `using` alias doesn't parse

```cpp
#include <type_traits>
int main() {
    if (!std::is_array<int[5]>::value) return 1;   // ❌ "unsupported statement kind"
    return 0;
}
```

Same for the alias form:

```cpp
using A = int[5];                                  // ❌
```

`int arr[5];` in a normal local-var declaration parses fine — only
the *type-position* `T[N]` (template arg, `using` alias RHS) trips.

Blocks `<type_traits>::is_array`, `is_bounded_array`,
`is_unbounded_array`, `extent`, `rank` direct exercises.


## CB-51 — `remove_volatile` / `remove_cv` don't strip volatile

**Status: ✅ landed (single-qualifier form).** Root cause was not in
the intrinsic — std/type_traits implements these with partial
template specialisations (`remove_volatile<volatile T>`,
`remove_cv<volatile T>`). The
[`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
`deduce_pattern` strip-and-match branch covered only Const-qualified
patterns. For `Volatile` it fell through to the structural-mismatch
tail and the partial spec was rejected — the primary
`using type = T;` (with T = `volatile int`) won, so the result type
was still `volatile int` rather than `int`.

Fix generalises the same branch to accept Const **and** Volatile
patterns symmetrically: when the pattern is `QualifiedType(Volatile,
X)` and the arg is `QualifiedType(Volatile, Y)`, recurse with the
qualifier stripped from both sides. Partial-spec strictness still
rejects an unqualified arg against a qualified pattern.

Pinned by
[`tests/unit/tree_interp/partial_spec_volatile.in`](../../tests/unit/tree_interp/partial_spec_volatile.in).

**Repro (now passes):**

```cpp
#include <type_traits>
int main() {
    return std::is_same<std::remove_volatile_t<volatile int>, int>::value ? 0 : 1;
}
```

**Still gated:** `std::remove_cv_t<const volatile int>` doesn't
reduce — the leading `const` token isn't folded into a nested
`QualifiedType(Const, QualifiedType(Volatile, int))` by the parser
(the AST leaves it as a stray `TokenKw const` adjacent to the
QualifiedType-wrapped `volatile int`). Tracked separately as a
parser corner; the single-qualifier remove_cv paths
(`remove_cv_t<const int>` / `remove_cv_t<volatile int>`) work.


## CB-52 — `make_signed_t` / `make_unsigned_t` don't swap sign

**Status: ✅ landed.**
[`src/semantics/fold_variable_templates.cpp`](../../src/semantics/fold_variable_templates.cpp)

```cpp
std::is_same<std::make_signed_t<unsigned int>, int>::value   // now true
std::is_same<std::make_unsigned_t<int>, unsigned int>::value // now true
```

Root cause was shared with CB-53: `resolve_type_alias_head` and
`inline_type_alias_target` consulted only `type_alias_classes`,
which is populated when the PRIMARY class template's body
contains `using type = X;` directly. For traits whose primary is
an empty forward declaration (`template<class T> struct
make_signed;`) but whose `using type` lives only in explicit
specs (`template<> struct make_signed<unsigned int> { using type
= int; };`), the lookup missed and the fold bailed.

Fix: fall back to the generic `class_templates` map when
`type_alias_classes` doesn't contain the trait name. The
downstream `select_specialization` picks the matching spec and
`extract_type_alias_target` reads the `using type` from the
spec's class body.

Test pinned:
[`tests/unit/tree_interp/spec_picker_via_class_templates_fallback.in`](../../tests/unit/tree_interp/spec_picker_via_class_templates_fallback.in)
— `make_signed_t` / `make_unsigned_t` across `unsigned int` ↔
`int`, `unsigned char` ↔ `signed char`, `short` ↔
`unsigned short`.


## CB-53 — `enable_if_t<true, T>` alias-template doesn't resolve to `T`

**Status: ✅ landed (shared fix with CB-52).**
[`src/semantics/fold_variable_templates.cpp`](../../src/semantics/fold_variable_templates.cpp)

```cpp
std::is_same<std::enable_if_t<true, int>, int>::value   // now true
```

Same root cause as CB-52: `enable_if`'s primary template is an
empty forward declaration; `using type = T;` lives only in the
`<true, T>` partial spec. The `Cls<args>::type` fold looked up the
trait name only in `type_alias_classes`, which doesn't register
traits with empty primaries.

Fix: extend `resolve_type_alias_head` and
`inline_type_alias_target` to also consult the generic
`class_templates` map; `select_specialization` then picks the
matching spec and reads the spec's `using type`.

The SFINAE form `class = enable_if_t<…>` (default template arg)
was unaffected — it goes through a different lookup path
(`evaluate_constraint` on the rank-template-candidate side,
CB-42).

Test pinned:
[`tests/unit/tree_interp/spec_picker_via_class_templates_fallback.in`](../../tests/unit/tree_interp/spec_picker_via_class_templates_fallback.in)
covers both CB-52 and CB-53 cases.


## CB-54 — Implicit conversion from `integral_constant{}` braced temp misses

```cpp
int v = std::integral_constant<int, 5>{};   // ❌ v == 0
```

`integral_constant<T, v>::operator value_type() const noexcept`
doesn't fire on the braced-init temporary. Same for the call
operator `()`:

```cpp
int v = std::integral_constant<int, 9>{}();   // ❌ v == 0
```

Reading the static directly works (`integral_constant<int,5>::value == 5`).
Lvalue + convert may also work and is worth confirming.


## CB-55 — `std::next` second arg doesn't bridge to `iterator_traits::difference_type`

**Status: ✅ landed.** Regression test:
[`tests/unit/tree_interp/non_deducible_qname_param.in`](../../tests/unit/tree_interp/non_deducible_qname_param.in).

**Symptom.**

```cpp
int* it = arr;
int* p = std::next(it, 2);   // "call target unresolved"
```

`std::next` takes
`(InputIt it, typename iterator_traits<InputIt>::difference_type n = 1)`.
With the default, deduction never visits the second param and the
call works. With an explicit count, the picker rejected the
candidate at deduction time.

**Root cause.** Per [temp.deduct.type]/5, `typename Cls<T>::member`
in a function-parameter type is a *non-deduced context* — names
like these don't contribute to template-argument deduction. cpplet's
`deduce_pattern` fell through to a structural `types_equal` for any
pattern it didn't have an explicit case for, including
QualifiedName patterns. So a `(typename traits<InputIt>::diff)`
param vs an `int` arg returned false from `deduce_pattern`,
killing the whole candidate.

**Fix.** [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp):

- `deduce_pattern` now returns `true` for QualifiedName patterns
  without trying to match structurally — the standard's
  non-deduced-context rule.
- `rank_template_candidate` got a companion fallback: when the
  substituted param type is still an unresolved
  `QualifiedName(TemplateId, NameRef)` after substitute
  (i.e. the trait member couldn't be reduced) AND
  `conversion_rank` returned `kRankIncompat`, accept the arg at
  `kRankUserConversion` so the candidate stays viable. A
  more-specialised concrete overload still outranks it on
  tiebreak.


## CB-56 — `std::begin`/`end` raw-array overload not preferred

```cpp
int arr[5];
auto* p = std::end(arr);    // ❌ "call target unresolved"
auto n = std::size(arr);    // ❌ "member-call on non-class type"
bool e = std::empty(arr);   // similar
```

`<iterator>` declares both:

```cpp
template<class C> constexpr auto size(const C&) -> decltype(c.size());
template<class T, size_t N> constexpr size_t size(const T (&)[N]) noexcept;
```

The picker grabs the generic container overload first, then chokes
on `c.size()` because `T[N]` is not a class. The `T (&)[N]`
specialisation is more specific per the standard's overload
ranking but isn't preferred here.


## CB-57 — Unsigned shift overflow not truncated to T's bit-width

**Status: ✅ landed.** Two independent fixes had to converge:

1. [`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp)
   `eval_bin_op`'s `BitShl` handler now reads the LHS Value's type
   and, when it's an unsigned Int, masks the int64 payload into the
   type's declared bit-width before and after the shift — matching
   the `BitShr` shape that landed for [CB-6](#cb-6). Per [expr.shift]/1
   the unsigned-shift result is `E1 × 2^E2 mod 2^N`; the mask gives
   us exactly that.

2. Pre-fix, the LHS slot's `type` was the **initialiser**'s type, not
   the variable's declared type — `auto top = identity(0x10u)` left
   `top` with the IR's `int_t(32, true)` from the IntConst, so the
   unsigned mask never fired even when the user wrote `unsigned int`.
   Same gap on function params (call args' types overrode the
   declared param type). `VarDecl` and `Call` now pin
   `v.type = n.var_ref->type` after the rvalue / copy.

3. Integer literal suffixes (`u`, `l`, `ll`) now thread end-to-end:
   - [`src/parser/ast.cpp`](../../src/parser/ast.cpp) TokenIntLit
     case stamps `kTypeModUnsigned` / `kTypeModLong` /
     `kTypeModLongLong` from the lexer's `IntegerValue.is_unsigned` /
     `width`.
   - [`src/parser/rules/int_literal.cpp`](../../src/parser/rules/int_literal.cpp)
     copies `type_modifiers` from TokenIntLit to the IntegerLit AST.
   - [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
     `infer_type` IntegerLit case stamps the modifiers onto the
     returned `BuiltinType` so template deduction binds `T` to the
     suffix-implied type (otherwise `rotl(0x80000000u, 1)` deduced
     `T = int` and the rotate went through signed-shift semantics).
   - [`src/ir/lower.cpp`](../../src/ir/lower.cpp) `lower_expr`
     IntegerLit branch reads the modifiers and emits IntConst with
     `int_t(width, !is_unsigned)`. Direct-literal expressions
     (`0x10u << 28`) now wrap without going through an `auto` var
     first.

Tests pinned:
[`tests/unit/tree_interp/int_literal_suffix_type.in`](../../tests/unit/tree_interp/int_literal_suffix_type.in)
covers the suffix round-trip (template deduction, shift wrap,
unsigned-positive compare). `tests/std/bit/rotl_rotr.in`
unskipped — `rotl` / `rotr` behavioural tests now pass.

**Repro (now passes):**

```cpp
#include <bit>
int main() {
    if (std::rotl(0x80000000u, 1) != 1u) return 5;
    return 0;
}
```


## CB-58 — Static const member defined out-of-class doesn't resolve

**Status: ✅ landed.** Minimal repro now passes:

```cpp
struct X {
    int v;
    static const X less;
};
inline constexpr X X::less{-1};

int main() {
    int x = X::less.v;   // returns 0 (was: "member-access on non-class type")
    return x == -1 ? 0 : 1;
}
```

Four converging fixes — the out-of-class definition wasn't even
parsing into a `VarDecl` before:

- **Parser — accept QualifiedName as a var-decl declarator**
  ([`src/parser/rules/var_decl.cpp`](../../src/parser/rules/var_decl.cpp)).
  `accepts_second_kind` previously demanded `NameRef`; relaxed to
  also allow `QualifiedName` in Root / NamespaceBody parents (the
  only legal positions for `Type Cls::name` declarators). Without
  this, the `inline constexpr X X::less{...}` shape stayed as
  loose tokens at namespace scope.
- **Parser — `init-list` rule sees a QualifiedName declarator**
  ([`src/parser/rules/init_list.cpp`](../../src/parser/rules/init_list.cpp)).
  The brace-init reclassification (`Block` → `InitList`) only
  fired when `prev` was a bare `NameRef`. Extended to also accept
  `QualifiedName`.
- **Parser — `expr-stmt` defers to the pending out-of-line var-decl**
  ([`src/parser/rules/expr_stmt.cpp`](../../src/parser/rules/expr_stmt.cpp)).
  Inside a namespace body (initially shaped as a `Block` before
  `namespace-decl` rewraps it), `expr-stmt` was grabbing the
  `InitList ;` tail and producing `ExprStmt(InitList)` before
  var-decl could fold the four slots. Added a guard: skip when
  the preceding live sibling is a `QualifiedName` preceded by a
  type-shape node — that's the pending var-decl's tail.
- **Semantics — `register_var_decl` re-points the in-class Decl
  at the out-of-line VarDecl**
  ([`src/semantics/scope_builder.cpp`](../../src/semantics/scope_builder.cpp)).
  Out-of-line definition no longer registers a new `Declaration`
  in the namespace scope; instead, it looks up the in-class
  `static const T name;` via qualified path, swaps its
  `ast_node` to the out-of-line `VarDecl` so the initializer is
  reachable from the in-class entry, and propagates `is_constexpr`
  + `is_inline` (the standard semantics of `inline constexpr T
  Cls::name{…};`). The wrapping `DeclModifierList`'s flag-hoist
  pass walks the namespace's `by_name` looking for a Decl with
  the wrapped `ast_node`, but our in-class Decl lives in the
  CLASS scope — so we set the flags directly.
- **Semantics — `lookup()` prefers the body-bearing class scope
  over the forward**
  ([`src/semantics/lookup.cpp`](../../src/semantics/lookup.cpp)).
  Multi-component qualified lookups (`std::strong_ordering::less`)
  hit the forward + body redeclaration split in two places: the
  first-component scope pick (line 411-ff) and the intermediate-
  step pick (line 461-ff). Both treated the forward's empty class
  scope vs the body's non-empty class scope as ambiguous and
  bailed. Both now prefer the non-empty (body-bearing) scope and
  only flag ambiguity when neither resolves the empty-vs-non-
  empty tiebreak.
- **IR — `collect_globals_inner` handles QualifiedName declarators**
  ([`src/ir/lower.cpp`](../../src/ir/lower.cpp)). For the out-of-
  line shape the surrounding namespace scope can't find the Decl
  by simple `name_n.text` — `name_n` is a `QualifiedName`. Walks
  the qualified path and matches by `ast_node == &n` so the
  in-class Decl (whose `ast_node` was re-pointed above) gets a
  `GlobalVar` entry in the same map.
- **IR — `resolve_class_decl` prefers the body-bearing class
  Decl and falls back to a pinned `resolved_decl`**
  ([`src/ir/lower.cpp`](../../src/ir/lower.cpp)). Same
  forward + body asymmetry inside the IR: each find_direct
  bucket returns both Decls and the first was the (member-less)
  forward. Now picks the one with a `ClassBody` child, and
  additionally trusts a NameRef's pre-pinned `resolved_decl`
  when the unqualified name isn't reachable from the current
  scope chain — including the case where the resolver pinned a
  same-named ctor whose `owning_scope` is the class scope (step
  one level out to recover the class type Decl).

Test pinned: the
[`tests/std/compare/strong_ordering.in`](../../tests/std/compare/strong_ordering.in)
/ `weak_ordering.in` / `partial_ordering.in` suite was the
original motivating use case. Those tests are
[std-test-runner-owned](../../tests/std/) and remain skipped at
the time of this change while the parallel std session
re-validates them; the compiler-side fixes above unblock them
end-to-end on the minimal repro and pave the path for the suite
to be unskipped once the std session runs.

**Follow-on landed (auto-deduced static const from forward+body
class).** After the parser / scope-builder / lookup / IR fixes
above, `auto lt = ns::X::less;` still failed at runtime with
"member-access on non-class type" when X had a forward declaration
preceding the body and the body declared the same-named ctor: the
in-class `static const X less;` decl's TYPE-slot NameRef "X" was
pinned by the resolver to the ctor (`X@N:M` in class scope) rather
than the class itself, because `walk_chain` from inside X's class
scope returned the ctor entry under `by_name["X"]` and the resolver's
"pin if size == 1" gate fired before walking outward to the class
type Decl. The auto-deduced type for `lt` then carried a NameRef
whose `resolved_decl` was a function; downstream `infer_type` /
`lower_type` couldn't recover X's class identity and `lt.v` faulted.

Three converging additional fixes:

- **Walk-chain — surface the class's own Decl as the
  injected-class-name** ([`src/semantics/lookup.cpp`](../../src/semantics/lookup.cpp)).
  When the search reaches a Class scope whose `owning_decl->name`
  matches the lookup, ordinary `find_direct` returned nothing,
  AND the search started from a strictly nested scope
  (`s != from`), push the class Decl into `tls_union`. The
  `s != from` gate keeps the class's own declarator-position
  NameRef out of the injection — explicit / partial
  specialisation TemplateIds are bound to their own class scope
  via `scope_for(&wrapped)` so they would otherwise self-resolve
  and break the existing instantiation dump expectations.

- **Resolver — prefer the unique Type Decl in type contexts**
  ([`src/semantics/resolver.cpp`](../../src/semantics/resolver.cpp)).
  When `walk_chain` returns multiple candidates and the NameRef
  sits in a type-shape parent (`QualifiedType`, `PointerType`,
  `ReferenceType`, `ArrayType`, `FunctionType`,
  `MemberPointerType`, `BaseSpec`), pin to the unique
  non-dependent, non-specialization Type Decl. Lets the
  injected class name (now surfaced alongside the ctor entries
  in `by_name`) win at type position; the existing single-Type-
  candidate path still serves expression-position uses
  (constructor calls, member-function lookups).

- **Walk-chain — body-bearing preference for plain classes**
  ([`src/semantics/lookup.cpp`](../../src/semantics/lookup.cpp)).
  Single-component leaf lookups dedupe forward + body class
  Decls of the same name when their `introduced_scope`s are
  empty vs. non-empty (`prefer_body_bearing_types`), mirroring
  the qualified-name preference that already existed at the
  scope-step level.

- **IR lowering — preserve unnamed parameter slots**
  ([`src/ir/lower.cpp`](../../src/ir/lower.cpp)).
  `collect_one_function` previously skipped `ParamDecl` nodes
  with fewer than two children, dropping the IR slot for
  `(int, strong_ordering v)` style friend operators where the
  first param is type-only. The skip mis-aligned the call
  site's positional args with the function's params — the
  body's `v.value` resolved to the wrong slot. The slot is now
  allocated with an empty `name`, matching the source's arity.

Test pinned:
[`tests/unit/tree_interp/static_member_via_forward_decl.in`](../../tests/unit/tree_interp/static_member_via_forward_decl.in)
— mirrors `<compare>::strong_ordering`'s forward + body + reversed-
operand-friend shape. Unskips
`tests/std/compare/strong_ordering.in` / `weak_ordering.in` /
`partial_ordering.in`.


## CB-59 — Assign from `static_cast<T&&>(...)` yields zero

**Status: ✅ landed.** Both init and assign positions failed (the
table caveat about init "working" turned out to be wrong on the
pinned binary). Root cause: the NamedCast lowering routes
`static_cast<T&&>(lvalue)` through `bind_ref`, which produces
`UnaryOp(AddrOf, lvalue) : Reference(T)`. Tree-interp evaluates
that as `Value{type=Reference(T), payload=Value*}`. The Assign /
VarDecl branches stored that Value verbatim into the destination
slot — so a primitive `int` slot ended up holding the held
`Value*` bits, which read back as 0 when the slot was next
consumed.

Fix in [`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp):
both Assign and VarDecl now check whether the rvalue's type is
`Reference` while the destination slot's type isn't. When so,
they peel one `Value*` indirection so the **value** behind the
reference is copied. The reference-binding path (ctor argument
into `T&&` param, `bind_ref` into reference-typed slot) keeps the
payload as-is.

Tests pinned:
[`tests/unit/tree_interp/assign_from_rvalue_cast.in`](../../tests/unit/tree_interp/assign_from_rvalue_cast.in) —
init / assign / chained-swap shapes.

`std::swap<T>` for primitive `T` now works end-to-end through
the canonical `tmp = move(a); a = move(b); b = move(tmp);` body.

**Repro (now passes — exits 7):**

```cpp
int main() {
    int a = 3, b = 7;
    a = static_cast<int&&>(b);
    return a;
}
```

## CB-60 — `std::to_underlying` (template `static_cast<__underlying_type(T)>`) unresolved

```cpp
#include <utility>
enum class E : int { A = 1 };
int main() {
    return (int)std::to_underlying(E::A);   // ❌ "call target unresolved"
}
```

Minimal repro that bypasses `<utility>` and writes the same body
directly still trips:

```cpp
enum class E : int { A = 1 };
template<class Enum>
constexpr __underlying_type(Enum) to_under(Enum e) {
    return static_cast<__underlying_type(Enum)>(e);   // ❌ "unsupported statement kind"
}
int main() { return to_under(E::A); }
```

Direct `static_cast<int>(E::A)` outside a template works (exit 1
as expected), so the gap is template-dependent
`__underlying_type(Enum)` evaluation — neither in the type slot
nor in the `static_cast<>` target.

Blocks `std::to_underlying`; minor — direct `static_cast<int>(e)`
is always available.

## CB-61 — `numeric_limits<unsigned int>::min()` doesn't return 0

```cpp
#include <limits>
int main() {
    unsigned int m = std::numeric_limits<unsigned int>::min();
    if (m == 0) return 0;          // never taken
    if (m > 100) return 99;         // taken — m has a non-zero payload
    return 1;
}
```

`(int)m` truncates to 0, but `m == 0u` is false and `m > 100` is
true. So the slot has a non-zero internal payload that reads
back as 0 when narrowed to `int`. Standalone `unsigned m = 0u`
behaves correctly, so the gap is specific to the macro-instantiated
`numeric_limits<unsigned int>::min()` return path. Likely a
return-conversion shape: the body `return 0;` (int literal) inside
a `static constexpr unsigned int min()` doesn't widen/zero-extend
properly for that signature on tree-interp's slot model.

`numeric_limits<int>::min/max` and the integer-typed `digits`
constants work — behavioral tests can avoid `unsigned` extrema
for now.

## CB-62 — `remove_reference_t<const T&>` loses the `const`

**Status: ✅ landed.**
[`src/semantics/fold_variable_templates.cpp`](../../src/semantics/fold_variable_templates.cpp)

```cpp
#include <type_traits>
int main() {
    using R = std::remove_reference_t<const int&>;
    return std::is_same_v<R, const int> ? 0 : 1;   // returns 0 now
}
```

Misdiagnosed in the original report — the `remove_reference`
spec picker DID handle `const T&` correctly. The failure was in
the `using R = ...` indirection: the inline form
`is_same_v<remove_reference_t<const int&>, const int>` (without
the named alias) already worked.

Root cause: `rewrite()`'s special-case for `UsingAliasDecl[1]`
inlined the alias-template-id ONCE (turning
`remove_reference_t<const int&>` into
`QualifiedName(remove_reference<const int&>, type)`) then
`continue`d to the next sibling — skipping the further fold that
reduces the `::type` access against the partial spec.

Fix: turn the single-shot inline inside the UsingAliasDecl
special-case into a fixpoint loop that chains
alias-template-id → `QualifiedName(...)::type` → concrete
substituted type. Same shape can chain arbitrarily — e.g.
`using R = remove_cv_t<remove_reference_t<T>>;` would peel both
hops.

Test pinned:
[`tests/unit/tree_interp/using_alias_template_id_fold_chain.in`](../../tests/unit/tree_interp/using_alias_template_id_fold_chain.in)
— `using R = remove_reference_t<const int&>` (and `int&` /
`int&&` siblings) compared against the expected reduced type.

This cascades into `remove_cvref_t<const T&>` and `decay_t<const T&>`
not collapsing to `T`. Also blocks `add_pointer_t<int>` (which
goes through `remove_reference_t<T>*` internally).

Workaround: peel ref/cv manually in templates that need the
result; the basic single-step traits work fine.

## CB-63 — `auto` local from iterator subtraction doesn't unify with templated `D`

**Status: ✅ landed.**
[`src/semantics/resolve_auto.cpp`](../../src/semantics/resolve_auto.cpp),
[`src/compiler.cpp`](../../src/compiler.cpp)

```cpp
template<class It, class D, class Compare>
int f(It, D hole, D n, Compare) { return static_cast<int>(hole + n); }

template<class It, class Compare>
int g(It first, It last, Compare comp) {
    auto n = last - first;
    return f(first, n - n, n - 1, comp);   // now resolves
}
```

Root cause: the compiler's `resolve_auto_types(st, *root)` calls
walked only the root AST. Template-function instances live in the
`InstanceRegistry`, not in the root tree, so `auto`-typed locals
inside an instance body (`auto n = last - first` in `g<int*,
…>`) stayed as literal `BuiltinType auto` Decls after
instantiation. Every downstream deduction through `n` — like
`f(first, n - n, n - 1, comp)` — saw `n` as un-typed,
rank_template_candidate dropped its candidate, and the resolver
gave up with "call target unresolved".

Fix: add `resolve_auto_types_with_instances(st, root, registry)`
mirroring `mark_dependent_names_with_instances` — runs the same
auto-deduction walk over the root AND every instance tree in
`registry.entries()`. compiler.cpp's pipeline now calls the
instance-aware variant at every site (the lambda dump expected
output gained one `auto` → `int` rewrite as a side-effect; the
new deduction picks up the lambda's substituted operator()
return through the instance walk).

Test pinned:
[`tests/unit/tree_interp/auto_in_template_instance.in`](../../tests/unit/tree_interp/auto_in_template_instance.in)
— exercises the heap-helper shape from `<algorithm>` (the original
motivating use case).

## CB-64 — Cross-instantiation state leak between overload bodies

```cpp
template<class A, class B>
bool f(A a1, A a2, B b1, B b2) { /* ... */ }

template<class A, class B>
bool f(A a1, A a2, B b1) {
    B b2 = b1; while (a1 != a2) { ++a1; ++b2; }   // compute matching end
    /* same body as 4-arg form, inlined */
}

int main() {
    int a[5], b[5];
    f(a, a+5, b, b+5);   // works in isolation
    f(a, a+5, b);         // ❌ second call returns wrong answer when
                          //     the first 4-arg call ran with different data
}
```

The 3-arg overload alone gives the right answer; calling the 4-arg
overload *first* with a non-permutation input corrupts the
3-arg call result. Looks like template-instantiation cache state
bleeding across overloads sharing the same name. Worked around
by dropping the 3-arg overload of `std::is_permutation` from the
behavioral test surface — only the 4-arg form is exercised.

## CB-65 — `static_cast<__underlying_type(T)>(e)` in template body fails

(See CB-60; renumbered nothing — kept here for grouping.)

Blocks `std::to_underlying`.

## CB-66 — Ctor-init from `&ref` doesn't bind member pointer

**Status: ✅ landed.** The reported symptom — "container ends up
null after ctor" — turned out to be one step downstream of an
**unparsed constructor**. The ctor head `H(Box& x) : container(&x)
{}` mis-parsed as:

```
(NameRef H)
(ParenExpr (BinaryOp & (NameRef Box) (NameRef x)))   ← not a ParamList!
(TokenPunct :)
...
```

`pointer-type` / `reference-type` rules refuse to fold `Box * p` /
`Box & x` at the *only* position of a single-arg ParenGroup
without a trailing comma (the bare-NameRef-type case is ambiguous
with `(a * b)` / `(a & b)` arithmetic). For non-ctor function
declarators the existing `func-param-rescue` rule handled this —
it rewrote `[Type, Name, ParenExpr(BinaryOp(&|*, X, Y))]` into a
proper `ParenGroup(ParamList(ParamDecl(Reference/PointerType(X),
Y)))`. But the ctor shape has **no return-type slot**, so the
rescue's `i >= 2` requirement never matched, and the constructor
was never recognised. `cls->methods` then only held the implicit
destructor; `pick_constructor` for `H it(p)` found no viable ctor;
var-decl lowering fell through and the local stored bare init
bits instead of a constructed object.

Fix in
[`src/parser/rules/func_param_rescue.cpp`](../../src/parser/rules/func_param_rescue.cpp):
accept the 2-slot ctor shape `[Name, ParenExpr(BinaryOp(&|*|&&,
Type, NameRef))]` when the parent is `ClassBody`. Same rewrite as
the regular case — synthesise `ParenGroup(ParamList(ParamDecl(
Reference/PointerType(Type), NameRef)))`. The `&&` form catches
rvalue-ref single params (`H(int&& v)`) folded as logical-and by
the same parser ambiguity.

Tests pinned:
[`tests/unit/tree_interp/ctor_single_ref_pointer_param.in`](../../tests/unit/tree_interp/ctor_single_ref_pointer_param.in)
— `C& x` (template), `Box* p`, `Box& x`, `int&& x` ctor shapes
all bind through the member-init list.

**Repro (now passes):**

```cpp
struct Box { int v; };
template<class C>
struct W { C* container; constexpr explicit W(C& x) : container(&x) {} };
int main() {
    Box b;
    W<Box> a(b);
    return a.container == &b ? 0 : 1;
}
```

**Related-but-separate caveat:** `tests/std/iterator/back_inserter.in`
and `tests/std/functional/ref_cref.in` still fail at downstream
gaps. The ctor-head parse is no longer the blocker. Three follow-on
issues surfaced and were partially addressed during the CB-66
follow-up sweep:

- **Unary `operator*` dispatch on class-template instances**: the
  resolver pinned the PRIMARY template's `operator*` Decl on the
  `*it` UnaryOp node, then `lower_unary_op`'s `fn_ast_to_ir_`
  lookup missed (the IR holds the instance method's clone under a
  different ast_node), and lowering fell through to a primitive
  `UnaryOp Deref` on a struct payload — null-deref at runtime.
  **Fix landed** in [`src/ir/lower.cpp`](../../src/ir/lower.cpp):
  mirrors the existing CB-40 recovery for binary operators —
  when the resolved decl is a class-member fn but its ast_node
  isn't in `fn_ast_to_ir_`, walk the receiver's IR class via
  `find_method` to pick up the instance method. Pinned by
  [`tests/unit/tree_interp/unary_op_class_template_member.in`](../../tests/unit/tree_interp/unary_op_class_template_member.in).
- **Parser parse of `const typename T::name& param`**: the
  typename-prefix rule only fired when the previous slot was a
  separator (`,` / `(` / `[` / `;` / `=`) or at position 0, so a
  parameter shape like `(const typename Container::value_type& v)`
  left `typename` as a raw TokenKw child and the surrounding
  ParenGroup never folded into a ParamList. Function-template
  instances then materialised with a malformed `operator=`
  declaration that IR couldn't lower. **Fix landed** in
  [`src/parser/rules/typename_prefix.cpp`](../../src/parser/rules/typename_prefix.cpp):
  the prev-token allow-list now includes `const` and `volatile`.
- **Outstanding gap — operator overload resolution on class-template
  instance member functions**: `*it = v` (where `it` is a
  `back_insert_iterator<vector<int>>` instance) still leaves the
  outer `=` BinaryOp unresolved. The resolver's `try_member_operator`
  walks the PRIMARY's class scope (whose `operator=` param type is
  the dependent `typename Container::value_type` — pick_best can't
  rank against a concrete int arg) instead of the INSTANCE's
  substituted method. Two prerequisite fixes are needed for this to
  resolve cleanly: (a) `infer_type` on UnaryOp / BinaryOp / etc.
  whose resolved decl is a class-template member function must
  substitute the class template's params (`Container → vector<int>`)
  AND the injected class name (`back_insert_iterator → instance
  TemplateId`) into the cached return type, so the outer operator's
  argument-type probe lands on a concrete TemplateId; (b)
  `try_member_operator`'s class lookup, when the probe is a
  concrete TemplateId, must redirect to the on-demand instance's
  Declaration (registered by `materialize_one` in the primary's
  owning scope under the canonical TemplateId spelling). Both are
  intricate — partial drafts hit a canonical-spelling mismatch
  between the user-spelled type (`std::vector<int, allocator<int>>`,
  with vector's `Allocator = allocator<T>` default filled in by
  `build_mapping`) and the instance's registered name
  (`std::vector<int>`, without the default), so the registry
  lookup misses. Resolving requires aligning the two spelling
  paths. Left for a future session — `back_inserter.in` and
  `ref_cref.in` remain skipped behind CB-66 until then.

## CB-67 — `reverse_iterator(iter)` ctor doesn't bind `current`

```cpp
std::array<int, 4> a = {1,2,3,4};
auto rb = a.rbegin();              // reverse_iterator(end())
auto re = a.rend();                // reverse_iterator(begin())
if (rb == re) ...;                 // ❌ true; bases compare equal
```

`explicit reverse_iterator(Iterator x) : current(x) {}` ctor isn't
binding `current`, so two reverse_iterators built from different
iterators compare equal.

Blocks: reverse iteration over containers (`array::rbegin`/`rend`),
likely `vector::rbegin`/`rend` (currently also stubbed).

## CB-68 — `make_unique<T>(args...)` pack expansion fails

**Status: ✅ landed (single-arg `new T(value)`); pack expansion deferred.**
[`src/parser/rules/new_delete.cpp`](../../src/parser/rules/new_delete.cpp),
[`src/ir/lower.cpp`](../../src/ir/lower.cpp),
[`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp)

```cpp
template<class T>
T* make(T value) { return new T(value); }
int* p = make<int>(42);   // *p == 42
```

Pre-fix, `new T(value)` inside a template body folded `T(value)`
as a CallExpr before the new-expr rule could claim the window —
`new` was left as a stray keyword between `return` and the
CallExpr, the return-stmt rule never fired, and the block dumped
a "unsupported statement kind" placeholder. Even direct `new
int(42)` had the init args dropped by `lower_new_expr` (the
old comment read "V1: ctor args / init lists are ignored"), so
the heap cell came back default-zero-initialised regardless.

Three converging fixes:

- [`src/parser/rules/new_delete.cpp`] `new-expr` recognises a
  `CallExpr(NameRef, ArgList)` (or `ExprStmt(CallExpr…)`) at the
  Type-and-init position when the head is a bare NameRef. The
  CallExpr's head becomes the NewExpr's Type slot and its
  ArgList becomes the init slot — covers both the
  `new T(value)` (Block parent) and `(new T(value))` (ParenGroup
  parent) shapes that the existing rules couldn't match.

- [`src/ir/lower.cpp`] `lower_new_expr` lowers the init
  expression (peeling ParenExpr / ArgList) and stashes it as the
  first child of the New IR node with `int_value == 2` (a
  scalar-with-init marker). Existing markers 0 (default-init)
  and 1 (array form) are preserved.

- [`src/backends/tree_interp/tree_interp.cpp`] `eval_new`
  recognises the new marker and uses children[0] as the init
  rvalue rather than the count expression, assigning into the
  freshly-allocated cell.

Test pinned:
[`tests/unit/tree_interp/new_dependent_type_init.in`](../../tests/unit/tree_interp/new_dependent_type_init.in)
— `new T(value)` in template body, `new int(42)` direct, and
`holder<int>(new int(99))` shapes.

**Pack-expansion fully resolved.** With CB-85's
`expand_pack` fix to handle sibling packs in parallel,
`new T(static_cast<Args&&>(args)...)` now substitutes both `Args`
and `args` together. Three further fixes followed to make
`std::make_unique` produce a properly-constructed object:

- `src/ir/lower_call.cpp` — class-typed `new T(args)` now picks
  the matching ctor and stashes both the callee and the lowered,
  ref-bound args as children with `int_value == 3` (class-with-
  ctor marker). Pre-fix the args were dropped on the floor and
  the heap slot came back default-zero-initialised.
- `src/backends/tree_interp/tree_interp.cpp` — `eval_new` reads
  the `int_value == 3` marker, default-inits the heap slot, then
  runs the ctor with `this = &slot`.
- Companion deref for scalar-with-init: when the init is a
  Reference-typed rvalue (the `static_cast<Args&&>(arg)` /
  bind_ref AddrOf shape that perfect-forwarding passes through),
  peel one level of Reference before storing into the heap cell;
  otherwise the cell receives a `Value*` payload instead of the
  scalar.
- `lower_call_expr` callable-class-field branch: `del_(ptr_)`
  inside `~unique_ptr` where `del_` is a class-typed field now
  lowers as `this->del_(ptr_)` via FieldAccess + `operator()`
  member-call dispatch, instead of failing as "call target
  unresolved".

Test pinned:
[`tests/unit/tree_interp/new_class_with_ctor_args.in`](../../tests/unit/tree_interp/new_class_with_ctor_args.in)
— `new T(pack)` with class + scalar T, plus the
functor-field invocation that `~unique_ptr` relies on.
`tests/std/memory/unique_ptr_basic.in` now passes.

## CB-69 — Duplicate template declaration shadows the defined overload

**Status: ✅ landed.**
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)

```cpp
template<class T, class U = T>
constexpr T f(T& obj, U&& new_value) {
    /* body */
    return obj;
}

// Second declaration (no body, e.g. an out-of-class redeclaration).
template<class T, class U = T>
constexpr T f(T& obj, U&& new_value) noexcept;

int main() { int x = 5; return f(x, 10); }   // now returns 5
```

Pre-fix: scope_builder registered the two TemplateDecls as separate
Declarations. Ordinary lookup surfaced both; the ast_node dedupe in
`filter_functions` couldn't merge them because the AST nodes
differ. `pick_best`'s partial-ordering tier then saw two equally-
specialised candidates (same signature) and bailed on ambiguity —
the call resolved to nullptr and lowering halted with "call target
unresolved".

Fix: `filter_functions` runs `drop_forward_redeclarations` after
the ast_node dedupe — for each candidate without a body, scan the
surviving set for a sibling sharing the same param-type shape AND
carrying a body, and drop the bodyless one. The bodied
declaration is the only viable entity to dispatch through, so the
picker now sees a single template candidate. Same-signature is
compared via `function_param_lists_equal` (pairwise `types_equal`
on the ParamDecl type shapes).

Test pinned:
[`tests/unit/tree_interp/template_redecl_forward.in`](../../tests/unit/tree_interp/template_redecl_forward.in)
— `template<class T, class U = T> constexpr T exch(T&, U&&) { ... }`
followed by a `noexcept` redeclaration of the same signature; `exch(x, 10)`
now resolves to the body.

Unblocks: `std::exchange` (the canonical `<utility>` form keeps
both the defined template and a noexcept-redeclaration).

## CB-70 — Operator overload resolution fails when operand is typed via a `using` alias

**Status: ✅ landed.**
[`src/semantics/adl.cpp`](../../src/semantics/adl.cpp),
[`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)

```cpp
namespace ns {
template<class T>
struct S { T x; constexpr S(T v) : x(v) {} };

using IntS = S<int>;

template<class T>
constexpr bool operator==(const S<T>& a, const S<T>& b) { return a.x == b.x; }
}

int main() {
    ns::IntS a(5);
    ns::IntS b(7);
    if (a == b) return 1;            // now returns 0
    return 0;
}
```

Two converging gaps in operator-overload resolution against a using-
alias-typed operand:

1. **ADL associated-namespace collection** ([`adl.cpp`](../../src/semantics/adl.cpp))
   — `collect_from_type` resolved the alias's Declaration and added
   its OWN enclosing namespace, but didn't recurse into the alias's
   target. So a `using IntS = ns::S<int>;` declared OUTSIDE `ns`
   left `ns` out of the associated namespaces, and ADL couldn't
   reach `ns`'s free `operator==<T>` template. Fix: when the
   resolved Declaration's `ast_node` is a `UsingAliasDecl`, also
   walk `children[1]` (the alias target) through the same
   collection routine, picking up the target's namespace, template
   arg classes, bases, and hidden friends. Template-aliases get a
   TemplateDecl-wrapped `ast_node` and are skipped here — they're
   expanded elsewhere by `scan_for_requests`.

2. **Template-arg deduction structural matching** ([`deduce.cpp`](../../src/semantics/deduce.cpp))
   — `deduce_pattern`'s TemplateId-vs-TemplateId branch required the
   arg side to be a literal TemplateId, but `infer_type` returns the
   QualifiedName naming the alias, not the alias's target. Fix: add
   a `unwrap_alias` helper that peels non-template using-aliases on
   a NameRef / QualifiedName, and apply it on the arg side **only**
   when the pattern needs structural matching (TemplateId,
   PointerType, ReferenceType, QualifiedType, ArrayType,
   FunctionType). The peel is intentionally NOT applied for the
   bare-T pattern branch: keeping `T = int64_t` (the alias name the
   user wrote) over `T = long long` (the peeled target) preserves
   spelling parity between the substituted parameter type and the
   alias-typed argument's outer peel, so the downstream
   `types_equal` / `conversion_rank` comparisons see the same
   alias-NameRef on both sides instead of one peeled and one not.

Test pinned:
[`tests/unit/tree_interp/binop_via_using_alias.in`](../../tests/unit/tree_interp/binop_via_using_alias.in)
— exercises both forms: alias declared inside the same namespace as
the class, and alias declared outside (forcing ADL to recurse into
the target). `tests/std/chrono/duration_compare.in` is unskipped as
a consequence.

**Related-but-separate gap:** `friend` operator declared INSIDE a
class template body (the hidden-friend pattern) still doesn't get
picked up reliably for `a == b` calls; see
[`tests/unit/tree_interp/binop_via_using_alias.in`](../../tests/unit/tree_interp/binop_via_using_alias.in)'s
test cases for a probe. That's a separate `hidden_friends` wiring
issue, not the alias-peel CB-70 covers.

## CB-71 — Member compound-op / unary-op on `chrono::duration` corrupts struct slot

**Status: ✅ landed.**
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp),
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)

```cpp
#include <chrono>
int main() {
    std::chrono::seconds s(10);
    ++s;
    return (int)s.count();    // returns 11
}
```

Two converging fixes — the symptom was a primitive `UnaryOp PreInc`
running on a struct payload because the unary `++` never reached
the instance's `operator++` method.

- **`resolve_operator` drops class-scope candidates from the
  free-operator search** ([`overload.cpp`](../../src/semantics/overload.cpp)).
  After `try_member_operator` returned null (the LHS's
  using-alias declarator path didn't unwrap to a class type with
  an `introduced_scope`), the free-operator path's ordinary
  lookup happily surfaced the SAME-NAMED method from the
  enclosing class scope. `pick_best` then accepted that method
  for `++int_field` — leading to a recursive call with the
  field's `int*` shoved into a `Class*` `this` slot and the
  body's next field access failing on a non-struct value.
  Filter out `owning_scope->kind == ScopeKind::Class`
  candidates: those are class methods and should only fire via
  `try_member_operator`, never as free operators.
- **`resolve_operator` drops the free-operator search when no
  operand is class-typed** ([`overload.cpp`](../../src/semantics/overload.cpp)).
  Mirrors [over.match.oper]/3.4 — built-in candidates only
  compete with user-defined free operators when at least one
  operand is of class / enumeration type. Without this,
  `int + int` inside an `operator+(B,B)` body recursively
  rebinds to the same `operator+` and the body never terminates.
- **`lower_unary_op` falls back to `find_method` when
  `resolve_operator` couldn't pin a target** ([`lower.cpp`](../../src/ir/lower.cpp)).
  When `resolved_decl` is null on a unary op whose punct is one
  of `++ -- * + - ~ !`, infer the operand's IR class via
  `lower_type` and look up the matching member operator by name
  via `find_method`. Mirrors the existing CB-40 recovery for
  resolved-but-templated-primary member operators.

Test pinned:
[`tests/unit/tree_interp/preinc_class_instance.in`](../../tests/unit/tree_interp/preinc_class_instance.in)
— direct member-op dispatch plus class-template-instance path.

## CB-72 — Templated forwarding-ref ctor `__builtin_addressof(static_cast<T&>(u))` yields null

**Status: ✅ landed (with caveat on `const T` instances).**
Five converging fixes across the deduction / instantiation /
dependency-marking / scope / IR layers.

```cpp
template<class T>
struct refwrap {
    T* ptr_;
    template<class U> refwrap(U&& u) : ptr_(__builtin_addressof(static_cast<T&>(u))) {}
};

int main() {
    int x = 42;
    refwrap<int> r(x);
    return r.ptr_ == nullptr ? 1 : 0;   // now returns 0
}
```

CB-66 fixed the **non-templated** `H(Box& x) : container(&x)` ctor
shape — that one was a parser bug. This is a different ctor shape:

- ctor is a **member template** (`template<class U>`)
- param type is a **forwarding ref** (`U&&`), not a plain `T&`
- init expression chains **`__builtin_addressof(static_cast<T&>(u))`**

Five-part fix:

1. [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp):
   `deduce_template_args` extended to recognise CtorDef / CtorDecl
   wrapped declarations (ParamList lives at children[1] rather
   than children[2]).

2. [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp):
   `synth_template_id` and `materialize_one` extended to handle
   CtorDef / CtorDecl name slots (children[0] rather than [1]).
   Ctors are registered under the class's bare name in the parent
   scope, so a by-`ast_node` lookup pins the instance Declaration
   after registration.

3. [`src/semantics/scope_builder.cpp`](../../src/semantics/scope_builder.cpp):
   `register_template_decl`'s switch now matches CtorDef /
   CtorDecl so the TemplateParams scope gets spliced as the
   ctor's function-scope parent. Without this, the inner
   `U`-param uses never get `is_dependent` set and the
   substituted ctor body ends up with a `Reference(?)` param
   type.

4. [`src/ir/lower.cpp`](../../src/ir/lower.cpp): new
   `try_instantiate_ctor_template` helper walks the class body
   for TemplateDecl-wrapped CtorDef, runs deduction +
   `instantiate_on_demand`, and routes the result through
   `collect_one_constructor` so the instance lands in
   `fn_ast_to_ir_`. Called as a fallback in both
   `build_class_ctor_call_block` (VarDecl path) and the CallExpr-
   as-temporary ctor path (the inner `return refwrap<T>(t)` shape
   for `std::ref` / `std::cref` helpers — gated to single-arg
   calls to avoid mis-routing span's `(It, size_type)` /
   `(It, End)` overloads). Also peels a `DeclModifierList`
   wrapper around the ctor so `constexpr refwrap(U&& u)` is
   discoverable.

5. [`src/ir/lower.cpp`](../../src/ir/lower.cpp):
   `lower_unary_op` for `AddrOf` detects a Reference-typed
   operand (the result of `bind_ref` wrapping
   `static_cast<T&>(u)`) and re-types the existing AddrOf as
   `Pointer<pointee>` instead of double-wrapping. Without this
   `__builtin_addressof(static_cast<T&>(u))` produced a
   `Pointer<Pointer<int>>` payload that miscompiles to null.

Tests pinned:
- [`tests/unit/tree_interp/template_ctor_forwarding_ref.in`](../../tests/unit/tree_interp/template_ctor_forwarding_ref.in)
  — direct construction (`refwrap<int> r(x)`) and construction
  through a function template (`mkref<int>(x)`).

**Caveat: `refwrap<const T>` instances still leave the ctor
unbound.** `lower_type` on `TemplateId(refwrap,
[QualifiedType(const, T)])` returns null, so the CallExpr ctor
path bypasses the fallback entirely — the class instance exists
in the IR but no ctor method is materialised. Blocks the
`std::cref` overload that produces `reference_wrapper<const T>`.
[`tests/std/functional/ref_cref.skip`](../../tests/std/functional/ref_cref.skip)
stays present until the `const`-in-class-template-arg
`lower_type` gap closes.

## CB-73 — `operator=` overload with template-dependent param type doesn't resolve

**Status: ✅ landed.** [`src/ir/lower.cpp`](../../src/ir/lower.cpp)

```cpp
struct holder { int value = 0; void push_back(int v) { value = v; } };
template<class C>
struct sink {
    C* container;
    using vt = decltype(C{}.value);
    constexpr explicit sink(C& x) : container(&x) {}
    constexpr sink& operator=(const vt& v) {
        container->push_back(v);
        return *this;
    }
};

int main() {
    holder h;
    sink<holder> s(h);
    int ten = 10;
    s = ten;                  // now dispatches through instance operator=
    return h.value == 10 ? 0 : 1;
}
```

Root cause: `resolve_operator`'s `try_member_operator` looked up
`operator=` on the PRIMARY template's class scope, where the
parameter type is the dependent `const typename C::value_type&`.
`pick_best` couldn't rank that against a concrete `int` arg and
returned no match — the resolver left the BinaryOp without a
`resolved_decl` and lowering fell through to a primitive `Assign`.

Fix: `lower_binary_op` now falls back to `find_method` on the
LHS's IR class for the assignment / compound-assignment family
(`= += -= *= /= %= &= |= ^= <<= >>=`) when `resolve_operator`
didn't pin a target. The IR class is the INSTANCE — its
`operator=` has SUBSTITUTED parameter types (`const int&` for
`sink<holder>::operator=`), and `find_method`'s name-based
match doesn't need to redo the impossible dependent-vs-concrete
ranking the resolver couldn't finish.

Test pinned:
[`tests/unit/tree_interp/op_assign_dependent_param.in`](../../tests/unit/tree_interp/op_assign_dependent_param.in)
— `s = ten` against a class-template instance whose `operator=`
parameter type uses `decltype(C{}.value)` (a member alias).

## CB-74 — Parser-fold of two TemplateId defaults in template-param-list

**Status: ✅ landed (parser fix; `typename`-in-arg follow-on
deferred).**
[`src/parser/rules/template_decl.cpp`](../../src/parser/rules/template_decl.cpp)

The reported symptom was that `std::priority_queue<int> pq;
pq.empty()` faulted "member-call on non-class type" — but the
root cause wasn't an empty-body ctor gap; the priority_queue
template declaration itself wasn't folding into a
TemplateParamList, so no instance of `priority_queue<int>` was
materialised and `pq`'s IR Type came back unset (`(Local p ?)`).

Specifically, `template<class T, class C = vec<T>, class M =
less<T>>` failed to fold whenever TWO type-template defaults
each contained a `<...>`. `binary-op` had already claimed the
first `class C = vec<T>` window as a `BinaryOp(=, NameRef C,
TemplateId vec<T>)` before `template-param-list` ran — the
rule's TypeParam-arm saw a `BinaryOp` where it expected a
`NameRef`, bailed, and the whole template head dumped as loose
tokens.

Fix: recognise the pre-folded `BinaryOp(=, NameRef, TypeShape)`
shape at the slot after `class`/`typename`. Commit phase peels
the BinaryOp's (Name, Default) children straight into the
TemplateTypeParam. With the fold restored the surrounding
ClassDecl registers normally, scope-builder and the
instantiator pick up the user's defaults, and the priority_queue
instance materialises.

Test pinned:
[`tests/unit/tree_interp/template_param_list_two_default_template_ids.in`](../../tests/unit/tree_interp/template_param_list_two_default_template_ids.in).

**`typename`-in-template-arg follow-on deferred.**
`std::priority_queue` itself still gates on
`less<typename Container::value_type>` parsing: the `typename`
keyword inside a TemplateId arg-list needs `typename-prefix`
stripping, but that rule fires *after* `template-id-typed`
forms the TemplateArgList — chicken-and-egg. An exploratory
extension to consume `typename` tokens inside
`template-id-typed`'s arg walk regressed `vector::operator=`'s
`allocator_traits<Allocator>::propagate_on_container_copy_assignment::value`
chain lookup, so the fix is reverted. `tests/std/queue/priority_queue.skip`
remains gated on this follow-on.

## CB-75 — Nested struct returned from template-class method loses struct-ness

**Status: ✅ landed.** Two converging fixes:

1. [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp):
   `injected.primary_class_scope` now walks past the TemplateParams
   wrapper to land on the actual class body scope before being
   handed to `substitute()`. Without this, the
   `inside_primary_class` check in `substitute.cpp`'s CB-75 drop
   never matched (the primary's `nested` Declaration's
   `owning_scope` is the class body, not the TemplateParams
   wrapper), so the resolved-decl pin on the substituted return
   type stayed pointed at the primary's nested class instead of
   getting dropped for mark_dependent_names to re-resolve at the
   instance's scope.

2. [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp):
   `infer_type` for `CallExpr` whose callee is a `MemberAccess`
   (i.e. `o.make(args)`) now delegates to `infer_type` on the
   `MemberAccess` itself, which knows how to walk the receiver
   class's scope. The MemberAccess case extended to also recognise
   `FuncDef` / `FuncDecl` Declarations and return the function's
   declared return type. Without this, `auto n = o.make(...)`
   went unresolved through `resolve_auto`'s `infer_type` call (no
   MemberAccess-callee branch existed for CallExpr), leaving the
   var's auto type unbound and field access on `n` failing
   downstream as "member-access on non-class type".

Test pinned:
[`tests/unit/tree_interp/nested_struct_returned_from_template_method.in`](../../tests/unit/tree_interp/nested_struct_returned_from_template_method.in)
exercises the exact CB-75 repro shape.

**Unblocked:** `std::forward_list` partial use — the iterator's
nested struct identity is now preserved through `fl.begin()` /
`fl.end()`. The remaining `forward_list/basic.in` failure is a
separate iterator-arithmetic gap (see the test's `.skip` file).

```cpp
template<class T>
struct outer {
    struct nested {
        T* ptr;
        nested() : ptr(nullptr) {}
        nested(T* p) : ptr(p) {}
    };
    nested make(T* p) { return nested(p); }
};

int main() {
    int x = 42;
    outer<int> o;
    auto n = o.make(&x);
    return n.ptr == nullptr ? 1 : 0;   // ✅ now returns 0
}
```

## CB-76 — `*it = v` deref-then-assign doesn't dispatch op= chain

**Status: ✅ landed.**
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)

```cpp
template<class C>
struct sink {
    C* container;
    using vt = typename C::value_type;
    constexpr explicit sink(C& x) : container(&x) {}
    constexpr sink& operator=(const vt& v) { container->push_back(v); return *this; }
    constexpr sink& operator*() { return *this; }
};

int main() {
    holder h;
    sink<holder> s(h);
    int ten = 10;
    *s = ten;            // op= now fires; h.value == 10
    return h.hits == 1 && h.value == 10 ? 0 : 1;
}
```

Pre-fix the picker's pin on the BinaryOp `=` was empty (CB-73's
template-dependent-param signature couldn't rank against a
concrete int), so `lower_binary_op`'s CB-73 fallback tried to
recover the receiver class via `infer_type(LHS)`. For the
deref-chain shape the LHS is `(UnaryOp * -> operator*@N:M ...)`
and `infer_type` returns the PRIMARY template's return-type
spelling — the injected class name as a bare `NameRef`.
`lower_type` couldn't resolve that NameRef (the primary has no
concrete IR Class), `recv_cls` stayed null, and the lowerer fell
through to a primitive struct `Assign` that silently overwrote
the wrapper's payload without invoking `operator=`.

Fix: when `infer_type` returns `Reference(NameRef / QualifiedName
/ TemplateId)` with no resolvable `recv_cls`, fall back to
lowering the LHS expression and peeling its IR type's
`Reference`/`Pointer` wrapper to recover the class identity. The
lowered LHS honours the substitution chain (`operator*` is
already attached to the instance's IR `Class`, so its return
type's `pointee` carries the right class) that AST inference
missed. The fallback is gated on the template-chain shape so
plain LHSes (`d.x = v` on a diamond-ambiguous member) don't
double-lower and emit duplicate diagnostics.

Tests pinned:
- [`tests/unit/tree_interp/output_iterator_deref_assign.in`](../../tests/unit/tree_interp/output_iterator_deref_assign.in)
  — exercises the template `sink<C>::operator*` returning `*this`
  then `= v` binding to the wrapper's `operator=`, including the
  secondary call `*s = twenty` that the original
  `std::back_inserter` use pattern depends on.
- [`tests/unit/tree_interp/output_iterator_template_body.in`](../../tests/unit/tree_interp/output_iterator_template_body.in)
  — same `*it = v` shape but with the Assign inside a substituted
  function template body (the `std::copy` use shape). Surfaced
  as a follow-on because the resolved-decl branch of
  `lower_binary_op` ALSO needed the speculative-LHS fallback —
  the resolver pinned `operator=` on the primary template (whose
  `ast_node` isn't in `fn_ast_to_ir_`) and the `else if (Class)`
  recovery probe re-fell through `infer_type` / `lower_type` and
  again hit the bare primary `NameRef`.

Unblocks: `std::back_inserter` / `std::front_inserter` /
`std::insert_iterator` end-to-end use through `*it = v`,
including `std::copy(src, src+n, std::back_inserter(v))` which
exercises the inserter's `operator=` from inside the substituted
copy-template body.
`tests/std/iterator/back_inserter.in` (skip file removed) now
passes end-to-end.

## CB-77 — Built-in `<=>` for primitive operands

**Status: ✅ landed.**
[`src/ir/lower.cpp`](../../src/ir/lower.cpp)

C++ spec models `a <=> b` on primitives as returning
`std::strong_ordering` / `partial_ordering`. cpplet doesn't model
those ordering classes inside the IR; instead `lower_binary_op`
detects `PunctuatorId::Spaceship` on arithmetic / pointer operands
and emits a Ternary chain that yields an int `-1` / `0` / `1`:

```
(a < b) ? -1 : ((a > b) ? 1 : 0)
```

Downstream consumers that compare the result against `0`
(`r < 0`, `r == 0`, `r > 0`) read the right sign, which matches
the contract of `strong_ordering` / `partial_ordering`
comparisons in idiomatic use. Class-typed `<=>` operands continue
to take the overloaded-operator path.

Implementation reads each operand twice (e.g. once for the
`<` test, once for the `>` test) via a recursive `mk_clone`
helper that deep-copies the IR sub-tree — avoids re-running
side effects.

Test pinned:
[`tests/unit/tree_interp/spaceship_int_builtin.in`](../../tests/unit/tree_interp/spaceship_int_builtin.in).

## CB-78 — `__builtin_bit_cast(To, from)`

**Status: ✅ landed.** Three converging fixes:

1. [`src/semantics/intrinsics.cpp`](../../src/semantics/intrinsics.cpp):
   `try_fold_intrinsic_call` recognises `__builtin_bit_cast` and
   folds it to a `NamedCast` AST node with `int_value == 1` as a
   bit-cast marker, carrying the destination type and source
   expression as the two children.

2. [`src/ir/lower.cpp`](../../src/ir/lower.cpp): `lower_named_cast`
   propagates the bit-cast marker by emitting an `IrKind::Convert`
   with the marker preserved.

3. [`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp):
   the Convert evaluator detects the marker and performs a
   `std::memcpy`-style bit-preserving copy for the IEEE-754 ↔
   integer pairs (`float` ↔ `int` at 32 bits, `double` ↔
   `int64` at 64 bits); other shapes fall through to value-
   preserving Convert.

Test pinned:
[`tests/unit/tree_interp/builtin_bit_cast.in`](../../tests/unit/tree_interp/builtin_bit_cast.in).

## CB-79 — `ratio<N, D>::num` / `::den` don't normalise via gcd

**Status: ✅ landed (compiler-side parser fix + std/ratio update).**

Per `[ratio.ratio]/4`, `std::ratio<N, D>::num` and `::den` are
reduced to lowest terms (sign carried on num). Pre-fix cpplet's
`std/ratio` stored them verbatim because the canonical
gcd-normalising init wouldn't parse: the class-body var-decl
shape `static constexpr T v = call(N, D) + lit;` failed at the
parser layer.

Two converging fixes:

1. [`src/parser/rules/func_call.cpp`](../../src/parser/rules/func_call.cpp):
   `func-call` is gated to `is_sequence_kind(p.kind)` parents to
   avoid mis-folding ctor declarations as calls inside ClassBody.
   Added an exception: when the parent is ClassBody AND walking
   back through prior siblings finds a `=` punct before any
   statement-boundary token (`;` / `{` / `}` / `,`), we're in a
   var-decl init position where calls are unambiguous. Let
   `func-call` fire to fold `f(args)` into a CallExpr.

2. [`src/parser/rules/binary_op.cpp`](../../src/parser/rules/binary_op.cpp):
   extended the existing `Type {…} / (…)` defer to also recognise
   ParenExpr (when `paren-expr` already lifted `(arg)` into
   ParenExpr before the call could fold). Without the extension,
   `binary-op` claimed `Type` as the rhs of a `Name + Type`
   BinaryOp, leaving the trailing ParenExpr stranded.

With the parser unblocked, `std/ratio` now defines a free
`std::__ratio_gcd(intmax_t, intmax_t)` constexpr helper and
computes `num` / `den` using sign + abs + gcd, matching the
standard.

Tests pinned:
- [`tests/unit/tree_interp/class_body_init_with_call_and_binop.in`](../../tests/unit/tree_interp/class_body_init_with_call_and_binop.in)
  exercises `static constexpr T v = call(N, D) + lit;` in a class
  template; `R::v` reads the correct value at the consumer.
- `tests/std/ratio/comparison.in` (skip file removed) now passes:
  `ratio<1,2> == ratio<2,4>` returns true.

## CB-80 — Explicit-template-arg function call `Cls::tmpl<X>(arg)` parsed as comparison chain

**Status: ✅ landed (parser fix).** Same family as CB-44.

`std::chrono::duration_cast<std::chrono::milliseconds>(one_sec)`
was parsed as
`(std::chrono::duration_cast < std::chrono::milliseconds) > (one_sec)`
because:
- The CB-44 defer for `<` only fires when a `,` is seen between
  `<` and `>` at depth 0 (multi-arg template). For single-arg
  template calls (`<X>`) there's no `,` to signal "this is a
  template-arg list".
- `template-id-typed`'s unambig-trailing check didn't recognise
  ParenExpr after `>` as a strong template-call signal.

Two converging fixes:

1. [`src/parser/rules/binary_op.cpp`](../../src/parser/rules/binary_op.cpp):
   defer `>` followed by ParenExpr / ParenGroup when walking back
   through siblings finds a matching `<` whose preceding slot is a
   NameRef / QualifiedName / TemplateId. Also added a forward-
   walk for `<` to defer when the chain closes cleanly at `>`
   followed by a ParenExpr.

2. [`src/parser/rules/template_id_typed.cpp`](../../src/parser/rules/template_id_typed.cpp):
   accept ParenExpr / ParenGroup after `>` as an unambig-trailing
   context, but only when the LHS is a QualifiedName (qualified
   names are a strong signal of a real named entity, not an
   arbitrary variable that could participate in `a < b > (c)`
   comparison). The bare-NameRef case stays on the
   `template-id-ambig` path.

Test pinned:
[`tests/unit/tree_interp/qualified_template_func_call.in`](../../tests/unit/tree_interp/qualified_template_func_call.in)
— `ns::identity<int>(x)` resolves to the template function.

**Partial unblock:** `std::chrono::duration_cast<T>(d)` now parses
and reaches function instantiation. The deeper half — evaluating
`ratio<N, D>::num` inside a substituted body — still gates on
adding a richer constexpr fold for class member traits whose
inits include `std::__ratio_gcd(...)` and ternaries. Tracked as
the deeper half of CB-48.

## CB-81 — Field compare inside `operator==` returns wrong result

**Status: ✅ landed.**
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)

```cpp
template<class T>
struct outer {
    struct node { T value; node* next; };
    node* head_;
    struct iter {
        node* n;
        iter() : n(nullptr) {}
        iter(node* p) : n(p) {}
        bool operator==(const iter& o) const { return n == o.n; }
    };
    outer() : head_(nullptr) {}
    void push(const T& v) {
        node* p = new node;
        p->value = v; p->next = head_;
        head_ = p;
    }
    iter begin() { return iter(head_); }
    iter end()   { return iter(nullptr); }
};

int main() {
    outer<int> l; l.push(5);
    auto b = l.begin();      // b.n == head node (non-null)
    auto e = l.end();        // e.n == nullptr
    return (b == e) ? 1 : 0;  // now returns 0
}
```

Root cause: the picker in `try_member_operator` couldn't
canonicalise the receiver's instance-class spelling when the
LHS was a `QualifiedName` whose head is a `TemplateId`
(`outer<int>::iter`). Ordinary path lookup of `operator==`
landed on the primary's member set whose param signature uses
the dependent injected class name; `pick_best` couldn't rank
it against the concrete RHS receiver and bailed without
pinning a target. The downstream IR fell through to a synth
`Assign`/comparison shape that snapshotted the wrong `n`
slot, surfacing as "`n == o.n` returns true even when the
two pointers visibly differ".

Two converging fixes in
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp):

1. `try_member_operator` now canonicalises a
   `QualifiedName(TemplateId head, ::, name)` receiver into
   the head's canonical-instance form before path lookup, so
   ordinary member lookup hits the instance's substituted
   `operator==` directly. Restricted to QualifiedName-with-
   TemplateId-head — plain `TemplateId` receivers stay on the
   primary-name path to preserve `vector<int>` /
   `bitset<N>`-style member-set overload tie-breaks.

2. `conversion_rank`'s "different spellings, same type"
   fallback was tightened: the injected-class-name NameRef
   fallback only fires when the *other* side resolved via the
   TemplateId-aware `resolve_qname_member` path. Without this
   gate the reflection-side `info` (in `std::meta`) resolved
   via the NameRef fallback too, ranking `info` ≈ another
   instance class and routing comparison through the wrong
   overload (`reflect_object(g)` is a prvalue, surfacing
   downstream as "expression is not an lvalue" in the IR
   when AddrOf was applied to an IntConst).

Test pinned:
[`tests/unit/tree_interp/nested_iter_pointer_field_equality.in`](../../tests/unit/tree_interp/nested_iter_pointer_field_equality.in)
— class-template-wrapped nested iterator's pointer-field
`operator==` correctly distinguishes null vs non-null in
both directions.

`tests/std/forward_list/basic.skip` stays present: with CB-81
fixed the forward_list test still trips on a separate
template-default-arg lower bug (`class A = alloc<T>` default
breaks `iterator(head_)` ctor binding at the `begin()`
return site — the iter's `n` pointer ends up null even
though `head_` is non-null).

## CB-82 — `auto` deduction of nested struct loses struct-ness when outer template has template-typed second param

**Status: ✅ landed.** Regression test:
[`tests/unit/tree_interp/auto_nested_class_template_two_args.in`](../../tests/unit/tree_interp/auto_nested_class_template_two_args.in).

**Symptom.**

```cpp
outer<int, myalloc<int>> l;  // second template arg is itself a TemplateId
l.push(5);
auto b = l.begin();
return b.n == nullptr ? 1 : 0;   // would hit "member-access on non-class type"
```

Single-arg `outer<int>` worked; the second template arg being a
`TemplateId` was the trigger.

**Root cause.** The MemberAccess canonical-name builder in
`deduce.cpp`'s `infer_type` flattened the receiver `TemplateId` into a
single string (`outer<int, myalloc<int>>`) so the receiver class
instance could be looked up. The arg loop handled `NameRef`,
`IntegerLit`, `BuiltinType`, but bailed on a nested `TemplateId` arg —
`infer_type` returned null on the first
`resolve_auto_types_with_instances` pass. On the second pass (after
`resolve_overloads` pinned the method) the `expr.resolved_decl` branch
ran instead, deep-copying the PRIMARY template's `begin` return type.
Its nested `NameRef iter` still pointed at the primary's nested iter
Decl, which has no entry in `class_ast_to_ir_` — `lower_type`
returned null and `b` ended up untyped.

**Fix.** [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp) —
made the canonical-name builder a recursive `spell` so nested
`TemplateId` args spell to their own canonical form. The first
`resolve_auto_types_with_instances` pass now lands on the INSTANCE's
begin (whose return-type `NameRef iter` was re-pinned to the
instantiated nested iter Decl by post-substitute
`mark_dependent_names`), and `auto` deduction lands on the correct
nested-class type.

## CB-83 — Template instantiation: key computation cost on repeated references

**Status: ✅ landed (perf only — modest residual benefit).**
Initial focused benchmark (pre-parser-merge) showed
`chrono/duration_basic.in × 10` drop 4.41s → 2.95s (−33%
wall-clock). After the subsequent parser composer-pass merge
landed (commits `c131d7e` etc.), the same benchmark runs in
~1.3s with or without this optimisation — the parser work
removed the bulk of the per-call overhead that this fast path
was eliminating. Profiling confirms the fast path still fires on
~100% of `materialize_one` calls (1076 fast / 0 slow on the
chrono test) with an 88% cache-hit rate, so the optimisation
keeps doing its job — it just doesn't dominate runtime any more.
Correctness contract on `is_same_v<ratio<2,4>::type, ratio<1,2>>`
is preserved.

**Severity (pre-fix): CRITICAL — global perf blocker.** Hit any
`#include <ratio>` or `#include <chrono>` (which pulls ratio in).
The cost compounded across every duration / time_point /
chrono-typedef use.

### What was actually happening (vs. initial diagnosis)

The initial CB-83 prediction was "no memoization at all → exponential
instantiation cascade". Profiling showed the diagnosis was off: the
registry-by-canonical-name cache in `materialize_one` *did* hit (e.g.
`ratio<60, 1>` was requested 60+ times during `duration_basic.in`, all
but 1 of those were cache hits). The real cost was **building the
cache key**:

```cpp
NodePtr synth = synth_template_id(template_decl, mapping, st, pack_mapping);
std::string canonical;
spell(*synth, canonical);
```

`synth_template_id` deep-copies every mapped arg's Node tree into a
fresh synthesised TemplateId — paid on **every** call, including
cache hits. For repeated `ratio<60, 1>` requests that's 60×
`deep_copy(IntegerLit 60) + deep_copy(IntegerLit 1)` plus the
surrounding TemplateId / TemplateArgList Node allocations — pure
waste on hits.

### Fix

[`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp):
new `spell_canonical(template_decl, mapping, pack_mapping, ..., out)`
writes the canonical name directly into a string by walking
`template_decl`'s TemplateParamList and calling the existing `spell`
on each mapped value in-place — no `deep_copy`, no synthesised Node
tree. `materialize_one` tries this fast path first; falls back to
`synth_template_id` only on cache miss (where the synth tree is
genuinely needed downstream as a self-reference for `substitute` and
as `inst->synth_args_tree`).

### Effect

Pre-parser-merge benchmark (where this optimisation was the
dominant bottleneck):

| Benchmark | Before | After | Δ |
|-----------|--------|-------|---|
| `chrono/duration_basic.in` × 10 (serial loop) | 4.41s | 2.95s | **−33%** |
| `tests/run-std.sh` user CPU | 202.4s | 197.3s | −2.5% |

Post-parser-merge (current): the same benchmark hovers around
1.3s for both configurations — within measurement noise. The
parser composer pass reduced overall instantiation pressure such
that the per-call Node-allocation savings no longer move the
needle. The fast path is still taken on essentially every call
(1076 fast / 0 slow on chrono), so the optimisation is a no-cost
clean-up — it just no longer carries the wall-clock importance
the original CB-83 prediction expected.

### The original "self-recursive" concern

`using type = ratio<num, den>` was hypothesised to cause infinite
recursion via "the same in-progress instantiation references itself."
That doesn't actually happen — the canonical name lookup at the start
of `materialize_one` HITS the previously-completed instance even when
the inner alias is encountered during body substitution of a SIBLING
ratio that happens to reduce to the same form. The "in-progress
placeholder" trick a textbook implementation would need is not
required given the current iteration ordering.

### Variant still pending: deep-deduplication for shared args

Same-args repeats still pay the per-call `spell` cost (cheap but
non-zero). A future variant could memoize at the
`(TemplateDecl*, raw-arg-node-pointers-tuple)` level — return the
existing Declaration without even running `spell`. Estimated
additional win <5% based on the user-CPU residual. Filed for later.

### Repro

The standard libc++/libstdc++ `<ratio>` shape — required by [ratio.ratio]/4:

```cpp
template<intmax_t N, intmax_t D = 1>
class ratio {
public:
    static constexpr intmax_t num = ... / __ratio_gcd(N, D);
    static constexpr intmax_t den = ...;
    using type = ratio<num, den>;        // ← self-recursive alias
};

constexpr intmax_t __ratio_gcd(intmax_t a, intmax_t b) {
    return b == 0 ? a : __ratio_gcd(b, a % b);   // recursive constexpr
}
```

When the picker instantiates `ratio<2, 4>`:

1. Compute `num` initialiser → recursive `__ratio_gcd(2, 4)` evaluation.
2. Compute `den` initialiser → another recursive `__ratio_gcd(2, 4)`.
3. See `using type = ratio<num, den>` → request to instantiate `ratio<1, 2>`.
4. Instantiating `ratio<1, 2>`:
   - num init → recursive `__ratio_gcd(1, 2)`.
   - den init → recursive `__ratio_gcd(1, 2)`.
   - `using type = ratio<1, 2>` ← **same template-args as the in-progress
     instantiation, references itself.**

Production C++ compilers handle this via **template-instantiation
memoization**: keyed by `(template-name, template-args-tuple)`. When
step 4's inner `ratio<1, 2>` is requested while `ratio<1, 2>` is already
being instantiated, the picker hands back the existing in-progress
token — no fresh work.

Without that memoization, every reference to `ratio<X, Y>` redoes:
- two `__ratio_gcd(N, D)` calls (each a recursive chain in itself)
- a fresh `ratio<num, den>` instantiation which itself does the same

Multiplicatively across every chrono::seconds, milliseconds, nano, …
typedef. The chrono header alone declares ~20 ratio-backed durations
and ~5 clocks built on them. A single `#include <chrono>` triggers
hundreds of redundant ratio instantiations.

### Why the standard library writes it this way

The spec [ratio.ratio]/4 requires `typedef ratio<num, den> type;`. The
`type` alias must be the **canonical reduced form**, so that
`ratio_add<A, B>::type` is the reduced form (not a fresh alias chain).
Replacing with `using type = ratio;` violates `is_same_v<ratio<2,4>::type,
ratio<1,2>>` which the standard requires to be `true`.

### Fix path

The clean fix is **memoization in template instantiation**: cache
`(template-decl, args-tuple) → instantiated-token`. On a hit, reuse;
on a miss, materialize and cache. This is the standard model in clang's
`InstantiateClassTemplateSpecialization` and gcc's `tsubst`.

Memoization is **not just for ratio** — it's a general pattern. Any
self-referential template typedef hits this. Other examples in std:
- `std::iterator_traits` recursively defines through `Iter::iterator_category`.
- `std::common_type` does fold-like instantiation through itself.
- `std::reference_wrapper<reference_wrapper<T>>` collapses.
- `std::tuple<Args...>::type` patterns.

### Cpplet-side workaround status

Tested removing `using type = ratio<num, den>` in favour of `using type
= ratio;` — pragmatic and snaps the recursion, but breaks `is_same_v`
identity contract. Decided NOT to apply (correctness-over-shortcut, per
project policy).

### Impact on std test wall-clock

Currently any test pulling in `<chrono>` pays the ratio-instantiation
tax in compile time. Whole `tests/std/chrono/*` suite spends most of its
parser-time in this recursion. Hard to quantify without an interp
profile (a profiling probe in `try_match` would give actual numbers).
But the empirical user-observation is "wall-clock тормоза" — consistent
with the multiplicative blow-up.

### Tests blocked by perf, not correctness

Symptomatic correctness gates: CB-48, CB-79 partially overlap because
the chrono `duration_cast` body trips on `Period::num * ToPeriod::den`
during the same path. Memoization fix here is upstream of those — once
landed, several CB-48-family edge cases will resolve naturally.

## CB-84 — `friend operator==` inside class template doesn't dispatch on instance args

**Status: ✅ landed.** Regression test:
[`tests/unit/tree_interp/friend_operator_in_class_template.in`](../../tests/unit/tree_interp/friend_operator_in_class_template.in).

**Symptom.** A class template that follows the canonical libc++ /
libstdc++ "hidden-friend equality" pattern produces wrong-answer
results at the call site. The same comparison logic written as a
non-friend named method, or as a free templated `operator==` defined
outside the class, returns the correct result.

### Repro

```cpp
#include <cstddef>

template<class T, std::size_t N>
class C {
public:
    constexpr C() : size_(0) {}
    constexpr void push(const T& v) { storage_[size_++] = v; }

    friend constexpr bool operator==(const C& a, const C& b) {
        if (a.size_ != b.size_) return false;
        for (std::size_t i = 0; i < a.size_; ++i)
            if (!(a.storage_[i] == b.storage_[i])) return false;
        return true;
    }

private:
    T storage_[N];
    std::size_t size_;
};

int main() {
    C<int, 8> a; a.push(1); a.push(2); a.push(3);
    C<int, 8> b; b.push(1); b.push(2); b.push(3);
    C<int, 8> c; c.push(1); c.push(2); c.push(4);

    if (!(a == b)) return 1;        // ✅ ok
    if (a == c) return 2;           // ❌ returns true — should be false
    return 0;
}
```

Observed: the `a == c` call returns `true`. The body's element loop
either doesn't run, or reads stale / shared payload from `storage_`.

### What works (canonical fallbacks)

**(1) Same body in a public non-friend named method:**

```cpp
constexpr bool __equals(const C& other) const { /* same loop */ }
```

Returns the correct result when called as `a.__equals(c)`.

**(2) Same body in a free templated `operator==` defined outside the class:**

```cpp
template<class T, std::size_t N>
constexpr bool operator==(const C<T, N>& a, const C<T, N>& b) {
    /* needs a public helper or `friend` access — but the loop dispatches correctly */
}
```

Both forms dispatch and read the right per-instance payload.

### Root cause

The resolver pinned `BinaryOp.resolved_decl` to the PRIMARY template's
friend Decl. The IR collected the friend as a FREE function from each
instance's substituted body (so `fn_ast_to_ir_` indexes it by the
INSTANCE's ast_node), and
`Lowerer::resolve_binary_op_target`'s
`fn_ast_to_ir_.find(n.resolved_decl->ast_node)` consequently missed —
the only fallback was for `owning_scope->kind == Class` (member
operators on a class-template instance). For free-scoped friends the
lowerer fell through to builtin-Eq emission, comparing the class
operands as raw struct values; with no actual call into the user-
written body, equality became layout-equality (false for every shape
in this code path), which presented as "operator== returns wrong /
stale result."

### Fix

[`src/ir/bind_callsites.cpp`](../../src/ir/bind_callsites.cpp) —
when the primary `fn_ast_to_ir_` lookup misses for a
`BinaryOp.resolved_decl`, search `module_->functions` for a FREE
function whose name matches and whose first parameter's class type
matches the LHS receiver's IR class. Picks up the instantiated friend
(which was collected against the INSTANCE's substituted ast_node).

### Impact

Blocks the canonical hidden-friend equality pattern for class
templates — the form the libc++ / libstdc++ standard-library
implementations universally use for `operator==` (and `operator<=>`)
on containers, iterators, optional, expected, pair, tuple, etc.
Without it, std headers either ship a less-idiomatic free templated
form (with `friend` access to private state) or skip equality.

### Std-side status

`std/inplace_vector` keeps the canonical hidden-friend form per
project policy (no workarounds for compiler limitations).
`tests/std/inplace_vector/equality_swap.skip` is parked until this CB
lands.

## CB-85 — Pack expansion of `static_cast<Args&&>(args)...` through functional-cast / ctor call

**Status: ✅ landed.** Regression test:
[`tests/unit/tree_interp/parallel_pack_expansion.in`](../../tests/unit/tree_interp/parallel_pack_expansion.in).

**Symptom.** A variadic template body that materialises `T` via the
canonical perfect-forwarding form fails with "ambiguous or unresolved
name" inside the substituted body. The same body with the `static_cast`
wrapper stripped (`T(args...)`) lowers and runs correctly.

### Repro

```cpp
template<class T, class... Args>
T make(Args&&... args) {
    return T(static_cast<Args&&>(args)...);   // ❌ ambiguous or unresolved name
    // return T(args...);                      // ✅ ok
}

struct P { int x, y; P(int a, int b) : x(a), y(b) {} };

int main() {
    P p = make<P>(3, 4);
    return (p.x != 3 || p.y != 4) ? 1 : 0;
}
```

Same shape fails when the cast-wrapper expansion sits inside a
functional-cast (`T(static_cast<Args&&>(args)...)`), inside a braced
init (`T{static_cast<Args&&>(args)...}`), or inside a placement-new
init expression (already filed separately for `new` as CB-68).
Single-arg + zero-arg packs both fail; the zero-arg case happens to
parse to an empty argument list and compiles when the rest of the
body still typechecks.

### Root cause

`expand_pack` in [`src/semantics/substitute.cpp`](../../src/semantics/substitute.cpp)
drove iteration off a SINGLE pack name (the first one found by
`find_pack_name_in_pattern`). For `static_cast<Args&&>(args)...` it
picked `Args`, set `mapping[Args] = int` per iteration, and cloned
the pattern N times — but the FUNCTION-parameter pack `args` got no
per-iteration binding, so every clone kept the bare un-substituted
`(NameRef args)`. The "other pack name continues to apply via
pack_mapping" optimistically assumed pack_mapping would expand the
second pack as a whole, but per [temp.variadic]/8 sibling packs must
expand IN PARALLEL with equal lengths — and the substituted result
needs the i-th element of EACH pack on iteration i.

### Fix

Collect every distinct pack name referenced in the pattern via a new
`collect_pack_names_in_pattern` helper, enforce equal lengths across
them, and on iteration i bind ALL pack names to their i-th element
in `per_iter`. `static_cast<Args&&>(args)...` now substitutes both
`Args` and `args` together — the cloned body produces
`static_cast<int&&>(args_0), static_cast<int&&>(args_1)` as expected.

### Std-side surface

Canonical [container.requirements] perfect-forwarding shapes that
this gates:

- `inplace_vector::emplace_back(Args&&... args)` body
  `new (...) T(std::forward<Args>(args)...)` — equivalent to the
  failing repro since `std::forward<Args>(args)` ↪ `static_cast<Args&&>(args)`.
- `inplace_vector::emplace(const_iterator, Args&&... args)` body.
- `vector::emplace_back` / `emplace` (currently shipped with the
  un-wrapped `args...` form as a pragmatic-but-not-canonical shape).
- `optional::emplace`, `variant::emplace`, `any::emplace`, etc. — any
  std body that requires perfect forwarding of a pack into `T`'s ctor
  through a functional-cast.

### Workaround in std

None compliant. The non-wrapped `args...` shape works for trivial /
copy-friendly types but isn't perfect-forwarding-correct (an lvalue
ref param is passed as lvalue, which copies instead of moving on
rvalues — observable for movable types like `unique_ptr`). Per the
project's no-workarounds policy, inplace_vector's emplace-family
keeps the canonical `static_cast<Args&&>(args)...` form and the
emplace-with-multi-arg test is parked until this lands.

## CB-86 — `auto` from header-shipped container's `begin()` loses pointer typedef

**Symptom.**

```cpp
#include <inplace_vector>

int main() {
    std::inplace_vector<int, 8> v;
    v[0] = 42;
    auto b = v.begin();
    if (b[0] != 42) return 1;       // ❌ subscript: base has no type
    return 0;
}
```

Same shape with `<array>`, `<vector>` containers fails identically.
`v.begin()` returns the typedef `iterator = T*`; `auto b = ...; b[0]`
should subscript a plain `int*`. The lowerer reports "subscript: base
has no type" on the auto-declared `b`.

### What works

- Explicit `int* b = v.begin();` — subscript fires fine.
- `auto b = v.begin(); auto bb = b; bb[0]` — also fails.
- Routing through an intermediate `int* p = b; p[0]` works (post-typed).
- The same mock structure inlined in the test file (`template<class T,
  size_t N> struct C { using iterator = T*; T data[N]; iterator begin()
  { return data; } };` + `auto b = c.begin(); b[0]`) works.
- The mock through a header-shipped `<initializer_list>` /
  `<iterator>` / `<stdexcept>` include also works.

**Status: ✅ landed.** Regression test:
[`tests/unit/tree_interp/auto_namespaced_template_member_call.in`](../../tests/unit/tree_interp/auto_namespaced_template_member_call.in).

### Root cause

Two cooperating gaps in `deduce.cpp`'s MemberAccess `infer_type` path:

1. **Unqualified lookup of namespaced instances.** The canonical-name
   builder produced `vector<int, allocator<int>>` (canonical, no
   namespace prefix) and ran an UNQUALIFIED lookup from `main`'s block
   scope. Class-template instances are parked in the primary's owning
   namespace (`std::` here), so the bare-name lookup walked through
   root and never reached `std`. `infer_type` returned null on the
   first `resolve_auto_types_with_instances` pass.
2. **Overload-set ambiguity in the no-call-arg MemberAccess case.**
   Even when the lookup did land on the right class scope, picking the
   FIRST FuncDef/FuncDecl in the `find_direct("begin")` hit was
   incorrect for classes with multiple `begin` overloads
   (`begin()` + `begin() const`, or `span::first<C>()` template +
   `span::first(N)` non-template) — the picker happily returned the
   wrong overload's dependent return type, which `lower_type` couldn't
   resolve, producing the "subscript: base has no type" downstream.

### Fix

[`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp):

- On unqualified-lookup miss for a namespaced TemplateId head, retry
  with a qualified path `[ns..., name<args>]` so `lookup` walks into
  the namespace where the instantiator parked the spec.
- In the no-call-arg overload-set picker: drop function-template
  Decls (their primary signature has a dependent return type),
  dispatch on receiver const-ness (`is_const_method` on the Decl
  compared against a re-walk of `recv` for an outer `QualifiedType`
  const wrapper) to pick between `begin()` / `begin() const`, and
  bail when multiple concrete overloads still survive so a later
  `resolve_overloads` pass can pin the call site via the
  resolved-decl path.

### Related

CB-82 covers the struct-typed nested-iterator variant via the
recursive canonical-name spell; CB-86 is the pointer-typed-iterator
+ namespaced-primary path. Both land together because the same
`infer_type` MemberAccess builder hosts the two fixes.

## CB-87 — Namespace-scope `constexpr` enum-class variable doesn't fold on qualified access

**Status: ✅ landed.**
[`src/ir/lower_expr.cpp`](../../src/ir/lower_expr.cpp)

```cpp
namespace ns {
    enum class E : int { A, B, C };
    constexpr E e_a = E::A;
}

int main() {
    int x = (int)ns::e_a;   // now folds to 0
    return x;
}
```

Root cause: `lower_qualified_name`'s constexpr-variable fold
recurses into `fold_constexpr_init` on the variable's init
expression (`E::A`). `fold_constexpr_init` delegates to
`eval_int_constexpr`, whose `QualifiedName` case only handled
`DeclKind::Variable` leaves — for `E::A` the leaf's resolved decl
is `DeclKind::Enumerator`, so eval returned `std::nullopt`. The
fold then bailed and the outer lowerer fell through to the
"unsupported decl kind" placeholder.

Fix: `eval_int_constexpr`'s `QualifiedName` case now also
recognises `DeclKind::Enumerator`, returning the declared
`enumerator_value` directly. This unblocks the canonical
`<atomic>` aliases (`inline constexpr memory_order
memory_order_relaxed = memory_order::relaxed;`) and any
similar enum-class-typed namespace-scope constants.

Test pinned:
[`tests/unit/tree_interp/namespace_constexpr_enum_class_qualified.in`](../../tests/unit/tree_interp/namespace_constexpr_enum_class_qualified.in)
— `(int)ns::e_a` / `(int)ns::e_b` / `(int)ns::e_c` against an
in-namespace `enum class E { A, B, C }` chain.

### Std-side surface

`std/atomic` declares the canonical [atomic.types.operations] aliases:

```cpp
inline constexpr memory_order memory_order_relaxed = memory_order::relaxed;
inline constexpr memory_order memory_order_consume = memory_order::consume;
// ... etc
```

Per [atomic.order]/1 these are the **only** way to spell the orderings
in pre-C++20 code; C++20 also adds the enum-class scope but doesn't
deprecate the named aliases. Without this CB, the named-alias form
fails on the qualified-access lowering even though both spellings are
present in the std header. Tests use the `std::memory_order::relaxed`
spelling as a workaround.

### Workaround in std-side tests

Spell the constant through its enum-class scope:

```cpp
std::memory_order mo = std::memory_order::relaxed;   // ✅ works
std::memory_order mo = std::memory_order_relaxed;     // ❌ CB-87
```

The aliases stay declared in the header for source compatibility;
this CB just gates `(int)`-style folds through the namespace-scope
constexpr binding.

## CB-88 — `const T&` + `T&&` ctor pair on primitive T loses struct identity

**Symptom.** A class template with sibling `const T&` and `T&&`
ctors, when instantiated with a primitive T (`int`, `long`, etc.)
and called with the value-carrying ctor, produces an instance whose
subsequent member access faults with "FieldAccess parent is not a
struct value". Removing either ctor makes it work. Substituting a
class T (struct, etc.) for the template parameter also makes it work.

### Repro

```cpp
template<class T>
struct H {
    T s;
    bool b;
    H() : b(false), s() {}
    H(const T& v) : b(true), s(v) {}
    H(T&& v) : b(true), s(static_cast<T&&>(v)) {}
    bool ok() const { return b; }
};

int main() {
    H<int> h(42);           // either ctor is picked
    return h.ok() ? 0 : 1;  // ❌ FieldAccess parent is not a struct value
}
```

The fault is in the subsequent `h.ok()` member access — the `this`
slot read for `ok()` doesn't see `h` as a struct value. With the
single-ctor variant (only `const T&` or only `T&&`) the same shape
works. With `H<P>` for any struct `P` the dual-ctor shape works too.

### What works (canonical fallbacks)

- `H<int> h; h.ok();` — default ctor + member call works (returns `false`).
- `H<P> h(p); h.ok();` for struct P — dual-ctor shape works.
- Removing the `T&&` ctor — `H<int> h(42); h.ok();` works (picks `const T&`).
- Removing the `const T&` ctor — `H<int> h(42); h.ok();` works (picks `T&&`).

### Likely cause

When both `const T&` and `T&&` ctors are present and T is a primitive,
the picker may be choosing the `T&&` overload for the rvalue arg but
the substituted-body's `static_cast<T&&>(v)` field-init path emits an
IR that copies the int payload into the struct slot in a way that
strips struct-ness from the subsequent `this`. This is in the same
family as CB-19 / CB-22 / CB-25 (struct-identity loss on primitive-
field classes through ctor / return paths) but specific to the
dual-ctor + rvalue-arg + primitive-T combination.

### Std-side surface

Blocks `std::optional<T>` for primitive T:

```cpp
std::optional<int> opt(42);   // ❌ subsequent .has_value() faults
std::optional<P> opt(p);      // ✅ works (P is a struct)
```

Per [optional.optional.ctor], optional has both `optional(const T&)`
and `optional(T&&)` overloads with no SFINAE that would drop one. The
canonical form must keep both — they exist in libc++ / libstdc++.

### Workaround in std-side tests

Use either default-ctor + assignment, or a struct-wrapped value, until
the dual-ctor primitive-T picker is fixed. Current `<optional>` tests
exercise only the default-ctor / nullopt-ctor paths.

## CB-89 — `numeric_limits<T>::max()` returns `INT_MAX` for non-int T

**Status: ✅ landed (T1.1).** Regression test:
[`tests/unit/tree_interp/numeric_limits_long_max.in`](../../tests/unit/tree_interp/numeric_limits_long_max.in).

**Severity: CRITICAL.** Cascaded through every standards-conformant
bounds-aware code path.

### Repro

```cpp
#include <iostream>
#include <limits>
int main() {
    std::cout << "int::max="           << std::numeric_limits<int>::max()           << "\n";
    std::cout << "long::max="          << std::numeric_limits<long>::max()          << "\n";
    std::cout << "long long::max="     << std::numeric_limits<long long>::max()     << "\n";
    std::cout << "unsigned::max="      << std::numeric_limits<unsigned>::max()      << "\n";
    std::cout << "unsigned long::max=" << std::numeric_limits<unsigned long>::max() << "\n";
    std::cout << "size_t::max="        << std::numeric_limits<std::size_t>::max()   << "\n";
    return 0;
}
```

Observed:

```
int::max=2147483647            // ✅ correct
long::max=2147483647           // ❌ should be 9223372036854775807
long long::max=2147483647      // ❌ should be 9223372036854775807
unsigned::max=2147483647       // ❌ should be 4294967295
unsigned long::max=2147483647  // ❌ should be 18446744073709551615
size_t::max=18446744073709551615  // ✅ correct (via using-alias chain)
```

### What works

- `numeric_limits<int>::max()` picks the `int` spec and returns
  `INT_MAX` correctly.
- `numeric_limits<size_t>::max()` — `size_t = decltype(sizeof(0))` =
  `unsigned long`, and the spec picker peels this alias and lands on
  the `unsigned long` spec. CB-39's "spec picker rejects type alias
  requests" was the fix that made this path work.
- `numeric_limits<long>::is_signed` returns `1` correctly.
- `numeric_limits<unsigned long>::is_signed` returns `0` correctly.

So the spec picker DOES match the right specialisation (per the
`is_signed` value), but `max()` / `min()` / `lowest()` / `digits`
return the int specialisation's values rather than the matched spec's
values.

### Root cause

The original hypothesis (cached return-literal across specs) was
wrong. Each spec's `max()` IR body correctly materialised its
spec-specific literal — `numeric_limits<long int>::max` returned
`IntConst 9223372036854775807`, etc. The bug was at the CALL-SITE
LOOKUP: the picker pinned the WRONG spec's `max` Function*.

Three independent canonical-name spellers were used to build
lookup keys for `Cls<T>::member`:

- `instantiate.cpp::spell` — used to NAME class-template instances
  in the registry. Emits modifiers correctly: `long` →
  `"long int"`, `unsigned long` → `"unsigned long int"`.
- `resolver.cpp::spell_canonical` — used by the
  QualifiedName-with-TemplateId resolver to look up the
  instance Decl. Also emits modifiers correctly.
- `overload.cpp::spell_tid_canonical` — used by `callee_path` to
  build the `[std, numeric_limits<X>, max]` lookup path that
  `resolve_callee` consumes. **Dropped `type_modifiers`** —
  `long` (= `BuiltinType(Int, +Long)`) spelled as `"int"`.

The picker's path therefore looked up `[std, numeric_limits<int>,
max]` for `numeric_limits<long>::max`, landed on the int spec's
`max` Function*, and pinned the call there. The
QualifiedName-resolver's path (which DID find the right spec)
fired second, found `node.resolved_decl` already set, and didn't
re-pin.

### Fix

[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp) —
brought `spell_tid_canonical` in line with the other two
spellers: `BuiltinType` emit walks `unsigned` / `signed` /
`short` / `long` / `long long` modifiers around the primary
keyword, plus added `char8_t` / `char16_t` / `char32_t` /
`wchar_t` to the per-keyword table for parity.

### Impact

Unblocks every standards-conformant bounds-aware path that goes
through `numeric_limits<T>::{min,max,lowest,digits}` for non-int
T: saturation arithmetic for `long` / `long long` / `unsigned`,
chrono bounds-checking, `<charconv>` integer-conversion bounds,
generic `max_size()` on containers, etc.

## CB-90 — CPO invocation through `inline constexpr __fn{}` not callable

**Status: ✅ landed (T1.2).** Regression test:
[`tests/unit/tree_interp/cpo_call_through_inline_constexpr.in`](../../tests/unit/tree_interp/cpo_call_through_inline_constexpr.in).

**Severity: CRITICAL.** Unblocked the entire `std::ranges::*`
algorithm surface and any C++20+ CPO-shaped API.

### Repro

```cpp
struct fn {
    template<class T>
    constexpr T operator()(T x) const { return x + 1; }
};
inline constexpr fn func{};

int main() {
    int x = func(5);             // ❌ call target unresolved
    return x == 6 ? 0 : 1;
}
```

The call site `func(5)` fails with "call target unresolved". The
inline-constexpr CPO instance `func` exists (its struct ctor is
invoked at static-init time), but invocation as `func(args)` doesn't
route through the struct's `operator()`.

### Root cause

The resolver pinned the call site's target directly to
`__fn::operator()` (a class method) — so the IR-side
`resolve_call_target_free` found `target` early and skipped the
`!target` callable-object dispatch entirely. The implicit-`this`
branch (which DOES exist further down in `lower_call_expr`) only
fires when `target->owning_class == current_class_` — i.e. for a
method-calling-method-in-same-class shape — and so didn't trigger
for `main`'s `func(5)`. Result: `Call(operator(), args)` was
emitted with NO `this` argument; the interpreter read `args[0]`
as `this` (mistyped pointer) and the rest of the args at off-
by-one slots, returning garbage.

### Fix

[`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp) — after the
implicit-`this` (same-class) branch, when `target` IS the
`operator()` of some class (detected by name suffix: the IR
Function's name carries the mangled
`Cls::operator()` or `Cls::operator()<...>` form, so we match
the `operator()` marker anywhere in the name and require a
`<` or end-of-string immediately after), walk the scope chain
for a variable / global with the callee NameRef's text whose
class matches the target's `owning_class`. Synthesise `&recv` as
the implicit `this` argument before emitting the Call. Works for
both local-variable CPOs (`auto cmp = std::less{}; cmp(a, b);`)
and namespace-scope ones (the standard's
`inline constexpr __fn func{}` shape).

### Std-side surface (unlocked)

Every C++20 CPO callsite. cpplet's stubs that this CB unlocks:

- **`<algorithm>::ranges::*`** — ~80 algorithm CPO wrappers (`find`,
  `find_if`, `sort`, `copy`, `transform`, `min`, `max`, `clamp`,
  `is_permutation`, the entire `<algorithm>` mirrored into `ranges::`).
- **`<iterator>::ranges::*`** — `advance`, `distance`, `next`, `prev`,
  `iter_move`, `iter_swap`.
- **`<ranges>::views::*`** — `all`, `single`, `filter`, `transform`,
  `take`, `drop`, `iota`, `reverse`, `join`, `split`, `lazy_split`,
  `counted`, `common`, `keys`, `values`, `elements`, `enumerate`, ...

### Original priority

Without this CB, every `<ranges>` test that imports the
`std::ranges::*` algorithm is gated. The std headers ship the CPO
class+inline-constexpr-instance pair (the standard shape per
[customization.point.object]) but the call path is dead.

## CB-91 — `destroy_at` on class with overloaded ctors fails lookup

**Symptom.**

```cpp
#include <memory>
struct P { int x; P() : x(0) {} P(int v) : x(v) {} };
int main() {
    P p;
    std::destroy_at(&p);
    return 0;
}
```

Compile-time error: `<unknown>:N:N: error: ambiguous member 'P' in
'P' — non-virtual inheritance yields multiple subobjects`.

### What works

- `P p; p.~P();` — direct pseudo-destructor call works.
- `struct Q { int x; ~Q() {} };` (single-ctor) — `destroy_at(&q)`
  works.
- `P` with only a default ctor — works.
- `P` with only a value ctor — works.

### Likely cause

`destroy_at`'s body is `p->~T()` (with T deduced from `T* p`). When T
has multiple ctors, the name `P` appears multiple times in the class
scope as Declaration-of-ctor entries. The pseudo-destructor lookup
walks the class scope for `~P` (the destructor by name) but trips on
the name-collision check that thinks the ctor's `P` identifier is a
sibling. The "non-virtual inheritance" message is misleading — there's
no actual inheritance.

### Impact

Every container destruction path that walks elements via `destroy()` /
`destroy_n()` on class-T elements with `default + value` ctors faults.
Most std-side classes (Point-like, RAII handles, allocator-aware
wrappers) have at least 2 ctors. This includes `std::vector<P>`
teardown, `std::list<P>`, container reset / clear paths via
`allocator_traits::destroy`.

### Workaround

None compliant. Tests that exercise the destroy path use single-ctor
types or skip the destroy call. The std-side `destroy()` /
`destroy_n()` bodies route through `destroy_at` per [memory.uninit]
and rely on the same lookup path.

## CB-92 — Functional cast of `static_cast<int&&>(arg)` on primitive doesn't fold

**Symptom.**

```cpp
int x = int(static_cast<int&&>(7));   // ❌ x is 0, expected 7
int y = int(7);                       // ✅ y is 7
int z = static_cast<int>(7);          // ✅ z is 7
```

Inside a pack expansion the same shape loses values:

```cpp
template<class T, class... Args>
T make(Args&&... args) {
    return T(static_cast<Args&&>(args)...);   // ❌ wrong for T=int
}
int main() {
    int x = make<int>(42);              // ❌ x is 0, expected 42
}
```

### What works

- Same shape with `T = struct P` (class type) folds correctly. CB-85's
  fix to pack-name expansion covers the class-T path; this CB is the
  primitive-T residual.
- `T(args...)` without the `static_cast` wrapper folds correctly for
  both primitive and class T.

### Impact

Blocks canonical perfect-forwarding bodies for primitive T:

- `std::construct_at<int>(p, 7)` — body `*p = T(static_cast<Args&&>(args)...);`
- `std::vector<int>::emplace_back(7)` — would fail if vector used
  canonical forwarding (vector currently uses unwrapped `args...`).
- `std::inplace_vector<int, N>::emplace_back(7)` — canonical body
  fails on primitive T even though it works on class T after CB-85.

### Workaround

Use the unwrapped `args...` shape — fine when the arg is already an
lvalue / when no rvalue-binding is required. cpplet's `construct_at`
uses this shape with a comment noting the canonical-form gap.

## CB-93 — `static_cast<UnsignedT>(-1)` doesn't wrap to all-ones

✅ **Resolved.**

**Original symptom.**

```cpp
#include <cstddef>
int main() {
    std::size_t x = static_cast<std::size_t>(-1);
    return x > 1000000 ? 0 : 1;   // ❌ used to return 1, now returns 0
}
```

`static_cast<size_t>(-1)` is the canonical "all-ones" expression for
unsigned types. `std::size_t` reaches `unsigned long` via the
canonical decltype-alias chain `using size_t = decltype(sizeof(0));`
in `<cstddef>`. The cast-target lowering walked through `UsingAliasDecl`
into the `DecltypeExpr` body and there `lower_type` had no case for
`DecltypeExpr` — it returned null. With the target type unknown,
the CastExpr emitted no `Convert`, and the literal `-1` stayed as
the signed value (≈ a small negative); `x > 1000000` was then false.

### Fix

`lower_type` got a `case NodeKind::DecltypeExpr` that recognises
the `decltype(sizeof(X))` / `decltype(sizeof X)` body shape and
returns `unsigned long` (cpplet's `size_t` canonical form):

```cpp
case NodeKind::DecltypeExpr:
    if (!t.children.empty()
        && t.children[0]
        && (t.children[0]->kind == NodeKind::SizeofExpr
             || t.children[0]->kind == NodeKind::SizeofType)) {
        return a.int_t(64, /*is_signed=*/false);
    }
    return nullptr;
```

This is a narrow recognition — `decltype` bodies that are NOT
`sizeof(…)` still fall through to null (the general decltype-of-
arbitrary-expression case isn't required for the canonical size_t
spelling). With the target type known, the existing CastExpr path
emits the int-to-int `Convert` and the literal flips to all-ones.

### Regression test

[`tests/unit/tree_interp/cb93_decltype_alias_cast.in`](../../tests/unit/tree_interp/cb93_decltype_alias_cast.in)
— `static_cast<std::size_t>(-1) > 1000000` returns 0.

### Knock-on cleanups (not done in this CB; safe to do whenever)

- `std/string_view::max_size()` and `std/string::max_size()`
  currently use a literal `9223372036854775807ULL` workaround. Now
  that the canonical `static_cast<size_type>(-1) / sizeof(CharT)`
  spelling works, those can be restored.

## CB-94 — `friend bool operator== = default` without `<=>` doesn't generate body

**Symptom.**

```cpp
class C {
    unsigned char v_;
public:
    constexpr explicit C(unsigned v) : v_(v) {}
    friend constexpr bool operator==(const C& a, const C& b) noexcept = default;
};

int main() {
    C a{1}, b{1};
    return (a == b) ? 0 : 1;   // ❌ function 'operator==' has no body
}
```

### What works

- Adding a defaulted `friend operator<=>` alongside generates `==`
  via the spaceship: `friend auto operator<=>(const C&, const C&) =
  default;` makes the implicit `==` from the `<=>` work.
- Writing the `==` body explicitly (`return a.v_ == b.v_;`) works.

### Impact

- `std::chrono::weekday` — per [time.cal.wd], has only `==` (no
  ordering). Currently shipped with an explicit body workaround.
- `std::stop_token` — defaults `==` only.
- Any class whose semantics include equality but not ordering.

### Workaround

Write the `==` body explicitly:

```cpp
friend constexpr bool operator==(const C& a, const C& b) noexcept {
    return a.v_ == b.v_;
}
```

`std/chrono` applies this for `weekday`.

## CB-95 — Local class `struct X {};` inside function body fails

**Symptom.**

```cpp
int main() {
    struct X { int v; };
    X x;
    x.v = 42;
    return x.v == 42 ? 0 : 1;
}
```

Reports "tree-interp: placeholder hit in statement: unsupported
statement kind" at the local class definition. Same `struct X` at
file scope works fine.

### Impact

Blocks idiomatic test scaffolding where helper types live inside
`main()` to avoid namespace pollution, and any test that uses a
lambda capture / local trait scoped to one function. Each test that
needs a local struct hoists it to file scope.

## CB-96 — Forwarding-ref `<=>` operands rejected as non-arith

**Symptom.**

```cpp
template<class T, class U>
auto cmp(T&& t, U&& u) { return t <=> u; }   // ❌ spaceship: non-arith operands

int main() {
    auto r = cmp(3, 5);                       // T=int, U=int
    return r < 0 ? 0 : 1;
}
```

The same body with `T` (no forwarding-ref):

```cpp
template<class T>
auto cmp(T t, T u) { return t <=> u; }       // ✅ works
```

works. The forwarding-ref form fails because the substituted body
sees the operand as reference-typed and the spaceship operator's
"arithmetic operand" check rejects the reference type without
auto-dereferencing it.

### Impact

Blocks the canonical libc++/libstdc++ `compare_three_way` body:

```cpp
struct compare_three_way {
    template<class T, class U>
    constexpr auto operator()(T&& t, U&& u) const {
        return static_cast<T&&>(t) <=> static_cast<U&&>(u);
    }
};
```

cpplet currently stubs this with `throw 0;` and a comment. Without
this CB, `compare_three_way{}` can't be invoked, which gates the
canonical default-comparator path of
`lexicographical_compare_three_way` (the implementation in
`std/algorithm` works around by returning `int` via explicit `<` /
`>` checks instead of `<=>`).

### Workaround

Use direct `<` / `>` comparisons in algorithm bodies instead of `<=>`
on forwarded args.

## CB-97 — `using T = iterator_traits<It>::value_type; T()` in template body doesn't fold

**Symptom.**

```cpp
template<class It>
void f(It first) {
    using T = typename std::iterator_traits<It>::value_type;
    *first = T();   // ❌ call target unresolved
}

int main() {
    int arr[3] = {1, 2, 3};
    f(arr);
    return arr[0];
}
```

The same shape with a concrete builtin type (`using T = int; *first
= T();`) works.

### What works

- Calling `iterator_traits<It>::value_type` directly outside a
  template body (with `int*`) works.
- Using a helper function that takes `T*` (instead of using-alias
  inside the template body) and deduces T from the pointee works:

  ```cpp
  template<class T> void __init(T* p) { *p = T(); }
  template<class It> void f(It first) { __init(&*first); }
  ```

### Impact

Affects every generic algorithm that needs to value-construct or
default-construct using the iterator's value type:

- `std::uninitialized_value_construct` / `_n`
- `std::uninitialized_default_construct` / `_n`
- Generic `fill` patterns that need a deduced T

### Workaround

`std/memory` uses a `__value_init(T*)` helper that deduces T from the
pointee, instead of `typename iterator_traits<It>::value_type T; T()`.
Once this CB lands, the canonical body can be restored.

## CB-98 — Namespace-scoped CPO invocation `ns::func(args)` not callable

**Status: ✅ landed (qualified call path; `using`-decl path is residual).**

CB-90 landed the top-level CPO call path
(`inline constexpr fn func{}; func(args);`), but the canonical std-
side spelling places CPOs inside the `std::ranges::` (or `std::views::`
/ `std::execution::` / etc.) namespace, and the qualified
`std::ranges::distance(b, e)` call was previously stuck on "call
target unresolved."

### Repro

```cpp
namespace ns {
    struct fn { constexpr int operator()(int x) const { return x + 1; } };
    inline constexpr fn func{};
}
int main() { return ns::func(5) == 6 ? 0 : 1; }   // ❌ call target unresolved
```

### What works (top-level form from CB-90)

```cpp
struct fn { constexpr int operator()(int x) const { return x + 1; } };
inline constexpr fn func{};
int main() { return func(5) == 6 ? 0 : 1; }       // ✅ works
```

### What fails (namespace-scoped variants)

- Qualified: `ns::func(5)`.
- `using` declaration: `using ns::func; func(5);`.

### Std-side surface

Every C++20 ranges CPO ships under `std::ranges::` namespace:

- `std::ranges::advance`, `distance`, `next`, `prev`, `iter_move`,
  `iter_swap`
- `std::ranges::find`, `find_if`, `count`, `for_each`, `transform`,
  `copy`, `move`, `sort`, `binary_search`, ... — ~80 algorithms
- `std::views::all`, `single`, `filter`, `transform`, `take`, `drop`,
  `iota`, `reverse`, ...

All gated on the qualified call path through `std::ranges::` /
`std::views::`.

### Fix

Two-line extension of CB-90's callable-object dispatch in
[`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp). The branch
previously gated on `callee.kind == NodeKind::NameRef` and walked
the scope chain for a variable named `callee.text`. Added a
sibling branch for `callee.kind == NodeKind::QualifiedName`: lower
the QN to its `VarRef` / `GlobalRef`, accept when the result is a
class-typed lvalue, then re-use the same `find_method(cls,
"operator()", …)` + `&recv → this` synthesis.

Pinned regression test:
[`tests/unit/tree_interp/cb98_namespace_scoped_cpo.in`](../../tests/unit/tree_interp/cb98_namespace_scoped_cpo.in).

### Residual

The using-declaration form `using ns::func; func(5);` still fails.
The using-decl introduces `func` into the surrounding scope as a
different Declaration kind, and the unqualified NameRef-callee
branch's `find_direct(callee.text)` doesn't chase through the
using-decl to the underlying global. Tracked separately (low
priority — std-side surface is `std::ranges::*` qualified spelling).




## CB-99 — `auto` deduction over function-template return loses type

**Severity: HIGH.** Surfaced when CB-48 follow-on landed and the
duration-cast body started working end-to-end with explicit-type
destinations; the canonical `auto in_ms = …` shape exposes a
distinct gap.

### Repro

```cpp
template<class T> T make(int v) { return T(v); }
struct Foo { int x; Foo(int v) : x(v) {} int get() const { return x; } };

int main() {
    auto f = make<Foo>(42);
    return f.get() == 42 ? 0 : 1;   // ❌ "member-call on non-class type"
}
```

The local `f` ends up declared as `?` (unknown type); subsequent
member access on `f` then fails because the receiver isn't typed
as a class. Explicit `Foo f = make<Foo>(42);` works.

### What works

- Explicit-type destinations: `Foo f = make<Foo>(7);`.
- `auto f = Foo(7);` direct-init (no function-template indirection).
- `auto f = static_cast<Foo>(...);` — cast lowering stamps the type.

### Impact

Blocks the canonical std-side use of any generic factory:

- `auto x = std::chrono::duration_cast<…>(d);`
- `auto p = std::make_unique<T>(args…);`
- `auto v = std::make_shared<T>(args…);`
- `auto h = std::make_pair(a, b);`
- `auto r = std::ranges::find(rng, val);`

All work today only when the destination type is spelled out.

### Likely cause

`resolve_auto` (or its function-call return-type analogue) doesn't
propagate the instantiated function-template's return type back to
the var-decl slot. The instance's IR Function carries the correct
`Returns ...` type but the var-decl slot stays `?`.

### Workaround in std-side tests

Use explicit destination types until this lands. Specifically,
`tests/std/chrono/duration_cast.in` keeps its `.skip` against
CB-99 until the canonical `auto in_ms = …` shape works.

## CB-102 — Templated CPO `operator()` via qualified namespace name

**Severity: CRITICAL.** Blocks the entire `std::ranges::*` algorithm
surface. CB-98 fixed the qualified-CPO call for non-templated
`operator()`; this is the templated-body residual.

### Repro

```cpp
namespace ns {
    struct fn {
        template<class T>
        constexpr T operator()(T x) const { return x + 1; }
    };
    inline constexpr fn func{};
}

int main() {
    return ns::func(5) == 6 ? 0 : 1;   // ❌ call target unresolved
}
```

### What works (post-CB-98)

- **Non-templated** `operator()`: `struct fn { int operator()(int) const { ... } };` →
  `ns::func(5)` works.
- **Unqualified** templated CPO at namespace `std`: `func(5)` with the same
  templated `operator()`, called from the same TU, sometimes works depending
  on where `func{}` lives.
- Direct member call on a local instance: `ns::fn{}(5)` does dispatch the
  template (different lookup path).

### Likely cause

CB-98's qualified-name CPO branch in `lower_call_expr` synthesises
the call as `recv.operator()(args)` after looking up the variable
holding the CPO. For non-templated `operator()`, the resolved call
target is a direct `Function` Decl. For **templated** `operator()`,
the resolved target is a `FunctionTemplate` Decl — the synthesis
emits the call with the template-decl as `target` without driving
the per-call template instantiation. The lowerer then can't find a
concrete function body and reports unresolved.

The non-CPO mirror (`struct fn { template<class T> T operator()(T) const; };
fn f; f(5);`) works because the direct-method-call path goes through
`find_method` which handles function-template member resolution.

### Std-side surface

Every C++20 ranges-CPO has a template `operator()`. Currently stubbed
behind this CB:

- **`<algorithm>::ranges::*`** — `find`, `find_if`, `find_last`,
  `find_end`, `find_first_of`, `adjacent_find`, `mismatch`, `equal`,
  `search`, `search_n`, `for_each`, `for_each_n`, `copy`, `copy_n`,
  `copy_if`, `copy_backward`, `move`, `move_backward`, `fill`,
  `fill_n`, `generate`, `generate_n`, `transform`, `replace`,
  `replace_if`, `replace_copy`, `replace_copy_if`, `swap_ranges`,
  `iter_swap`, `reverse`, `reverse_copy`, `rotate`, `rotate_copy`,
  `shift_left`, `shift_right`, `sample`, `shuffle`, `unique`,
  `unique_copy`, `partition`, `partition_copy`, `partition_point`,
  `stable_partition`, `sort`, `partial_sort`, `partial_sort_copy`,
  `stable_sort`, `nth_element`, `lower_bound`, `upper_bound`,
  `equal_range`, `binary_search`, `merge`, `inplace_merge`,
  `includes`, `set_union`, `set_intersection`, `set_difference`,
  `set_symmetric_difference`, `push_heap`, `pop_heap`, `make_heap`,
  `sort_heap`, `is_heap`, `is_heap_until`, `min`, `max`, `minmax`,
  `min_element`, `max_element`, `minmax_element`,
  `lexicographical_compare`, `lexicographical_compare_three_way`,
  `clamp`, `next_permutation`, `prev_permutation`, `is_permutation`,
  `count`, `count_if`, `is_sorted`, `is_sorted_until`,
  `is_partitioned`, `starts_with`, `ends_with`, `contains`,
  `contains_subrange`, `fold_left`, `fold_right`, `fold_left_first`,
  `fold_right_last`, `all_of`, `any_of`, `none_of`.
- **`<iterator>::ranges::*`** — `iter_move`, `iter_swap`.
- **`<ranges>::views::*`** — `all`, `single`, `filter`, `transform`,
  `take`, `drop`, `iota`, `reverse`, `join`, `split`, `lazy_split`,
  `counted`, `common`, `keys`, `values`, `elements`, `enumerate`, ...

### Workaround in std-side tests

None compliant — every ranges-CPO is a templated `operator()`. Tests
stay on the free-function `std::find(b, e, v)` etc. forms.

## CB-103 — Tag literal with extra args to ctor or fn fails

**Severity: HIGH.** Blocks the canonical `in_place` / `unexpect` /
`in_place_type<T>` / `in_place_index<I>` ctors of `optional` /
`expected` / `any` / `variant`. CB-100 fixed the single-tag-arg-no-
extras case (`optional<int>(std::nullopt)`); this is the residual
when a tag literal is passed **alongside** value args.

### Repro

```cpp
#include <optional>
int main() {
    std::optional<int> opt(std::in_place, 42);   // ❌ unsupported expression kind
    return opt.has_value() ? 0 : 1;
}
```

Same shape fails for:

```cpp
#include <expected>
int main() {
    std::expected<int, int> e(std::unexpect, -7);   // ❌
}
```

And for a free function taking the tag type:

```cpp
#include <utility>
void f(std::in_place_t) {}
int main() {
    f(std::in_place);   // ❌ call target unresolved
}
```

### What works (post-CB-100)

- Single tag arg, no extras: `optional<int>(std::nullopt)` → works.
- Same ctor signature called with a NAMED local instance of the tag:
  `std::in_place_t tag{}; ...(tag, 42)` — typically fails the same way
  (the local-instance ctor is itself blocked because `in_place_t`'s
  `explicit ctor() = default` has no body, but the function-arg path
  is the canonical std-side spelling and it's that path which CB-103
  tracks).
- The free-function form `f(std::in_place)` also fails — argument-
  matching to the function param can't bind the const-time tag instance.

### Likely cause

`std::in_place`, `std::unexpect`, `std::in_place_type<T>`,
`std::in_place_index<I>` are `inline constexpr Tag value{};`
namespace-scope instances. CB-87 fixed the read of such a binding
(e.g. `(int)std::memory_order_relaxed`). CB-100 fixed the ctor path
when the tag is the **only** arg. The combination "tag binding as the
first arg of a multi-arg ctor or free function" still hits the parser
/ resolver gap — the tag arg is dropped or mis-substituted before the
call's overload-set lookup runs, so the matching ctor / function is
never selected.

**Update (post-CB-104 investigation, May 2026).** The residual is
isolated to the picker, NOT the std side. `<expected>` already
declares `template<class... Args> expected(in_place_t, Args&&...)`
(line 108 of `std/expected`), and it still fails the same way as
`optional` (which doesn't yet declare the variant). A reduced
free-function repro confirms the picker rather than the parser:

```cpp
struct Tag {};
inline constexpr Tag tag{};
template<class... Args>
constexpr int sum(Tag, Args... args) { return (args + ...); }
int main() { return sum(tag, 20, 22); }   // ❌ call target unresolved
```

Drop the leading `Tag` (or drop the pack and pass only `tag`) and
the same callable resolves. The picker's deduction step fails when
the SIGNATURE mixes a non-deduced fixed leading parameter (the tag
type) with a trailing deduced pack. Same shape underlies CB-106
(class-template-member variadic + leading pointer); the two are
likely the same underlying picker bucket.

Adding the `in_place_t, Args&&...` ctor to `<optional>` is
symmetric with `<expected>` and would land for free once the picker
fix arrives — until then, neither std-side nor a test would observe
behaviour change, so we hold off to keep the std minimal.

### Std-side surface

- `std::optional<T>(in_place, args...)` — emplace-construct in-place.
- `std::optional<T>(in_place, initializer_list, args...)` — same with init list.
- `std::expected<T, E>(in_place, args...)` — emplace value.
- `std::expected<T, E>(unexpect, args...)` — emplace error.
- `std::expected<T, E>(in_place, initializer_list, args...)`.
- `std::expected<T, E>(unexpect, initializer_list, args...)`.
- `std::any(in_place_type<T>, args...)` — type-erased emplace.
- `std::variant(in_place_index<I>, args...)`.
- `std::variant(in_place_type<T>, args...)`.

Without this CB, every `(in_place, args)` ctor stays unreachable —
users must construct via the value-ctor (which materialises a temp
T first), losing the no-copy guarantee.

### Workaround in std-side tests

Use the value-ctor:

```cpp
std::optional<P> opt(P(args...));    // ✅ materialises temp, then moves
std::optional<P> opt(in_place, args); // ❌ blocked on CB-103
```

`tests/std/optional/struct_value.in` uses the value-ctor form.

## CB-104 — Unnamed parameter pack in templated `operator()` doesn't resolve

**Severity: HIGH.** Narrow but symmetric with CB-102: even *post*
CB-102 the qualified-CPO call still fails when the templated
`operator()` declares the parameter pack **without** a name. This
is the canonical ranges-CPO stub shape (`(A&&...)` with no `args`
identifier).

### Repro

```cpp
namespace outer {
namespace inner {
struct __find_fn {
    template<class... A> constexpr auto operator()(A&&...) const { throw 0; }
};
inline constexpr __find_fn find{};
}}

int main() {
    outer::inner::find(0);          // ❌ call target unresolved
    return 0;
}
```

Adding a name to the pack — `operator()(A&&... a) const` — makes the
exact same call resolve (the body then throws as expected).

### What works (post-CB-102)

- **Named pack** `operator()(A&&... a)` — resolves and calls.
- Single named pack arg with explicit instantiation also works.
- Non-pack unnamed param `operator()(A&&)` is unaffected (CB-103-class
  shape and has its own rescue path).

### Likely cause

The CPO dispatch path picks the templated `operator()` by name, then
needs to deduce the pack from the call's argument list. The unnamed-
parameter form leaves no `ParamDecl` identifier for the pack-binding
slot, and the deduction machinery treats the pack as "no parameter"
rather than "anonymous parameter," so the substitution against
`A&&...` never runs and the picker reports unresolved. Naming the
pack creates the ParamDecl and the deduction completes.

### Std-side surface

Every `<algorithm>::ranges::*` CPO stub in `std/algorithm` declared
as `template<class... A> constexpr auto operator()(A&&...) const`
hits this. ~80 CPOs. Trivial std-side fix: rename to
`operator()(A&&... args)`. No call-site changes needed.

### Workaround in std-side tests

Use the named-pack form on every CPO stub. The bodies stay `throw 0`
until each is implemented — but the call resolving is the prereq for
test authoring against `std::ranges::*`.

## CB-105 — `requires` clause disambiguation fails for 3-arg member overload

**Severity: HIGH.** CB-38 fixed the 2-arg overload pair (`assign(size_t,
T)` vs `template<In> requires !is_integral_v<In> assign(In, In)`).
The 3-arg shape with a leading positional arg doesn't get the same
treatment.

### Repro

```cpp
template<class T>
struct V {
    using It = T*;
    int insert(It pos, unsigned long n, const T& x) { return 100; }
    template<class In>
    requires (!std::is_integral_v<In>)
    int insert(It pos, In first, In last) { return 200; }
};

int main() {
    V<int> v; int* p = nullptr; int src[2]{};
    return v.insert(p, src, src + 2);  // expected 200, gets 100
}
```

### What works

- 2-arg shape (CB-38) with the same `requires (!is_integral_v<In>)`
  resolves correctly.
- C++20 `requires` clause IS evaluated by the picker
  (`evaluate_constraint`) — just not in this 3-arg overload-set.

### Likely cause

The picker's `rank_template_candidate` runs the constraint check, but
the 3-arg overload-set's pre-ranking pass picks the `(It, size_t, T)`
overload by some structural-arg-count score that wins before the
constraint-eval branch fires for the template candidate. The 2-arg
shape has no such pre-pick because both overloads are at the same
template-tier rank.

### Std-side surface

- `vector::insert(const_iterator, InputIt, InputIt)`.
- Same shape in `deque`, `list`, `string`, `forward_list`, etc.

### Workaround in std-side tests

Use the init_list overload (`insert(pos, initializer_list)`) — std-
side reroutes that to a hand-rolled inline body that avoids the
contested overload set. Iterator-pair insert stays unreachable.

## CB-106 — Variadic template member with pointer first arg not found

**Severity: HIGH.** Variadic templated member of a class template whose
first parameter is a pointer (e.g. `T*` / iterator) reports "method
not found" at the call site. Same shape with non-pointer first param
works.

### Repro

```cpp
template<class T>
struct V {
    template<class... Args>
    int emplace(T* pos, Args&&... args) {
        return pos == nullptr ? 0 : 1;
    }
};

int main() {
    V<int> v; int x;
    return v.emplace(&x, 99);  // ❌ method not found
}
```

Replacing `T* pos` with `int pos` resolves fine.

### Likely cause

The picker's deduction step for variadic templates derives the pack
binding from the trailing args, but the leading `T*` pattern's
candidate-rank against an `int*` call arg lands the candidate in a
"never picked" bucket — the per-arg score against a pointer
parameter rejects the variadic template, and there's no fallback
member to dispatch to.

### Std-side surface

- `vector::emplace(const_iterator, Args&&...)`.
- Same shape in deque / list / etc.
- Any `*_n` / `insert_*` member with an iterator + variadic pack.

### Workaround in std-side tests

None on the std side — leave bodies as `throw 0`. Tests can call
`emplace_back(args)` (no iterator) which works.

## CB-107 — Templated member operator on class template corrupts receiver

**Severity: MEDIUM.** Member operator `template<class X> C& operator+=(
const C<X>&)` on a class template (primary or full specialisation)
lowers but the receiver state is corrupted after the call — subsequent
field access faults.

### Repro

```cpp
template<class T> class C {
public:
    T v;
    C(T x = T()) : v(x) {}
    template<class X> C& operator+=(const C<X>& other) {
        v = v + other.v;
        return *this;
    }
};

int main() {
    C<int> a(3), b(5);
    a += b;
    return a.v == 8 ? 0 : 1;  // ❌ FieldAccess parent is not a struct value at a.v
}
```

### Likely cause

Templated `operator+=` member on a class template instantiates per
call but the picker pins the wrong target (probably the implicit-
generated `operator=` or treats the call as binary-op-on-primitive
because it can't see the user-defined templated member). The receiver's
storage gets clobbered by the mis-dispatch.

### Std-side surface

- `std::complex<T>` cross-precision compound (`+=` / `-=` / `*=` /
  `/=`) operators that take `complex<X>` with X ≠ T.
- Any class-template user operator templated on a foreign value type.

### Workaround in std-side tests

Stay on same-T compound assignment (which dispatches to the non-
templated `operator+=(const T&)` scalar form). Std-side bodies for
the templated overloads ARE implemented but unreachable; left in
place so they activate when the picker lands.

## CB-108 — Ref-qualified member method not found by picker

**Severity: MEDIUM.** Member method declared with `&` (or `&&`) ref-
qualifier reports "method not found" at the call site. Removing the
ref-qualifier makes the call resolve.

### Repro

```cpp
struct Opt {
    int v;
    template<class F> int and_then(F&& f) & {  // note the trailing &
        return f(v);
    }
};

int main() {
    Opt o{5};
    int r = o.and_then([](int x) { return x * 2; });
    return r == 10 ? 0 : 1;  // ❌ method not found
}
```

### Likely cause

The picker's member-lookup ignores ref-qualified overloads — the
`& / && / const& / const&&` suffix on the function signature isn't
folded into the candidate set, so the lookup misses entirely. (When
the call would be ambiguous between two ref-qualified overloads of
the same name, the picker also has no tiebreak — but the immediate
miss happens before that point.)

### Std-side surface

- `std::optional<T>::and_then(F) &`, `const&`, `&&`, `const&&`.
- `std::optional<T>::transform(F)` — same four overloads.
- `std::optional<T>::or_else(F) const&`, `&&`.
- `std::expected<T, E>::and_then` / `or_else` / `transform` /
  `transform_error` — all four ref-qualified variants per name.
- Any C++23 monadic ops on stdlib types.

### Workaround in std-side tests

None for now — bodies stay `throw 0`. C++ allows the unqualified
form to substitute for all four `*&` shapes, but spec requires the
qualified shape and tests that exercise rvalue overloads can't be
written until this lands.

## CB-109 — `reverse_iterator` namespace-scope `operator!=` shadows ADL

**Severity: HIGH.** Adding a templated free `operator!=` for
`reverse_iterator<I>` at namespace `std` scope (the canonical spelling
to support `it != end()` in for-loops) breaks `array != array`,
`vector != vector`, `optional != optional`, and `complex != complex` —
the picker matches the reverse_iterator overload for unrelated
TemplateId args. Without the explicit `!=` for reverse_iterator, the
for-loop pattern silently terminates at iteration 0 because `!=`
isn't synthesised from `==`.

### Repro

```cpp
#include <array>
#include <iterator>

namespace std {
template<class I1, class I2>
constexpr bool operator!=(const reverse_iterator<I1>&, const reverse_iterator<I2>&) {
    return false;
}
}

int main() {
    std::array<int, 3> a = {1, 2, 3};
    std::array<int, 3> b = {1, 2, 3};
    if (a != b) return 1;  // ❌ matches reverse_iterator's `!=`
    return 0;
}
```

### Likely cause

Picker's `operator!=` lookup at the use site collects free templated
`operator!=` candidates from `std`, but doesn't filter by template-arg
class match against the call's argument types — `array<int, 3>` gets
"matched" against `reverse_iterator<I1>` and the picker returns the
constant `false` instead of synthesising the auto-generated `!=` from
the existing `array::operator==`.

### Std-side surface

Affects every templated `operator!=` we'd want to declare at namespace
`std` for an iterator wrapper (move_iterator, common_iterator, etc.).
Currently we only declare `==`, leaving `!=` synthesis broken for
those iterators in for-loop contexts.

### Workaround in std-side tests

Re-rewrite for-loops to use `==` with explicit early-break, or stash
the end iterator and compare with `!(it == end)`. Ugly; ranged-for
remains the recommended path where applicable.

## CB-110 — `auto` deduction from static method via using-alias loses class type

**Severity: HIGH.** `auto z = Cls::static_method();` followed by `z.x`
faults "member-call on non-class type" when `Cls` is a using-alias to
a class-template instance (the canonical chrono / time_point shape).
Spelling the type explicitly (`Cls z = …;`) preserves the class type
and `z.x` resolves.

### Repro

```cpp
#include <chrono>

int main() {
    auto z = std::chrono::seconds::min();
    return z.count();  // ❌ member-call on non-class type at z.count()
}
```

`std::chrono::seconds z = std::chrono::seconds::min();` works.

### Likely cause

`auto` deduction for a static-method call resolves the callee through
the alias-chained class (CB-99 fixed the function-template return,
which lands here), but the deduced class identity is the alias-target
(`duration<int64_t, ratio<1, 1>>`) rather than the alias-spelled name
the user wrote. The auto-var-decl's struct-pin then mismatches against
later member lookups, which key off the alias spelling.

### Std-side surface

- `auto z = chrono::seconds::min() / max() / zero();` (and every
  other chrono duration / time_point static factory).
- Any class-template static factory called through a using-alias.

### Workaround in std-side tests

Spell the type explicitly. `chrono/zero_min_max.in` stays parked
because its expected idiomatic shape uses `auto`.

## CB-111 — Brace-init second arg in multi-arg member call

**Severity: MEDIUM.** CB-47 fixed `f({1,2,3})` against a single
`initializer_list<E>` parameter. The multi-arg member-call shape with
init_list as a non-first parameter still hits "multi-element brace-
init not yet supported."

### Repro

```cpp
#include <vector>
int main() {
    std::vector<int> v = {10, 50};
    v.insert(v.begin() + 1, {20, 30, 40});  // ❌ multi-element brace-init not yet supported
    return 0;
}
```

`v.insert(v.begin() + 1, il)` with `std::initializer_list<int> il{20,
30, 40};` works (explicit-typed local).

### Likely cause

CB-47's `build_il_call_arg_block` synthesises the temp init_list when
the brace-init is in CallExpr arg position, but the helper bails when
the receiver is a member-call (`obj.method(args)`) rather than a free
function call. The lowering path differs (`lower_member_call` vs
`lower_call_expr`), and the member-call branch doesn't know to defer
ArgList lowering until after a synthesised init_list temp is wired
into the call's locals.

### Std-side surface

- `vector::insert(pos, {a, b, c})` — multi-arg member-call with
  init_list as 2nd arg.
- Same shape for any `insert` / `append` / `replace` on string,
  deque, list, basic_string, set, map, etc.

### Workaround in std-side tests

Hoist the brace-init to an explicit `std::initializer_list<T>` local
and pass that. Less ergonomic; documented in
`tests/std/vector/insert_init_list.in`.

