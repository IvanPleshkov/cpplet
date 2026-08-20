# cpplet bug & gap tracker (driven by cppreference test sets)

Source of truth: the cppreference test corpus at
[`cpplet-cppreference-tests`](../../cpplet-cppreference-tests). Each
report under `report/<set>/files.txt` lists the test paths in that
set; this document groups the failures by **root cause** rather than
by report so a single fix can retire multiple entries.

**Legend**:
- ✅ closed (root fix landed; some downstream layers may still block
  the end-to-end test from passing)
- 🟡 partial (some shape works, broader form still blocked)
- ❌ open
- 🚧 in progress

The per-set breakdown lives in [Pass counts](#pass-counts) — read the
methodology note at the top of that section before quoting a number
from it.

The "Locale" column of the older tables names the file as of the fix.
Where that file has since moved, the link points at today's location
— notably the tree-walking `src/backends/tree_interp/tree_interp.cpp`,
retired in favour of [`src/backends/cps_interp/cps_interp.cpp`](../src/backends/cps_interp/cps_interp.cpp).

---

## Pass counts

> **Methodology note — the mode named below does not exist (#278).**
> This section used to open with "Mode: `--parse-only` (compile gate
> only; runtime/iostream samples count as 'passing' once the snippet is
> fully parsed, instantiated and tree-IR lowered)". cpplet has never had
> that flag: `cpplet --parse-only x.cpp` prints
> `cpplet: unknown option --parse-only` and exits 2 (option table:
> [`src/main.cpp:142`](../src/main.cpp)). So the numbers in this section
> cannot be reproduced as documented, and nothing committed here
> reproduces them at all — the corpus lives in the sibling
> `cpplet-cppreference-tests` checkout, no runner script is committed in
> this repo, and at audit time that repo's own README said runner
> scripts only "(eventually)" live there (#295). Everything below is a
> **dated snapshot of an external, ad-hoc measurement**, not something
> you can re-run.

What a "compile gate" means with today's binary, if you re-measure:
`cpplet --dump-tree-ir -I std <snippet>` runs the whole
`Compiler::run_pipeline` through IR lowering and stops. It exits 1 when
the lexer, one of the two parser fatals, or a `validate_*` pass reported
an error, and 0 otherwise — which is a **much weaker signal than a
pass**, in both directions:

- a construct the parser rules never fold exits 0 with no diagnostic and
  the raw tokens still in the tree — `struct S { int a }` (missing `;`)
  dumps `(Root (TokenKw struct) (NameRef S) (ClassBody …) (FuncDef …))`
  and exits 0;
- a `Placeholder` left in the IR also exits 0. The placeholder is
  *created* during lowering ([`src/ir/lower_expr.cpp:1421`](../src/ir/lower_expr.cpp))
  but only *reported* when the interpreter walks onto it
  ([`src/backends/cps_interp/cps_interp.cpp:3714`](../src/backends/cps_interp/cps_interp.cpp)).
  `tests/unit/tree_interp/var_template_self_recursion_no_hang.in` passes
  the gate and then fails under `--execute` with
  `cps-interp: expression kind not yet supported: Placeholder`.

That second point also means the tables below were **not** all produced
in one mode: `placeholder hit: …` and `tree-interp: …` lines (and the
`P1-tree-interp-*` bucket names) only exist at `--execute`, so the
error distribution comes from run-mode output while the 559/624
headline claims a compile gate.

The report directory was regenerated against a newer cpplet baseline.
The categorised buckets only enumerate the *remaining* failing tests
— previously-listed tests that now pass simply drop out of the
buckets, so direct bucket comparisons across regenerations are not
meaningful.

Focused subset (`tests/cpp/{types,concepts,utility,io}`) as recorded on
2026-05-18: **559 / 624 ≈ 90 %** *at the compile gate*. Full-corpus
snapshot from earlier in that session interrupted at 2050 / 3602 with
**1777 pass / 273 fail** (~87 %), same gate.

> **Never quote the 90 % without this line (#279).** The same corpus
> under `--execute` — i.e. counting a snippet only when it actually
> runs and exits 0 — scored **42 / 398 ≈ 11 %** on the
> `types+utility+concepts` part of that focused subset when the
> 2026-06-08 audit measured it
> ([`docs/audit-2026-06-08.md:620`](audit-2026-06-08.md)). The `io`
> part (226 tests) was not executed; even at a hypothetical 100 % it
> would cap the focused subset at ~43 % run-mode, not ~90 %. The two
> numbers are ~9× apart because they measure different things, and the
> smaller one is the one a reader means by "passing". Neither is
> re-runnable from this repo — see the methodology note above.

Per-bucket failures left in that regenerated report — a 2026-05-18
snapshot, never refreshed. A newer corpus run (2026-08-09/08-10) was
recorded only in the tracker, not written back here: #494 (67
static_asserts a conforming compiler proves true), #495 (46 ranges
snippets), #496 (6 negative snippets accepted — this table's
`P3-compile-fail-accepted` row says 8), #595 (~24 POSIX/C shim gaps).

| Set | Failing tests left | Currently passing | Last verified |
|---|---|---|---|
| P0-cpplet-crash | 1 | 0 | 2026-05-18 |
| P1-consteval-eval-fail | 2 | 0 | 2026-05-18 |
| P1-tree-interp-placeholder | 91 | 2 | 2026-05-18 |
| P1-tree-interp-uninit | 3 | 0 | 2026-05-18 |
| P2-constexpr-related | 2 | 0 | 2026-05-18 |
| P2-static-assert-stricter | 53 | 2 | 2026-05-18 |
| P3-compile-fail-accepted | 8 | 0 | 2026-05-18 |

The aggregate error distribution (top 20 categories across all sets).
Most of these lines are `--execute` output, not compile-gate output —
see the methodology note above:

| Count | First-line error |
|---|---|
| 41 | `static_assert failed` (concept/trait evaluated to wrong value) |
| 22 | `placeholder hit: member-call on non-class type` |
| 20 | `placeholder hit: call target unresolved` |
| 9 | `placeholder hit: unsupported expression kind` |
| 8 | `placeholder hit: qualified-name: unresolved` |
| 8 | `compiled but should not have` (P3 inverted expectations) |
| 6 | `placeholder hit: qualified-name expression: unsupported decl kind` |
| 6 | `placeholder hit: call callee shape not yet lowered` |
| 6 | `placeholder hit: ambiguous or unresolved name` |
| 5 | `placeholder hit: multi-element brace-init not yet supported` |
| 2 | `tree-interp: uncaught throw in constexpr evaluation` |
| 2 | `placeholder hit: unsupported template-id expr` |
| 2 | `placeholder hit: subscript: base has no type` |
| 2 | `placeholder hit: sizeof: type unresolved` |
| 2 | `error: consteval function call could not be evaluated` |

---

## Recently closed root fixes (chronological)

Each entry is a **root cause** that was landing — the affected
cppreference end-to-end count is in parens. Most fixes ripple
through many tests but don't immediately flip them to passing
because downstream layers (class object support, partial-spec
picker, …) still block.

### 2026-05-19

