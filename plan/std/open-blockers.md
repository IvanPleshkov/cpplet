# Open compiler blockers (CB-187+)

Active tracker for tree-interp / resolver limitations the std-
implementation session is currently working around. Companion files
(archived):

- [`compiler-blockers.md`](compiler-blockers.md) — CB-1..CB-111.
- [`open-blockers-cb112-cb140.md`](open-blockers-cb112-cb140.md) —
  CB-112..CB-140 (all resolved).
- [`open-blockers-cb141-cb186.md`](open-blockers-cb141-cb186.md) —
  CB-141..CB-186 (nearly all resolved; the open subset was migrated
  verbatim into this file with the original CB IDs preserved).

**Per project rules:** the std side does NOT route around these
with non-conformant hacks. Bodies stay `throw 0;` or
correct-but-blocked code until the compiler session lifts the
limitation. Repros below all fail against the current binary.

**Naming:** new CB IDs start at **CB-187**. Pre-existing IDs migrated
from the archive (CB-97, CB-105, CB-145, CB-178, CB-183) keep their
original numbers so `.skip` files and commit-message links still
resolve.

## Index

| ID | One-line | Severity |
|----|----------|----------|
| ~~[CB-97]~~ | ~~`using T = typename trait<It>::value_type; T()` value-init through pointer alias.~~ **Resolved 2026-05-31** in [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp). The CB-29 / CB-60 functional-cast branch only ranged over Int / Float / Bool aliases, so a using-alias chain that resolved to a pointer type (`iter_traits<T>::value_type` for `T = int*` via the primary `{ using value_type = T; }` spec, or any std-side `using` chain peeling to `T*`) fell through to `Placeholder "call target unresolved"`. Extended the value-init switch to also accept `TypeKind::Pointer` and emit `NullPtrConst` of the resolved type. Bool / Int / Float paths unchanged. The std-side `__init(T*)` helper workaround can be retired at leisure — the canonical alias spelling now lowers. Golden: `cb97_using_alias_value_init.in`. | — |
| ~~[CB-105]~~ | ~~`vector::insert(pos, ptr, ptr+n)` mis-picks the `(size_type, const T&)` overload through three coupled layers of broken machinery.~~ **Resolved 2026-05-31** in three commits:<br>1. **CB-165** (28-05) — `pick_constructor` started rejecting pointer→arithmetic conversions.<br>2. **Constraint-eval slice** ([`src/semantics/constraint.cpp`](../../src/semantics/constraint.cpp)) — the TemplateId branch of `evaluate_constraint` used to silently treat every non-concept TemplateId as a concept that returned `satisfied=true`, so `!is_integral_v<…>` flipped to `false` and the template overload got rejected. Now substitutes the TemplateId against the live mapping, runs `fold_variable_templates`, and folds the resulting `__is_integral(T)` intrinsic to a `BoolLit`. Golden: `cb105_var_template_in_constraint.in`.<br>3. **Trait-chain alias slice** ([`src/semantics/overload.cpp::rank_template_candidate`](../../src/semantics/overload.cpp)) — when the substituted param type stays a `NameRef` (instance's `using const_iterator = const_pointer;` alias decl), the CB-55 wildcard never fired because the QualifiedName probe only looked at the surface tree. Extended: when the first conversion-rank pass returns `Incompat`, peel up to 8 levels of UsingAliasDecl / TypedefDecl and either re-detect the `QualifiedName + TemplateId` wildcard shape on the peeled tree OR re-rank the arg against the fully-peeled concrete type. Covers both `const_iterator → typename trait<A>::pointer` and `const_iterator → const T*` chains. Golden: `cb105_trait_chain_iterator_alias.in`. | — |
| ~~[CB-145]~~ | ~~No stable per-template-instantiation tag (approach A).~~ **Resolved 2026-05-31** in [`src/backends/cps_interp/cps_interp.cpp`](../../src/backends/cps_interp/cps_interp.cpp). Root cause: the original CB-145 fix routed `Variable::is_static` slots through `tree_interp.cpp::static_locals_`, but the tree_interp backend was removed in the 2026-05-30 "new tree" commit and the static-locals handling never landed in `cps_interp.cpp` — the substituted fn-template body lowered the `static` flag correctly but the interp ignored it. Fix: ported the static-locals discipline — added `Shared::static_locals` (stable cell keyed by `Variable*`) + `Shared::static_inited` (gates init exactly once) + a `static_slot()` helper; modified `var_slot()`, the `VarDecl` handler, and the `KVarBind` continuation to route static vars through Shared. Repeated calls to the same `tag<T>()` now return the same address; distinct `T`s get distinct addresses (each instance has its own `Variable*`). Golden: `cb145_per_t_static_local.in`. | — |
| ~~[CB-178]~~ | ~~Class-template instantiator drops methods with multiple unnamed params.~~ **Resolved 2026-05-31** in [`src/parser/rules/multi_decl.cpp`](../../src/parser/rules/multi_decl.cpp). Root cause: `multi-decl` rule fired inside a function ParenGroup on the `T d, O, O` shape — splitting `T d` off as a VarDecl plus a trailing `T O` synthesised re-emission — before `param-list` could fold the whole list. The synthesised malformed ParenGroup then propagated into the class body via substitution; `--dump-instance-symbols A<int>` showed the two unnamed `O` params dumped LOOSE at class scope as `Decl Variable` entries, with the method itself gone. Fix: widen the ParenGroup-context bail-out so `multi-decl` refuses to split whenever any sibling is a compound-type node (`ReferenceType` / `PointerType` / `ArrayType` / `MemberPointerType` / `FunctionType` / pre-folded `ParamDecl`). Those nodes only appear in type position, so their presence is an unambiguous param-list signal. The `std/atomic` "name the params" workaround can be reverted at leisure. Golden: `cb178_unnamed_param_class_template.in`. | — |
| ~~[CB-183]~~ | ~~Variadic `std::thread` ctor — pack-capture closure body not lowered.~~ **Resolved 2026-05-31** in [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp). Two coupled fixes in `synthesize_for_lambda` / `synthesize_pack_capture_closures`: (1) non-pack captures (`[f, args...]` → `f` is non-pack, `args...` is pack) were ignored — only the pack entries became closure fields, so the per-instance closure class had `args_0`, `args_1`, … but no `f`, and the body's `f(args...)` lowered to `Placeholder "call target unresolved"`. Fix: walk `caps.children` in source order and emit fields for BOTH shapes; the order matches the LambdaExpr capture list so the post-instantiation `Construct` call (built from the primary closure's field layout) hands arguments to the right slots. (2) The 0-arg case (`wrap(f)` with empty `Args...`) bailed at the `if (pack_groups.empty()) return false;` gate even though the LambdaExpr still had a non-pack `f` capture that needed per-instance synthesis. Fix: dropped the early bail; the non-pack walk handles it. The `std/thread` explicit-arity 0/1/2/3 workaround can be reverted at leisure. Golden: `cb183_pack_capture_closure_non_pack_field.in`. | — |
| [CB-187](#cb-187--parser-templateid-with-functiontype-arg--reference-suffix-doesnt-fold-in-expression-position) | **Partial fix 2026-05-31**: `F<int(int)>` now folds to TemplateId at decl-scope ([`src/parser/rules/template_id_typed.cpp`](../../src/parser/rules/template_id_typed.cpp) — added FunctionType / ArrayType / QualifiedName to the `has_unambig_type` set). `reference_type` now accepts `[<, TemplateId, &&, >]` shapes ([`src/parser/rules/reference_type.cpp`](../../src/parser/rules/reference_type.cpp) — relaxed the op-precedence guard when the left context is `<` opening a template-arg list and `t` is a TemplateId). **Still open**: the actual `static_cast<F<int(int)>&&>(x)` shape inside `tests/std/functional/function_basic.in` case 13 doesn't fully fold because the rule dispatcher's restart-skip doesn't bring `reference_type` back into the candidate set after `template_id_typed` produces a TemplateId inside the static_cast's `<...>` brackets. The downstream `F<int(int)>* p;` shape has the same dispatcher-ordering problem — TemplateId forms but unary-`*` / `binary-*` race past it before `pointer_type` retries. Workaround: use `std::move(m)` (CB-188 closed; `std::move` parses and dispatches the move ctor cleanly), or factor the type through a `using` alias. | medium |
| ~~[CB-188]~~ | ~~VarDecl init from Call returning Reference skips move/copy ctor.~~ **Resolved 2026-05-31** in [`src/ir/lower_stmt.cpp`](../../src/ir/lower_stmt.cpp). Extended the CB-126 same-class forwarding branch in `lower_var_decl` with a parallel CallExpr arm: when `infer_type` on the RHS yields `Reference(T)` and T matches `v_ptr->type->class_def`, route through `build_class_ctor_call_block` so `pick_constructor` selects the right ctor. The canonical `T m2 = std::move(m);` shape (and any factory returning `T&`/`T&&`) now dispatches the move/copy ctor cleanly. Caveat: cpplet's IR models both `T&` and `T&&` as `Reference(T)`, so classes with BOTH `T(const T&)` and `T(T&&)` defined still hit the picker's ambiguity — the move ctor wins by current scoring tie-break, which silently picks the wrong overload for `const T&`-returning calls (`std::cref(s)` style). Tracking that residual edge as a separate item if it surfaces in std code. Golden: `cb188_move_from_call_returning_ref.in`. | — |

---

## CB-105 — `vector::insert(pos, ptr, ptr)` — still blocked on trait-chain alias deduction

**Severity: HIGH.** **Status:** two of three layers fixed; one
remaining gap blocks the full canonical shape.

Three independent layers stacked up here:

1. **CB-165 (closed 2026-05-28)** — `pick_constructor` rejecting
   pointer→arithmetic conversions so the `(size_type, const T&)`
   overload doesn't claim the call.
2. **CB-105 var-template constraint slice (closed 2026-05-31)** —
   `requires (!is_integral_v<InputIt>)` now folds correctly. Fix in
   [`src/semantics/constraint.cpp`](../../src/semantics/constraint.cpp):
   the TemplateId branch of `evaluate_constraint` used to dispatch
   *every* non-concept TemplateId through `eval_concept_id`, which
   silently returns satisfied=true when `lookup_concept` finds
   nothing. The negated form then flipped the verdict to
   "unsatisfied", and the template overload was rejected before
   ranking. The fix substitutes the TemplateId against the live
   mapping, runs `fold_variable_templates` on the result, and folds
   the resulting `__is_integral(T)` intrinsic to a `BoolLit`. The
   minimal repro (simple class template with concrete
   `using const_iterator = const T*`) now dispatches `insert<int*>`
   correctly. Golden: `cb105_var_template_in_constraint.in`.
3. **Remaining (open)** — full `std::vector<int>::insert(ptr,
   ptr)` still picks the wrong overload because the picker's
   template-arg deduction can't unify the `const_iterator pos`
   param with a `const int*` arg when `const_iterator` is defined
   through the `typename allocator_traits<Allocator>::const_pointer`
   alias chain. Without the deduction step succeeding the template
   candidate is rejected as `kRankIncompat`, and `find_method`
   falls back to first-name-and-arity-matching candidate (the
   non-template). Replicates with a hand-rolled `template<class T,
   class A> struct vec { using pointer = typename trait<A>::ptr; … };`
   shape — the moment `const_iterator` routes through a
   `typename trait<...>::member` alias, the picker stops finding
   the template overload viable.

**Repro:**
```cpp
#include <vector>
int main() {
    int arr[3] = {1, 2, 3};
    std::vector<int> v;
    v.insert(v.begin(), arr, arr + 3);
    return v.size() - 3;
}
// → cps-interp: unsupported pointer binary op
```

**Std surface blocked.** The canonical `vector::insert(it, first,
last)` for raw-pointer ranges, and any `assign(first, last)` /
`vector(first, last)` ctor that walks two pointer iterators. The
constraint slice unblocks classes that don't route their
iterator typedefs through `allocator_traits` (e.g. `inplace_vector`,
small-buffer-optimised containers).

**Likely fix area for the remaining gap:** `deduce_pattern` /
`alias_target_type` in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
when the param is a `NameRef` resolving to a `using-alias` whose
target is itself a `typename TemplateId::member` chain — needs to
resolve the chain through the class instance's introduced_scope
before comparing against the concrete arg type.

---

## CB-187 — Parser: TemplateId with FunctionType arg + reference suffix doesn't fold in expression position

**Severity: MEDIUM.** Discovered while finishing CB-183.d
(`std::function<R(Args...)>` runtime path). The shape

```cpp
template<class> struct F {};
int main() {
    F<int(int)> a;
    F<int(int)>* p = nullptr;                            // ❌ doesn't parse
    F<int(int)> b = static_cast<F<int(int)>&&>(a);       // ❌ doesn't parse
    return 0;
}
```

leaves the tokens after `F<int(int)>` un-folded — the parser drops
out of declaration / cast parsing and treats the trailing
`* p = …` / `&& > (a)` as bare TokenPunct nodes. AST dump:

```
(TemplateId (NameRef F) (TemplateArgList (FunctionType ...)))
(TokenPunct &&)
(TokenPunct >)
(ParenExpr ...)
```

Same TemplateId+suffix works when the inner template-arg is a
non-function type (`F<int>* p;` parses fine). The combination of
`FunctionType` inside a TemplateId + a reference / pointer
declarator-suffix in expression-position is what breaks.

**Std surface blocked.** `tests/std/functional/function_basic.in`
case 13 (`std::function<int(int)> m2 = static_cast<std::function<int(int)>&&>(m);`),
and any analogous shape that needs to spell a templated callable
type explicitly with `&` / `*` / `&&`.

**Workaround.** Use `std::move(m)` (parses cleanly and dispatches
the move ctor correctly after the CB-188 fix), or a `using` alias
(`using FN = std::function<int(int)>; FN m2 = static_cast<FN&&>(m);`
— the alias-based form parses).

**Likely fix area:** the reference-type rule's precedence guard
(`prev` `<` of TemplateId is treated as comparison) or the named-cast
rule's type-position acceptance set.

