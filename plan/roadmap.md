# cpplet — roadmap (status & TODO)

Living document. Captures what's built, what's outstanding, and a
rough cost/value ordering. Treat sizes (S/M/L) as "session-scale"
estimates for the cpplet pace, not days of human-only work.

**Legend**:
- ✅ implemented per the standard
- 🟡 partially implemented / simplified (deviation from the standard, but
  works for common cases)
- ❌ not implemented
- ➖ not applicable (e.g. removed from the standard before our target
  version)

## Current state

~35k lines of C++17. 88 parser rule files. 20 semantic modules
plus a Tree IR layer ([`src/ir/`](../src/ir/)) and a tree-walking
backend ([`src/backends/tree_interp/`](../src/backends/tree_interp/)).
530 golden tests. cpplet can `--execute` programs end-to-end
(constexpr eval AND runtime execution route through the same
backend). Stress test (`tests/stress/graphlib.cpp`, 1112 lines of
C++) parses with zero loose tokens. Binary ~960 KB (debug-friendly
flags; release O2 with no asserts smaller).

### What's done

#### Frontend pipeline

- ✅ Translation phases 1-7 (preprocessor, escape resolution,
  string concatenation, token lexing). UCN, raw strings, prefixed
  strings, UD-suffix literals.
- ✅ Rule-rewriting parser with ambiguity-as-data. Priority-first
  fixpoint driver. Each grammar construct lives in
  `src/parser/rules/<name>.cpp` — adding a feature = adding a
  rule file.

#### Parser coverage

- ✅ Classes, structs (via class), namespaces, enums (scoped /
  unscoped / anonymous), `final` on class, `override`/`final` on
  methods, access specifiers.
- 🟡 Inheritance — single + multi-base supported; virtual bases
  and access-specified-friend not yet.
- ✅ Composite types (`unsigned long long int`),
  pointer/reference types (including multi-level `int**`), array
  declarators with init lists, `decltype(expr)`, trailing return
  type `auto f() -> T`.
- ✅ Type aliases: `typedef`, `using A = T`.
- ✅ Functions: free, member, ctor/dtor (in-class and out-of-line),
  pure-virtual `= 0`, default args, variadic `...`, single-param
  vexing-parse rescue, operator names.
- ✅ Statements: `if`, `while`, `for` (with empty slots), range-for,
  `do`, `switch`/`case`/`default`, `break`/`continue`/`return`,
  blocks.
- ✅ Expressions: binary ops, unary prefix/postfix, ternary,
  subscript, member access (`.` and `->`), `sizeof` expr/type,
  named casts (`static_cast<T>(x)` etc.), parenthesized cast.
- ✅ Modifiers: `static`, `virtual`, `inline`, `extern`, `explicit`,
  `friend`, `constexpr`, `consteval`, `constinit`, `mutable`. All
  parsed and recognised. `constexpr` / `consteval` semantics now
  active through B6 (consteval calls forced to fold at compile
  time; constexpr functions evaluatable via the same engine).

#### Templates (slices 1-7 complete)

- ✅ TemplateDecl + TemplateId, parser ambiguity for `<` resolved
  via `Ambiguous` nodes.
- ✅ `TemplateParams` scope + dependent-name marking on NameRefs.
- ✅ `substitute(node, mapping)` — deep-copy with template-param
  rewriting.
- ✅ Instantiation work queue with canonical-name caching and
  depth limit (default 1024).
- ✅ SFINAE — full coverage across three engines.
  **Structural shape-failure** (`int::value` etc.) is detected by the
  `SubstitutionResult.ok` plumbing — failed substitution prunes the
  candidate instead of hard-erroring.
  **Type-mismatch SFINAE** at the call site is the overload rank
  ladder: when `conversion_rank(arg, param) == kRankIncompat`, the
  template candidate drops out of `pick_best`.
  **Expression-well-formedness SFINAE** lives in two places:
  (a) B4 concepts tier 4 — compound `requires { expr; }`
  requirements check the wrapped expression's well-formedness via the
  same substitution machinery; (b) the type-traits intrinsic family
  (`__is_constructible(T, Args...)`, `__is_assignable(T, U)` and
  their `_trivially_*` / `_nothrow_*` variants) — implemented via
  [`can_construct_type` / `can_assign_type`](../src/semantics/overload.cpp)
  probes that walk the candidate ctor / `operator=` set, rank each
  via `conversion_rank`, and report `true` iff at least one ranks
  compatibly. The probes resolve type names through `Node::resolved_decl`
  (phase-1 cache) so they work at AST-fold time without a scope
  cursor. Same-class fast-paths cover implicit copy/move ctors and
  implicit copy/move-assign. Triviality narrows to candidates without
  a user-written body (`= default` or declaration-only); nothrow
  narrows to candidates carrying the `noexcept` spec. Test:
  [`intrinsic_sfinae_constructible`](../tests/unit/tree_interp/intrinsic_sfinae_constructible.in).
  Deferred: default-arg handling on ctor probes (arity is matched
  exactly today, so `T(int = 0)` doesn't probe-constructible from
  zero args); `= delete` modelling for implicit ctors (the
  same-class fast-path is always `true`); strict aggregate
  field-type matching on classes without user ctors (we report
  `true` monotonically for matching arities).
- 🟡 Template-argument deduction — compound patterns `T`, `T*`,
  `T&`, `const T` only. No `T(U)` function-pointer patterns, no
  reference-collapsing nuances, no non-type-param deduction from
  calls.
- ✅ Member templates inside class bodies.
- ✅ Default template args (`template<T = int>`, `template<int N = 0>`).

#### Operator semantics (full)

- ✅ All binary / unary / postfix punctuator operators, including
  spaceship `<=>`, compound assignment, prefix vs postfix
  `++`/`--`.
- ✅ Member-function calls (`obj.foo()` / `ptr->foo()`) including
  chained calls (`a.foo().bar().build()`).
- ✅ Free + member operator resolution, with member preferred.
- ✅ Conversion operators: simple (`operator int`), composite
  (`operator unsigned long long`), user-typed (`operator MyClass`).
- ✅ User-defined literals: declarations (`operator""_kg(...)`) and
  call sites (`42_kg`).
- ✅ Implicit user-defined conversion via `operator T()` in overload
  picking (rank 4).
- 🟡 Conversion rank ladder — aligned with C++ standard at the
  major-step level (`exact / cv / promotion ([conv.prom],
  [conv.fpprom]) / conversion / user-conversion / incompat`).
  Sub-ranks (preserved-sign rule, function-pointer ranks,
  reference-binding tie-breaks) not modelled.

#### Semantics

- ✅ Scope tree (Global, Namespace, Function, Block, Class,
  TemplateParams).
- ✅ Declaration records (`is_template`, `is_dependent`,
  `is_specialization` flags), resolved-decl back-pointers on
  AST nodes, instance registry.
- ✅ `lookup()`, `mark_dependent_names()`, `resolve_ambiguous()`,
  `resolve_overloads()`, `instantiate_all()`.
- ✅ SymbolTable string-pool (`intern()`) for synthesised composite
  names.