| # | Root | Locale | Status |
|---|---|---|---|
| 99 | Two coupled fixes that together get **CTAD + class templates with default args** all the way down to instance materialisation — `std::vector v{1, 2, 3}` now produces `vector<int, allocator<int>>` at the IR layer (the runtime ctor still throws because std/vector's body is a stub, but the type machinery is correct). **Update 2026-08-15 (#280):** std/vector's bodies are real now, but this CTAD spelling deduces `vector<int, int>` as measured today — the defaulted `Allocator` binds to a brace element because the element-wise ctor competes with the `initializer_list` one; tracked as [#710](https://github.com/IvanPleshkov/cpplet/issues/710). (a) Parser: `brace-construct-expr` accepted `>>` (`RightShift` punctuator) as an expression-introducer alongside other binary-op puncts. That let it fire on `Foo<A<int>> v{init}` BEFORE the inner `A<int>` template-id-typed had folded — eating `v{init}` as `CallExpr(v, InitList)` and orphaning the outer template-id. The shape never reached `var-decl`. Excluded `RightShift` for the same reason `>` / `>=` were already excluded (they're the template-arg-list closer). (b) Semantics: `apply_ctad`'s implicit-ctor / aggregate / explicit-guide result builders previously skipped class-template params with defaults that weren't directly bound during deduction, emitting a partial `TemplateArgList`. Downstream `instantiate.cpp::build_mapping` requires `args.size() == params.size()` for non-pack templates, so a 1-arg `vector<int>` couldn't bind against the 2-param primary `template<class T, class Allocator = allocator<T>>`. The instance never materialised. `apply_ctad` now emits the param's default-arg expression itself (deep-copied from the primary's `TemplateParamList` entry) for each undeduced default param; the existing `substitute` then rewrites the embedded `T` references with the bound type. Test: [`template_default_arg_ctad`](../tests/unit/tree_interp/template_default_arg_ctad.in). | [src/parser/rules/brace_construct_expr.cpp](../src/parser/rules/brace_construct_expr.cpp), [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp) | ✅ |
| 98 | Class templates with default args that themselves contain a template-id — `template<class T, class A = allocator<T>> class vector` — silently failed to fold into a `TemplateDecl`. Two coupled parser fixes: (a) `template-id-typed` now flags the nested `<` inside such a default as `unambig_leading` when the outer `<` is preceded by the `template` keyword (template-param-list opener). Without this, the inner `allocator<T>` couldn't disambiguate from a `<` comparison, so the default-arg consumption in `template-param-list` failed and the surrounding `TemplateDecl` never formed. (b) `param-list` now recognises a fused `BinaryOp(=, NameRef, default-Expr)` in a parameter slot — the generic `binary-op` rule sometimes claims the `Name = default` chunk before `param-list` reaches it, leaving the param-list rule unable to find the next-comma boundary. The unfuse path splits the BinaryOp in place into separate name + init siblings and resumes the per-param walk. Effect: `std::vector`, `std::basic_string`, and similar templates now register with `is_template = true`. ~9 (was 5) vector ctors parse correctly. Downstream end-to-end instantiation of `std::vector<int>` is still blocked by a separate instantiator gap (default class-template args aren't filled when the use-site omits them — even an explicit `Vec<int>` against `template<class T, class A = Alloc<T>>` fails at the IR layer). Test: [`template_default_arg_parsing`](../tests/unit/tree_interp/template_default_arg_parsing.in). | [src/parser/rules/template_id_typed.cpp](../src/parser/rules/template_id_typed.cpp), [src/parser/rules/param_list.cpp](../src/parser/rules/param_list.cpp) | ✅ |
| 97 | Runtime initializer_list-ctor dispatch — `Cls c{e0, e1, …}` per [over.match.list]/1. Three IR helpers added to [src/ir/lower.cpp](../src/ir/lower.cpp): (a) `pick_il_constructor(cls, &out_il_cls)` finds the unique class ctor whose first non-default param has IR type `Struct(initializer_list<E>)` — recognised by the canonical name prefix `initializer_list<` on the IL class instance. (b) `find_own_field` looks up a Class field by name. (c) `build_il_ctor_call_block` synthesises a Block: hidden `E[N]` array local seeded from the brace elements; hidden `initializer_list<E>` local with `begin_` set to `&arr[0]` and `size_` to N; default-init for the user var; finally `Call(ctor, &user, __il_obj)`. `lower_var_decl`'s brace-init class path now tries the IL ctor first — matching the standard's preference — falling back to the per-element ctor / aggregate paths. Tested end-to-end on custom IL-ctor classes (`Sum{1,2,3,4,5}.total == 15`). std::vector / std::string still fail at apply_ctad-time because their `vector` Declaration in the std namespace has `is_template=false` (a separate symbol-table bug — friend-class / partial-spec interactions in `<vector>` register an extra non-template entry that wins the resolved-decl pin). When that's untangled, the IL-ctor runtime path is ready to fire for them too. Test: [`il_ctor_runtime`](../tests/unit/tree_interp/il_ctor_runtime.in). **Update 2026-08-15 (#280):** untangled — `std::vector<int> v{1,2,3}` and `std::string s{'a','b','c','d'}` now construct, index and destroy end-to-end through this path, and the three helpers live in [src/ir/lower_class_init.cpp](../src/ir/lower_class_init.cpp) (`pick_il_constructor` :490, `build_il_ctor_call_block` :870), not `lower.cpp`. The CTAD spelling `std::vector v{1,2,3}` followed under #710; what still fails is `multimap` — see section D. | [src/ir/lower_class_init.cpp](../src/ir/lower_class_init.cpp) | ✅ |
| 96 | Pack args + NTTP arithmetic in explicit deduction guide results — std::array's `template<class T, class... U> array(T, U...) -> array<T, 1 + sizeof...(U)>` shape. Two coupled fixes: (a) `scope_builder::register_deduction_guide` now builds a `ScopeKind::TemplateParams` scope hosting the guide's params and registers each as a `TemplateParam` Declaration with `is_dependent=true`. Without this `mark_dependent_names` couldn't flag the guide's `NameRef T` / `NameRef U` uses as dependent, and `substitute` left them un-substituted. (b) `apply_ctad::try_apply_guide` extended with pack-aware matching: identifies a trailing `PackExpansion(NameRef U)` in the guide's `ArgList`, deduces leading non-pack params per-arg, then absorbs the tail call-args into `SubstitutionPackMap[U]`. The pack-aware `substitute` overload expands the pack and folds `sizeof...(U)` to a literal; `fold_template_arg_constants` (running right after `apply_ctad`) then collapses any `1 + IntegerLit(N)` BinaryOps in the resulting `TemplateArgList` to a single literal. So `std::array{1, 2, 3, 4, 5}` now deduces `std::array<int, 5>` via the standard explicit-guide path rather than the bespoke aggregate-single-array-field fallback (kept as a safety net). Pack must be trailing; mid-list pack guide params and multi-pack templates are still bailed. Test: [`ctad_pack_guide_nttp`](../tests/unit/tree_interp/ctad_pack_guide_nttp.in). | [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp), [src/semantics/scope_builder.cpp](../src/semantics/scope_builder.cpp) | ✅ |
| 95 | Pack ctors as implicit deduction guides. Extends `try_implicit_ctor_guide` with: (a) Tracks the class's pack template param (`template<class... Ts>`) and the ctor's own pack template param separately in `class_pack_param` / `ctor_pack_param`. Multi-pack-param templates aren't supported yet (single-pack convention). (b) Identifies pack `ParamDecl`s in both AST shapes — `Ts... vals` (`ParamDecl is_pack=true`) and anonymous `Ts...` (`ParamDecl > PackExpansion(NameRef Ts)`). (c) Splits the call into leading non-pack args (per-element deduction) plus the pack-absorbing tail; each tail arg's `infer_type` lands in `SubstitutionPackMap[pack_name]`. (d) Result `Cls<class_params…>` emits the pack class param wrapped in a `PackExpansion(NameRef pack_name)`; the pack-aware `substitute` overload expands it to N concrete args. The all-bound check treats a pack class param as bound when `pack_mapping` has its entry (possibly zero-length). Runtime-side limitation: cpplet's instantiator only expands pack `ParamDecl`s into individual `Function::params` slots when the pack has 0 or 1 elements. Larger packs leave a single `rest` slot on the IR Function and `pick_constructor`'s arity-match no longer fires; the CTAD deduction still produces the right `Cls<inferred…>` type for any size, but actually calling the ctor at runtime is blocked on the instantiator-side pack expansion (separate fix). Test: [`ctad_pack_ctor`](../tests/unit/tree_interp/ctad_pack_ctor.in). | [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp) | 🟡 |
| 94 | Templated constructors as implicit deduction guides + `initializer_list<T>`-ctor brace-init shortcut. Extends `try_implicit_ctor_guide`: (a) when a ctor's Declaration carries its own `template_decl_node` (e.g. `template<U> W(T x, U y)`), the ctor's own param names are unioned into the deduction set alongside the class-template params; deduction can now consume both T (from arg 0) and U (from arg 1). The result type stays `Cls<class_params…>` — ctor params drop out post-deduction, so guides where some class param isn't deducible from the ctor signature (`std::vector(InputIt, InputIt)` — class param `T` never appears) correctly fall through. Pack ctor templates skipped. (b) New `synth_init_list_type` + initializer-list shortcut per [over.match.list]/1: for brace-init when a ctor has a single non-default `initializer_list<X>` param, synthesise a virtual arg of type `initializer_list<infer_type(brace_args[0])>` and deduce `X` against the ctor's param type. Required-param counting now also distinguishes default-arg params from no-default ones, so ctors like `vector(initializer_list<T>, Allocator = Allocator())` participate via the IL path even though their declared arity is 2. The runtime IR side hasn't yet learned how to **dispatch** a call to an initializer_list ctor (no backing storage materialisation), so this fix only advances CTAD's deduction; downstream lower_var_decl still hits "multi-element brace-init not yet supported" when actually constructing the deduced instance. Test: [`ctad_templated_ctor`](../tests/unit/tree_interp/ctad_templated_ctor.in). | [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp) | 🟡 |
| 93 | Constructor-derived implicit deduction guides per [over.match.class.deduct]/1.7 — and the aggregate-deduction candidate per /1.8. Two new helpers in `apply_ctad`: (a) `try_implicit_ctor_guide` synthesises a guide from each non-template ctor of the class template — class-template param names are bound by deducing the ctor's param types against `infer_type(call_arg)`, then `Cls<bound_params…>` is built via `substitute`. (b) `try_implicit_aggregate_guide` does the same against the class's own data members in declaration order, covering aggregate templates with no ctor (e.g. `template<class T> struct Box { T v; }` + `Box b{42}` → `Box<int>`). Both fall after explicit guides (fix 92) and require all class-template params to bind. Limitations: templated ctors (`template<It> vec(It, It)` — needs combined class+ctor param binding, addressed in fix 94) and pack params (`class... Ts` — needs `SubstitutionPackMap`) are deferred. A resolver-side robustness change in `resolved_class_template_primary` now walks `owning_scope->find_direct(name)` for a same-named sibling marked `is_template` when the resolved decl latched onto a non-template entry (forward-decl / friend-class / spec quirks in headers like std/vector occasionally register multiple Declarations for the same primary). Tests: [`ctad_implicit_ctor_guide`](../tests/unit/tree_interp/ctad_implicit_ctor_guide.in), [`ctad_implicit_aggregate`](../tests/unit/tree_interp/ctad_implicit_aggregate.in). | [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp) | ✅ |
| 92 | C++17 explicit class-template argument deduction guides — `template<class T, class U> Tmpl(T, U) -> Tmpl<T, U>;` — were silently dropped by the parser as 4 raw siblings, so `Tmpl x{a, b}` / `Tmpl x(a, b)` couldn't pick up the deduced template args. Three pieces: (a) New parser rule [`deduction-guide`](../src/parser/rules/deduction_guide.cpp) folds the raw `TemplateParamList + CallExpr(Name, ArgList) + TokenPunct(->) + ExprStmt(TemplateId)` sibling sequence (and the unfolded `TemplateId + Semicolon` shape) into a fresh `DeductionGuide` AST node carrying (TemplateParamList, ArgList of guide param types, result TemplateId). Slotted right after `template-decl` in spike_rules so the regular `template<…> class/function` shapes win when they apply. (b) `scope_builder::register_deduction_guide` looks the target class up by the result TemplateId's head name in the enclosing scope and pushes the guide onto the class Declaration's new `deduction_guides` list ([src/semantics/declaration.h](../src/semantics/declaration.h)). (c) `apply_ctad::try_apply_guide` walks each registered guide before falling back to the aggregate single-array-field path: collects the explicit template-param names, runs `deduce_pattern_public` on each `(guide_param_type, infer_type(call_arg))` pair, then `substitute()`s the mapping into the guide's result TemplateId and assigns it back to the VarDecl's type slot. Downstream `instantiate_all` materialises the deduced instance from there. Handles single types and qualified namespace-scoped templates (`ns::Box b{99}`). Packs (`class... U`) are deferred — the simple deduction helper doesn't currently produce pack bindings. The std::array shape with `1 + sizeof...(U)` in the result keeps the existing aggregate-array fallback because the literal-arithmetic substitution would need NTTP folding. Test: [`ctad_deduction_guide`](../tests/unit/tree_interp/ctad_deduction_guide.in). One existing parser golden ([structured_bindings_variants](../tests/unit/parser/structured_bindings_variants.expected)) updated — std::pair's guide now folds into a DeductionGuide node in dumps. | [src/parser/ast.h](../src/parser/ast.h), [src/parser/ast.cpp](../src/parser/ast.cpp), [src/parser/rules/deduction_guide.cpp](../src/parser/rules/deduction_guide.cpp), [src/parser/rules/all.h](../src/parser/rules/all.h), [src/parser/spike_rules.cpp](../src/parser/spike_rules.cpp), [src/semantics/declaration.h](../src/semantics/declaration.h), [src/semantics/scope_builder.cpp](../src/semantics/scope_builder.cpp), [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp) | ✅ |
| 91 | User-declared constructors weren't collected as IR Functions — cpplet ignored `CtorDef` / `CtorDecl` in `collect_functions`, so `A a{4, 5}` for `struct A { A(int, int); }` either tripped "multi-element brace-init" (zero-field case) or **silently bypassed the ctor** doing aggregate field-by-field assignment (the user's `A(int p, int q) : x(p*2), y(q+100) {}` saw `x=p` `y=q` instead of `x=p*2` `y=q+100` — a latent correctness bug). Four new pieces: (a) `collect_one_constructor` synthesises a `Function*` with hidden `this` first param + source params, sets `Function::is_constructor` (new flag in [src/ir/ir.h](../src/ir/ir.h)), and schedules body-lowering. (b) `lower_bodies` handles `CtorDef` shape (`NameRef, ParamList, [MemInitList?, Block]`); when the optional `MemInitList` is present, `build_ctor_mem_init_prologue` synthesises one `Assign(FieldAccess(*this, idx), expr)` ExprStmt per `MemInit(field, ArgList(expr))` and prepends them to the lowered Block. `seed_param_var_map` extended to find the ParamList at children[1] for ctors (children[2] for FuncDef). (c) `pick_constructor` matches by arity (`params.size() - 1 == arg_count`, excluding the synth `this`); ambiguous-arity bails. `build_class_ctor_call_block` emits `Block(VarDecl(default a), ExprStmt(Call(ctor, &a, args…)))`. (d) `lower_var_decl` now consults the ctor path **before** the aggregate path — per [dcl.init.list]/3.6 a class with user-declared ctors is not an aggregate. Handles brace-init `A a{args}`, copy-list-init `A a = {args}`, paren-init `A a(args)` (multi-arg via `ParenGroup(ArgList)`), single-arg paren-init `A a(7)` (parser folds the lone arg through `ParenExpr`), and empty brace `A a{}` (calls the user default ctor if present). Aggregate fallback still fires when no matching ctor exists. Mem-inits naming a base class are silently skipped — base-class ctor delegation is a separate fix. Test: [`class_ctor_call`](../tests/unit/tree_interp/class_ctor_call.in). One existing tree-ir golden ([coroutine_template_promise](../tests/unit/tree_ir/coroutine_template_promise.expected)) updated to reflect ctors now appearing in dumps. | [src/ir/ir.h](../src/ir/ir.h), [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 90 | `const auto v = {1, 2, 3};` (and any `auto`-deduced `initializer_list` local) hit "multi-element brace-init not yet supported" because the il-var detection in `lower_var_decl` only recognised a bare `TemplateId initializer_list<…>` in the type slot. After `resolve_auto_types` deduces the type, the slot carries a `QualifiedType const` shell, so the check fired against the wrong shape. Fix: peel `QualifiedType` wrappers when probing the type slot, and drop the `v_ptr->type` precondition so the il-var path works even when the concrete `initializer_list<T>` instance wasn't pre-materialised (the runtime cell stays storage-less, but the VarDecl no longer fails). Constexpr / `static_assert` reads still flow through `substitute_constexpr_locals`'s InitList-passthrough — those were already wired up. Test: [`auto_initializer_list`](../tests/unit/tree_interp/auto_initializer_list.in). | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 89 | Multi-dimensional C-array brace-init: `int a[2][3] = {{1,2,3},{4,5,6}};`. `lower_var_decl`'s array-init branch lowered each top-level InitList element via `lower_expr` and assumed a scalar result, so a nested `{1,2,3}` hit "multi-element brace-init not yet supported". Added `emit_array_assigns` helper that recurses when the element type is an array and the source element is an InitList — emits `Assign(Subscript(Subscript(v, k), j), e_kj)` chains for arbitrary rank. Also dropped the `init_list.children.size() >= 2` gate so the per-element loop fires for single-element forms like `int v[3] = {42};` (previously `lower_expr(InitList)` mis-lowered as a scalar `IntConst 42` and the VarDecl tried to store an int into an int[3] cell). Test: [`array_2d_brace_init`](../tests/unit/tree_interp/array_2d_brace_init.in). | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 88 | Class-template argument deduction for the std::array aggregate shape. `std::array data{1, 2, 3}` previously failed with "multi-element brace-init not yet supported" because cpplet ignored the deduction guide and left the VarDecl's type slot unresolved. New semantic pass `apply_ctad` runs between `mark_dependent_names` and `fold_intrinsics` / `instantiate_all`: walks every VarDecl, and when the type slot is a NameRef / QualifiedName pointing at a class-template primary whose body matches `template<class T, NTTP N> struct C { T elems[N]; … };`, deduces `T = infer_type(init[0])` and `N = element-count`, then rewrites the type-slot AST to `TemplateId(head, TemplateArgList(T, N))`. The downstream instantiation pipeline materialises the concrete class from there — no CTAD-specific code is needed in the IR phase. Handles 3/5 of the cppref tests previously stuck on this placeholder; the remaining two use CTAD in expression position (range-for over an InitList of CTAD-deduced classes), which would need a context-aware CTAD pass — deferred. Test: [`std_array_ctad`](../tests/unit/tree_interp/std_array_ctad.in). | [src/semantics/apply_ctad.h](../src/semantics/apply_ctad.h), [src/semantics/apply_ctad.cpp](../src/semantics/apply_ctad.cpp), [src/compiler.cpp](../src/compiler.cpp) | ✅ |
| 86 | Member function templates referencing enclosing-class state — `struct C { int v; template<class T> int mul(T x) const { return v*x; } };` followed by `c.mul(5)` failed with "method not found". Three coupled fixes: (a) `resolve_member_call` no longer `drop_templates` on member-fn candidates — runs them through `pick_best` / `materialise_pick`, the same path free-function templates use. (b) `materialize_one` parks member-template instances under the enclosing class scope (`outer = primary->owning_scope` when the primary is owned by a Class) so name resolution in the substituted body finds class fields. (c) `collect_one_function` recognises mangled `ClassName::method<…>` NameRefs, looks up the class, and recurses with `owning_class` set so the IR `Function` gets a synthesised `this` parameter. (d) `lower_call_expr`'s member-access path prefers the instance's `Function*` via `method_ast.resolved_decl → fn_ast_to_ir_` over the name-based `find_method` (the instance carries the `<args>` suffix that `find_method` won't match). Test: [`member_template_with_class_state`](../tests/unit/tree_interp/member_template_with_class_state.in). | [src/semantics/overload.cpp](../src/semantics/overload.cpp), [src/semantics/instantiate.cpp](../src/semantics/instantiate.cpp), [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 87 | Brace-elision for aggregates with a single own data member of array type ([dcl.init.aggr]/16). `std::array<int, 3>{1, 2, 3}` is the canonical case — `std::array` has one field `T elems[N]`, and the flat form is shorthand for `array{ {1, 2, 3} }`. Before the fix, cpplet's three class-init paths each treated the outer braces as positional fill against the single field and rejected element 1 as non-convertible to `int[3]`. Fixed in all three: (a) `build_class_brace_init_block` for local `VarDecl` — emits per-element `Subscript(FieldAccess(v, fld), k) = e_k` assigns when the single field is an array. (b) `lower_class_construct` for prvalues / `substitute_constexpr_locals` `CallExpr(Type, InitList)` shape — wraps the elements as an inner `Construct(array, …)` then outer `Construct(class, inner)`. (c) `lower_global_initializers` for namespace-scope globals — same inner/outer Construct wrap. (d) Nested-array-field init in `build_class_brace_init_block`'s per-element loop — the canonical doubly-braced `array{{1,2,3}}` previously hit "multi-element brace-init not yet supported" because the inner `{1,2,3}` was lowered as a stand-alone expression; now expanded element-wise into the field's array slots. Paired with a subscript-resolver fallback in `lower_subscript_expr`: `try_member_operator` bails on TemplateId-typed receivers, so `arr[0]` on `std::array<int, 3>` arrived with `resolved_decl` unset. Class-receiver branch added that mirrors `lower_call_expr`'s member-access path — `find_method(probe->class_def, "operator[]")` when the base type is `Struct`. Test: [`std_array_brace_elision`](../tests/unit/tree_interp/std_array_brace_elision.in). | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |

### 2026-05-18

| # | Root | Locale | Status |
|---|---|---|---|
| 1 | `find_method` flagged overloaded `T foo()/T foo() const` as "ambiguous member" — picks by const-qualifier now | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 2 | `resolve_coroutine_promise_types` couldn't see `promise_type` inside class-template `introduced_scope` (TemplateParams wrapper). Walks through to the inner `ScopeKind::Class` child now. | [src/semantics/resolve_coroutines.cpp](../src/semantics/resolve_coroutines.cpp) | ✅ |
| 3 | `pointer-type` rule grabbed `n *` in ternary RHS (`cond ? a : n * factorial(...)` → bogus `VarDecl`). Leading-context guard for `?` / `:` added. | [src/parser/rules/pointer_type.cpp](../src/parser/rules/pointer_type.cpp) | ✅ |
| 4 | IR had no `TernaryExpr` lowering case. New `IrKind::Ternary` + tree-interp evaluator. | [src/ir/ir.h](../src/ir/ir.h), [src/ir/lower.cpp](../src/ir/lower.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 5 | `decl-modifier` rule didn't fire in `Block` parent, so `constexpr int x = …;` in a function body stayed as raw `TokenKw`. | [src/parser/rules/decl_modifier.cpp](../src/parser/rules/decl_modifier.cpp) | ✅ |
| 6 | In-body `static_assert` couldn't read a local `constexpr`: lower_stmt now clones the cond AST and substitutes references to constexpr-marked variables with their initializers. | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 7 | `template-id-typed`'s tombstone-unaware close-search walked past the opening `<` and never found the matching `>`. Anchored to `lt_pos + 1`. | [src/parser/rules/template_id_typed.cpp](../src/parser/rules/template_id_typed.cpp) | ✅ |
| 8 | `template-id-typed` deferred when `<args>` was the last child of a `ParenGroup` / `ParenExpr` (no token follows `>`). Treats that as unambig_trailing now. | [src/parser/rules/template_id_typed.cpp](../src/parser/rules/template_id_typed.cpp) | ✅ |
| 9 | `arg_list` only accepted `is_expr_kind` children; trait intrinsics like `__is_trivially_constructible(T, const T&)` need type-kind args. Accepts both kinds. | [src/parser/rules/arg_list.cpp](../src/parser/rules/arg_list.cpp) | ✅ |
| 10 | `base_spec` rule grabbed a bare `NameRef` base before `template-id-typed` could fold the trailing `<args>`. Defers now when the base NameRef is followed by `<`. | [src/parser/rules/base_spec.cpp](../src/parser/rules/base_spec.cpp) | ✅ |
| 11 | `binary_op` grabbed `<` in template-arg context (`Tmpl < OtherName(args)` → bogus `BinaryOp<` + `CallExpr`). Two new guards: defer when right operand is `NameRef + ParenGroup`, and defer when the precedence chain's `>` is actually a template-arg-list closer (look-back for unmatched `<` headed by Name/QualifiedName). | [src/parser/rules/binary_op.cpp](../src/parser/rules/binary_op.cpp) | ✅ |
| 12 | `fold_variable_templates::rewrite` didn't re-attempt path 2 after substituting a TemplateId — added fixpoint loop per slot. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp) | ✅ |
| 13 | `eval_concept_id` reused a stale `cd->constraint_expr` pointer after `fold_variable_templates` rewrote the concept body in place. Re-fetches `ConceptDecl.children[1]` through the Declaration's `ast_node`. | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp) | ✅ |
| 14 | `evaluate_constraint` defaulted to `satisfied = true` for trait-call concept bodies. New `CallExpr` branch substitutes through the mapping and forwards to `try_fold_intrinsic_call`. | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp) | ✅ |
| 15 | `substitute` dropped `resolved_decl` for stable bindings (Type/TypeAlias/Namespace/Concept/Enumerator). Now propagates them so concept evaluation can resolve substituted class names. | [src/semantics/substitute.cpp](../src/semantics/substitute.cpp) | ✅ |
| 16 | `__is_convertible_to` didn't handle pointer-to-pointer (`T*` → `T*`). Adds a one-hop peel through `PointerType`. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 17 | `lookup_concept` only handled bare `NameRef`. Consults `resolved_decl` on the head (or its leaf NameRef for `QualifiedName`) first. | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp) | ✅ |
| 18 | `fold_intrinsics` dependent-arg bail-out missed args wrapped in `QualifiedType` / `PointerType` / `ReferenceType` / `TemplateId`. Walks the arg tree recursively now. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 19 | Lookup of multi-component qualified names failed on re-opened namespaces (`std::ranges::…`). Accepts multiple Declaration candidates as long as they share `introduced_scope`. | [src/semantics/lookup.cpp](../src/semantics/lookup.cpp) | ✅ |
| 20 | `using A = TemplateId<…>;` left raw tokens because `expr-stmt` absorbed `TemplateId;` before using-alias could match. Added post-expr-stmt arm. | [src/parser/rules/using_alias.cpp](../src/parser/rules/using_alias.cpp) | ✅ |
| 21 | `concept-decl` rule needed three shapes (raw `=`, post-BinaryOp, post-ExprStmt). Implemented. | [src/parser/rules/concept_decl.cpp](../src/parser/rules/concept_decl.cpp) | ✅ |
| 22 | `static-assert-decl` rule fired after `expr-stmt` had wrapped the inner `(cond);` block. Moved before `expr-stmt`. | [src/parser/spike_rules.cpp](../src/parser/spike_rules.cpp) | ✅ |
| 23 | `volatile T` didn't parse — extended `qualified-type-const` rule to accept either `const` or `volatile`. | [src/parser/rules/qualified_type_const.cpp](../src/parser/rules/qualified_type_const.cpp) | ✅ |
| 24 | `extract_value_expr` didn't peel `: true_type` / `: false_type` bases. Split collect into two passes (aliases first, then templates) and re-walk through the alias map. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp) | ✅ |
| 25 | `Cls<args>()` value-init temp on a value-alias class wasn't folded. New `try_inline_value_alias_default_ctor` path. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp) | ✅ |
| 26 | `bool_constant<…>` / `integral_constant<…>` head short-circuit: returns the args' last entry without needing a class_decl lookup. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp) | ✅ |
| 27 | `build_mapping` aborted on unnamed template parameters (`template<class>`). Skips them now. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp) | ✅ |
| 28 | `sizeof(Empty)` parsed as `SizeofExpr(NameRef)` because `(Empty)` lifts to `ParenExpr` first. lower_expr routes through `lower_type` when the operand is a NameRef/QualifiedName naming a Type. | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 29 | `cast-builtin` grabbed `(int)+1` after `sizeof`, mis-parsing `sizeof(int)+1` as `sizeof((int)+1)`. Defers when preceded by `sizeof` / `alignof`. | [src/parser/rules/cast_builtin.cpp](../src/parser/rules/cast_builtin.cpp) | ✅ |
| 30 | `requires-expr` rule only accepted `(params)` as `ParenGroup`. A `(T& t)` single-param body folds through binary-op to `ParenExpr`; accept that shape too, with a trailing-clause guard. | [src/parser/rules/requires_expr.cpp](../src/parser/rules/requires_expr.cpp) | ✅ |
| 31 | Concept simple-requirement well-formedness: `requires(T& t) { t.method(); }` no longer defaults to `true` regardless of T. Walks the substituted expression and confirms direct member-access lookups; recognises `static_cast<T&&>(t).m()` and `ranges::<cpo>(t)`. | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp) | ✅ |
| 32 | `synthesise_req_param_scope` accepts the `(T& t)` ParenExpr-fold-through shape so `infer_type(t)` lands. | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp) | ✅ |
| 33 | `__is_same`, `__is_signed`, `__is_unsigned` intrinsics added; `is_same/is_array/is_member_pointer/is_member_object_pointer/is_member_function_pointer/is_base_of/is_pointer/is_reference/is_lvalue_reference/is_rvalue_reference/is_const/is_volatile/is_signed/is_unsigned/is_function` in std/type_traits rerouted through intrinsics. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp), [std/type_traits](../std/type_traits) | ✅ |
| 34 | `__is_base_of` returned `true` for `union` types. Now refuses unions per [meta.rel]. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 35 | Trait intrinsics didn't peel `using` type aliases. New `peel_type_alias` walker. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 36 | `T[N]` in trait-arg position parses as `SubscriptExpr`; `__is_array` recognises the type-base form. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 37 | `member_pointer_type` rule required a declarator name after `*` — added type-only context (`using A = int S::*;`, params, …). | [src/parser/rules/member_pointer_type.cpp](../src/parser/rules/member_pointer_type.cpp) | ✅ |
| 38 | Type-only member-func-pointer (`using A = int (S::*)(args);`) didn't parse. New `MemberFuncPointerType` rule. | [src/parser/rules/func_pointer.cpp](../src/parser/rules/func_pointer.cpp), [src/parser/spike_rules.cpp](../src/parser/spike_rules.cpp) | ✅ |
| 39 | `lower_qualified_name` for constexpr Variable with literal init now folds to `IntConst` / `BoolConst` / `FloatConst`. | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 40 | `__is_same` recursive `decltype(expr)` resolution + builtin int canonicalisation (`signed int == int`). | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 41 | Out-of-line member function definitions (`int Cls::method() { ... }`) were mis-classified as `CtorDef` because the leading return type was ignored by `ctor-def`. Parser gains a leading-type guard; IR `collect_one_function` attaches the body to the in-class `Function*` so virtual dispatch hits real code. | [src/parser/rules/ctor_def.cpp](../src/parser/rules/ctor_def.cpp), [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 42 | `_Static_assert` (C11/C23 spelling) added as a synonym for `static_assert` in the keyword table. | [src/lexer/token_lexer.cpp](../src/lexer/token_lexer.cpp) | ✅ |
| 43 | Anonymous array-of-pointer params (`int main(int argc, const char*[])`) parsed as raw tokens, so the function had no `main`. `pointer-type` recognises BracketGroup as a name-less terminator in a ParenGroup; `array-type` gains an anonymous form for `Type [N]` inside ParenGroup. | [src/parser/rules/pointer_type.cpp](../src/parser/rules/pointer_type.cpp), [src/parser/rules/array_type.cpp](../src/parser/rules/array_type.cpp) | ✅ |
| 44 | `substitute_constexpr_locals` infinite-recursed (and crashed via stack exhaustion) when a constexpr local's initializer transitively referenced another constexpr local still being expanded. Added a `Declaration*` in-progress set so cycles short-circuit. Surfaced on `std::string_view::begin()` + `static_assert(*begin == 'a');`. | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 45 | `probe_assign` returned `true` for built-in `T = U` even when `T` was a non-reference / const-ref / rvalue-ref — `is_assignable_v<int, int>` flipped to `true`. Built-in path now requires `target_type` to be a non-const lvalue reference. | [src/semantics/overload.cpp](../src/semantics/overload.cpp) | ✅ |
| 46 | `__is_same(decltype(name), T)` couldn't see through bare `auto`: fold_intrinsics runs before `resolve_auto_types`, so the declared-type slot still read `auto`. Resolver now falls back to `infer_type` on the var's initializer when the declared type is the bare auto placeholder. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 47 | `typedef-decl` only fired in `Root` / `NamespaceBody` / `ClassBody`; an in-function `typedef int* IntPtr;` therefore left the `typedef` keyword as a raw sibling and `IntPtr` ended up registered as a `VarDecl` — alias peeling for traits missed it. Added `Block` to `accepts_parent_kind`, and `lower_stmt` now emits an empty IR block for `TypedefDecl` / `UsingAliasDecl` so the in-body alias parses end-to-end. | [src/parser/rules/typedef_decl.cpp](../src/parser/rules/typedef_decl.cpp), [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 48 | `__is_same` skipped using/typedef alias peeling on its raw arguments, so `is_same_v<IntPtr, int*>` (where `IntPtr` is a typedef for `int*`) reported `false`. Both sides now peel through `peel_type_alias` before `types_equal`. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 49 | `types_equal` ignored `int_value` / `float_value` for `IntegerLit` / `FloatLit` nodes — so two NTTP-instantiated template-ids like `integral_constant<int, 2>` and `integral_constant<int, 4>` compared equal once their `text` field had been blanked by substitution. Literal-value comparison added. | [src/semantics/deduce.cpp](../src/semantics/deduce.cpp) | ✅ |
| 50 | `is_void` / `is_null_pointer` / `is_integral` / `is_floating_point` lived as primary-template + explicit-specializations on individual built-in types; the trait fold always picked the primary (false) because cpplet has no partial-spec picker. Rerouted through their matching `__is_*` intrinsics. | [std/type_traits](../std/type_traits) | ✅ |
| 51 | `fold_intrinsics` only walked the main AST tree, not the instance bodies inside `InstanceRegistry`. Pre-instantiate dependent-arg bail-out left calls like `__is_integral(T)` unfolded; after substitution to `__is_integral(char)` no later pass attempted the fold. Added a registry sweep inside `fold_intrinsics`, plus a final `mark_dependent_names` + `fold_intrinsics` pass after the resolve-overloads chain (covers lazy instantiations of user templates). | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp), [src/compiler.cpp](../src/compiler.cpp) | ✅ |
| 52 | `__has_unique_object_representations` returned `true` unconditionally; now returns `false` for the built-in floating-point types per [meta.unary.prop]/9. Class-type answer still optimistic (implementation-defined). | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | 🟡 |
| 55 | `NullPtrLit` / `CharLit` / `StringLit` weren't in `lower_expr` — `int* p = nullptr;` / `char c = 'a';` / `const char* s = "x";` all hit `unsupported expression kind`. Added a new `IrKind::NullPtrConst` (returns `Value*=nullptr`) and `IrKind::StringConst` (materialises a stable byte-block in a per-Interpreter `string_pool_` on first eval); `CharLit` lowers as `IntConst{int8 code, type=int}`. `to_bool` now reports pointer values per [conv.bool]. | [src/ir/ir.h](../src/ir/ir.h), [src/ir/lower.cpp](../src/ir/lower.cpp), [src/ir/dump.cpp](../src/ir/dump.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 56 | `decltype((expr))` (parenthesised id-expression form) was being skipped by the `__is_same` decltype resolver. Now wraps the inferred type in `ReferenceType` when the inner expression is an lvalue per [dcl.type.decltype]/4 (NameRef / SubscriptExpr / `*p` / MemberAccess / `++/--`). | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 57 | Trait intrinsics couldn't see through `using A = B; using B = decltype(...)` alias chains — `is_signed_v<std::streamsize>` fell back to `false` because the top-level resolver only fired for direct `DecltypeExpr` args. Added a `walk_aliases` pass that follows `UsingAliasDecl` / `TypedefDecl` until a `DecltypeExpr` is exposed, then runs the existing decltype resolver. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |
| 58 | `std/cstddef::ptrdiff_t` was defined as `decltype((char*)0 - (char*)0)`; cpplet's parser doesn't yet fold the C-style cast inside a `decltype` operand. Switched to `long` directly — implementation-defined choice per the standard. Notes-only deferral of the parser fix. | [std/cstddef](../std/cstddef) | 🟡 |
| 59 | `std/ios::streamsize` was re-declared on top of the one already coming from `<iosfwd>`; two using-aliases in the same namespace stopped the QualifiedName resolver from pinning a single Declaration for `std::streamsize`. Removed the duplicate — the alias is now reachable only via the iosfwd inclusion chain. | [std/ios](../std/ios) | ✅ |
| 60 | Reference-to-array params (`void f(int (&a)[N])`) and pointer-to-array params (`int (*a)[N]`) didn't fold — `array-pointer-decl` only fired at namespace / class / block scope. Added a sibling `array-pointer-param` rule that lives inside a ParenGroup, accepts `,` / `=` / end-of-paren as terminator, and emits a `ParamDecl(Reference/Pointer(ArrayType…))`. | [src/parser/rules/func_pointer.cpp](../src/parser/rules/func_pointer.cpp), [src/parser/spike_rules.cpp](../src/parser/spike_rules.cpp), [src/parser/rules/all.h](../src/parser/rules/all.h) | ✅ |
| 61 | `lower_subscript_expr` rejected `a[i]` where `a` was `int (&a)[N]` — the base's IR type carried `Reference(Array(...))` and the lookup only accepted bare `Array` / `Pointer`. Now peels a top-level `Reference` before classifying; the interp's `Subscript` mirrors that peel (`place_of(VarRef)` already auto-derefs the Reference cell). | [src/ir/lower.cpp](../src/ir/lower.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 62 | Multi-element brace-init for built-in arrays (`int v[3] = {1, 2, 3};`) hit the generic `multi-element brace-init not yet supported` placeholder in `lower_expr(InitList)`. `lower_var_decl` now mirrors the class-typed path: emits a Block with a default-init `VarDecl` followed by per-element `Assign(Subscript(var, k), init_list[k])`; trailing missing elements value-initialise per [dcl.init.aggr]/4. | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 63 | T4 — `std::cout` end-to-end. Added two host-syscall escape intrinsics (`__cpplet_write_stdout` / `__cpplet_write_stderr`, recognised by the tree-interp by Function name). std/iostream rewritten as a regular C++ implementation: minimal `__ostream` struct, inline `cout`/`cerr` globals, `operator<<` overloads for every scalar/`const char*`/manipulator-fn-ptr/`nullptr_t`, hand-rolled `__format_int` / `__format_uint` / `__format_double`. | [src/semantics/scope_builder.cpp](../src/semantics/scope_builder.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp), [std/iostream](../std/iostream) | ✅ |
| 64 | Namespace-scope variables (`inline T name = …;` in a namespace) had no `IrKind::GlobalRef` path. New `collect_globals` pass populates `module_->globals`, `lower_global_initializers` lowers each init (Placeholder-skipping for compile-time-only side-effect inits), `lower_name_ref`/`lower_qualified_name` emit `GlobalRef`, and the interp lazily inits the cells in a per-Interpreter `globals_` map. | [src/ir/lower.cpp](../src/ir/lower.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 65 | `infer_type` had no `QualifiedName` case, so ADL on `std::cout`-style args couldn't associate any namespace and free `operator<<` overloads were invisible. Added a case that routes through the QualifiedName's (or leaf NameRef's) `resolved_decl` → `type_slot_of`. | [src/semantics/deduce.cpp](../src/semantics/deduce.cpp) | ✅ |
| 66 | `collect_from_type` (ADL helper) did a fresh unqualified lookup of the type's name, which failed when the type lived in a different namespace from the call site. Now consults `resolved_decl` on the NameRef / QualifiedName / TemplateId head first — the lookup is the fallback. | [src/semantics/adl.cpp](../src/semantics/adl.cpp) | ✅ |
| 67 | `collect_one_function`'s OperatorName switch only knew about the comparison family + a few unary ops; `<<`, `>>`, `=`, all the compound-assigns, `()`, `[]`, etc. fell through to `default: return;` so the operator's IR `Function*` never landed in `fn_ast_to_ir_` and `lower_binary_op` couldn't dispatch through the overload-resolved Decl. Switch extended to cover the full punctuator-style operator family. | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 68 | `CastExpr` / `NamedCast` weren't in `lower_expr`'s switch — every `(T)x` and `static_cast<T>(x)` hit `unsupported expression kind`. Added a case that returns the operand with the result type stamped on top for type-only casts, and a new `IrKind::Convert` path for int ⇄ float so the runtime payload actually converts. | [src/ir/lower.cpp](../src/ir/lower.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 69 | Compound-assignment operators (`+=`, `-=`, …, `<<=`, `>>=`) weren't lowered. `lower_binary_op` now desugars `a OP= b` into `a = a OP b` (lvalue evaluated twice; canonical NameRef / VarRef / FieldAccess shapes have no observable duplication). | [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 70 | `eval_bin_op` treated every numeric operand as `int64`, so `3.14 * 1000.0` collapsed to `3 * 1000 = 3000`. Added a floating-point arithmetic path that fires whenever either operand carries a `double` payload (Add/Sub/Mul/Div + the six comparisons). | [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 71 | `array-pointer-param`'s anonymous-array form (T1's `(T*)[N]` shape) inside a ParenGroup fired on `s[n]` inside `while (s[n])` — `s` is a NameRef that `is_type_kind` accepts, brackets follow, anon-array rule grabbed the slice. Added a guard that requires the NameRef to resolve to a Type / TypeAlias before allowing the anon form. | [src/parser/rules/array_type.cpp](../src/parser/rules/array_type.cpp) | ✅ |
| 72 | `std::cin` end-to-end. Third host-syscall intrinsic `__cpplet_read_stdin_byte()` returns the next stdin byte (0..255) or -1 on EOF. std/iostream's `__istream` struct buffers one byte of lookahead so `operator>>` can peek before consuming; overloads for `int`/`long`/`long long`/`short`/their unsigned counterparts, `float`/`double`, `char`, and a defensively-capped `char*` writer. `operator!(cin)` plus `__good(cin)` cover the `if (cin >> x)` predicate (full `explicit operator bool` would need an in-class declaration that V1's struct doesn't have yet). | [src/semantics/scope_builder.cpp](../src/semantics/scope_builder.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp), [std/iostream](../std/iostream) | ✅ |
| 73 | Trait-fold value-alias path ignored partial / explicit specs — `is_const<const T>::value`, `extent<int[3]>::value`, etc. always returned the primary template's default because `inline_value_alias_expr` short-circuited through the primary's `bool_constant<…>` / `integral_constant<…>` body. Now consults `select_specialization` (taking the new optional `SymbolTable*` arg) before pulling the body; the spec's `SpecMatch.spec_mapping` flows into the existing `substitute()` machinery in place of the primary's `build_mapping`. `[step]`-trace plumbing kept the change to ~80 lines. | [src/semantics/fold_variable_templates.h](../src/semantics/fold_variable_templates.h), [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp), [src/compiler.cpp](../src/compiler.cpp) | ✅ |
| 74 | `Cls<args>::type` sibling fold — `remove_reference<T&>::type`, `remove_const<const T>::type`, etc. always fell through to the primary's body (giving `int&`, `const int`, …) because `fold_variable_templates` only recognised the `::value` shape. New `type_alias_classes` collection + `try_inline_type_alias` mirror the value-alias path: walk `(QualifiedName TemplateId (NameRef type))`, pick the best partial spec via `select_specialization`, substitute the spec's `using type = X;` target. Two pieces of plumbing made it work: (a) `deduce_pattern_public` gained a `strict_partial_spec` flag — when set, reference / `const` patterns require structural match between pattern and arg (so `T&` against `int&` binds `T=int`, not `T=int&`; the existing function-template call deduction path keeps the lvalue-strip behavior because the flag defaults to false). `select_specialization` flips it on. (b) `class_decl_from_spec_or_template` accepts both a TemplateDecl and a bare ClassDecl — `Declaration::ast_node` for specs points at the wrapped ClassDecl directly, while the primary path passes a TemplateDecl. Test: [`partial_spec_picker_type_fold`](../tests/unit/tree_interp/partial_spec_picker_type_fold.in). | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp), [src/semantics/deduce.h](../src/semantics/deduce.h), [src/semantics/deduce.cpp](../src/semantics/deduce.cpp), [src/semantics/specialize.cpp](../src/semantics/specialize.cpp) | ✅ |
| 75 | Alias-template inlining (`_t` aliases). Use sites like `remove_reference_t<int&>` previously stayed as raw TemplateIds; the trait-fold's `::type` fold couldn't reach them because the alias body wasn't yet expanded. New `alias_templates` map + `try_inline_alias_template` substitute the alias target at use sites, then the fixpoint loop re-folds the result via `::type`. The parser's `using-alias` rule now strips a leading `typename` keyword so `using Foo = typename Cls<T>::type;` parses as `UsingAliasDecl` with a clean QualifiedName target. Two safeguards keep the in-place rewrite from corrupting the alias definitions themselves: `any_dependent_name_ref` bails the fold when args still reference unbound template params (otherwise the inner `Cls<T>::type` inside the alias body folds against the primary's identity `using type = T;` body and destroys the body), and `rewrite` skips `UsingAliasDecl[1]` so `type_aliases`'s borrowed pointer into the alias body stays valid for peeling at use sites. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp), [src/parser/rules/using_alias.cpp](../src/parser/rules/using_alias.cpp) | ✅ |
| 76 | Default-template-arg parity in trait-fold's `build_mapping`. Single-arg uses of `extent<int>` rejected because `params.size() != args.size()` — the primary's `template<class T, unsigned N = 0>` second slot has a default that wasn't honoured. `build_mapping` now reads the per-param default-arg child (children[1] for `TemplateTypeParam`, children[2] for `TemplateNonTypeParam`) and fills missing trailing positions, letting `extent<int>::value` collapse to `0` via the primary's body. | [src/semantics/fold_variable_templates.cpp](../src/semantics/fold_variable_templates.cpp) | ✅ |
| 77 | Brace-init prvalues (`T{args}` / templated `Wrap<int>{40, 2}` in expression position) hit "call target unresolved" because the parser left `[Type, Block]` as separate siblings — `init-list` only fires for `=` / `,` / `return` / `T name {init}` contexts, and `lower_call_expr` rejected class-typed callees in `T(args)` functional-cast shape. New parser rule `brace-construct-expr` recognises `[Type, Block]` in expression position (parent is `ParenGroup` / `BracketGroup` / `ArgList` / `Block` AND prev is `;` / `=` / `,` / `{` / `(` / `return` / `case`) and folds to `CallExpr(Type, InitList)`; `lower_call_expr` now routes a CallExpr whose callee `lower_type` resolves to a `TypeKind::Struct` with `class_def` through the existing `lower_class_construct` helper (same `IrKind::Construct` produced by class member default-init). Test: [`brace_construct_prvalue`](../tests/unit/tree_interp/brace_construct_prvalue.in). | [src/parser/rules/brace_construct_expr.cpp](../src/parser/rules/brace_construct_expr.cpp), [src/parser/rules/all.h](../src/parser/rules/all.h), [src/parser/spike_rules.cpp](../src/parser/spike_rules.cpp), [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 78 | Function-template deduction off a brace-init prvalue: `sum_n(Wrap<int>{40, 2})` and `process(counted_iterator<int*>{p, 5})` reported "call target unresolved" because (a) `infer_type` returned null for `CallExpr(Type, InitList)` so the picker couldn't see the arg's type, and (b) `deduce_pattern` had no case for `TemplateId` vs `TemplateId` and fell through to literal `types_equal` which rejected `counted_iterator<It>` against `counted_iterator<int*>`. Added an `infer_type` path that returns `deep_copy(callee)` when callee is type-kind and args is InitList/ArgList. Added a `deduce_pattern` case that zips template args position-by-position (after a leaf-name match between heads), threading `strict_partial_spec` through. | [src/semantics/deduce.cpp](../src/semantics/deduce.cpp) | ✅ |
| 79 | T7 CPO / concept-body SFINAE for `std::ranges::range<int>`, `__member_begin<int>` etc. evaluated to `true` (incorrect) because the constraint evaluator's `well_formed` walker returned the permissive "couldn't infer → `true`" default whenever the inferred receiver type wasn't a class shape. Two tightening fixes: (1) MemberAccess branch rejects non-class bases (BuiltinType, PointerType, ArrayType, ReferenceType, FunctionType, MemberPointerType) — `int.begin()` is unambiguously ill-formed. (2) The CPO dispatcher (`ranges::<name>(arg)` callee) similarly rejects scalar / pointer / function args before falling through; arrays still go through the permissive path (the CPO struct has a `T (&)[N]` overload that's always well-formed). Together these make `range<int>` → `false`, `range<int*>` → `false`, while keeping `range<int[3]>` → `true` and `range<HasBeginEnd>` → `true`. Test: [`cpo_range_concepts`](../tests/unit/tree_interp/cpo_range_concepts.in). | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp) | ✅ |
| 81 | T10 `typename T::name` SFINAE always evaluated to `true` because the constraint evaluator's typename-requirement branch only checked that substitute produced a well-shaped type — it never verified the trailing name actually named a member type of the resolved base class. Added member-type-existence check: peel through cv / ref / TemplateId head to a class Declaration, then `find_direct(name)` in its `introduced_scope` and require at least one hit of `DeclKind::Type` / `TypeAlias`. Fall-through stays permissive for dependent / non-class bases. Paired with a lowerer fix: TemplateId-concept-id path in `lower_expr` now consults `head.resolved_decl` first so a concept-id substituted into expression position from another namespace (e.g. trait-fold inlines `std::__uses_allocator_has<T>` into user-scope static_assert; unqualified lookup from user scope would miss the std-internal concept) resolves via the pinned Concept. Together these let [`std/memory::uses_allocator<T, Alloc>`](../std/memory) evaluate correctly for any T. Existence-only initial cut. | [src/semantics/constraint.cpp](../src/semantics/constraint.cpp), [src/ir/lower.cpp](../src/ir/lower.cpp), [std/memory](../std/memory) | ✅ |
| 83 | T2 `return p.x * p.x + p.y * p.y;` parsed as `ReturnStmt(p.x*p.x)` + stranded `+` + `ExprStmt(p.y*p.y)` because `expr-stmt` greedily folded `p.y * p.y;` into a stand-alone statement before `binary-op` could finish the outer `+` chain. Same issue for any compound arithmetic on member access in return position. Added a guard in `expr-stmt`: don't fold `Expr ;` when the preceding live sibling is a binary-op punctuator (`+`, `-`, `*`, `/`, `%`, bitwise/shift/comparison/logical, all compound-assigns). Affects ALL compound expressions in expression-statement context — not just constexpr. Side benefit: improves `int volatile vx = 0;` style declarator parsing where the leading `int` + `volatile vx` shape previously left `0;` to be eaten as a sibling ExprStmt. | [src/parser/rules/expr_stmt.cpp](../src/parser/rules/expr_stmt.cpp) | ✅ |
| 85 | T1 class-typed prvalues in constexpr context — top cluster (~28 placeholders in cppref corpus). Three independent fixes: (a) `binary-op` rule defers when RHS is a type-shape node followed by `{` (`Block` or raw `{`) or by `(` (raw `LeftParen` or unfolded `ParenGroup`). Without this, `constexpr auto x = Month{3} + 5;` folded as `BinaryOp(=, x, Month)` before `brace-construct-expr` could turn `Month{3}` into a CallExpr; `constexpr auto p = add(flip(Pair{1,2}), 100);` similarly grabbed `p = add` before `func-call` landed. (b) `brace-construct-expr` accepts `Root` / `NamespaceBody` parents (re-added) and its prev-sibling expression-introducer check now also accepts binary-op punctuators (`+ - * / % | & ^ << >> && || < <= > >= == != ?`) so the RHS of binary chains lands on the path too. Declaration shapes (`enum X { … }`) still filtered by the prev-sibling NOT being one of those introducers. `:` deliberately excluded — it's the enum-underlying-type introducer. (c) `lower_member_access` static-data-member-via-instance fallback: when `find_field` misses, look up the name in the class's `introduced_scope` (via `st_.scope_for(cls->ast_back)`) and fold a constexpr Variable with IntegerLit / BoolLit / FloatLit init to the IR literal directly — mirrors the existing `lower_qualified_name` path for `Cls::name`. Three test goldens regenerated: parser/decltype_combos (now parses `decltype(T{} + T{})` correctly), parser/structured_bindings_variants, parser/variable_templates. Test: [`t1_class_prvalue_constexpr`](../tests/unit/tree_interp/t1_class_prvalue_constexpr.in). | [src/parser/rules/binary_op.cpp](../src/parser/rules/binary_op.cpp), [src/parser/rules/brace_construct_expr.cpp](../src/parser/rules/brace_construct_expr.cpp), [src/ir/lower.cpp](../src/ir/lower.cpp) | ✅ |
| 84 | T2 `constexpr int arr[3] = {10, 20, 30};` at namespace scope ended up with a default-init (all-zero) cell so `static_assert(arr[0] == 10)` always failed. `lower_global_initializers` had a class-type aggregate path emitting `IrKind::Construct` but no array-type counterpart. Added an array-type branch: emit `Construct` with `class_ref == nullptr` and the array type on `n.type`. The tree-interp's `Construct` branch grew an array path that reads `n.type->array.size` for the extent, evaluates each child as the element rvalue, and fills the missing trailing slots with `default_value(elem)`. | [src/ir/lower.cpp](../src/ir/lower.cpp), [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp) | ✅ |
| 82 | T10 full standard semantics for `uses_allocator<T, Alloc>`: ALSO check `is_convertible_v<Alloc, typename T::allocator_type>`. Encoded as a single concept body `requires { typename T::allocator_type; requires __is_convertible_to(Alloc, typename T::allocator_type); }` — cpplet's constraint evaluator short-circuits the `&&` chain in requires-body so the convertibility nested-requirement never instantiates on a T lacking the member. Three supporting fixes: (a) [`intrinsics.cpp`](../src/semantics/intrinsics.cpp) lifted `peel_type_alias` to a file-level `peel_type_alias_global` and extended it to handle the post-substitute `QualifiedName(base, member)` shape where neither pin is set — walks the substituted base's class scope and looks up the trailing member directly. `__is_convertible_to`'s arg processing now peels both args before `unwrap_type` so `typename T::allocator_type` reaches the intrinsic as its underlying type. (b) New parser rule [`typename-prefix`](../src/parser/rules/typename_prefix.cpp) strips a disambiguating `typename` keyword in arg-list / template-arg / paren / bracket contexts so `__is_convertible_to(A, typename T::nested)` folds to a clean CallExpr (the `typename` keyword has no semantic effect in cpplet's pipeline). Block parent is excluded so requires-body type-requirements (`typename T::name;`) stay intact for the constraint evaluator's typename-requirement branch. (c) Regression test extended with the convertibility verdict and the negative case `uses_allocator_v<WithAlloc, double>` → `false`. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp), [src/parser/rules/typename_prefix.cpp](../src/parser/rules/typename_prefix.cpp), [src/parser/rules/all.h](../src/parser/rules/all.h), [src/parser/spike_rules.cpp](../src/parser/spike_rules.cpp), [std/memory](../std/memory) | ✅ |
| 80 | T7 hard-coded `kRangesCpos` name list removed; CPO recognition now structural — callee's `resolved_decl` is a namespace-scope `DeclKind::Variable`. Required layered fixes across resolver / lookup / substitute / parser: (a) [`scope.cpp::find_direct`](../src/semantics/scope.cpp) folds inline-namespace transparency per [namespace.def]/8 — names declared inside `inline namespace X { … }` are visible from the enclosing namespace; scope_builder marks the body scope via a new `is_inline_namespace` flag on `Scope` (parser already emits `keyword_id = Inline` on the NamespaceDecl). Without this, lookup of `std::ranges::begin` couldn't reach the `__ranges_acc::begin` variable. (b) [`substitute.cpp`](../src/semantics/substitute.cpp) propagates `resolved_decl` through to substituted concept bodies for `DeclKind::Variable` whose `owning_scope` is `Namespace` / `Global` (CPO objects). Local variables and function parameters never reach this branch with `resolved_decl` set (they're re-bound at instance scope), so the broader category is safe. (c) Two parser fixes unblock CPO-host class definitions: `binary-op` now defers in base-spec context after `public` / `private` / `protected` / `virtual` (previously the guard only fired for a bare `:`), and `template-id-typed` recognises a nested template-id whose left neighbour is an unfolded outer `<` headed by a NameRef / QualifiedName / SpliceExpr. Together these let `class derived : public base<derived<T>>` (the CRTP `view_interface`-style shape used throughout `std/ranges`) parse as a real `ClassDecl` instead of leaking class members into the enclosing namespace. (d) Constraint evaluator's CPO branch now accepts ANY namespace-scope Variable as a CPO object — the std/ranges set AND user-defined CPOs both flow through the same path. Tests: extended [`cpo_range_concepts`](../tests/unit/tree_interp/cpo_range_concepts.in) to cover a user-defined `user_ns::my_op` CPO without any cpplet-side knowledge of the name. | [src/semantics/scope.h](../src/semantics/scope.h), [src/semantics/scope.cpp](../src/semantics/scope.cpp), [src/semantics/scope_builder.cpp](../src/semantics/scope_builder.cpp), [src/semantics/substitute.cpp](../src/semantics/substitute.cpp), [src/semantics/constraint.cpp](../src/semantics/constraint.cpp), [src/parser/rules/binary_op.cpp](../src/parser/rules/binary_op.cpp), [src/parser/rules/template_id_typed.cpp](../src/parser/rules/template_id_typed.cpp) | ✅ |
| 53 | `using-alias` rule didn't fire in `Block` parent, so an in-function `using IntPtr = int*;` stayed as raw tokens — alias peeling and trait folds couldn't see it. Added `Block` to the rule's parent-kind accept list. | [src/parser/rules/using_alias.cpp](../src/parser/rules/using_alias.cpp) | ✅ |
| 54 | Type-shape trait intrinsics (`__is_const`, `__is_pointer`, `__is_reference`, …) saw the raw `DecltypeExpr` wrapper instead of the underlying type. Added a top-level resolver at the entry of `try_fold_intrinsic_call` that swaps each `decltype(expr)` arg for `infer_type(expr)`, with a `resolved_decl` fallback for the scope-less fold context. | [src/semantics/intrinsics.cpp](../src/semantics/intrinsics.cpp) | ✅ |

---

## Open root causes (grouped by feature gap)

### A. Class object support in tree-interp (large)

The biggest cluster. Tests that fail because the tree-interp can't
construct a class-typed value, can't preserve its type through an
operator / method call, or can't materialise a temporary. Rough
count across reports: **~50 tests** stuck on these shapes.

| Symptom (placeholder text) | Approx. test count | Example |
|---|---|---|
| `member-call on non-class type` | 23 | `md.month()` on `constexpr auto md = std::chrono::July/15;` |
| `member-access on non-class type` | 1 | similar |
| Concept evaluation through CPO without direct member match | several | `range<NotRange2>` where begin returns void* (needs result-type check, not just member existence) |

**Path forward**: model a class-typed prvalue in IR so member access / method call on the result is honoured. Substantial — touches IR shape, tree-interp value handling, and the lowering of operator overloads on class operands. ❌

### B. Partial-specialisation picker for class templates (medium)

`std::is_member_pointer<T>` and friends used to fail because their
canonical implementation uses partial specs on type patterns
(`<T C::*>`, `<T[N]>`, `<T&>`, …). We side-stepped most of the
common cases by re-routing the affected traits through matching
`__is_*` intrinsics ([std/type_traits](../std/type_traits)), but:

- `std::make_signed_t<T>` / `std::make_unsigned_t<T>` rely on
  explicit specialisations — no intrinsic substitute today.
- `std::remove_extent_t<T>`, `std::remove_pointer_t<T>` and other
  unary type-manipulating traits use the same shape.
- Container traits like `std::uses_allocator<C, A>` need partial
  specs on the container class template.

**Path forward**: teach the trait-fold pass to pick a partial spec
when its pattern unifies against the substituted args. The
[`is_more_specialized`](../src/semantics/deduce.h) helper already
implements partial ordering; we'd reuse it to rank candidates.
Affects: ~10–15 tests, likely more once a path is wired. 🟡 (some
traits ✅ via intrinsic shortcut)

### C. ADL / free-function call resolution in concept bodies (medium)

`std::ranges::range<T>` and friends use `ranges::begin(t)` /
`ranges::end(t)`. We hardcode a CPO-name allow-list for the common
names (begin / end / cbegin / cend / rbegin / rend / crbegin /
crend / size / ssize / empty / data / cdata) in
[`well_formed`](../src/semantics/constraint.cpp). That hides the
issue but doesn't generalise.

**Path forward**: when a simple-requirement is a free-function
call, run name lookup (with ADL on the substituted arg types) and
check at least one candidate's constraints satisfy. Affects: ~6–8
tests. ❌

### D. Multi-element brace-init — remaining holes after sweep

Closed in this session:
- Aggregate VarDecl, prvalue, and global paths (fix 87, brace-elision)
- std::array CTAD (fix 88, aggregate single-array-field shape)
- Multi-dim C-array `int a[N][M] = {{…},{…}}` and `int v[N] = {x}`
  single-element forms (fix 89)
- `const auto v = {1, 2, 3}` initializer_list peeling through
  `QualifiedType` (fix 90)
- **User-declared constructors** — `A a{args}`, `A a(args)`, copy-
  list-init `A a = {args}`, empty `A a{}` (calls default ctor when
  present); per [dcl.init.list]/3.6 a class with user ctors is not
  an aggregate, so ctor-call wins over aggregate init (fix 91 —
  closed a latent correctness bug where `: x(p*2)` mem-inits were
  silently replaced by aggregate `x=p`)

**No longer blocked** (re-verified 2026-08-15, #280 — this section
used to claim `<vector>` / `<string>` "declare ctor signatures but
all bodies `throw 0`", and that the IR could not dispatch an
`initializer_list` ctor; neither has been true since the containers
were implemented and fix 97 landed):

- `std::vector<int> v{3, 1, 4}` constructs, indexes and destroys
  end-to-end. `pick_il_constructor`
  ([src/ir/lower_class_init.cpp:490](../src/ir/lower_class_init.cpp))
  and `build_il_ctor_call_block` (same file, :870) synthesise the
  `__il_arr` / `__il_obj` backing storage and call the real ctor at
  [std/vector:119](../std/vector). Pinned by
  [`tests/std/vector/init_list_ctor`](../tests/std/vector/init_list_ctor.in)
  and [`basic_il_ctor`](../tests/std/vector/basic_il_ctor.in).
- `std::string s{'a','b','c','d'}` likewise runs (`size() == 4`,
  element access correct) through
  [std/string:381](../std/string). Pinned by
  [`tests/std/string/init_list_ctor`](../tests/std/string/init_list_ctor.in).
- Residual `throw 0;` stub counts as of 2026-08-15: std/vector 5 of
  900 lines (alloc-aware copy/move ctors, an `InputIt`-range
  overload, the `formatter` methods), std/string 46 of 1459,
  std/map 17 of 519 — the core paths are real bodies, not stubs.
  Per-header state is tracked in [docs/std/README.md](std/README.md).

Remaining shapes that still hit this placeholder fall into 2
buckets:

1. **`multimap` brace-init — a missing std/ ctor, not a compiler
   gap.** `std::multimap<int,int> m{{1,2},{1,3},{2,4}}` still lowers
   to `multi-element brace-init not yet supported`
   ([src/ir/lower_expr.cpp:1175](../src/ir/lower_expr.cpp)) because
   `class multimap` in [std/map](../std/map) declares no
   `multimap(initializer_list<pair<Key, T>>, …)` ctor at all — only
   `map` has one (std/map:88), and for `multimap` only the
   *deduction guide* exists (std/map:490). `pick_il_constructor`
   finds no candidate and the aggregate fallback then fails.
   `m.insert({1, 2})` works, so the container itself is fine. ❌
   (a std/ task, not an IR one)

2. **CTAD form of a container brace-init** — `std::vector v{3, 1, 4}`
   with no explicit template args used to deduce `vector<int, int>`:
   the defaulted `Allocator` param bound to the third brace element
   instead of falling back to `allocator<T>`, because the
   element-wise ctor `vector(size_type, const T&, const Allocator&)`
   competed as an implicit guide *alongside* rather than *after* the
   `initializer_list` ctor ([over.match.list]/1). The deduced
   instance was nonsense, so its body lowered to a Placeholder at
   runtime — the explicitly spelled `std::vector<int, int> v{…}`
   failed identically, which is how you told this apart from a
   brace-lowering bug. Fixed under
   [#710](https://github.com/IvanPleshkov/cpplet/issues/710):
   `try_implicit_ctor_guide` now sweeps the ctor list twice for
   brace-init — pass 0 admits only `initializer_list` ctors, pass 1
   is the element-wise match — so the standard's two phases of
   list-initialization are ordered rather than merged. Paren-init
   starts at pass 1 and keeps picking the element-wise ctor. Tests:
   [`ctad_init_list_ctor_preempts_elementwise`](../tests/unit/tree_interp/ctad_init_list_ctor_preempts_elementwise.in),
   [`vector/ctad_init_list`](../tests/std/vector/ctad_init_list.in). ✅

A third minor case: `std::initializer_list v1 = {1, 2, 3}` (CTAD on
initializer_list) — the class has private fields with private ctors,
so neither aggregate-CTAD nor the ctor-call path apply. The standard
treats `initializer_list<T>` braced-list construction as compiler
magic; supporting it cleanly needs special-case wiring.

❌ on the deeper blockers; ✅ on everything else in this category.

### E. Class member-function pointer parsing (small)

`using mfp = int (S::*)();` now parses (this session). What's still
missing:

- `&S::member` address-of-member expressions don't parse cleanly
  in many positions.
- `s.*pmf` / `s->*pmf` operator support.

Affects: `is_member_function_pointer` test, a few iterator tests.
🟡

### F. CV propagation for class types in IR (small)

`obj.method()` resolution defaults `receiver_is_const = false` —
cpplet's IR strips cv at type-lowering time. For overloaded
`T begin() / T begin() const`, that gives the wrong result on a
const receiver. Marginal — most cppreference tests have non-const
receivers, but it's a latent footgun. 🟡

### G. `consteval` body evaluation (small)

Two P1-consteval tests fail at "consteval function call could not
be evaluated at compile time". The body uses `if consteval` /
multi-init `for` / `long double` — all separate small parser/IR
features. ❌

### H. Pure-virtual dispatch at compile-time (very small)

Root cause closed: out-of-line member definitions now attach their
body to the in-class `Function*` instead of becoming a separate
`CtorDef` (fix 41). The `std::launder` snippet still fails further
along — `new(this) Derived;` (placement-new on a constexpr receiver)
hits "unsupported statement kind" in tree-interp lowering, which is a
separate gap. ✅ (root) / ❌ (downstream placement-new)

### I. `cout`-using samples never reach end-to-end pass (large blocker on test counts)

Many cppreference samples use `std::cout` in `main`. Even when the
static_asserts pass, the runtime `cout <<` path hits placeholders
and trips exit_code=1. These are out of scope for the
constant-evaluation effort but inflate the "failed" count.

**Mitigation**: distinguish "constant-evaluation passes" from
"runtime passes" in the test report so we can score the former
independently. ❌

---

## Outstanding parser ambiguities surfaced by cppreference tests

Smaller than the feature gaps above; called out separately
because each is a one-rule fix.

| Symptom | Example | Status |
|---|---|---|
| `decltype(i)` doesn't resolve through `infer_type` without a scope handle | `is_same_v<decltype(i), decltype(j)>` in trait position | 🟡 (works for plain locals; fails when the inner is more complex) |
| `decltype((expr))` (parenthesised id) yields the wrong category | `is_same_v<decltype((42)), int>` (P1-tree-interp-placeholder) | ❌ |
| `&A::member` not parsed as pointer-to-member literal | `is_member_function_pointer<decltype(&A::member)>::value` | ❌ |
| `static_assert` with `_Static_assert` C-style spelling | `tests/c/language/_Static_assert/000.cpp` | ✅ |
| `int main(int argc, const char*[])` (anonymous param type with array decay) | P1-consteval-eval-fail's `consteval/000.cpp` | ✅ |
