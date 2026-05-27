# Compiler blockers CB-112..CB-140 — **archived**

> **STATUS: archived / closed for new entries.** This file is the
> historical log of compiler limitations the std-implementation
> session tracked between CB-112 and CB-140. All entries were either
> closed or rendered moot by subsequent compiler fixes. The active
> tracker for new work is [**open-blockers.md**](open-blockers.md),
> which starts fresh at CB-141+. New CB IDs go there.

Active tracker for tree-interp / resolver limitations that the std-
implementation session is currently working around. Companion file:
[`compiler-blockers.md`](compiler-blockers.md) — archived log of
CB-1..CB-111 (open subset migrated here verbatim; resolved entries
stay only in the archive).

**Per project rules:** the std side does NOT route around these with
non-conformant hacks. Bodies stay `throw 0;` or correct-but-blocked
until the compiler session lifts the limitation. Repros below all
fail against the pinned [`.work-std/cpplet`](../../.work-std/).

CB IDs from the archive are preserved (CB-29, CB-56, etc.). New IDs
opened in this file should pick up where the archive left off
(CB-112+).

## Index

| ID | One-line | Severity |
|----|----------|----------|
| [CB-29](#cb-29--alias-template-id-as-functional-cast-rx) | **Fixed 2026-05-25.** Three landings in `src/ir/lower_type.cpp`: (1) `case DecltypeExpr` recognises `decltype(true ? declval<T>() : declval<U>())` and returns the lowered type when both branches agree (the canonical `common_type<T, U>::type` terminator); (2) `case TemplateId` no longer bails on `canonicalize_template_id` failure when the head is an alias-template — letting `decay_t<decltype(...)>` and other inner-substituted shapes route to inline-expansion instead of returning null; (3) alias-template inline expansion accepts QualifiedName-headed TemplateIds (`std::common_type_t<int, int>`) by probing the leaf NameRef's `resolved_decl` and supports a trailing parameter pack (`template<class... T>`) via `SubstitutionPackMap`. Together these let the chain `common_type_t<M, N>` (instance body) → `typename common_type<int, int>::type` → spec `decay_t<decltype(true ? declval<int>() : declval<int>())>` → `int` resolve inside the IR without needing a post-instantiate fold pass on instance bodies. Golden test `cb29_common_type_t_template_pack.in`. Unblocks `std::common_type_t<M, N>(arg)` and `<numeric>::gcd` / `lcm`-style narrowing | medium |
| [CB-56](#cb-56--stdsize--stdempty-raw-array-overload-not-preferred) | Fixed. `conversion_rank` learns Array-vs-Array cv-element adjust; partial-ordering treats `Array(const T, N)` as cv-qualified array per [basic.type.qualifier]/2 so `const C&` absorbs `const T(&)[N]`. `std::size(int[5])` picks raw-array overload | high |
| [CB-60](#cb-60--stdto_underlying-static_cast__underlying_typet-template-body) | **Fixed 2026-05-25.** Three pieces: (1) parser `template-id-typed` treats `static_cast` / `dynamic_cast` / `const_cast` / `reinterpret_cast` keyword before an unmatched `<` as unambig-leading, so the nested `underlying_type_t<Enum>` inside `static_cast<underlying_type_t<Enum>>(e)` parses as a TemplateId even when its trailing context is a paren-arg; (2) `infer_type` synthesises an enum-class enumerator's type as the enclosing EnumDecl's NameRef so `to_underlying(E::A)` deduces `Enum = E`; (3) the parse-time `__underlying_type(T)` rule still folds to `int` for any enum (the existing limitation), which is correct for the standard's enum-class-on-int default. Unblocks `std::to_underlying<E>(E::A)` | low |
| [CB-67](#cb-67--reverse_iteratoriter-ctor-doesnt-bind-current) | **Fixed 2026-05-24.** `operand_is_class_typed` now peels NameRef→UsingAliasDecl pins when the alias target is a TemplateId, so `auto rb = a.rbegin(); rb != re` routes through the class-template `!=` operator. Canonical reverse-iterator loop form (`!=` / `*` / `++`) works | medium |
| [CB-72](#cb-72--reference_wrapper-templated-forwarding-ref-ctor-yields-null) | **Fixed 2026-05-25.** Three landings: (1) `spell_tid_canonical` got a `QualifiedType` case (prints `const T` / `volatile T`) so `reference_wrapper<const int>` canonicalises consistently for instance-registry lookup; (2) `infer_type`'s MemberAccess branch substitutes the recv's TemplateId args into the method's pinned-primary return type when the method's owning class is a template; (3) `is_lvalue_arg(CallExpr)` reports lvalue when the resolved callee has an lvalue-ref (`Amp`, not `LogicalAnd`) return type per [basic.lval]/4 — fixes the picker's tie-break between `cref(const T&)` and `cref(const T&&) = delete` at the recursive call site in `cref(reference_wrapper<T>)`'s body. Std-visible: `reference_wrapper<const T>`, `cref(x)`, `cref(cref(x))` all work end-to-end. Triple-level cref-of-cref-of-cref still hits a separate dependent-body picker cycle (out of scope). Golden tests `cb72_reference_wrapper_const_get.in`, `cb72_cref_of_cref.in` | medium |
| [CB-74](#cb-74--prioritystdless-default-via-typename-cvalue_type-doesnt-parse) | **Fixed 2026-05-25.** Canonical default `Compare = less<typename Container::value_type>` now parses and instantiates end-to-end. Two-layer fix: (a) `typename_prefix` rule now strips `typename` inside an unfolded template-arg-list at template-parameter default-arg position (detected by walking back from the outer `<` to find `=` before any class/struct/union keyword — so partial-spec arg-lists like `struct alloc_pointer<A, void_t<typename A::pointer>>` do NOT trigger the strip and previously-inactive SFINAE specs stay inactive); (b) `build_mapping` now post-substitute reduces leftover `typename TID::member` shapes via `reduce_typename_member_aliases`, threading `SymbolTable` through `scan_for_requests` / `build_mapping` to locate the target class's matching spec and substitute the alias body. Restored canonical signature in `std/queue` | medium |
| [CB-93](#cb-93--static_castsize_type-1-via-decltypealias-chain-doesnt-wrap) | **Fixed 2026-05-25.** `fold_constexpr_init` learned the NamedCast shape (alongside CastExpr / functional-cast CallExpr), so a class-scope `static constexpr T npos = static_cast<size_type>(-1);` folds with `T` reached through a `size_type = std::size_t = decltype(sizeof(0))` chain. `S<int>::npos == static_cast<std::size_t>(-1)` now compares equal. (The original C-style `(std::size_t)-1` shape remains parser-ambiguous — workaround: use `static_cast<std::size_t>(-1)`.) | medium |
| [CB-97](#cb-97--using-talias-from-iterator_traitsitvalue_type-doesnt-fold) | **Fixed 2026-05-24.** Two fixes: (1) `scope_builder.cpp`'s partial-spec registration now accepts `spec_arg_count` in `[required, total]` (where `total - required` is the count of defaulted primary params), so `iterator_traits<T*>` registers against the `template<class Iter, class = void>` primary instead of with `primary=null`; (2) `lower_type.cpp`'s QualifiedName-with-TemplateId-head branch falls through to `select_specialization`, with truncation when the request has canonical defaults filled in (e.g. `iterator_traits<int*, void>` truncates to `<int*>` for the 1-arg pointer partial). Walks the matched spec's body for the leaf member-alias and substitutes via the picker's bindings | medium |
| [CB-103](#cb-103--tag-literal-with-extra-args-to-ctor) | **Fixed 2026-05-24** for `optional<T>(in_place, value)`. Two fixes: (1) std/optional grew `optional(in_place_t)` / `template<class U> optional(in_place_t tag, U&& u)` ctors; (2) `try_instantiate_ctor_template` relaxed its DeclModifierList-wrapped ctor template gate so multi-arg ctor templates whose FIRST param is concrete (a tag type like `in_place_t`) are accepted. The span(It, size_type) vs span(It, End) tiebreak stays narrow. Same shape applies to other tag-routed ctors (expected, variant, any) when those land | high |
| [CB-105](#cb-105--requires-clause-disambiguation-fails-for-3-arg-member-overload) | Fixed for self-contained class templates. `resolve_member_call` now looks up the receiver's canonical class-template instance via the registry and uses ITS class scope for member-overload lookup, so the picker sees the substituted member-template params directly. Plain non-template-class `using It = T*;` cases also covered via a final NameRef-alias-peel branch in `deduce_pattern`. Std vector body trips a downstream "unsupported pointer binary op" (separate issue) | high |
| [CB-106](#cb-106--variadic-template-member-with-pointer-first-arg-not-found) | Fixed. Same instance-scope-lookup fix as CB-105: `v.emplace(&x, 99)` now finds `template<class... Args> emplace(T* pos, Args&&...)` because the V<int> instance's emplace param type is `int*` (already substituted), so deduction matches arg `&x` directly | high |
| [CB-109](#cb-109--reverse_iterator-namespace-scope-operator-shadows-adl) | **Fixed 2026-05-24.** Picker no longer bleeds class-template `operator!=` candidates into unrelated TemplateId args. Std-side reinstated dropped basic_string relational ops (`!=` / `<` / `>` / `<=` / `>=`). Golden: `string/relational_ops.in` mixes string + array + vector + list comparisons | high |
| [CB-110](#cb-110--auto-deduction-from-static-method-via-using-alias-loses-class-type) | **Fixed 2026-05-25.** The chrono `seconds::min() / max()` chain now resolves end-to-end. Root cause was that `synth_template_id` (the helper that builds the substituted-class TemplateId for an instance, e.g. `duration<long long int, ratio<1, 1>>`) constructed a bare text-only NameRef as the head — no `resolved_decl` pin. Downstream consumers (ADL's `collect_from_type`, `operand_is_class_typed`) saw a TemplateId whose head couldn't be looked up from the call site (main scope has no visible `duration`) and gave up — so `auto mn = seconds::min()` deduced to a TemplateId that ADL couldn't trace back to `std::chrono`, the `mn >= mx` picker found 0 associated namespaces, and the comparison silently fell through to a raw struct-vs-struct BinaryOp. Fix: pin the head NameRef's `resolved_decl` to the primary template Declaration (`st.primary_for_template_decl(&template_decl)`) when synthesising the TemplateId. ADL then walks back to the chrono namespace and the templated `operator>=` dispatches. Test `tests/std/chrono/zero_min_max.in` activated | high |
| [CB-111](#cb-111--brace-init-second-arg-in-multi-arg-member-call) | **Fixed 2026-05-24.** `lower_call_expr`'s member-overload ambig tiebreak now scores InitList args against `initializer_list<E>`-typed params with a +100 bias, so `v.insert(pos, {1, 2, 3})` picks the IL overload (vs `insert(pos, T&&)`) and `lower_call_args`'s IL-arg block fires. CB-47 covered the single-arg shape; this closes the multi-arg member-call case | medium |
| [CB-112](#cb-112--nested-proxy-class-operator-assigned-through-subscript-call) | **Fixed 2026-05-24.** `resolve_binary_op_target`'s CB-40 speculative-LHS-lowering fallback now accepts `SubscriptExpr` in its chain_shape set, so the proxy class is recovered and `find_method(proxy, "operator=")` dispatches. Unblocks `vector<bool>` / `bitset` proxy-iterator write idiom | high |
| [CB-124](#cb-124--tx--unqualified-call-combinations-in-template-body) | **Fixed 2026-05-25** for the pointer-diff `(T)(args)` shape. `lower_call_expr` detects `CallExpr(ParenExpr(TypeName), ArgList(args))` and re-dispatches as a functional cast when the inner resolves to a type Decl (TypeAlias / Type) or BuiltinType. Unblocks `(std::size_t)(end - begin)` non-template and `(T)(x + 0.5)` template-body shapes. Remaining: `(T)sqrt(x)` (parser-ambiguous `(name)(args)`) and unqualified `sqrt` (genuinely unreachable without `using std::sqrt;` — ADL on builtin double doesn't reach `std` namespace). Both fall back to documented `std::`-qualified + `static_cast` workaround | medium |
| [CB-125](#cb-125--pointer-indirect-class-template-member-assign-doesnt-dispatch-operator) | **Fixed 2026-05-24.** Two `infer_type` MemberAccess-case fixes: (1) peel NameRef→UsingAlias-bound-TemplateId so `list<T>`'s `using Node = __list_node<T>;` lookup lands on the right class; (2) full-path canonical retry so the spell lambda's leaf-only QualifiedName truncation doesn't miss `Node<std::tracked<int>>`-shaped instances. Std-side named-ref workarounds can be unwound on follow-up | high |
| [CB-126](#cb-126--copy-init-body-skipped-for-class-template-ctor) | **Fixed 2026-05-24** for `C<T> q = p;` (NameRef copy-init). Two fixes: (1) `build_ctor_mem_init_prologue` routes class-typed mem-inits through a field-ctor `Call` instead of a bitwise field assign; (2) `lower_var_decl` detects NameRef copy-init of a same-class local and dispatches the copy ctor via `build_class_ctor_call_block`. Range-for desugaring also switched to `auto&` so iterator mutations propagate. CallExpr/cast init shapes still on the generic bit-copy path | high |
| [CB-127](#cb-127--boolx-explicit-cast-doesnt-dispatch-class-template-operator-bool) | **Fixed 2026-05-24.** CastExpr / NamedCast lowering for `(bool)x` / `static_cast<bool>(x)` (also `(int)x` / `(float)x`) now scans the class's methods for `operator <target>` and dispatches through it. Mirrors `lower_var_decl`'s existing class-to-primitive path | low |
| [CB-128](#cb-128--placement-new-new-void-targs-not-supported) | **Fixed 2026-05-24.** Both `::new (place) T(args)` and `new (place) T(args)` work for scalar + class + class-template T, with and without ctors, with and without args. Closes the parser/lowerer side; std-side refactor (vector double-destroy hack, shared_ptr 2-alloc, variant/optional/any storage, `uninitialized_*`) now unblocked. Sub-cases [CB-136](#cb-136--placement-new-zero-arg-form-doesnt-default-init) and [CB-137](#cb-137--placement-new-on-class-template-templateid-doesnt-find-ctors) also fixed | high |
| [CB-129](#cb-129--function-pointer--function-type-as-template-type-argument-fails) | **Fixed 2026-05-25.** Three landings: (1) `func-call` defers when the slot to the left of the callee is `>` closing a still-unfolded template-arg list with a NameRef / QualifiedName head — required because `Holder<int(*)(int)> h(dbl)`'s inner `PointerType(FunctionType)` arg delays TemplateId folding, so func-call would otherwise eat `h(dbl)` as a call before var-decl could see `TemplateId, NameRef, ParenExpr`. Gated to declaration-scope parents so `if (y < 0 && x > foo())` inside a ParenGroup stays a comparison. (2) `lower_call_expr` falls back to a function-pointer-field call when `find_method` misses — look up the name via `find_field`, build the FieldAccess chain, and if the field's type is `Pointer(Function)` emit a callee-less `Call` over the loaded fn-ptr (same shape as free fn-ptr variables). (3) `canonical::spell` handles `FunctionType` as `R(Args...)` so `Holder<int(*)(int)>` canonicalises to `Holder<int(int)*>` instead of `<expr>`. Golden test `cb129_funcptr_template_arg.in`. Unblocks `unique_ptr<FILE, decltype(&fclose)>` and the canonical C-API resource-deleter pattern | medium |
| [CB-130](#cb-130--partial-template-specialization-member-ops-not-dispatched) | **Fixed 2026-05-25.** Four parser/naming landings unblock the partial-spec head ((1) `operator_name` accepts `operator new[]` / `operator delete[]`; (2) `binary_op` defers after `struct/class/union`; (3) `array_type` admits parent `Block`; (4) `canonical::spell` knows `ArrayType` as `T[]` / `T[N]`). Two follow-up landings (CB-130 residual) make template ctor in a partial spec materialise on `new T[N]` arguments: (5) `infer_type` learned the `NewExpr` case (`new T(args)` / `new T[N]` infers to `T*`) so the picker's deduction sees the arg type; (6) `ctor_param_score` rejects `nullptr_t` param (NameRef whose `UsingAliasDecl` target is `DecltypeExpr(NullPtrLit)`) against non-nullptr arg types, so the `unique_ptr(nullptr_t)` ctor no longer steals matches from the template ctor through the AST-fallback conservative score. Golden tests `cb130_partial_spec_array_form.in` (non-template ctor) and `cb130_unique_ptr_array_form.in` (`std::unique_ptr<int[]>(new int[4])` end-to-end) | medium |
| [CB-131](#cb-131--namespace-scope-function-template-with-enum-class-first-arg--explicit-template-arg-doesnt-resolve) | **Fixed 2026-05-24.** `deduce_pattern`'s NameRef / QualifiedName fallback now accepts a match when both sides resolve to the same `Declaration` — so a fn-param-type `byte` (NameRef pinned to `ns::byte` EnumDecl) matches an arg of type `QualifiedName(ns, byte)` (leaf also pinned to the same EnumDecl). Previously fell through to literal `types_equal` which rejected on kind mismatch. Unblocks `std::to_integer<I>(b)` and other namespace-scope fn templates with same-namespace enum-class param types | medium |
| [CB-132](#cb-132--brace-init-temporary-as-binary-op-operand-for-enum-class) | **Fixed 2026-05-25.** Two pieces: (1) `lower_call_expr`'s functional-cast / value-init path accepts `InitList` as the args slot (alongside `ArgList`), so the brace-init shape `std::byte{0x33}` reaches the same scalar-convert handling as `std::byte(0x33)`; (2) `lower_type` resolves a NameRef / QualifiedName pinned to an `EnumDecl` to the enum's underlying type (default `int`, or the explicit `: T` underlying spec), so the picker sees a real integral type for the cast target. Unblocks every `<cstddef>::byte` chained-mask idiom | low |
| [CB-133](#cb-133--chained-static_cast--bitop--comparison-in-if-condition) | **Fixed 2026-05-25.** `cast-unary-ambig` parser rule now defers when the leading `(name)` ParenGroup is preceded by `>` belonging to a `static_cast` / `dynamic_cast` / `const_cast` / `reinterpret_cast` opener (depth-balanced walk-back to the matching `<`). Without the defer, `static_cast<int>(f) & 0xFF` claimed `(f) & 0xFF` as an Ambiguous {cast, binop} before named-cast could fire, leaving the outer chain unparseable. `if ((static_cast<int>(f) & 0xFF) != 0xF0)` now parses end-to-end | low |
| [CB-134](#cb-134--from_chars-with-trailing-enum-class-arg-doesnt-dispatch) | **Fixed 2026-05-25.** Root cause was a parser bug, not picker-side: `param-list` broke the parameter loop on `[Type Name, Comma, NameRef-type (unnamed)]`, silently dropping any trailing unnamed class/enum-typed param. So `from_chars(..., double&, chars_format)` parsed as `from_chars(..., double&)` — at the call site the picker had no 4-arg overload to choose. Fix: when the prior slot was a NAMED param (`Type Name`), accept the trailing bare NameRef type as an unnamed param. Restricted to "any prior named slot" so call-shape intrinsics like `__builtin_bit_cast(int, x)` stay on the CallExpr path. Std-side: added the 4-arg float / double / long-double overloads to `<charconv>` (chars_format arg ignored; cpplet's strtod parse behaves as `chars_format::general`). Same shape applies to `to_chars` floats which were already declared but were unreachable before this fix | medium |
| [CB-135](#cb-135--member-access-via-this--unqualified-on-class-template-in-nested-template-operator) | **Fixed 2026-05-25.** `resolve_callee`'s callable-object dispatch (`s(args)` where `s` is a class-template instance) now passes the receiver's instance Declaration as `outer_class_inst` to `materialise_pick_with_outer`. Without this, the materialised member-template instance landed as a free function (canonical name `S::operator()<int>` not `S<int>::operator()<int>`), `collect_one_function`'s class-prefix match dropped its `owning_class`, and the body lost its `this` param — `this->val_` then lowered against a class-less self and tripped "member-access on non-class type." Mirrors the same fix from `resolve_member_call` (CB-105/CB-106 era) | medium |
| [CB-136](#cb-136--placement-new-zero-arg-form-doesnt-default-init) | **Fixed 2026-05-24.** Empty `T()` / `T{}` shapes (ParenGroup / Block / empty ArgList / empty ParenExpr) detected in the placement lowerer and routed to value-init: scalars get `Assign(*place, 0)`, classes with no materialised ctor get `New(int_value=4, callee=nullptr)` to default-construct the slot. Golden coverage in `placement_new.in` | medium |
| [CB-137](#cb-137--placement-new-on-class-template-templateid-doesnt-find-ctors) | **Fixed 2026-05-24.** Parser CB-68 branch accepts a TemplateId / QualifiedName head on the folded `CallExpr(Wrap<int>, ArgList(w))` shape. Lowerer falls back to an implicit-copy `ExprBlock(Assign(*place, arg), place_ptr)` when `pick_constructor` returns null but the single arg's type matches the destination class — the tagged-value Assign replaces the cell's payload wholesale. Same path covers the `using W = Wrap<int>;` alias variant | high |
| [CB-138](#cb-138--explicit-template-arg-on-member-template-fn-doesnt-dispatch) | **Fixed 2026-05-24.** Parser: `template-id-typed` treats `.` / `->` as unambig-leading context (member-access guarantees `<` opens a template-id), and `member-access` accepts TemplateId as the member slot when followed by `ParenGroup` / `ParenExpr` (gates out deduction-guide trailing return shape). Resolver: `resolve_member_call` extracts head NameRef + explicit template args from a TemplateId-method, pins the result on both the outer TemplateId and inner NameRef. IR: `lower_call_expr`'s MemberAccess path descends into the TemplateId head for the lookup-name probe (skips destructor calls to preserve class-template-instance dtor naming). Unblocks `variant::emplace<I>` / `variant::emplace<T>`, `tuple::get<I>(t)` member form | medium |
| [CB-139](#cb-139--calling-operator-on-a-class-template-arg-inside-a-template-fn-body) | **Fixed 2026-05-24.** `lower_call_expr`'s callable-object dispatch peels a single `Reference` wrapper before checking for `TypeKind::Struct`, so a `URBG& g` parameter (typed `Reference(W<int>)`) reaches `find_method(W<int>, operator())`. Non-template-class receivers already hit the resolved_decl→fn_ast_to_ir_ fast path; class-template instances missed it because the primary's operator()'s ast_node ≠ the instance's. Pairs with CB-135 for full `<random>` distribution use | high |
| [CB-140](#cb-140--namespace-scope-template-class-template-member-fn-member-access) | **Fixed 2026-05-25** for the callable-object (`dist(g)`) shape. CB-135's outer-class-instance lookup in `resolve_callee` was spelling `foo::D<int>` as the canonical key, but instances are registered by bare name within their owning namespace — so the namespace-prefixed lookup missed every namespace-scoped class-template instance and the materialised `operator()` landed without `owning_class`, leaving the body's `lo_` / `hi_` field accesses unresolved. Fix: strip the namespace prefix off the TemplateId head when building the canonical for `registry.find`. Std-side: enabled `uniform_int_distribution<IntType>::operator()(URBG&)` with the actual uniform-mapping body. The explicitly-named-method shape (`d.scale<U>(arg)` from outside) and `(T)x` C-style cast in template body remain separate issues (CB-124 family) | high |

---

## CB-29 — Alias-template-id as functional cast `R(x)`

**Fixed 2026-05-25.** The full `std::common_type_t<M, N>(arg)`
chain now lowers end-to-end inside a template instance body.

Three landings in `src/ir/lower_type.cpp`:

1. **`case DecltypeExpr`**: recognise the canonical
   `decltype(true ? declval<T>() : declval<U>())` shape used by
   `common_type<T, U>::type` in `std/type_traits`. When both
   branches lower to the same type, return that type — the
   chain's terminator. Gated on the callee's head NameRef text
   being literally `"declval"` since `substitute` doesn't carry
   Function `resolved_decl` through.

2. **`case TemplateId`**: the early bail
   `if (!canonicalize_template_id(t, canonical)) return nullptr;`
   used to abort lower_type whenever an arg couldn't be spelled
   (typical case: an inner `decltype(...)` arg produced by an
   alias-template substitution). Relaxed to fall through when
   the head names an alias template — letting inline expansion
   handle shapes like `decay_t<decltype(...)>`. Pre-CB-29 bail
   preserved for class-template TemplateIds (those would have
   returned null anyway and downstream paths assume that).

3. **Alias-template inline expansion** at the same site now
   accepts a QualifiedName-headed TemplateId (probing the leaf
   NameRef's `resolved_decl` first, then the QualifiedName's
   own) — so `std::common_type_t<int, int>` resolves the same
   way `remove_reference_t<X>` already did. The substitution
   also supports a trailing parameter pack (`template<class...
   T> using common_type_t = ...;`) by filling a
   `SubstitutionPackMap` slot for the pack name with the tail
   args, so the body's `T...` PackExpansion expands correctly.

Together these let the chain
`common_type_t<M, N>` (instance body, M=N=int)
→ `typename common_type<int, int>::type`
→ partial spec body `decay_t<decltype(true ? declval<int>() : declval<int>())>`
→ `typename decay<decltype(...)>::type`
→ primary body `decltype(...)` substituted with `T = decltype(...)`
→ inner DecltypeExpr handler returns `int`
collapse without needing the pre-instantiate `fold_variable_templates`
pass to run again on the instance body.

```cpp
#include <type_traits>
template<class M, class N>
constexpr int mk(M m, N n) {
    using R = std::common_type_t<M, N>;
    R a = R(m);                     // ✅ lowers to int
    R b = R(n);
    return static_cast<int>(a + b);
}
int main() { return mk(7, 5); }     // returns 12
```

**Std-side surface:** unblocks `<numeric>::gcd` / `<numeric>::lcm`
and any user code with the `common_type_t<T...>(value)` shape
inside a template body.

**Test:** `tests/unit/tree_interp/cb29_common_type_t_template_pack.in`.

---

## CB-56 — `std::size` / `std::empty` raw-array overload not preferred

**Fixed.** Two pieces landed:

1. `conversion_rank` learns the ArrayType-vs-ArrayType branch: same-
   extent comparison recurses into the element types so an `int[5]`
   arg can cv-adjust into a `const int[5]` reference param (per
   [conv.qual]/3, modelling the cv on the array as cv on the element).
   Without it, `Array(int, 5)` vs `Array(QualifiedConst(int), 5)`
   fell off the end of `conversion_rank` and ranked incompat.

2. `deduce_pattern` (strict-partial-spec mode) treats
   `Array(QualifiedConst(T), N)` as interchangeable with
   `QualifiedConst(Array(T, N))` per [basic.type.qualifier]/2. This
   lets `const C&` absorb `const T(&)[N]` during partial ordering, so
   the raw-array overload dominates the generic-container template
   and the picker selects it for `std::size(int[5])`.

**Test:** `tests/std/iterator/std_size_empty.in` (activated).

---

## CB-60 — `std::to_underlying` (`static_cast<__underlying_type(T)>` template body)

```cpp
#include <utility>
enum class E : int { A = 1 };
int main() { return std::to_underlying(E::A); }
// ❌ "call target unresolved" inside to_underlying body
```

`std::to_underlying` body is

```cpp
template<class T> constexpr auto to_underlying(T e) {
    return static_cast<__underlying_type(T)>(e);
}
```

The `__underlying_type(T)` intrinsic inside a template function body
isn't recognised. Concrete `__underlying_type(E)` works in non-
template context.

**Std-side surface:** `std::to_underlying<E>(e)` — the canonical
C++23 enum-to-underlying conversion.

**Test:** `tests/std/utility/to_underlying_basic.skip`.

---

## CB-67 — `reverse_iterator(iter)` ctor doesn't bind `current`

**Partial.** Basic `auto rb = a.rbegin(); *rb` works on the current
binary (the original "ctor doesn't bind" failure landed). The
parked test still fails because the loop body uses
`it != a.rend()`, which is CB-109 (no synthesised `!=` for
reverse_iterator, and adding a free `!=` breaks unrelated `!=`).

```cpp
std::array<int, 3> a = {10, 20, 30};
auto rb = a.rbegin();
if (*rb != 30) return 1;   // ✅ works
auto re = a.rend();
for (auto it = rb; it != re; ++it) { ... }   // ❌ blocked on CB-109
```

**Std-side surface:** Canonical reverse-iteration loop pattern over
any container with `rbegin()` / `rend()`.

**Test:** `tests/std/array/reverse_iteration.skip` — gated jointly
on CB-67 (mostly closed) and CB-109 (open).

---

## CB-72 — `reference_wrapper` templated forwarding-ref ctor yields null

**Mostly fixed 2026-05-25.** The earlier diagnosis ("substitute
carries the primary's param-decl pin through, so later infer_type
walks return the dependent T& slot") was correct in spirit but
located the bug one node away from the actual fix site. Two
landings clear the common shapes:

### Root causes (both fixed)

1. **`spell_tid_canonical` had no `QualifiedType` case.** When
   `resolve_member_call` saw a TemplateId recv (e.g.
   `reference_wrapper<const int>` inside the substituted `cref<
   const int>` body), it called `spell_tid_canonical` to build the
   instance-registry lookup key. The `(QualifiedType const
   (BuiltinType int))` arg slot fell through the spell switch's
   `default: return false;` branch — leaving the canonical
   truncated at `reference_wrapper<` (mid-spelling), the
   `registry.find` missed, the instance-scope swap on line 2976
   of `overload.cpp` never fired, and `find_direct` ran against
   the PRIMARY's class scope. The primary's `get` method returns
   `T&` (NameRef T), so the picked method's return-type slot was
   dependent — every downstream `infer_type` reading
   `method.resolved_decl->ast_node->children[0]` got a NameRef T
   shape and the surrounding deducation bound the wrong outer
   template-param.

   Fix: add the `QualifiedType` arm to `spell_tid_canonical`,
   matching the spellings produced by `canonical::spell` and
   `spell_canonical`. Now `reference_wrapper<const int>` and
   `unique_ptr<const T[]>`-style canonicals key consistently into
   the instance registry.

2. **`infer_type` cached the primary's method-pin past
   instance materialisation.** Even with the canonical fixed, some
   resolve passes run BEFORE the matching instance exists — those
   pin `method.resolved_decl` to the primary's method. Later
   passes don't re-pin (the existing pin short-circuits the
   binding loop), and the primary's return type slot stays
   dependent. Fix: in `infer_type`'s MemberAccess branch, when
   `method.resolved_decl` points to a method whose owning class is
   itself a template (the class Decl has a `template_decl_node`),
   re-derive the return type by substituting the receiver's
   TemplateId args into the primary's return-type slot before
   returning. The substituted shape is concrete and downstream
   deduction sees the right type. Costs one extra
   `infer_type(receiver)` per MemberAccess call on a class-
   template instance — negligible relative to the picker's
   overall traversal.

### What works now

```cpp
#include <functional>
int main() {
    int x = 5;

    // (a) Direct const-T form — used to fail "member-call on
    //     non-class type". Now resolves via the registered
    //     `reference_wrapper<const int>` instance.
    std::reference_wrapper<const int> r1(x);
    if (r1.get() != 5) return 1;

    // (b) `cref(x)` end-to-end (already worked before).
    auto r2 = std::cref(x);
    if (r2.get() != 5) return 2;
    return 0;
}
```

### Residual — fixed 2026-05-25

```cpp
auto r1 = std::cref(x);
auto r2 = std::cref(r1);     // now works
```

Root cause: the picker's reference-binding tie-break in
`conversion_rank` charges `kSubRefBindInvalid = 100` when an
lvalue arg meets an rvalue-ref param. The two competing
candidates for `cref(t.get())` at the recursive call site are:
- `cref(const T&)` — lvalue ref to const T, rank 0 for an lvalue
  arg.
- `cref(const T&&) = delete` — rvalue ref to const T, should
  rank 0+100 for an lvalue arg.

Pre-fix, `is_lvalue_arg(CallExpr)` returned false unconditionally,
so `t.get()` (a function call) was treated as a prvalue and
BOTH candidates ranked 0 → tie → ambiguous. Fix: when the
CallExpr's resolved callee has an lvalue-ref return type
(`ReferenceType` whose `punct_id == Amp`, NOT `LogicalAnd`),
report lvalue per [basic.lval]/4. Falls back to prvalue when the
callee isn't yet resolved (matches prior behaviour for unresolved
calls). Mirror peel handles a `MemberAccess` callee whose
`children[1]->resolved_decl` carries the method binding.

**Std-side surface:** all `std::cref(x)` shapes, including
`std::cref(std::cref(x))`. Triple-level cref-of-cref-of-cref
still trips a separate dependent-body cycle in the picker
(unrelated `cref<T>` instance creation with `T` dependent) — out
of scope for this residual.

**Tests:** `tests/unit/tree_interp/cb72_reference_wrapper_const_get.in`,
`tests/unit/tree_interp/cb72_cref_of_cref.in`.

---

## CB-74 — `priority_queue<T>` default via `typename C::value_type` doesn't parse

**Fixed 2026-05-25.** Two-layer landing makes the canonical
`Compare = less<typename Container::value_type>` parse and
instantiate end-to-end.

**Parser side (`src/parser/rules/typename_prefix.cpp`).** The rule
now strips `typename` inside an unfolded template-arg-list at
template-parameter default-arg position. The detection walks back
from the typename's surrounding `<…>` opener and looks for `=`
(default-arg separator) at the same depth, bailing if a class /
struct / union keyword or `;` / `{` / `}` appears first. This is
precise enough to fire for
`less<typename Container::value_type>` in a `template<…, class
Compare = …>` list, while NOT firing for partial-spec arg-lists
like `struct alloc_pointer<A, void_t<typename A::pointer>>` (those
have a class keyword before the outer `<`, no `=`). Keeping the
SFINAE partial specs inactive is required: the picker can't yet
reject them for ill-formed substitutions, and activating them
would surface previously-dormant breakage in iterator_traits /
alloc_pointer / alloc_propagate_* for pointer / allocator types.

**Semantic side (`src/semantics/instantiate.cpp`).** Even after
substitution, the filled-in default `less<typename Container::
value_type>` would leave `typename vector<int>::value_type` as an
unresolved qualified-name; the canonical name spelling wouldn't
match the registered `less<int>` instance. `build_mapping` now
calls `reduce_typename_member_aliases` on the substituted default
subtree: post-order walk that, for each `QualifiedName(TID, name)`
shape, resolves the target class template, picks the matching
spec, finds the named alias in its body, and substitutes the
class's bindings into the alias target. `SymbolTable& st` is
threaded through `scan_for_requests` and `build_mapping` for this
purpose.

```cpp
#include <queue>
int main() {
    std::priority_queue<int> pq;
    pq.push(3);
    pq.push(7);
    return pq.top();                    // ✅ 7
}
```

**Test:** `tests/unit/tree_interp/cb74_priority_queue_typename_default.in`,
`tests/std/queue/priority_queue.in`.

---

## CB-93 — `static_cast<size_type>(-1)` via decltype-alias chain doesn't wrap

**Partial.** Direct `static_cast<unsigned long>(-1)` wraps to all-
ones (CB-93 archive landed for non-template case). The residual is
the chain through `size_type = std::size_t = decltype(sizeof(0))`
inside a class template body:

```cpp
template<class T>
struct S {
    using size_type = std::size_t;
    static constexpr size_type npos = static_cast<size_type>(-1);
};
int main() { return S<int>::npos == (std::size_t)-1; }
// ❌ qualified-name expression: unsupported decl kind
```

Inside template-body lowering, the `decltype`-alias chain doesn't
land on `unsigned long`, so the static_cast emits `(UnaryOp Neg
(IntConst 1))` without a `Convert` node. With a DIRECT
`using size_type = unsigned long;` it works.

**Std-side surface:** Every container's `npos` defined via the
canonical `size_type(-1)` shape. Currently worked around with
literal `18446744073709551615ULL` in `std/string_view::max_size()`
etc.

---

## CB-97 — `using T = iterator_traits<It>::value_type; T()` doesn't fold

```cpp
template<class It>
void f(It first) {
    using T = typename std::iterator_traits<It>::value_type;
    *first = T();           // ❌ "call target unresolved" at T()
}
```

Same shape with `using T = X;` where X is a concrete builtin type
works. Affects all generic `uninitialized_*` and meta-aware
algorithm bodies that need a value-init `T()` derived from an
iterator's value_type. Worked around via a `__init(T*)` helper that
deduces T from the pointee.

**Std-side surface:** Bodies in `<memory>` / `<algorithm>` that
need an iterator-derived T value-init.

---

## CB-103 — Tag literal with extra args to ctor

**Partial.** Free-function `void f(std::in_place_t)` parses (CB-103
archive landed `func-param-rescue` for the unnamed-tag-param case).
The optional / expected ctor variants with extras still don't:

```cpp
#include <optional>
int main() {
    std::optional<int> opt(std::in_place, 42);   // ❌ unsupported expression kind
    return opt.has_value();
}
```

Needs both: (a) std-side `(in_place_t, Args&&...)` ctor declaration
on optional / expected (currently missing), AND (b) the parser /
resolver to route the `in_place` tag literal + extras into that
ctor's overload set.

**Std-side surface:**

- `std::optional<T>(in_place, args...)`
- `std::optional<T>(in_place, initializer_list, args...)`
- `std::expected<T, E>(in_place, args...)` / `(unexpect, args...)`
- `std::any(in_place_type<T>, args...)`
- `std::variant(in_place_index<I>, args...)` / `(in_place_type<T>, args...)`

Without this CB every `(in_place, args)` ctor stays unreachable —
users must construct via the value-ctor (which materialises a temp
T first), losing the no-copy guarantee.

---

## CB-105 — `requires` clause disambiguation fails for 3-arg member overload

**Fixed.** Root cause was `resolve_member_call` looking up member
candidates in the *primary* class template's scope, so any class-
scope `using It = T*;` stayed dependent and the picker couldn't
rank the template overload against a concrete `int*` arg.

Fix: when the receiver type is a TemplateId (`V<int>`),
`resolve_member_call` now spells the canonical instance name and
finds the registered instance via the registry; member-overload
lookup switches to that instance's class scope, where `It` and
similar aliases are already substituted to their concrete target.
The picker then sees the candidate's param types in concrete form
and ranks them directly.

A secondary fallback in `deduce_pattern` (final NameRef/QualifiedName
alias peel) covers the non-template-class shape `struct V { using
It = int*; … };` for completeness — the alias is unwrapped one
step and matching continues against the alias target.

**Std-side surface:** `vector::insert(const_iterator, InputIt,
InputIt)`. The plain-class case now picks the InputIt template
correctly. The std vector body trips on a separate "unsupported
pointer binary op" once the right overload runs — unrelated CB
downstream.

---

## CB-106 — Variadic template member with pointer first arg not found

**Fixed** by the same instance-scope-lookup change as CB-105. The
primary `V::emplace` has `T* pos` (dependent T), and `deduce_pattern`
rejects an `int*` arg against the unsubstituted `T*` pattern (T is
the outer-class param, not the function template's deducible name).
After the receiver-instance scope switch, the picker sees V<int>'s
emplace template with `int*` for pos, and deduction of `Args...`
proceeds against the remaining args.

**Std-side surface:** `vector::emplace(const_iterator, Args&&...)`
and every container `emplace(iter, args)` overload. `emplace_back`
(no iterator) works.

---

## CB-109 — `reverse_iterator` namespace-scope `operator!=` shadows ADL

**FIXED 2026-05-24.** The picker no longer bleeds class-template
`operator!=` candidates into unrelated TemplateId arguments —
adding `template<class I1, class I2> bool operator!=(const
reverse_iterator<I1>&, const reverse_iterator<I2>&)` at `std`
scope (or the basic_string equivalent) no longer misfires for
`array<int, N> != array<int, N>` or `vector<int> != vector<int>`.

The earlier CB-125 spell-lambda fix (full-path retry on
QualifiedName-rooted TemplateId args) plus the picker's existing
TemplateId-head narrowing combine to confine these candidates to
their declared class-template specialisations.

Std-side: reinstated the dropped `operator!=` / `<` / `>` /
`<=` / `>=` for `basic_string` (previously left as `.compare()`
workarounds because the picker bled them into array / vector /
list comparisons). Golden coverage in
`tests/std/string/relational_ops.in` exercises strings, arrays,
vectors, and lists in the same program to catch any future
re-emergence of the bleed.

Original report kept below for historical context.

---

Adding free templated `operator!=` for
`reverse_iterator` at `std` scope (the canonical spelling to make
`it != end()` work in for-loops) breaks unrelated `!=`:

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
    if (a != b) return 1;   // ❌ matches reverse_iterator's !=
    return 0;
}
```

Picker matches the reverse_iterator `!=` for unrelated TemplateId
args (`array<int, 3>`). Without the free `!=`, the for-loop pattern
silently terminates at iter 0 (no auto-synthesis from `==`).

**Std-side surface:** Every templated `operator!=` we'd want at
namespace `std` for an iterator wrapper. Currently only `==`
declared; `!=` relies on synthesis which doesn't fire in for-loop
contexts.

---

## CB-110 — `auto` deduction from static method via using-alias loses class type

**FIXED 2026-05-25.** Full chrono `seconds::min()` /
`seconds::max()` / `seconds::zero()` chain works end-to-end,
including the `mn >= mx` comparison via the chrono `operator>=`
template.

```cpp
#include <chrono>
int main() {
    auto mn = std::chrono::seconds::min();       // ✓ deduces to duration<long long int, ratio<1, 1>>
    auto mx = std::chrono::seconds::max();
    if (mn >= mx) return 4;                      // ✓ dispatches chrono::operator>= template
    return 0;
}
```

### Root cause

`synth_template_id` (the helper in `instantiate.cpp` that builds
the substituted-class `TemplateId` for an instance — e.g. the
return type slot of `duration<long long, ratio<1, 1>>::min()` gets
rewritten from a bare `NameRef "duration"` to `TemplateId(NameRef
"duration", TemplateArgList(long long int, ratio<1, 1>))`)
constructed the head `NameRef` from text alone, without pinning
`resolved_decl`. Downstream consumers that walk the head to
recover the owning namespace — ADL's `collect_from_type`,
`operand_is_class_typed`'s scope-chain lookup — saw a bare-text
NameRef and tried unqualified lookup from the call site, which
fails when the call is in `main` and the template lives in
`std::chrono`. Symptoms:

  * `mn`'s inferred type was a `TemplateId` whose head's
    `resolved_decl` was null.
  * ADL on `mn >= mx` returned 0 associated namespaces.
  * `operator>=` lookup in main found 0 candidates.
  * The picker bailed; the IR emitted a raw `(BinaryOp Ge mn mx)`
    over struct types, which the tree-interp treated as a default
    truth value and the test took the wrong branch.

### Fix

In `synth_template_id`, after building the head NameRef, pin
`head->resolved_decl = st.primary_for_template_decl(&template_decl)`.
The primary's owning_scope already threads back to the right
namespace, so `try_resolved` in ADL's `collect_from_type` accepts
the head directly and the associated-namespace walk reaches
`std::chrono`. From there `adl_lookup_functions("operator>=", …)`
surfaces the templated comparison overloads and the picker
dispatches correctly.

### Earlier history

The prior partial CB-110 fix landed two pieces (kept):
  * `substitute.cpp` treats FuncDef / FuncDecl's children[0]
    (return type) as a decl-type-slot so the name-based
    injected-class-name fallback rewrites `static X make()` to
    `static X<long long> make()`.
  * `spell_tid_canonical` peels namespace-scope `using X =
    BuiltinType;` aliases so `numeric_limits<int64_t>` collapses
    to the canonical instance key `numeric_limits<long long int>`.

The new pin completes the chain: the substituted return type now
carries enough information for the post-deduce overload picker to
participate in normal ADL.

**Std-side surface:** Every chrono duration / time_point static
factory called through a using-alias spelling. Also unblocks any
class-template-instance returned by value whose deduced type
needs ADL on the substituted return type.

**Test:** `tests/std/chrono/zero_min_max.in` (activated).

---

## CB-111 — Brace-init second arg in multi-arg member call

```cpp
#include <vector>
int main() {
    std::vector<int> v = {10, 50};
    v.insert(v.begin() + 1, {20, 30, 40});   // ❌ multi-element brace-init not yet supported
    return 0;
}
```

CB-47 fixed `f({1,2,3})` against a single `initializer_list<E>`
parameter. The multi-arg member-call shape with init_list as a
non-first parameter still hits the placeholder; the
`build_il_call_arg_block` helper bails when the receiver is a
member-call (`obj.method(args)`) rather than a free function.

`v.insert(v.begin() + 1, il)` with an explicit-typed
`std::initializer_list<int> il{20, 30, 40};` local works.

**Std-side surface:** `vector::insert(pos, {a, b, c})` and the
same shape on string / deque / list / set / map. Worked around in
`tests/std/vector/insert_init_list.in` by hoisting the brace-init
to a local.

---

## CB-112 — Nested proxy class `operator=` assigned through subscript call

**FIXED 2026-05-24.** When `operator[]` returns a class proxy by
value, `v[i] = x` now dispatches the proxy's `operator=` body
instead of reporting "non-reference call used as lvalue."

Fix: `src/ir/bind_callsites.cpp::resolve_binary_op_target`'s
CB-40 fallback (which speculatively lowers the LHS to recover
the receiver class when `infer_type` can't) previously gated
the speculative lowering to `chain_shape = UnaryOp || CallExpr`.
SubscriptExpr was excluded, so the proxy class was never
recovered and the rule fell through to a plain `Assign`. Adding
`SubscriptExpr` to the chain_shape set lets the speculative
LHS lowering surface the proxy's class type, and
`find_method` dispatches its `operator=` body. The
`materialize_if_class_prvalue` call inside
`lower_overloaded_bin_op` then wraps the prvalue subscript
result in a `Materialize` temp so the call's implicit `this`
arg is an honest lvalue.

Unblocks `std::vector<bool>::reference`,
`std::bitset::reference`, and any nested proxy-iterator
container's write-side idiom.

Original report kept below for historical context.

---

When `operator[]` returns a nested `reference`
proxy class by value, `v[i] = x` reports "non-reference call used as
lvalue." A standalone (non-nested) proxy class with the identical
shape works.

```cpp
template<class A>
class V {
public:
    bool storage[4];
    class reference {                       // nested
        bool* p_;
    public:
        reference(bool* p) : p_(p) {}
        reference& operator=(bool x) { *p_ = x; return *this; }
    };
    reference operator[](int i) { return reference(&storage[i]); }
};

int main() {
    V<int> v;
    v[0] = true;                            // ❌ "non-reference call used as lvalue"
    return 0;
}
```

Moving `reference` to a non-nested location resolves the assignment.
Picker doesn't dispatch through `reference::operator=` when the LHS
is a call result whose return type is a nested class — it tries to
write into the temporary's storage slot instead.

**Std-side surface:** `std::vector<bool>::reference` (canonical proxy
pattern), `std::bitset::reference`, any future proxy-iterator
containers.

**Workaround:** Read-side works (`bool x = v[i];` invokes the
implicit `operator bool()` correctly). Write-side stays unreachable;
test `vector/bool_basic.in` exercises only read-side.

---

## CB-124 — `(T)x` / unqualified-call combinations in template body

**Severity: MEDIUM.** Partial.

Sub-cases known to fail / work in the latest binary:

| Form | Status |
|------|--------|
| `(T)sqrt(...)` (C-style cast + unqualified cmath call in template body) | ❌ "unsupported statement kind" |
| `static_cast<T>(sqrt(...))` (unqualified call inside `static_cast<T>`) | ❌ "call target unresolved" — picker can't see cmath via ADL inside template body |
| `static_cast<T>(std::sqrt(...))` (qualified call inside `static_cast<T>`) | ✅ works |
| `T r = sqrt(...); return r;` (implicit conversion via T variable) | ✅ works for non-template arithmetic, but cmath call still needs `std::` qualification |
| `(size_t)(end - begin)` (C-style cast on pointer-diff in non-template) | ❌ "unsupported statement kind" — workaround: assign to `ptrdiff_t`, then `static_cast<size_t>(diff)` |

### Std-side surface

- `std::abs(complex<T>)` and the rest of complex's free math fns —
  implemented using the `std::sqrt` + `static_cast<T>` pattern.
- `std::stoi` / `stol` / `stoll` / `stod` etc — pointer-diff for
  `*pos` out param uses the `ptrdiff_t diff = end - begin;
  *pos = static_cast<size_t>(diff);` two-step.

### Workaround

Always use `std::`-qualified cmath calls + `static_cast<T>` (not
C-style cast) inside function-template bodies. For pointer-diff
casts, store in `ptrdiff_t` first, then `static_cast<size_t>`.

---

## CB-125 — Pointer-indirect class-template member assign doesn't dispatch `operator=`

**FIXED 2026-05-24.** Two fixes in `src/semantics/deduce.cpp::infer_type`'s
MemberAccess case let `nn->val = v` dispatch `operator=` even when
`val`'s field type goes through a namespaced or aliased
TemplateId:

1. NameRef → using-alias peel: when the receiver type is a
   `NameRef` bound to a `UsingAliasDecl` whose target is a
   TemplateId (e.g. `using Node = __list_node<T>;` inside
   `list<T>`), peel one step to the TemplateId before doing the
   class lookup. Without this the lookup landed on the alias
   Decl (whose `introduced_scope` doesn't contain the
   forwarded class's fields) and `infer_type` returned null.

2. Full-path lookup retry: the in-place TemplateId-canonicalisation
   spell lambda truncates `std::tracked<int>` args to the leaf
   (`tracked<int>`), missing instances the instantiator
   registered under their full-path name. When the leaf-only
   lookup misses OR resolves to the primary template only,
   build a full-path canonical (joining QualifiedName children
   with `::`) and retry. Adopts the second result only if it
   yields a CONCRETE Type (skips when both are template
   primaries, preserving existing test paths that rely on the
   leaf form).

Coverage:
- `tests/std/memory/list_of_shared.in` exercises
  `list<shared_ptr<Item>>::push_back` through the alias-peel
  path.
- The std/* container workarounds that previously bound a named
  ref before assigning can be unwound on a follow-up; the
  picker now dispatches the field type's `operator=` directly.

Original report kept below for historical context.

---

When the LHS of an assignment is a pointer-
indirect member access (`p->field` or `(*p).field`) and the field
is a class template (`shared_ptr<int>`, `string`, etc.), the picker
silently drops the assignment — the RHS isn't copied into the
field. Binding a named reference to the field first works.

```cpp
template<class T> struct Node { T val; };
int main() {
    std::shared_ptr<int> a(new int(42));
    Node<std::shared_ptr<int>>* nn = new Node<std::shared_ptr<int>>;
    nn->val = a;                  // ❌ silently no-op — a.use_count() stays 1
    return (int)a.use_count();
}
```

```cpp
// Works: bind a reference first.
auto& slot = nn->val;
slot = a;                          // ✅ a.use_count() == 2
```

### Std-side surface

Every linked-data-structure container that constructs a node and
assigns the value through the resulting pointer:

- `std::list` — push_back / push_front / insert
- `std::forward_list` — push_front / insert_after
- `std::deque` — push_back / push_front (chained `_map[i].p[j]` form)
- `std::unordered_map` / `unordered_multimap` — emplace,
  insert_or_assign

All of the above adopted the named-ref workaround.

### Workaround

```cpp
T& slot = nn->val;
slot = v;
```

---

## CB-126 — Copy-init body skipped for class-template ctor

**FIXED 2026-05-24** for the NameRef copy-init shape — the most
common path (`C<T> q = p;` where `p` is a local of the same
class). Two fixes:

1. `src/ir/lower_bodies.cpp::build_ctor_mem_init_prologue` now
   routes mem-init `: v(args)` for class-typed fields through a
   `Call(field_ctor, &this->field, args...)` instead of a
   bitwise field assign. Pre-fix `C() : v() {}` emitted an empty
   body (the empty-args branch skipped silently) and
   `C(const C& o) : v(o.v) {}` emitted a bitwise `this->v = o.v`
   that shared the source's ref-counted pointer without bumping
   the count. Defaulted / declared-only ctors stay on the
   previous bit-copy / no-op path (the runtime guards against
   "function has no body").

2. `src/ir/lower_stmt.cpp::lower_var_decl` adds a copy-init
   detection: when the VarDecl init is a bare `NameRef` whose
   resolved declaration matches the destination class, look up
   the source variable's type via `var_map_` (no speculative
   `lower_expr` — that perturbed std/list's range-for desugaring
   caches) and route through `build_class_ctor_call_block` when
   a CONCRETE copy ctor exists. Skips when only a templated
   forwarding-reference ctor would match (`template<class U>
   refwrap(U&& u)`) — that fallback misfires by instantiating
   the template with `U = refwrap<int>` and producing self-
   referential storage.

Other shapes (CallExpr / cast / operator init) still hit the
generic bit-copy path; probing them at the VarDecl site would
have to be done without side effects on the
`callsite_target_` / `fn_ast_to_ir_` caches.

Additional safety adjustment in `src/semantics/desugar_range_for.cpp`:
the synthesised `__range` binding is now `auto&` (binding a
reference to the user's container) rather than plain `auto`
(value-init via copy ctor). Pre-CB-126 the value-init didn't
matter — bit-copy left internal pointers aliasing — but with
the new copy-ctor dispatch, a `list`-style class with a deep
copy ctor turned `__range` into an independent container and
per-element mutations through iterators no longer reached the
source. The `auto&` shape matches the standard
([stmt.ranged]).

Original report kept below for historical context.

---

`C<T> q = expr;` (copy-init form) doesn't run
the user-defined copy/move ctor body for class templates — fields
end up default-initialised. Direct-init `C<T> q(expr);` runs the
body. Same problem for `auto p = make_X(...)` where the rhs
returns by value and the user-side variable is initialised through
the copy-init path.

```cpp
std::shared_ptr<int> p(new int(42));     // direct-init, ctor body runs
std::shared_ptr<int> q = p;              // ❌ copy-init body skipped → q empty
std::shared_ptr<int> r(p);               // ✅ direct-init, refcount bumps
r = p;                                   // ✅ assignment operator body runs
auto s = std::make_shared<int>(5);       // ❌ auto deduction + copy-init temp
std::shared_ptr<int> t;
t = std::make_shared<int>(5);            // ✅ assign-from-rvalue body runs
```

Related but distinct from CB-116 (default-ctor body) and CB-122
(non-zero init-list values). This one is specifically about
copy/move ctor bodies under copy-init form.

### Std-side surface

- `shared_ptr<T>` / `weak_ptr<T>` users hit this when writing
  `shared_ptr<T> p = q;` or `auto p = make_shared<T>(…)`.
- Vector / list / etc. internally used to suffer from the
  `*p = T(args...)` path in `allocator_traits::construct` (the
  temp wouldn't carry state). Rewritten to direct field-assign.
- Related sub-case: `p = make_unique<T>(…)` (assign from rvalue
  returned by template factory) trips the picker into reporting
  `"function 'operator=' has no body"` — it dispatches to a
  partial-spec / deleted op= instead of the same-type move-assign.
  Same root cause: copy-init / copy-from-rvalue dispatch loses
  the class-template specialization. Workaround: bind the rvalue
  to a named temp and `static_cast<T&&>` move-assign through it.
- `p = nullptr` for class-template smart pointers — same picker
  failure mode ("operator= has no body"); dispatch picks up the
  `= delete` or a stub-body sibling instead of
  `operator=(nullptr_t)`. Workaround: `p.reset();`.

### Workaround

Use direct-init `C<T> q(expr)` for ctors, or default-construct +
assign: `C<T> q; q = expr;`.

---

## CB-127 — `(bool)x` explicit cast doesn't dispatch class-template `operator bool`

**Severity: LOW.** `if (x)` and `if (!x)` dispatch `operator bool`
correctly (CB-113 closed). But `(bool)x` / `bool b = x` / `bool b
= (bool)x` skips the conversion operator and yields `false` for a
non-empty class-template instance.

```cpp
std::shared_ptr<int> p(new int(42));
if (p) { ... }              // ✅ true
if (!p) { ... }             // ✅ false
bool b = (bool)p;           // ❌ b == false even though p holds a non-null ptr
```

### Std-side surface

Minor. Users rarely explicitly cast smart pointers to bool —
the `if (...)` shape covers the common case.

### Workaround

```cpp
bool b = !(!p);             // double-bang routes through CB-113-fixed path
// or
bool b = p.get() != nullptr;
```

---

## CB-128 — Placement-new `::new (void*) T(args...)` not supported

**FIXED 2026-05-24.** Placement-new parses and lowers for both
forms — scalar (`::new ((void*)buf) int(42)` / `new (buf) int(42)`)
and class (`::new ((void*)buf) X(args)` / `new (buf) X(args)`).

Golden coverage in `tests/unit/tree_interp/placement_new.in`.

Implementation:
- Parser (`src/parser/rules/new_delete.cpp`):
  - `GlobalNewPrefixRule` (new): fires on a `::` TokenPunct
    followed by `new` keyword and collapses the pair into a bare
    `new` TokenKw. Keeps the rule's first-kind narrow (TokenPunct
    + ScopeResolution only), so it doesn't perturb the driver's
    `kw_mask` narrowing on TokenPunct positions — earlier
    attempts at widening `NewExprRule`'s first-kind set to
    include TokenPunct broke `_sentinel = new Node;` parsing in
    std/list, which the separate-rule shape avoids entirely.
  - `NewExprRule` (existing): detects an optional `(place)`
    ParenExpr between `new` and the type, flags the resulting
    `NewExpr` with `is_pack=true, int_value=4`, and prepends the
    placement expression as the first child.
- Lowerer (`src/ir/lower_call.cpp::lower_new_expr`): for the
  placement marker, emits an `ExprBlock(Assign(*place, init),
  place_ptr)` for scalar pointees and `New(int_value=4,
  callee=ctor, children=[place_ptr, args...])` for class pointees.
- Tree-interp (`eval_new` int_value=4 branch): does not heap-
  allocate. Reinits the slot pointed to by the placement pointer
  to a default-constructed struct `Value`, then runs the ctor
  with `this` aimed at that slot. The tagged-value model can't
  reinterpret raw bytes, so the slot's prior payload (a `char`
  from the user's byte buffer) is replaced wholesale; the
  remaining cells of the buffer keep their byte payloads and go
  unused. Acceptable for V1.

Std-side cleanup (vector double-destroy hack, make_shared single-
alloc, variant/optional/any discriminated storage, allocator
construct/destroy split, `uninitialized_*` in `<memory>`) is now
unblocked.

Original report kept below for historical context.

---

```cpp
char buf[sizeof(int)];
int* p = ::new ((void*)buf) int(42);     // ❌ "unsupported statement kind"
struct X { int v; };
char buf2[sizeof(X)];
X* q = new (buf2) X{42};                 // ❌ same
```

### Std-side surface — this is the BIG one

Placement-new is the foundation of every container's allocation /
construction split per the standard:

- `allocator_traits<Allocator>::construct(a, p, args...)` should
  be `::new ((void*)p) T(forward<Args>(args)...)`. Without
  placement-new, cpplet falls back to `*p = T(args...)` — which
  requires `p` to already be a constructed `T` to assign to, so:
- `allocator<T>::allocate(n)` lowers to `new T[n]` (n
  default-constructed Ts) instead of `::operator new(n*sizeof(T))`
  (raw bytes). Default-ctor cost + double-destroy on `deallocate`
  (delete[] + explicit destroy = each element destructed twice).
- `vector` had to drop the explicit `destroy(p+i)` loop before
  `deallocate(_data, _cap)` to avoid double-destroy. Strictly
  non-conformant; works only because cpplet's allocator pairs
  `allocate` with `new T[n]`. A standard-conformant allocator
  would leak / UB.
- `shared_ptr` / `unique_ptr` can't allocate raw memory then
  construct in place — `make_shared<T>` is forced to two
  allocations (object + ctrl block) rather than the spec's single
  allocation.
- `std::vector<bool>` / `bitset` proxy-iterator construction also
  affected.
- `uninitialized_copy` / `uninitialized_move` / `uninitialized_fill`
  in `<memory>` — these are LITERALLY about placement-newing
  into raw memory; cpplet ships them as `throw 0`.
- `std::variant` discriminated-union storage — needs placement-
  new + explicit dtor to switch the active alternative. cpplet's
  variant keeps all alternatives resident as a workaround
  (std-departure documented in `<variant>`).
- `std::any` / `std::optional` proper storage — same.

### Workarounds employed so far

- vector: `_data[i] = x;` direct assign + skip explicit destroy
  loop. Couples cpplet's allocator to `new T[]` / `delete[]`.
- shared_ptr: separate ctrl-block allocation (2 allocations vs
  spec's 1).
- variant: all alternatives resident at once (`sizeof(variant)`
  is sum of all alternatives + tag, vs spec's max-of).
- list / forward_list / deque: nodes built via `new Node` (which
  default-constructs the value field), then `slot = v` via named
  ref (CB-125 workaround).

### Impact

Closing CB-128 would unlock:
1. Standard-conformant allocator semantics (proper allocate /
   construct / destroy / deallocate separation).
2. Removing the vector double-destroy hack and the deque slot-reset
   hack on pop/clear (they exist only because cpplet's allocator
   conflates allocation with construction).
3. Discriminated-union storage for variant / optional / any —
   removes the "all alternatives resident" std-departure in variant.
4. Single-allocation `make_shared<T>` per spec.
5. `uninitialized_copy` family in `<memory>`.
6. PMR allocator paths that route through `polymorphic_allocator`'s
   raw-byte interface.

This is foundational — most of the remaining std/ workarounds in
container-internals trace back to placement-new being missing.

---

## CB-129 — Function-pointer / function-type as template type argument fails

**Fixed 2026-05-25.** Three distinct bugs conspired to produce the
"unsupported statement kind" symptom; each landed in a different
phase of the compile pipeline.

### Root causes (all fixed)

1. **Parser: var-decl shape lost to func-call**
   (`src/parser/rules/func_call.cpp`). For
   `Holder<int(*)(int)> h(dbl);`, the inner `PointerType(FunctionType
   …)` template arg can't fold into a TemplateId in one parser pass
   — `template-id-typed` waits for the args to ripen. While the
   TemplateId is still unfolded, the children look like
   `[Holder, <, int(*)(int), >, h, (dbl), ;]`; func-call sees
   `[h, (dbl)]` and folds them into a CallExpr because its existing
   look-behind only deferred on already-folded `Type` siblings, not
   on the raw `>` token that closes a template-arg list.
   Fix: walk back from `>` to its matching `<` and defer when the
   slot before the `<` is a NameRef / QualifiedName. Restricted to
   declaration-scope parents (Root / NamespaceBody / Block /
   ClassBody); inside a `ParenGroup` (`if (y < 0 && x > foo())`),
   the `<` / `>` are comparison operators and func-call must
   continue to fold the call.

2. **IR: member-call doesn't recognise fn-ptr fields**
   (`src/ir/lower_call.cpp`). With the var-decl now folded, `h.f(21)`
   reached the IR lower with `cls = Holder<int(int)*>` and method
   name `f`. `find_method` looks for a method named `f` on the
   class; for our case `f` is a FIELD of type
   `Pointer(Function(int, int))`, so the lookup missed and the
   path placeholder'd "method not found".
   Fix: when `find_method` misses, try `find_field` for the same
   name. If found and the field's type is `Pointer(Function)`,
   build a FieldAccess chain onto the receiver, load the
   fn-ptr value, and emit a callee-less `Call` — the same shape
   `lower_call_expr` already uses for free function-pointer
   variables (`int (*fp)(int) = &f; fp(42);`).

3. **Canonical: `FunctionType` had no spelling**
   (`src/semantics/canonical_name.cpp`). The instance name for
   `Holder<int(*)(int)>` came out as `Holder<<expr>>` because
   `canonical::spell` had no case for `FunctionType`. Without a
   matching canonical, ir/lower_type lookups for the user's
   `Holder<int(*)(int)>` would miss the registered instance.
   Fix: spell `FunctionType` as `R(P1, P2, ...)` so the wrapped
   PointerType produces `int(int)*` for `int(*)(int)`. Note the
   spelling differs from C++'s source-level `int(*)(int)`
   declaration syntax — canonical names just need to be unique
   and consistent across the spell sites, not parser-compatible.

### Result

`Holder<int(*)(int)> h(dbl); h.f(21);` runs end-to-end. Golden test:
`tests/unit/tree_interp/cb129_funcptr_template_arg.in`. Also
unblocks user-side C-API resource-deleter patterns
(`unique_ptr<FILE, decltype(&fclose)>` shape, modulo the
template-ctor-in-partial-spec issue that CB-130's residual covers
separately).

### Std-side surface

- `std::unique_ptr<T, void(*)(T*)>` — function-pointer deleter
  (canonical C-API resource cleanup like `unique_ptr<FILE,
  decltype(&fclose)>`). Parser / IR / canonical are now ready; std
  consumers that route through `unique_ptr<T[]>` still need the
  CB-130 residual (template-ctor inside a partial spec).
- `std::function<R(Args...)>` — would still need a stubbed
  function-pointer wrapping shape, but the inner fn-ptr template
  arg now canonicalises and dispatches correctly.

---

## CB-130 — Partial template specialization member ops not dispatched

**Partial fix 2026-05-25.** The investigation found four distinct
parser / canonicalisation bugs that conspired to prevent partial-
spec member ops from dispatching. The original "subscript: base
has no type" symptom was downstream of the partial spec not even
registering against its primary in `std/memory`, which in turn was
downstream of a parser mis-fold triggered by surrounding code.

### Root causes (all fixed)

1. **`operator new[]` / `operator delete[]` parsing
   (`src/parser/rules/operator_name.cpp`).** The 3-token shape
   `[operator, new, [] ]` only matched the 2-token `operator new`
   rule; the trailing empty `[]` BracketGroup fell out and the
   lambda-expr rule subsequently claimed it as an empty capture
   list, mis-parsing the rest of the file. Required because
   `std/new`'s placement / sized / array-form overloads use
   `operator new[](...)` shapes. Fix: extend `operator-name` to
   peek a third slot for an empty BracketGroup after `new` /
   `delete`, record the array form via `punct_id = LeftBracket`
   alongside `keyword_id = New/Delete`. Dumper prints `operator
   new[]` / `operator delete[]`.

2. **`binary_op` eats the partial-spec head's `<`
   (`src/parser/rules/binary_op.cpp`).** In `template<class T>
   struct Foo<T[]>`, the binary-op rule ran on `Foo < T` (parent
   = NamespaceBody / Block; both sides are NameRefs) and folded
   them into `(BinaryOp < Foo T)`, stranding the trailing `[]>`.
   Fix: defer when the `<` is immediately preceded by a
   `struct/class/union` keyword. In that context the `<` opens a
   template-arg list, never a comparison.

3. **`array_type` rejects parent = Block
   (`src/parser/rules/array_type.cpp`).** A namespace body
   initially parses as `Block`; only later does `namespace_decl`
   fold the surrounding shape into `NamespaceBody`. The
   anonymous-array form's `prev_is_template_lt` parent whitelist
   omitted `Block`, so when `array_type` fired mid-fold on `T[]`
   inside `template<class T> struct Foo<T[]>` inside a namespace,
   the resolved-decl gate ran (template-params aren't pinned at
   parse time), `anon` flipped to false, and the trailing `[]`
   never folded. Fix: admit `Block` into the whitelist.

4. **`canonical::spell` doesn't know ArrayType
   (`src/semantics/canonical_name.cpp`).** Even with the partial
   spec correctly registered and instantiated, the instance
   registry stored `up<int[], default_delete<int[]>>` while the
   user's `up<int[]>` canonicalised to `up<<expr>, ...>` because
   the canonicaliser's `spell` lambda had no `ArrayType` case —
   it bailed and `instantiate.cpp`'s spell helper filled the
   position with `<expr>`. Fix: spell `ArrayType` as
   `<elem>[<size?>]`.

### Status

* Partial specs with **non-template ctors** work end-to-end:
  golden test `tests/unit/tree_interp/cb130_partial_spec_array_form.in`
  exercises `up<int[]>(new int[3])` → `p[0] = 10; p.get()`.

* **Template ctor inside a partial spec is now also fixed**
  (2026-05-25). The original "FieldAccess parent is not a struct
  value" symptom was downstream of `pick_constructor` picking
  the `unique_ptr(nullptr_t)` ctor (instead of the template ctor)
  via the AST-fallback "conservative score 1" path — that ctor
  body then ran `ptr_(nullptr)` and the subsequent `up[0]` access
  hit a null pointer.

  Two follow-up landings:

  - `infer_type` (`src/semantics/deduce.cpp`) recognises the
    `NewExpr` case: `new T(args)` / `new T[N]` infers to `T*`
    per [expr.new]/2. Without it,
    `deduce_template_args` couldn't see the arg type and
    `try_instantiate_ctor_template` failed silently.

  - `ctor_param_score` (`src/ir/lower_stmt.cpp`) recognises the
    `nullptr_t` alias shape (`NameRef` whose `resolved_decl` is
    a `UsingAliasDecl` whose target is `DecltypeExpr(NullPtrLit)`)
    and only accepts arg types compatible with the nullptr
    literal. Without this, the AST-fallback returned score 1 for
    any non-Struct, non-Int/Float/Bool arg type — including
    pointer args — and `pick_constructor` accepted the false
    match before `try_instantiate_ctor_template` could fire.

  Golden test `tests/unit/tree_interp/cb130_unique_ptr_array_form.in`
  exercises `std::unique_ptr<int[]> up(new int[4]); up[i] = …;
  up[i]; up.get();` end-to-end.

### Std-side surface

- `std::unique_ptr<T[]>` — array form: full construction,
  subscript, `get()`, and dtor work end-to-end.

---

## CB-131 — Namespace-scope function template with enum-class first arg + explicit template arg doesn't resolve

**Severity: MEDIUM.** A function template declared inside a named
namespace (`std`, or any user namespace), taking an enum-class-typed
first parameter, called with an explicit template argument from
outside that namespace — fails "call target unresolved." Same
template at global scope, OR called with ADL into the enclosing
namespace from outside, also fails. The body is fine; the picker
just doesn't reach it.

```cpp
namespace ns {
enum class byte : unsigned char {};
template<class IntType>
constexpr IntType to_integer(byte b) noexcept {
    return static_cast<IntType>(b);
}
}
int main() {
    ns::byte a{0xF0};
    int x = ns::to_integer<int>(a);   // ❌ "call target unresolved"
    return x == 0xF0 ? 0 : 1;
}
```

```cpp
// Also fails:
int x = to_integer<int>(a);   // unqualified, ADL into ns — same error
```

The same template at global scope (no namespace) works. A non-
template helper at namespace scope taking the same enum-class arg
also works. Template at namespace scope with a non-enum-class arg
works.

### Std-side surface

- `std::to_integer<I>(byte)` — entirely unreachable. Users have to
  write `static_cast<I>(b)` directly (which is what the function
  is spec'd to be).

### Workaround

```cpp
int x = static_cast<int>(b);   // exactly what to_integer is spec'd to do
```

---

## CB-132 — Brace-init temporary as binary-op operand for enum class

**Severity: LOW.** Passing an rvalue brace-init temporary of an
enum-class type as the RHS of an enum-class binary operator
reports "call target unresolved." The same op resolves when the
RHS is bound to a named local first.

```cpp
#include <cstddef>
int main() {
    std::byte a{0xF0};
    std::byte d = a & std::byte{0x33};   // ❌ "call target unresolved"
    return 0;
}
```

```cpp
// Works:
std::byte mask{0x33};
std::byte d = a & mask;                  // ✅
```

### Std-side surface

`<cstddef>::byte` chained-mask idiom — `b & std::byte{MASK}` is a
common pattern in user code. None of the std namespace itself
uses this shape; impact is purely user-facing.

### Workaround

Bind the temp to a named local: `std::byte mask{0x33}; b & mask;`.

---

## CB-133 — Chained `static_cast` + bit-op + comparison in if-condition

**Severity: LOW.** A multi-step expression combining a
`static_cast<int>(x)`, a bitwise op, and a comparison, all inside
an `if` condition, reports "unsupported statement kind."
Extracting each step into a named local works.

```cpp
#include <cstddef>
int main() {
    std::byte b{0x0F};
    std::byte f = ~b;
    if ((static_cast<int>(f) & 0xFF) != 0xF0) return 1;   // ❌ unsupported stmt
    return 0;
}
```

```cpp
// Works:
int fi = static_cast<int>(f);
int fmask = fi & 0xFF;
if (fmask != 0xF0) return 1;             // ✅
```

### Std-side surface

Hits any `<cstddef>::byte` masking expression in user code, and
generally any place a cast-derived intermediate is bit-masked
inline in an if-condition. Not blocking std itself.

### Workaround

Extract the cast result, then the bit-op result, into named locals
one step at a time.

---

## CB-134 — `from_chars` with trailing enum-class arg doesn't dispatch

**Severity: MEDIUM.** The float-parse `from_chars` shape with a
trailing `chars_format` arg (either defaulted or explicit) doesn't
resolve through the picker:

```cpp
#include <charconv>
int main() {
    const char* s = "1.5";
    double d = 0;
    auto r = std::from_chars(s, s + 3, d, std::chars_format::general);
    // ❌ "call target unresolved"
    return 0;
}
```

```cpp
// Works:
auto r = std::from_chars(s, s + 3, d);   // 3-arg form
```

The 3-arg form (no `chars_format`) resolves correctly. The 4-arg
form fails regardless of whether `chars_format` is declared with
a default (`chars_format = chars_format::general`) or as an
explicit parameter. The same shape affects `to_chars(...,
chars_format)` for floats.

### Std-side surface

- `std::from_chars(first, last, float|double|long double&,
  chars_format)` — entirely unreachable.
- `std::to_chars(first, last, float|double|long double, chars_format[, int])` —
  declared but picker can't reach them with explicit chars_format.

### Workaround

Use the 3-arg `from_chars(first, last, value)` form; cpplet's
strtod-based body always behaves like `chars_format::general` so
the result is the same.

---

## CB-135 — Member access via `this->` / unqualified on class template in nested template `operator()`

**Severity: MEDIUM.** Inside a nested template `operator()` body
on a class template, accessing class members via `this->member`
or unqualified `member` fails with "member-access on non-class
type" or "ambiguous or unresolved name." Member access works in
non-template member functions of the same class.

```cpp
template<class T>
class S {
    T val_;
public:
    S(T v) : val_(v) {}
    template<class U>
    bool operator()(U u) const {
        return val_ == u;           // ❌ "ambiguous or unresolved name"
        // return this->val_ == u;  // ❌ "member-access on non-class type"
    }
};
```

```cpp
// Works: non-template member fn can access `val_`.
bool eq(T u) const { return val_ == u; }
```

### Std-side surface

- `std::default_searcher::operator()` — body can't reach pattern
  bounds; forced to expose `pat_begin`/`pat_end` accessors and
  implement the search loop in the free `search()` instead.
- `std::boyer_moore_searcher::operator()` / 
  `std::boyer_moore_horspool_searcher::operator()` — same.
- Any iterator-adapter operator-template body that reads its
  own state.

### Workaround

Expose state as `const`-accessor methods; do the actual work in
a free function that calls the accessors. Or move the logic into
a non-template member fn that the operator-template forwards to
(if the template params aren't needed inside the body).

---

## CB-136 — Placement-new zero-arg form doesn't default-init

**FIXED 2026-05-24.** Empty-init shapes (`T()`, `T{}`, `T(no args)`)
now lower correctly for both scalars and class types.

Implementation (`src/ir/lower_call.cpp::lower_new_expr`, placement
branch):
- The init slot for `T()` / `T{}` arrives as an empty
  `ParenGroup` / `Block` / `ArgList` / `ParenExpr`. The lowerer
  detects all four shapes via an `empty_init` flag and routes
  them to a value-init path instead of trying to lower an init
  expression.
- Scalar / pointer pointee: emit
  `ExprBlock(Assign(*place, 0), place_ptr)` — synthesised zero
  rvalue typed to the pointee (`IntConst 0` for ints / pointers,
  `BoolConst false`, `FloatConst 0.0`). Matches the standard's
  value-init = zero-init for scalars.
- Class pointee with no matching ctor (the implicit-default case
  — `struct X { int v; };` carries no Function decl for the
  synthesised default ctor): emit
  `New(int_value=4, callee=nullptr, [place])`. eval_new sees the
  null callee and just reinits the slot to a default struct
  Value, no body call.

Std-side workaround in `construct_at`'s zero-arg branch can be
unwound on a follow-up; the direct `::new (p) T()` form now works.

Golden: `tests/unit/tree_interp/placement_new.in` (covers
`int()`, `int{}`, `Plain()`, `Wrap<int>()`).

Original report kept below for historical context.

---

Post-CB-128, `::new (p) T(arg1, arg2, ...)`
(any non-empty pack) works correctly for both scalar and class T.
The zero-arg / default-init forms still fail:

```cpp
struct X { int v; };
int main() {
    char buf[16];
    X* p = ::new ((void*)buf) X();   // ❌ "placement-new: no matching ctor"
    int z = 99;
    int* q = ::new ((void*)&z) int();   // ❌ "unsupported expression kind"
    int* r = ::new ((void*)&z) int{};   // ❌ "unsupported expression kind"
    return 0;
}
```

Class with explicit default ctor — same. Brace-init form
(`T{}`) — same.

### Std-side surface

- `construct_at(p)` (zero-arg) — forces an `if constexpr
  (sizeof...(Args) == 0)` branch that routes through a local
  default-construct (`T tmp = T(); *p = tmp;`).
- Every allocator / container path that wants placement-new-default
  on a freshly-allocated slot — must default-construct via local
  or via `construct_at(p)` (which itself uses the workaround).
- `make_shared<T>()` (no args) — same restriction.

### Workaround

```cpp
T tmp = T();
*p = tmp;
// instead of
::new (p) T();
```

---

## CB-137 — Placement-new on class-template TemplateId doesn't find ctors

**FIXED 2026-05-24.** Both shapes now work — TemplateId at the
new-type position AND the picker-side fallback when no ctor is
materialised:

1. **Parser (`src/parser/rules/new_delete.cpp`, CB-68-style
   branch)**: extended `call_for_new`'s head-kind check to accept
   `TemplateId` and `QualifiedName` in addition to `NameRef`. The
   CallExpr that the parser folded `Wrap<int>(w)` into used to be
   rejected because its head was a TemplateId — now it lifts the
   shape into a NewExpr (type = TemplateId, args = ArgList).

2. **Lowerer
   (`src/ir/lower_call.cpp::lower_new_expr`, placement branch)**:
   when `pick_constructor` returns null but `arg_irs.size() == 1`
   and the arg's type matches the destination class, emit
   `ExprBlock(Assign(*place, arg), place_ptr)` — the implicit-
   copy fallback. The tagged-value `Assign` replaces the cell's
   payload wholesale with the arg's struct ValueList, morphing
   the `char` cell into a struct. This covers
   `Wrap<int>(w)` (TemplateId new-type) and the
   `using W = Wrap<int>;  W(w)` alias variant uniformly — both
   end up with a `Wrap<int>` Class on the lowerer side whose
   methods list lacks a synthesised copy ctor.

Std-side: CB-128 + CB-125 + CB-136 + CB-137 together unblock the
container-internals refactor. `list` / `vector` / `make_shared` /
`variant` / `optional` / `any` can route through
`::new (place) T(args)` for class-template T without the
named-ref / 2-alloc / all-alternatives-resident workarounds.

Golden: `tests/unit/tree_interp/placement_new.in`'s
`class_template()` exercises all three TemplateId / alias /
unqualified shapes.

Original report kept below for historical context.

---

Post-CB-128 placement-new works for non-template
class types (`X`, `Cell`, `Item`). Once the new-type is a class-
template specialisation (`Wrap<int>`, `shared_ptr<int>`, `string`,
etc.) it fails:

```cpp
template<class T> struct Wrap { T v; };
int main() {
    Wrap<int> w;
    Wrap<int>* p = ...;
    ::new ((void*)p) Wrap<int>(w);   // ❌ "unsupported statement kind"

    using W = Wrap<int>;
    ::new ((void*)p) W(w);           // ❌ "placement-new: no matching ctor"

    return 0;
}
```

Same shape inside a template function body where `T` is bound to
a class template at the call site silently no-ops (the lowerer
emits the placement-new but the ctor body doesn't run, so the
slot stays default-constructed).

The first form ("unsupported statement kind") is parser/lowerer-
side — the new-type position doesn't accept a TemplateId. The
second form (alias-typedef workaround) is picker-side — the
compiler-generated copy/move ctors of a template specialisation
aren't in the candidate set that placement-new consults.

### Std-side surface — blocks the bulk of the CB-128 refactor

- **`list` / `forward_list` / `deque` / `unordered_*` node assigns**:
  can't use `::new (&nn->val) T(v)` when T is a class template;
  must keep the CB-125 named-ref workaround.
- **`vector<T>` for class-template T**: can't switch to raw-byte
  allocator + placement-new construct; must keep `new T[n]` +
  assign + skip-destroy departure.
- **`make_shared<T>` single-allocation**: needs placement-new T
  in the combined buffer — blocked.
- **`variant<T0, T1, ...>` discriminated union**: needs placement-
  new on whichever alternative is active — blocked.
- **`optional<T>` / `any` aligned storage**: same.

Effectively, **CB-128 alone doesn't unlock the std-side refactor**
for class-template Ts. CB-137 is the gating fix. CB-128 still
helps for non-template Ts (proxy-iterator construction etc.) and
for the `construct_at(p, args...)` API itself.

### Workaround

Keep the existing departures:
- Named-ref `T& slot = nn->val; slot = v;` for node assigns (CB-125 path)
- 2-allocation `make_shared` (object + ctrl block separately)
- All-alternatives-resident `variant`
- Direct-storage `optional` / `any`

---

## CB-138 — Explicit template arg on member template fn doesn't dispatch

**Severity: MEDIUM.** `obj.fn<I>(args)` where `fn` is a member
template (typically with first arg being a non-deducible NTTP or
class) reports "unsupported statement kind." Same with the
`obj.template fn<I>(args)` disambiguation syntax. Non-templated
member wrappers work; non-member templates with explicit args
also work; only the member-template + explicit-template-arg
combo on the call site is blocked.

```cpp
struct X {
    template<int I, class T> int emplace(T v) { return I + v; }
};
int main() {
    X x;
    return x.emplace<5>(7);             // ❌ "unsupported statement kind"
    // also: x.template emplace<5>(7);  // ❌ same
}
```

### Std-side surface

- `std::variant::emplace<I>(args...)` / `emplace<T>(args...)` —
  the canonical spec API. cpplet ships per-arm `emplace0` /
  `emplace1` workarounds.
- `std::tuple` `get<I>(t)` member form (the namespace-scope free
  `std::get<I>(t)` works).
- `std::any::emplace<T>(args...)` (also gated on the bigger
  fn-ptr-in-struct blocker).

### Workaround

Per-arm non-templated wrappers (`emplace0`, `emplace1`, ...) that
each placement-new the corresponding alternative. Or expose the
operation as a free function that takes the explicit-template arg
in a position the picker can resolve.

---

## CB-139 — Calling `operator()` on a class-template arg inside a template fn body

**Severity: HIGH.** Inside a template function body, calling `g()`
where `g`'s type is a template-class specialisation passed through
the template parameter fails ("call target unresolved" / "call
callee shape not yet lowered"). Non-template-class engine types
(plain `struct E { unsigned operator()(); }`) work; once the engine
is a class template (e.g. `mt19937 = mersenne_twister_engine<...>`)
the call doesn't lower.

```cpp
template<class T> struct W { unsigned operator()() { return 42; } };
template<class URBG> unsigned f(URBG& g) { return g(); }
int main() {
    W<int> w;
    return f(w);   // ❌ "call target unresolved"
}
```

```cpp
// Also fails:
template<class URBG> double gen(URBG& g) {
    auto v = g();   // ❌ for v = mt19937()
    return 0.0;
}
```

### Std-side surface

- **`<random>` distributions**: every `operator()(URBG&)` body calls
  `g()` to draw raw bits. Blocked for all distributions since the
  spec engines (`mt19937`, `minstd_rand`, `default_random_engine`)
  are class templates.
- **`<random>::generate_canonical`** — same blocker.
- Any other template fn that takes a template-class engine /
  callable and invokes its `operator()` from a template body.

### Workaround

None standard-conformant. Distributions in cpplet stay `throw 0`
until this closes.

---

## CB-140 — Namespace-scope template class + template member fn + member access

**Severity: HIGH.** Inside a template member function body of a
class template that lives in a non-global namespace, accessing the
class's own state — direct field, `this->field`, accessor method,
or class-scope qualified name — all fail. Removing the enclosing
namespace makes the exact same shape work.

```cpp
namespace foo {
template<class IntType>
class D {
public:
    D(IntType x, IntType y) : lo_(x), hi_(y) {}
    IntType a() const { return lo_; }
    template<class G> IntType gen(G& g) {
        return lo_ + (IntType)(g() % (hi_ - lo_ + 1));
        // ❌ "ambiguous or unresolved name" at lo_/hi_
        // also fails: this->lo_, D::lo_, a()
    }
private:
    IntType lo_, hi_;
};
}
```

The same `class D { ... }` at global scope works. CB-139's fix
unblocked the `g()` call but state access inside the same body is
still gated.

### Std-side surface

- **`<random>` distributions**: every `operator()(URBG&)` body
  reads distribution state. Even though `g()` itself dispatches
  post-CB-139, the body can't access `lo_/hi_`, `mean_/stddev_`,
  `lambda_`, etc. All distributions stay `throw 0`.
- Any class-template-of-template-member combination in `std`
  namespace that reads instance state during a templated call.

CB-135 covers a similar shape inside a nested `operator()` (where
the member access fails because the inner template scope can't see
the outer class fields). CB-140 is the namespace-of-template-class
flavor where the OUTER class member fn template can't see its own
state.

### Workaround

None standard-conformant. Lift the class out of the namespace
(non-conformant) or restructure with all logic in free templates
that take state by value (non-spec API).