- ✅ ADL (argument-dependent lookup) for free functions and free
  operators — associated-namespace computation from class types,
  wrappers (pointer / reference / cv) transparent, dedup with
  ordinary-lookup candidates. Cross-scope type-equivalence via
  Declaration identity (so `Foo` inside `ns` matches `ns::Foo`
  at the call site).
- ✅ C3 overload picker: templates participate in overload
  resolution via deduce-and-synth-rank, pick_best returns a
  PickResult (concrete | template+mapping), caller materialises
  template wins via `instantiate_on_demand`. Pure picker contract
  — no symbol-table mutation in pick_best. Enables ADL+template
  patterns (e.g. `algo(x)` → ADL into `ns::algo<T>` template →
  deduction → on-demand instantiation). resolve_overloads also
  walks instance bodies so nested calls inside instantiated
  templates get resolved.
- ✅ Two-phase lookup — ordinary + ADL phase, plus phase-1 binding
  cached on `Node::resolved_decl` and preserved across `deep_copy`,
  post-substitute QualifiedName re-resolution, using-directives,
  and hidden-friend ADL. Full M8 detail in the table row below.
- ✅ ADL covers free functions, operators, hidden-friend functions
  declared inline inside a class body. Base-class propagation
  and template type-argument associated-set propagation
  (`vector<MyT>` pulls in MyT's namespace) both done.

#### CLI & test infrastructure

- ✅ `--dump-pp-tokens`, `--dump-preprocessed-tokens`,
  `--dump-escape-resolved-tokens`, `--dump-concatenated-tokens`,
  `--dump-tokens`, `--dump-ast`, `--dump-symbols`,
  `--dump-resolved-ast`, `--dump-instantiations`,
  `--dump-instance-symbols`.
- ✅ `--max-instantiation-depth=N` for tests.
- ✅ Golden test harness with per-test `.args` files.

## What's left

Sizes: **S** = under one session, **M** = one session, **L** =
multi-session slice, **XL** = month-scale.

### Big chunks

| | ID | Feature | Size | Why it matters |
|--|----|---------|------|----------------|
| ✅ | B1 | **Lambdas** (`[capture](params) -> R { body }`, generic lambdas, init-capture) | L | Standard-compliant close across four tiers — detailed in [B1 final close]. Tier 1: parser (`LambdaExpr` / `CaptureList` / `Capture`), [`lambda-expr`](../src/parser/rules/lambda_expr.cpp) rule recognises `[caps] (params) [mutable/noexcept/constexpr/consteval]* [-> R] body`. All capture shapes parse: by-value `[a]`, by-ref `[&a]`, init `[v=e]`, by-ref init `[&v=e]`, `this`-capture, defaults `[=]`/`[&]`. Tier 2: closure-type synthesis via [`lower_lambdas`](../src/semantics/lower_lambdas.cpp) — synthesises hoisted `ClassDecl __lambda_N { capture-fields; operator()(params) { body } }` per lambda. Tier 3: generic lambdas. Abbreviated-templates pass runs after `lower_lambdas`, rewriting `auto` params in the synth'd `operator()` into a templated form. Instantiation extended to handle OperatorName-named templates (`synth_template_id` + `rewrite_name`). `g(3)` resolves end-to-end through `operator()<int>`. Tier 4: captures-as-class-members. Each capture synthesises a `VarDecl` in the closure ClassBody (placeholder `auto` type for plain/by-ref captures; init expression preserved for init-captures). New [`bind_capture_types`](../src/semantics/bind_capture_types.cpp) pass runs after `build_scopes` and resolves plain-capture field types by looking up the captured name in the lambda's enclosing scope; by-ref captures get `ReferenceType` wrapper around the resolved type; init-capture types ride M5's `resolve_auto`. Picker dispatches `f(args)` through the closure's `operator()` via the callable-object path in `resolve_callee`. **Tested**: by-value, by-ref, init, by-ref-init, default-capture, mutable/noexcept/constexpr specifiers, generic lambdas with deduction. **C++23 surface**: `static operator()` (P1169) — `static` accepted as a lambda specifier; `lower_lambdas` wraps the synth `operator()` in a `DeclModifierList(static)` so scope-builder registers it as a static member. **Deducing this** (P0847) — `[](this auto&& self, …)` parses as a `ParamDecl` with `keyword_id=This` (param-list bailout + slot machinery extended to recognise the leading `ThisExpr`); `lower_lambdas` strips the `this`-param from the synth `operator()`'s `ParamList` and injects a `self` `VarDecl` of closure-class type at the top of the body (preserving any `ReferenceType` / `QualifiedType` wrappers from the declared `auto&&`/`const auto&`/etc.). Picker's callable-object dispatch peels reference/qualifier wrappers so `self(args)` resolves through the closure's `operator()` — **recursive lambdas work end-to-end**. Side-fix: `reference-type` rule accepts `&&` (rvalue/forwarding ref, lexed as a single `LogicalAnd` token) and allows a leading `ThisExpr` so `this auto& self` folds cleanly. **C++20 explicit template-parameters** (`[]<typename T>(T a, T b){…}`) — lambda-expr rule walks the `<...>` between `]` and `(`, accepting `typename T` / `class T` (with optional default). The synth `operator()` is wrapped in a `TemplateDecl` carrying those params; abbreviated-templates pass folds any extra `auto`-typed params on top. `this`-capture synthesises a `__this` placeholder field; `bind_capture_types` walks the lambda's enclosing scope chain to the closest Class scope and resolves `__this` to `EnclosingClass*`. Body's `this`-uses still resolve to the closure (not the captured class) — body-rewriting to redirect `this` through `__this` is left for a future polish session. **C++23 attributes on operator()** (P2173): attributes between `[]` and `()` and after the param list / specifiers are absorbed by `lambda-expr` and silently dropped (per-attribute semantics deferred to diagnostics-time). **Function-pointer types** (`int (*p)(int)`, `int (*)(int)` in casts): new `FunctionType` NodeKind plus a [`func_pointer_decl`](../src/parser/rules/func_pointer.cpp) rule for declarators with names and a `func_pointer_type` rule for unnamed type-position uses. Captureless lambda → function-pointer assignment now parses (`int (*p)(int) = []{…}`); the implicit conversion is parse-invisible for cpplet (no semantic-conversion check, so no closure-side synthesis needed). |
| ❌ | B2 | **Modules** (C++20: `import`, `export`, module units, header units) | XL | Changes the preprocessor phase model. Heavy infrastructure: module interface units, BMIs (or our equivalent), import graph. |
| 🟡 | B3 | **Coroutines** (`co_await`, `co_yield`, `co_return`) | L | Multi-tier roll-out per [`coroutines.md`](coroutines.md). **Tier 0 ✅**: parser folds `co_*` into `CoAwaitExpr` / `CoYieldExpr` / `CoReturnStmt`; scope-builder's [`body_has_co_construct`](../src/semantics/scope_builder.cpp) walker (stops at lambdas + unevaluated-operand contexts) flags `Declaration::is_coroutine`; [`resolve_coroutine_promise_types`](../src/semantics/resolve_coroutines.cpp) caches `R::promise_type` on the function declaration; validity gate diagnoses `return` inside a coroutine ([stmt.return.coroutine]). Symbol dump renders `coroutine promise=R::promise_type`. **Tier 1 ✅**: synchronous awaitable rewrite via [`lower_coroutines`](../src/semantics/lower_coroutines.cpp). `co_yield E` → `co_await __promise.yield_value(E)`; `co_await E;` → `E.await_resume();` (statement context, `await_ready` elided — assumes sync-ready); `co_return [E];` → `promise.return_*([E]); goto __coro_final;`. Body wrapped in prologue (`get_return_object()` + `initial_suspend().await_resume()`) and epilogue (`__coro_final:` + `final_suspend().await_resume()` + `return __ret;`). **Tier 2a ✅**: heap-allocated frame via new pre-scope pass [`synth_coroutine_frames`](../src/semantics/lower_coroutines.cpp). Every coroutine grows a synthesised top-level `struct __CoroFrame_<fn> { int state; R::promise_type promise; };`; the ramp allocates it via `new`, and every promise reference routes through `__frame->promise.X` — promise side effects now survive past the ramp's return (`from_promise`-style patterns become possible). Side-fixes to lower.cpp's `collect_classes`/`collect_functions` recurse into nested ClassBody so `Task::promise_type` and its members get a real `ir::Class` / `Function` set. Tests under `tree_interp/`: [`coroutine_t1_co_return`](../tests/unit/tree_interp/coroutine_t1_co_return.in), [`coroutine_t1_co_yield`](../tests/unit/tree_interp/coroutine_t1_co_yield.in), [`coroutine_t1_co_return_value`](../tests/unit/tree_interp/coroutine_t1_co_return_value.in), [`coroutine_t2_promise_on_heap`](../tests/unit/tree_interp/coroutine_t2_promise_on_heap.in). **Tier 2b/c/3/4/5 deferred**: state-machine body rewrite (real suspend at `co_await` with `!await_ready()`), ramp/resume split into separate dispatcher functions, `coroutine_handle::resume()` / `destroy()` / `done()` wired against frame state, generator end-to-end, etc. |
| ✅ | B4 | **Concepts** (`concept`, `requires` clauses + expressions) | L | Language mechanism shipped across five tiers + tail-cleanup — detailed plan in [`concepts.md`](concepts.md). Tier 1: parser absorbs trailing `requires`-clauses (template head + declarator), scope-builder registers `ConceptDecl` as `DeclKind::Concept`, `Declaration::constraint_expr` threads the constraint into the picker. Tier 2: [`evaluate_constraint`](../src/semantics/constraint.cpp) handles bool-literal, `&&` / `\|\|` / `!`, and concept-id atoms; picker filters candidates whose constraint is unsatisfied (SFINAE-style). Tier 3: simple requirements inside `requires { … }` piggy-back on slice-6 `SubstitutionResult.ok`. Tier 4: type / nested / compound requirements fully wired. **Compound result-type check** (`{ expr } -> Concept;`): a fresh [`synthesise_req_param_scope`](../src/semantics/constraint.cpp) registers the requires-expr's parameters (`requires(T x) {…}`) as `Variable` Declarations in a synthetic `Function`-kind scope whose `synthesized_type` slot holds each param's substituted type — so the rest of the compiler's `infer_type` / `lookup_name_decl` machinery answers "what's the type of `x`?" inside the compound's `{ expr }` body uniformly. [`check_compound_result_type`](../src/semantics/constraint.cpp) substitutes `expr` against the outer template mapping, infers its type against that synthetic scope, then synthesises `Concept<inferred_type, …>` (or prepends to the explicit `Concept<extra-args>` form) and routes it through `eval_concept_id`. Tier 5: CNF/DNF subsumption tie-break with `||`-aware distribution (concept-ids as opaque atoms keyed by `(name, args)`). Tail-cleanup: type-constrained template parameter (`template<C T>`) reclassified during scope-binding — `TemplateNonTypeParam` mutates into `TemplateTypeParam` and the implicit `C<T>` atom is conjoined with any user-written constraint via `Declaration::synthesized_constraint`. **Abbreviated function templates** (`void f(C auto x)`): closed under M5 via the [`abbreviate_function_templates`](../src/semantics/abbreviated_templates.cpp) pass — `auto` params synthesize fresh template parameters, concept-prefixed `auto` injects an implicit `C<__auto_N>` atom into the wrapping `TemplateDecl`'s constraint. **Std `<concepts>`** (B4.5 fold-intrinsics machinery now in place): the header parses and instantiates cleanly through cpplet — typical patterns (`std::same_as<T, U>`, `std::integral<T>` via wrapping concept, `std::convertible_to<…>`, the `swappable` / `equality_comparable` family) compose, instantiate, and run. Tests: [`concepts_compound_result_type`](../tests/unit/tree_interp/concepts_compound_result_type.in) (compound `{ x } -> Concept` discriminates between admissible / non-admissible overloads end-to-end via SFINAE). **Deferred (precision items, not blockers):** (a) Strict standard subsumption with mapping-tagged atom identity (Tier 5.5) — the current opaque-atom keying handles the common cases (distinct concepts, strict supersets, `\|\|`-distribution) correctly per the comment in `normalize`; the standard's full atomic-constraint-identity rule (where two concepts aliasing the same body must still compare as different atoms via source-expression provenance) is parked behind that comment until a real std-lib header forces the discrimination. (b) Constraint evaluator's treatment of non-concept `TemplateId` (variable-template trait references like `std::is_integral_v<T>`) — they currently route through `eval_concept_id` and, finding no concept, conservatively short-circuit to `satisfied=true`; truly value-aware evaluation would need full constexpr-time variable-template instantiation + member-access fold. Practical impact: concept bodies that delegate exclusively to trait-`_v` references gate as conservatively-satisfied rather than truly discriminating on the trait. (c) Parser disambiguation between `QualifiedName<T>` (qualified TemplateId) and `Name < expr > …` in trailing-requires position — wrap with parentheses (`requires (std::integral<T>)`) until a smarter than-greater disambiguation lands. |
| ✅ | B4.5 | **Standard concept library** (`<concepts>`, `<type_traits>`) | L | Intrinsic surface covered via [`fold_intrinsics`](../src/semantics/intrinsics.cpp) (AST pass after `mark_dependent_names`) + scope-builder's [`inject_compiler_builtins`](../src/semantics/scope_builder.cpp) (synthetic Declarations at root scope, hidden from `dump_symbols` via `Declaration::is_compiler_builtin`). **Compile-time fold** rewrites recognised CallExpr's to a literal / simpler AST shape: type classifiers (`__is_class/union/enum/scoped_enum/polymorphic/empty/aggregate`) via a `classify(T)` helper; relationships (`__is_base_of`, `__is_pointer_interconvertible_base_of`, `__is_layout_compatible`) via `Declaration::bases` + `is_derived_from`; conservative-true predicates (`__is_constructible`, `__is_assignable`, `__is_trivial`, `__is_trivially_copyable`, `__is_trivially_destructible`, `__is_standard_layout`, `__has_unique_object_representations`, `__reference_constructs_from_temporary`, …); `__has_virtual_destructor` scans ClassBody for a virtual dtor; **`__is_final`** reads `Node::is_final` on the ClassDecl (parser captures the contextual `final` keyword after the class name); **`__is_abstract`** walks ClassBody for any FuncDecl with `Node::is_pure_virtual` set (parser captures the trailing `= 0`). **Runtime builtins**: `__builtin_addressof(x)` rewrites to `UnaryOp(Amp, deep_copy(x))` so any user `operator&` is bypassed; `__builtin_unreachable()` folds to an empty Block; `__builtin_LINE()` folds to an `IntegerLit` of the call-site's line. **FP specials** (`__builtin_huge_val*`, `__builtin_inf*`, `__builtin_nan*`, `__builtin_nans*`) fold to `FloatLit` carrying the host's `numeric_limits<double>::infinity()` / `quiet_NaN()` / `signaling_NaN()`. **Injected compiler-builtin Declarations**: `__builtin_va_list` as a Type, `__builtin_va_start/end/arg/copy` and `__builtin_coro_promise` as Function stubs — registered at root scope so `<cstdarg>` and `<coroutine>` resolve without choking; SymbolTable grows `adopt_synth_node` to own the synthetic AST nodes. **Deterministic dumps**: `Declaration::creation_order` (monotonic in `make_declaration`) is the final tie-break in symbol-dump sort, so the dump survives bucket-count shifts in `Scope::by_name` (the builtin injection moves the unordered_map's iteration). **`__underlying_type(E)`** is parsed as a CallExpr (func-call rule wins at the priority band) and a dedicated [`UnderlyingTypeRule`](../src/parser/rules/underlying_type.cpp) collapses it to `BuiltinType int` — `using T = __underlying_type(E);` then flows through the standard using-alias machinery (refinement: honour `enum E : long {}` explicit underlying — currently every enum reports as int). **`__make_integer_seq<Tmpl, T, N>`**: the intrinsics walker rewrites it to `Tmpl<T, 0, 1, …, N-1>` when `N` is a literal IntegerLit. **`__builtin_FILE()` / `__builtin_FUNCTION()`** now fold to interned `StringLit` text — input path comes via `fold_intrinsics(file_name=…)` plumbed from compiler.cpp, the walker tracks the enclosing FuncDef's name. **Extended floating-point types** (`_Float16/32/64/128`, `__bf16`): added as primary type keywords in the lexer's keyword table + `is_type_kw` / `is_primary_type_kw`; `lower_type` maps each to `Float(16/32/64/128)` IR widths (`__bf16` shares the 16-bit Float carrier with `_Float16` for v1). Tests: [`intrinsic_full`](../tests/unit/tree_interp/intrinsic_full.in) (~30 compile-time assertions), [`intrinsic_fp_specials`](../tests/unit/tree_interp/intrinsic_fp_specials.in), [`intrinsic_underlying_type`](../tests/unit/tree_interp/intrinsic_underlying_type.in), [`extended_fp_types`](../tests/unit/tree_interp/extended_fp_types.in). **SFINAE probes for constructibility / assignability** (`__is_constructible`, `__is_trivially_constructible`, `__is_nothrow_constructible`, `__is_assignable`, `__is_trivially_assignable`, `__is_nothrow_assignable`) implemented as [`can_construct_type` / `can_assign_type`](../src/semantics/overload.cpp) in the overload module: walk the candidate ctor / `operator=` set, rank each via `conversion_rank`, report `true` iff at least one ranks compatibly with the arg pack. Implicit copy/move ctor + assign covered via same-class fast-paths; aggregate / no-user-ctor classes report `true` for compatible arities. Trivially-X narrows to candidates without a user-written body (matches `= default` / declaration-only); nothrow-X narrows to candidates carrying `noexcept`. The probe resolves type names through `Node::resolved_decl` (phase-1 cache) so it works at AST-fold time without needing a scope cursor. Test: [`intrinsic_sfinae_constructible`](../tests/unit/tree_interp/intrinsic_sfinae_constructible.in).  **Deferred:** `__make_integer_seq` end-to-end via the std `make_integer_sequence` alias (the substituted RHS becomes the magic TemplateId, but downstream resolution of the alias's body isn't yet wired); explicit-underlying-type honouring for `__underlying_type(enum E : long {})`. |
| ✅ | B5 | **Exceptions** (`try`/`catch`/`throw`/`noexcept` spec + operator) | M | **Parser-side fully closed.** `try`/`catch (T [name]) / catch (...)` + `throw expr` / `throw;` rethrow fold cleanly; function-try-blocks land on free functions, ctors with mem-init-list, dtors (in-class and out-of-line), and methods; catch param is registered in the handler scope. Trailing exception specifications are absorbed by a single [`absorb_exception_spec`](../src/parser/rule_helpers.h) helper that covers every function-shape rule — `func-decl`, `func-def`, `ctor-decl`, `ctor-def`, `dtor-decl`, `dtor-def`, `out-of-line-dtor`, `conversion-op-decl`, `func-pointer-decl`, `func-pointer-type`, and `lambda-expr`. The helper accepts `noexcept`, `noexcept(expr)` (both as keyword + paren and as a pre-folded `NoexceptExpr` node), and the legacy C++03 dynamic spec `throw()` / `throw(T1, T2, …)` (removed in C++17 but still appears in legacy headers). **`noexcept(expr)` operator** folds via a pre-scope-builder AST pass ([`fold_noexcept_operator`](../src/semantics/fold_constants.cpp)) to a conservative `BoolLit true` — cpplet doesn't model runtime throwing, so "nothing throws" is the universal answer. Coverage test: [`exception_spec_complete`](../tests/unit/parser/exception_spec_complete.in). **Runtime / IR side shipped via unified scope-exit cleanup model** ([tree_ir.md](tree_ir.md) "Unified RAII cleanup + goto + Exceptions"): new `IrNode::cleanup` vector replaces the inline dtor children — every Block runs cleanup on *any* exit path (Normal / Return / Break / Continue / Goto / caught throw). `IrKind::Throw` / `Try` / `Catch` IR + lowering for `ThrowExpr` / `TryStmt` / `CatchClause`; exception object travels as a host-side `PendingException` C++ throw so RAII unwinding rides the C++ stack and each enclosing Block's `try`/`catch (PendingException&)` wraps its child loop in the same cleanup machinery used by every other flow status. Handler matching ([`catch_matches`](../src/backends/tree_interp/tree_interp.cpp)): wildcard / exact-type (TypeArena dedup → pointer equality) / `Struct(D)→catch(Struct(B))` via recursive [`is_base_of`](../src/backends/tree_interp/tree_interp.cpp) / `Pointer(D)→catch(Pointer(B))`. Function-try-block on free functions works after [`register_func_def`](../src/semantics/scope_builder.cpp) was extended to visit TryStmt-as-body. Rethrow `throw;` consults an `active_exceptions_` stack on Interpreter (push at handler entry, pop at handler exit even on nested throw). Uncaught throw wraps as `terminate called after throwing an instance of '<type>'` via a small `render_type` helper in tree_interp.cpp that prints source-form types (`int`, `Foo`, `Foo*`, `Foo&`) instead of `dump_type`'s S-expression. **Catch-by-reference** preserves the handler param's `Reference` type and binds to a stable storage cell living in `Interpreter::exception_storage_` (a `vector<unique_ptr<Value>>` so the cell pointer survives any `Frame::env` rehash a nested VarDecl might trigger). Push at handler entry, pop on any handler exit (including a re-throw out of the body). **By-value catch slicing**: when the catch handler's declared class is a proper public base of the thrown object's dynamic class, the runtime walks the base-subobject path via [`find_subobject_path_in`](../src/backends/tree_interp/tree_interp.cpp) and copies just that subobject into the handler's env slot — virtual dispatch through the handler binding then resolves to the base's override (rather than the derived's). **`noexcept` enforcement**: parser-side, [`absorb_exception_spec`](../src/parser/rule_helpers.h) now takes an out-param and recognises the non-throwing forms (`noexcept`, `noexcept(true)`, legacy `throw()`); each function-shape rule (func-decl, func-def, ctor-decl, ctor-def, dtor-decl, dtor-def, out-of-line-dtor, conversion-op-decl) threads the flag onto the new `Node::is_noexcept` slot. Scope_builder copies to `Declaration::is_noexcept`, lowering to `ir::Function::is_noexcept`, and `run_function` raises a separate `NoexceptViolation` host exception when a `PendingException` escapes a function with the flag set — surfaced at the top level as `terminate called: noexcept function 'f' threw an instance of '<type>'`. Tests under `tests/unit/tree_interp/`: `goto_*` (3 tests for the underlying unified-cleanup model), `try_catch_int`, `try_catch_wildcard`, `try_catch_handler_chain`, `try_catch_class_exact`, `try_catch_class_base`, `try_catch_raii_unwind` (3-level RAII unwind through block+function+try, total 111), `try_catch_nested`, `try_catch_slicing` (virtual dispatch through sliced base), `try_catch_byref_mutation` (mutation through non-const `T&` reference), `try_rethrow_basic`, `try_rethrow_with_raii`, `function_try_block_basic`, `function_try_block_rethrow`, `uncaught_throw_int`, `uncaught_throw_class`, `noexcept_violation`, `noexcept_throw_empty` (legacy `throw()`), `noexcept_no_throw`. **Parser disambiguation**: `catch (T& name)` (without `const`) used to fold as `BinaryOp(& T name)` and lose the catch-clause shape; [`CatchClauseRule`](../src/parser/rules/try_catch.cpp) now rescues both the raw `[NameRef, &/&&, NameRef]` 3-child shape and the post-fold `BinaryOp(& NameRef NameRef)` shape, synthesising a `ParamDecl(ReferenceType(T), Name)` directly — the catch context has no expression-vs-declarator ambiguity to defer to the generic rule. **Deferred:** ctor function-try-block with MemInitList — blocked by a pre-existing gap (cpplet's lower_bodies currently doesn't process `CtorDef` at all, so user-defined ctor bodies aren't lowered yet); once ctor lowering lands, the function-try-block-specific implicit-rethrow-on-handler-exit semantics is a single marker on `IrKind::Try`. |
| ✅ | B6 | **Constexpr evaluation** | L | Done via a unified Tree IR + `Backend.evaluate_expr` architecture rather than a standalone interpreter. Full plan / phase log in [`tree_ir.md`](tree_ir.md). The current [`TreeInterpBackend`](../src/backends/tree_interp/tree_interp.cpp) walks the IR with a `Place`-based lvalue model and serves BOTH `--execute` runtime AND every compile-time eval site: `static_assert` ([`evaluate_static_asserts`](../src/ir/constexpr_eval.cpp)), NTTP template-arg folding (AST-folder for literals + a second-wave backend pass for `CallExpr`-bearing args), `if constexpr` branch dropping ([`evaluate_if_constexpr`](../src/semantics/fold_constants.cpp)), and `consteval` enforcement ([`enforce_consteval_calls`](../src/semantics/fold_constants.cpp)). Folder covers `int` / `bool` / `char` / `float` / `double` constants, arithmetic / comparison / logical / bitwise / unary ops, free-function calls (with recursion). Same engine will plug into a future WASM/LLVM backend's JIT path. **Deferred:** classes / heap / exceptions in constexpr (lockstep with Phase 5+ IR coverage), full `decltype(auto)` value-category preservation, `consteval` enforcement for member-call sites. |
| ❌ | B7 | **Codegen → WASM** | XL | Nothing today. README's stated goal. The biggest single piece left for any "real compiler" outcome. |

### Mid-size pieces

| | ID | Feature | Size | Notes |
|--|----|---------|------|-------|
| ✅ | M1 | **Explicit / partial template specialization** (`template<> struct X<int>`, `template<T> struct X<T*>`) | M | Done across three phases. **Phase 1:** function-template partial ordering tie-break in pick_best (`is_more_specialized`, deduce.cpp). **Phase 2:** explicit specialisation for both class (`template<> struct Box<int>`) and function (`template<> int f<int>(int)`) templates. SymbolTable side-table `specializations_of()` keyed by primary Declaration. **Phase 3:** class partial specialisation (`template<T> struct Box<T*>`). `select_specialization` now uses `deduce_pattern` for partials and returns a `SpecMatch` with the deduced mapping. Most-specialised tie-break across competing partial specs via `patterns_more_specialized`. `materialize_one` applies the spec's own mapping to the spec body. Deferred: member specialisation, function-spec attachment when primary has multiple overloaded templates with same arity. |
| ✅ | M2 | **Variadic templates / parameter packs** (`template<typename... Ts>`, `sizeof...(Ts)`, fold expressions) | L | Complete: parser, substitution, deduction, fold evaluation, mid-list packs. AST: `PackExpansion`, `SizeofPack`, `FoldExpr` + `is_pack` flag. `SubstitutionPackMap` threads through substitute / deduce / materialize_one / instantiate_on_demand. `materialize_one` pre-expands pack ParamDecls into N concrete ParamDecls with fresh identifiers (`args_0, args_1, …`); body references like `f(args...)` unfold to `f(args_0, args_1, args_2)`. `sizeof...(pack)` folds to IntegerLit. Fold expressions evaluate at substitution time — all four forms (unary right/left, binary right/left) expand into proper left/right-associative BinaryOp chains. Empty explicit `Foo<>` parses against variadic primaries. **Mid-list packs**: `template<T, ...Mid, U> f(T, Mid..., U)` and class partial specs `template<First, ...Mid, Last> struct X<First, Mid..., Last>` work via head/pack/tail split in deduce / build_mapping / select_specialization. |
| ✅ | M3 | **`if constexpr`** | S | Parser marks the IfStmt with `keyword_id == Constexpr` ([`if-stmt`](../src/parser/rules/if_stmt.cpp)). A post-instantiate AST pass [`evaluate_if_constexpr`](../src/semantics/fold_constants.cpp) folds the condition via `try_fold_constant` and splices the chosen branch into the parent's children slot (empty Block when the false branch lacks an `else`). Dead branches never reach lowering or the interpreter — verified end-to-end with `if_constexpr` golden where the dropped branch calls a declaration-only function that would otherwise crash the run. Conds that don't fold (e.g. depend on a function call beyond the AST folder's reach) are left as ordinary IfStmts. |
| 🟡 | M4 | **Structured bindings** (`auto [a, b] = ...`) | M | **Aggregate + array source kinds shipped end-to-end.** Parser: `[const]? auto [&|&&]? [name1, name2, ...] = init ;` produces a `StructuredBindingDecl` node with the qualifier chain synthesised into the Type slot. Scope-builder's `register_structured_binding` infers the source type, walks own-fields of class aggregates (VarDecl / BitFieldDecl / FieldDecl) or steps array elements, and records each binding's per-position type on `Declaration::synthesized_type` — wrapped in `ReferenceType` / `QualifiedType` to match the user-written qualifier chain. Lowering ([`lower_structured_binding_decl`](../src/ir/lower.cpp)) emits a Block: a hidden `__sb_N` local of the init's type (bound as a reference for `auto&` / array sources, copied for plain `auto`), followed by one reference-typed binding local per name initialised with `AddrOf(FieldAccess(__sb, i))` for class aggregates or `AddrOf(Subscript(__sb, i))` for arrays. Bindings model as references uniformly at the IR level — write-through (`auto& [a, b] = p; a = 100;` mutates `p.x`) works without extra ABI machinery. Tests: [`structured_binding_class`](../tests/unit/tree_interp/structured_binding_class.in), [`structured_binding_ref_write`](../tests/unit/tree_interp/structured_binding_ref_write.in), [`structured_binding_array`](../tests/unit/tree_interp/structured_binding_array.in). Covers `std::pair` via aggregate path (public `first` / `second`). **Not yet shipped — tuple-like sources via `std::tuple_size<T>::value` + `get<I>(t)`:** required for `std::tuple` and any class that hides elements (`auto [it, ok] = map.insert(…)`, `auto [k, v] : map`). The customisation-point headers exist under [`std/utility`](../std/utility) / [`std/tuple`](../std/tuple), but neither the scope-builder's tuple-like detection (constexpr-eval `tuple_size<T>::value`) nor the lowering path that emits `get<I>(t)` calls is implemented. Aggregate-decomposition path always wins today even when tuple-like would apply per [dcl.struct.bind]. |
| ✅ | M5 | **`auto` deduction** | M | Narrow + extension + abbreviated function templates + generic lambdas + standard deduction-decay shipped. Narrow: var-decl initializer `auto x = init;` and function return `auto f() { return …; }`. Extension: qualifier variants (`auto&` / `const auto` / `const auto&`) via an auto-anchor walker that finds the bare `auto` inside `ReferenceType` / `QualifiedType` wrappers and splices the inferred type, preserving the surrounding shape; `decltype(auto)` (simplified — replaced wholesale by the inferred type, full value-category preservation deferred to B6); `template<auto N>` non-type template parameters; multiple-return-statement consistency via `types_equal`. **Abbreviated function templates** (`void f(auto x)` and `void f(Concept auto x)`): new `ConstrainedAutoType` NodeKind; a pre-scope-build [`abbreviate_function_templates`](../src/semantics/abbreviated_templates.cpp) pass rewrites every FuncDef/FuncDecl with `auto` params — synthesises `__auto_N` template parameters (names interned in SymbolTable for lifetime), replaces the type slots with dependent NameRefs, wraps the function in a TemplateDecl (or extends an existing one), and conjoins `Concept<__auto_N>` constraint atoms when an `auto` param was concept-prefixed. **Generic lambdas** (`[](auto x){…}`): closure-type synthesis in [`lower_lambdas`](../src/semantics/lower_lambdas.cpp) emits the captures-class with a templated `operator()` (auto params end up as dependent NameRefs against synthesized template params); call-site dispatch resolves `f(args)` through the closure's `operator()<T>` — see B1 Tier 3. **Deduction-decay** in [`resolve_auto`](../src/semantics/resolve_auto.cpp) follows [dcl.spec.auto.deduct]/5.1: plain `auto` strips top-level reference + cv and decays arrays / functions to pointers; wrapper variants (`auto&` / `const auto&`) strip only the outer reference so the wrapper's binding & cv apply. `decltype(auto)` follows [dcl.spec.auto.deduct]/5.2 — a conservative AST-shape `is_lvalue_expr` classification (NameRef / MemberAccess / SubscriptExpr / `*p` / prefix inc-dec / parens are lvalues) wraps the inferred type in `ReferenceType` when the initializer is an lvalue and leaves it bare for prvalues. `infer_type` ([`deduce.cpp`](../src/semantics/deduce.cpp)) now runs a rank-based [expr.arith.conv] usual-arithmetic-conversions ladder on built-in BinaryOp / UnaryOp operands (narrow ints promote to `int`, mixed widths pick the higher rank, `double` beats `float` beats integers, `long` / `long long` differentiate), models bare-function NameRefs as `FunctionType(ret, params)` so `auto fp = freefunc;` deduces `void(*)()` after decay, and infers element type for built-in `SubscriptExpr`. Coverage: [`auto_decay`](../tests/unit/resolved_ast/auto_decay.in), [`auto_promotion_ladder`](../tests/unit/resolved_ast/auto_promotion_ladder.in), [`decltype_auto_value_category`](../tests/unit/resolved_ast/decltype_auto_value_category.in), plus the qualifier-variants test. |
| 🟡 | M6 | **Designated initializers** (`{.x = 1, .y = 2}`) | S-M | Parser shipped. New `DesignatedInit` NodeKind (children: NameRef field, Expr init). New `designated-init` rule recognises `[Dot, NameRef, =, Expr]` inside Block / InitList contexts; runs before `binary-op` so the `=` between field and value isn't claimed as BinaryOp(=). `is_expr_kind(DesignatedInit) = true` so init-list folds them as valid elements. Bonus fix: `init-list` rule used to partially-move-then-bail on validation failure, leaving null children behind — now validates first, moves second. **Deferred:** semantic match against struct fields (verify each .name resolves to a member, check order matches declaration order). |
| ✅ | M7 | **Attributes** (`[[nodiscard]]`, `[[deprecated]]`, `[[maybe_unused]]`, `[[noreturn]]`, `[[likely]]`/`[[unlikely]]`, `[[fallthrough]]`) | S | Parser-only support, all positions. New `AttributeList` NodeKind. `attribute-list` rule folds nested `BracketGroup{BracketGroup{…}}` (the C++ `[[…]]` shape) into a single AttributeList preserving contents verbatim. Tier 1 positions: `decl-modifier` accepts AttributeList as a modifier-style prefix, so `[[nodiscard]] int f();`, `[[deprecated("…")]]`, mixed `[[…]] static int x;` and chained `[[a]][[b]]` all produce a clean `DeclModifierList` decoration. Tier 2 positions: (a) per-param attributes inside ParamList (`void f([[maybe_unused]] int x)`), with the param-loop and shape-detection both skipping leading AttributeList; (b) class-head (`class [[deprecated]] Foo {};`), via `block`'s class-head transparent-token list plus `class-decl` skipping AttributeList between the class-key and the name; (c) branch / loop attributes (`if (..) [[likely]] stmt`, `for (..) [[likely]] stmt`, also while / do / switch / else), absorbed by each stmt rule; (d) standalone statement attributes (`[[fallthrough]];`), accepted by `expr-stmt` as a stand-alone AttributeList element wrapped uniformly as ExprStmt. **Deferred:** per-attribute semantics (actual `nodiscard` discard warnings, `noreturn` flow analysis, `deprecated` use diagnostics, branch-prediction codegen hints) — a diagnostic-time / codegen concern, no parse-side blocker. |
| ✅ | M8 | **Two-phase lookup** (strict standard) | M | Closed end-to-end. **ADL** (free functions + operators) with base-class propagation through `Declaration::bases` and template-type-arg propagation through `TemplateArgList` was already in [`adl.cpp`](../src/semantics/adl.cpp). **Phase-1 binding**: [`mark_dependent_names`](../src/semantics/resolver.cpp) captures `Node::resolved_decl` on each `NameRef` whose ordinary lookup at template-definition scope yields a single non-dependent Declaration. `deep_copy` preserves the cached binding so substituted instances inherit the phase-1 result without re-resolving against the (different) instance scope — [temp.res] / [temp.dep.candidate]. Defining-name slots (FuncDef name child etc.) skip the cache via [`is_defining_name_slot`](../src/semantics/resolver.cpp) so self-bindings don't clutter dumps. `lower_name_ref` consults the cache and short-circuits the lookup. **Post-substitute QualifiedName re-lookup**: `QualifiedName` whose head is concrete (`Container::value_type` after `T → Container`) walks through the same pass and pins the multi-component lookup result on the QualifiedName itself. **Using-directives** — `using namespace X;` populates `Scope::using_directives` (scope_builder handles UsingDirective with `keyword_id == Namespace`, including qualified targets like `using namespace outer::deep;`); [`walk_chain`](../src/semantics/lookup.cpp) unions direct hits with each `using_directives` target's direct names at the same level — [basic.lookup.unqual] / [namespace.udir]. **Hidden-friend ADL with strict invisibility**: friend functions defined inline inside a `ClassBody` are rerouted to the enclosing namespace AND immediately pulled out of its `by_name` so ordinary lookup can't reach them. The Declaration stays in `SymbolTable::decls_` (lower.cpp walks ClassBody directly to collect functions, so IR generation still picks it up) and on the class's `Declaration::hidden_friends`. The ADL machinery returns an `AdlAssociated{namespaces, classes}` struct from [`associated_entities`](../src/semantics/adl.cpp); `adl_lookup_functions` walks each class's `hidden_friends` for the called name. Forward-declared friends (`friend void f(X);` without a body) stay visible via ordinary lookup as the standard prescribes — the strict invisibility kicks in only on inline-defined friends. `collect_one_function` in lower.cpp honours `mods.is_friend` and skips synthesising an implicit `this` parameter; it also sets `current_scope_` to the function's enclosing scope so a friend rerouted to a namespace resolves its parameter types from the right place. **Inherited member lookup unified into generic `lookup()`** — `Scope::owning_decl` round-trips Class scope ↔ Class Declaration in O(1) (populated by scope_builder at class-scope creation); `walk_chain` extends to walk the transitive `Declaration::bases` chain for Class scopes, with diamond detection on `seen` set, surfacing ambiguity through `LookupResult::is_ambiguous`. lower.cpp's ad-hoc inherited-member fallback in `lower_name_ref` is gone — inherited member references now flow through the same lookup → `find_field` path used by own members. Tests under `tests/unit/tree_interp/`: [`using_namespace_basic`](../tests/unit/tree_interp/using_namespace_basic.in), [`using_namespace_qualified`](../tests/unit/tree_interp/using_namespace_qualified.in), [`friend_inline_function`](../tests/unit/tree_interp/friend_inline_function.in), [`friend_inline_in_namespace`](../tests/unit/tree_interp/friend_inline_in_namespace.in), [`friend_adl_via_base`](../tests/unit/tree_interp/friend_adl_via_base.in) (hidden friend from a base class found via ADL on the derived). |
| ✅ | M9 | **Member initializer for non-static fields** (`class C { int x = 5; };`) | S | Parsing complete: equals-form (`int x = 5;`) shapes into VarDecl inside ClassBody; brace-init (`int z{42};`, `int z{};`) folds via `init-list` running inside ClassBody / Block when prev = NameRef, prev-2 = Type, and var-decl accepts `Type Name InitList ;`. Lowering side: each Field carries side-table pointers (`Class::field_init_ast` parallel to `fields`; `nv_field_init_ast` parallel to `nv_fields`) that `flatten_class_fields` captures from `VarDecl.children[2]`. A dedicated [`lower_member_initializers`](../src/ir/lower.cpp) pass runs after function bodies, lowering each captured AST init through the regular `lower_expr` machinery (single-element InitList collapses to its child for brace-init) and storing the result in `Class::field_init_ir`. Interp side: [`default_value`](../src/backends/tree_interp/tree_interp.cpp) takes an optional `Interpreter*` and evaluates `field_init_ir[i]` via `eval_standalone` when constructing each own field — so `S s;`, `new S`, and `new S[N]` all honour the declared defaults instead of zero-init. Tests: [`member_init_defaults`](../tests/unit/tree_interp/member_init_defaults.in), [`member_init_heap`](../tests/unit/tree_interp/member_init_heap.in). **Deferred:** multi-element brace-init for compound types (`Point{1, 2}` member-init currently falls back to a placeholder); only single-element brace-init / equals-form lowers today. |
| ✅ | M10 | **`explicit operator T()`** | S | `Declaration::is_explicit` flag set by scope-builder when a DeclModifierList wraps a conversion operator with the `explicit` keyword. `user_defined_conversion` filters explicit-flagged declarations out of the implicit-conversion path, so `eat_int(foo)` no longer silently invokes `explicit operator int()`. Explicit-cast contexts (`static_cast<T>(obj)`) don't go through that rank and are unaffected. Also handles C++20 conditional `explicit(condition)` — `decl-modifier` rule absorbs the parenthesised expression; literal `true`/`false` directly gates `is_explicit`. **Non-literal conditions** now flow through [`try_fold_constant`](../src/semantics/fold_constants.cpp); literal-arithmetic / comparison / logical forms (`explicit(1+1==2)`, `explicit(sizeof(int)==4)` once `sizeof` lands, etc.) fold to a BoolLit and gate properly. Function-call conds still conservatively map to explicit (those need the late backend-aware folder, which runs after scope-build). |
| ✅ | M10.5 | **`explicit` on single-arg constructors** + ctor-based implicit conversion | M | `user_defined_conversion` now has two paths: source-side `operator T()` (existing) and target-side ctor `T(source)` (new). Target path resolves the param class, walks ctors in its class scope, requires a single effective parameter (subsequent ParamDecls must have default args — detected via 3-child ParamDecl layout), and matches the first param's type against the arg via `conversion_rank` with UDC suppressed. The recursion guard (`allow_udc=false`) blocks UDC+UDC chains while preserving the standard-conversion → UDC path (`char → int → Wrap`). `is_explicit` ctors are filtered out exactly like explicit conversion operators. |

### Small chunks (low-hanging fruits)

| | ID | Feature | Size | Notes |
|--|----|---------|------|-------|
| ✅ | S1 | `noexcept` specifier + operator | S | Trailing `noexcept[(expr)]` absorbed by func-decl / func-def. |
| ✅ | S2 | `alignas` / `alignof` | S | `alignas(N)` strips at decl-prefix and inside class heads; `alignof(T)` shares the `sizeof` rule. |
| ✅ | S3 | `asm` block | S | `asm("string");` → AsmStmt. |
| ✅ | S4 | Function-try-block | S | Free functions, ctors (with or without mem-init-list), dtors. The `try` keyword between param-list and `:` is now skipped by mem-init-list; try-stmt absorbs the resulting MemInitList as its first child. |
| ✅ | S5 | `goto` / labels | S | Parser + runtime. `GotoStmt` / `LabelStmt` rules; `IrKind::Goto` / `IrKind::Label` + `label_name` field on IrNode; `FlowStatus::Goto` carrying the target label. The Block evaluator routes intra-block jumps (forward or backward) by scanning children for a matching `Label` and resuming at that index — no cleanup since locals stay in scope. Cross-scope jumps bail with cleanup and propagate up the unified scope-exit cleanup model (see [tree_ir.md](tree_ir.md) "Unified RAII cleanup + goto + Exceptions") — inner Block's dtor fires while the Goto-flow flows past it. While/For propagate Goto out of their body like Return. Unresolved-at-function-exit goto raises a host-side runtime_error. Tests: [`goto_forward_basic`](../tests/unit/tree_interp/goto_forward_basic.in), [`goto_backward_loop`](../tests/unit/tree_interp/goto_backward_loop.in), [`goto_cross_scope_cleanup`](../tests/unit/tree_interp/goto_cross_scope_cleanup.in). **Deferred:** forward goto past a class-typed VarDecl (the cleanup would fire dtor on an unconstructed local — standard forbids this anyway); backward goto re-running class VarDecls (would leak the prior instance — also non-portable in standard C++). |
| ✅ | S6 | `using enum` (C++20) | S | Unified UsingDirective covers `using X;`, `using namespace X;`, `using enum X;`. |
| ✅ | S7 | Inline namespaces | S | `inline namespace X { … }` recorded on NamespaceDecl via `keyword_id`. |
| ✅ | S8 | Anonymous unions / structs | S | ClassDecl with no name child; members injected into enclosing scope. |
| ✅ | S9 | Bit-fields (`int x : 4`) | S | New BitFieldDecl node + dedicated rule. |
| ✅ | S10 | Pointer-to-member type (`int Class::*`) | M | New MemberPointerType node + rule, runs before pointer-type. |
| ✅ | S11 | `obj->*pm` / `obj.*pm` | S | Added to `op_precedence` so binary-op picks them up. |
| ✅ | S12 | Three-way comparison synthesis (default `operator<=>`) | S | `auto operator<=>(const T&) const = default;` now derives all six relational ops (`<`, `<=`, `>`, `>=`, `==`, `!=`) per [class.spaceship]. The [`derive_comparison_ops`](../src/semantics/derive_comparison_ops.cpp) pass (runs before `build_scopes`) walks each ClassBody, finds defaulted-spaceship FuncDecls, collects own data-member names, and splices six synthetic `FuncDef`s in place — each with a lexicographic body built from `this->fX < __rhs.fX` chains (`if-return` cascade for the strict-less ops, `if-return-false` cascade for `==`/`!=`). The synth param's name slot is forced to `__rhs` so the body can reference it. Lowering side: `collect_one_function` accepts `OperatorName` for the six derived ops plus `<=>`, and `lower_binary_op` consults the BinaryOp's `resolved_decl` to emit a regular `Call` to the picked member operator (via the new `lower_overloaded_bin_op` helper; reference parameters bind via `bind_ref`). `ThisExpr` gets a `VarRef this_var_` lowering so the synthesised body's `this->f` member accesses resolve. Tests: [`spaceship_default_ops`](../tests/unit/tree_interp/spaceship_default_ops.in) and the updated [`spaceship_defaulted_derives_ops`](../tests/unit/symbols/spaceship_defaulted_derives_ops.in). |
| ✅ | S13 | Friend class declarations | S | Forward-decl ClassDecl now legal; `friend class X;` flows through decl-modifier. |
| ✅ | S14 | `concept` declarations (subset of B4) | S | Subsumed by B4: parser, scope-binding, constraint evaluator, and overload-filter all in place. |
| ❌ | S15 | Reflection / `__builtin_*` family (C++26 territory) | M+ | Per-builtin; only as needed. |

## Strategic targets

| Target | Critical features | Cost band |
|--------|-------------------|-----------|
| **Self-hosting cpplet** — parse + compile its own source | B1 (lambdas) + std-lib parse-cleanliness + minimal codegen (B7 trimmed) | 3-6 months |
| **C++23 parse-only completeness** — accept any valid C++23, ignore semantics for unimplemented bits | B2, B3, B4, B4.5, B5 + M-series | 2-3 months |
| **Academic compiler** — useful for research / experimentation | All of the above + B6 + diagnostics quality | 6-12 months |
| **Production-quality** | + ABI, perf, real std-lib implementation, linker integration | years |

## Suggested order of attack

Each step opens the next; cross-cutting prerequisites in
parentheses. Items marked ✅ are landed; ❌ remain.

1. ✅ **B1 lambdas** — unlocked self-hosting + std-lib parsing.
2. ✅ **B6 constexpr evaluation** — done via Tree IR + unified
   Backend ([`tree_ir.md`](tree_ir.md)). Opened M3 + real
   `static_assert` + NTTP arith + `consteval` enforcement.
3. ✅ **M5 `auto` deduction** + ✅ **M9 member initializers**.
4. ✅ **B5 exceptions** — parser + runtime via unified scope-exit
   cleanup model. `try`/`catch`/`throw`/`throw;` rethrow / RAII
   unwinding / public-base handler matching / function-try-block
   on free functions / uncaught → terminate diagnostic; `noexcept`
   enforcement still deferred (spec is consumed by the parser
   without recording today).
5. ✅ **M1 specialization**.
6. ❌ **B7 codegen MVP** — first end-to-end demo (constexpr ints →
   WASM). The biggest remaining single piece for "real compiler".
7. ✅ **B4 concepts** — Tier 1-5 landed (synthetic concepts).
8. ❌ **B4.5 standard concept library** — type-trait intrinsics +
   `declval` + parse-cleanliness of `<type_traits>` so `<concepts>`
   finally works end-to-end against the real std layer.
9. ✅ **M2 variadic templates / packs**.
10. ❌ **B3 coroutines** — niche but cheap once codegen exists.
11. ❌ **B2 modules** — the heaviest infrastructure piece.

Mid-stream IR-coverage bumps tracked in [`tree_ir.md`](tree_ir.md)
(virtual methods + inheritance, references + temporary lifetimes,
RAII, heap, C-arrays + pointer arithmetic, exception runtime,
unified scope-exit cleanup model) are all landed. These didn't sit
cleanly above as "open the next" gates — they're capability
extensions that gate specific real-world programs.

## Notes on cost realism

cpplet's pace is fast because **architecture × LLM assistance** is
multiplicative. A piece marked "L" here is 1-2 weeks of human-only
work for an experienced compiler engineer; in our setup, each is
typically 2-4 hours of focused session time.

The "S/M/L/XL" sizes assume the same multiplier. Codegen (B7) and
modules (B2) are the only XL items — they're XL not because the
work is intrinsically that much larger, but because each touches
infrastructure (object emission, link model, BMIs) we haven't yet
built. The rule-rewriting parser will not save us there.
