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
- ✅ Inheritance — single base, multiple base, **virtual base**
  (including the diamond shape; transitive `virtual_subobjects`
  set on `ir::Class` deduplicates the shared sub-object across
  derived paths and the constructor/destructor sequence honours
  the standard "most-derived first" virtual-base init order),
  and **`friend class X`** access through private/protected
  members. Tests:
  [`virtual_inheritance_single`](../tests/unit/tree_interp/virtual_inheritance_single.in),
  [`virtual_inheritance_diamond`](../tests/unit/tree_interp/virtual_inheritance_diamond.in),
  [`virtual_inheritance_method`](../tests/unit/tree_interp/virtual_inheritance_method.in),
  [`raii_vbase_diamond`](../tests/unit/tree_interp/raii_vbase_diamond.in),
  [`friend_inline_function`](../tests/unit/tree_interp/friend_inline_function.in).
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
- ✅ Template-argument deduction — compound patterns `T`, `T*`,
  `T&`, `T&&` (forwarding reference, with `[dcl.ref]/6`
  reference-collapsing), `const T`, `T[N]` (array element type +
  array-size NTTP deduction; NTTP names join the deducible set only
  when at least one TemplateTypeParam is present, so pure-NTTP
  templates stay on the explicit-args path), `Ret(Args)` /
  `Ret(*)(Args)` function-pointer patterns. Pointer parameters
  deduce from array arguments too — standard array-to-pointer
  decay applied during pattern matching (`first(T* p)` accepts
  `int[3]` and binds `T = int`). **Forwarding-ref deduction**
  ([temp.deduct.call]/3): parser stamps the `&&` form on
  `ReferenceType::punct_id` (and `func-param-rescue` recovers
  `BinaryOp(&&, T, x)` ambiguous parses); `deduce_pattern` detects
  `ReferenceType<NameRef T>` with the rvalue-ref marker and binds
  `T = arg_type` for rvalues / `T = ReferenceType<arg_type>` for
  lvalues (`is_lvalue_arg` classifies the call arg);
  `substitute` collapses `T& &` / `T& &&` / `T&& &` to `T&` and
  leaves `T&& &&` as `T&&` per [dcl.ref]/6. **`T(U)` function-
  pointer patterns**: new [`func-pointer-param`](../src/parser/rules/func_pointer.cpp)
  parser rule recognises `Ret (*Name)(Args)` inside a parameter
  ParenGroup (three declarator shapes — raw `[*, Name]`,
  `[UnaryOp(*, Name)]`, ParenExpr-wrapped) and emits the proper
  `ParamDecl(PointerType(FunctionType(R, ParamList(Args))), Name)`;
  `param-list` and the single-unnamed bail-out both pass-through
  pre-folded ParamDecls; `deduce_pattern` walks `FunctionType`
  (return + per-param) for the `T(U)` shape per
  [temp.deduct.type]/8. Tests:
  [`template_deduce_array`](../tests/unit/tree_interp/template_deduce_array.in),
  [`template_deduce_forward_ref`](../tests/unit/tree_interp/template_deduce_forward_ref.in),
  [`func_pointer_param`](../tests/unit/parser/func_pointer_param.in)
  (parser golden — runtime e2e for `kind(&helper)` blocked on
  cpplet's separate "address-of function" / function-pointer
  expression lowering gap).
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
- ✅ Conversion rank ladder — aligned with C++ standard
  ([over.ics.rank]) at the major-step level (`exact / cv /
  promotion / conversion / user-conversion / incompat`) with the
  full sub-rank ladder layered in: preserved-sign rule
  ([conv.rank], `int→int` < `int→unsigned`), boolean conversion
  ([conv.bool], worst sub-band), `T*`→`void*` ([conv.ptr]),
  `nullptr_t`→pointer ([conv.ptr]/1), reference-binding rules
  ([over.ics.rank]/3.3 — `T&` prefers lvalue, `T&&` prefers
  rvalue, `const T&` accepts both, non-const `T&` to rvalue is
  effectively excluded), and the function-pointer noexcept
  conversion ([conv.fctptr]/1 — `R(*)(Args) noexcept` →
  `R(*)(Args)` at a cv-adjust sub-rank, and reverse non-noexcept→
  noexcept rejected). Function-to-pointer decay ([conv.func])
  also handled.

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
| ✅ | B3 | **Coroutines** (`co_await`, `co_yield`, `co_return`) | L | Multi-tier roll-out per [`coroutines.md`](coroutines.md). **Tier 0 ✅**: parser folds `co_*` into `CoAwaitExpr` / `CoYieldExpr` / `CoReturnStmt`; scope-builder's [`body_has_co_construct`](../src/semantics/scope_builder.cpp) walker (stops at lambdas + unevaluated-operand contexts) flags `Declaration::is_coroutine`; [`resolve_coroutine_promise_types`](../src/semantics/resolve_coroutines.cpp) caches `R::promise_type` on the function declaration; validity gate diagnoses `return` inside a coroutine. **Tier 1 ✅**: synchronous awaitable rewrite via [`lower_coroutines`](../src/semantics/lower_coroutines.cpp). `co_yield E` → `co_await __frame->promise.yield_value(E)`; `co_await E;` → `E.await_resume();`; `co_return [E];` → `__frame->promise.return_*([E]); goto __coro_final;`. **Tier 2a ✅**: heap-allocated frame via new pre-scope pass [`synth_coroutine_frames`](../src/semantics/lower_coroutines.cpp). Synthesised `struct __CoroFrame_<fn> { int state; R::promise_type promise; <param fields>; };` lives at top level; the ramp allocates it via `new`. Side-fixes to lower.cpp's `collect_classes`/`collect_functions` recurse into nested ClassBody. **Tier 2b ✅**: ramp / resume function split. The synth pass also emits a stub `void __<fn>_resume(__CoroFrame_<fn>*)` next to each frame class; `lower_coroutines` moves the entire user body (with co_* rewrites) into the resume function and rewrites the original function into a ramp that allocates the frame, copies parameters into `__frame->arg_<name>` fields, calls `__cpplet_set_current_frame(__frame)`, evaluates `get_return_object()`, calls the resume function once, and returns the return-object. A new `rewrite_param_refs` walker reroutes user-body NameRefs that point at the ramp's parameters to `__frame->arg_<name>` so the resume function (which only sees `__frame`) can still read them. **Tier 2c ✅**: `coroutine_handle::resume()` / `done()` wired. Four cpplet-specific intrinsics injected via `inject_compiler_builtins` (`__cpplet_set_current_frame`, `__cpplet_current_frame`, `__cpplet_coro_resume`, `__cpplet_coro_done`); `std/coroutine`'s `coroutine_handle::resume()` / `done()` / `from_promise()` rewired to call them. The tree-interp intercepts the intrinsics by Function name (no IR-level indirect call needed): `set_current_frame` pushes a frame pointer on a side-channel stack, `current_frame` reads it (so `from_promise` from inside `get_return_object` returns a valid handle), `coro_resume` derives the resume-function name from the frame's class type (`__CoroFrame_<fn>` → `__<fn>_resume`) and calls it, `coro_done` reads `state == -1`. `register_cpplet_intrinsic_stubs` synth's an `ir::Function*` for each intrinsic so the lowerer's call-resolution path finds them; `lower_call_expr` got a lookup-by-name fallback so synth call sites (without `resolved_decl`) resolve cleanly. Tests under `tree_interp/`: [`coroutine_t1_co_return`](../tests/unit/tree_interp/coroutine_t1_co_return.in), [`coroutine_t1_co_yield`](../tests/unit/tree_interp/coroutine_t1_co_yield.in), [`coroutine_t1_co_return_value`](../tests/unit/tree_interp/coroutine_t1_co_return_value.in), [`coroutine_t2_promise_on_heap`](../tests/unit/tree_interp/coroutine_t2_promise_on_heap.in), [`coroutine_t2c_handle_resume`](../tests/unit/tree_interp/coroutine_t2c_handle_resume.in), [`coroutine_t2c_handle_done`](../tests/unit/tree_interp/coroutine_t2c_handle_done.in). **Tier 2d ✅** state machine: every `co_await` now expands at AST time into a 3-statement suspend protocol spliced at the parent block's level — `if (!E.await_ready()) { __frame->state = K; E.await_suspend(); return; } __coro_resume_K: {} E.await_resume();` — plus a dispatcher header in the resume function (`if (state == k) goto __coro_resume_k;`). States are assigned 1 to N: 1 for `initial_suspend`, 2..M for each `co_await` in the user body (including each `co_yield` that rewrote into one), M+1 for `final_suspend`; state -1 marks "done". Goto-walk-up + Goto-target-in-immediate-children means labels must live at the same Block level as the dispatcher — `lower_coroutines` therefore splices the user body's children flat into the resume body. Cleanup tolerance: the Block evaluator now skips cleanup statements whose primary VarRef target isn't in `env` (a suspend `return` may skip past a temp's VarDecl, leaving its slot uninit; without the skip, scope-exit dtors crash). Tests: [`coroutine_state_machine_generator`](../tests/unit/tree_interp/coroutine_state_machine_generator.in) (suspend_never initial + 3 suspend_always co_yields, 3 resumes), [`coroutine_state_machine_lazy`](../tests/unit/tree_interp/coroutine_state_machine_lazy.in) (suspend_always initial — body lazy-starts on first resume). **Tier 2e ✅** `destroy()` + `await_suspend` + `<coroutine>` integration: fifth intrinsic `__cpplet_coro_destroy(p)` forces `state = -1` (interp can't free heap allocations yet — closest "destroyed" signal we have); `__cpplet_coro_resume` checks state-≠-1 before dispatching so post-destroy resume is a no-op. `handle::destroy()` in std/coroutine now calls it. State-machine emission passes the frame pointer as `await_suspend`'s argument (cpplet-deviating from the standard's `coroutine_handle<>` — std/coroutine's `suspend_never` / `suspend_always` accept `void*` to match). **Tier 3 ✅** implicit `unhandled_exception` + awaiter spilling: (a) the interp's `__cpplet_coro_resume` dispatch wraps the resume call in `try { … } catch (PendingException& e) { promise.unhandled_exception(); state = -1; }` — uncaught throws inside the coroutine body route through the promise's handler and mark the frame done. The ramp's initial body run also goes through `__cpplet_coro_resume` so the same wrapper covers it. (b) Awaiter spilling: `lower_coroutines` looks up the promise's `initial_suspend` / `final_suspend` / `yield_value` method return types via `resolve_promise_class` + `promise_method_return_type`, splices matching `__awaiter_init` / `__awaiter_final` / `__awaiter_yield` fields onto the frame class's `ClassBody`, and emits a `build_spilled_protocol` that stores the awaiter into the field once (`__frame->__awaiter_K = E;`) before any `await_ready` / `await_suspend` / `await_resume` call. Stateful awaiters (e.g. `yield_value` with side effects in the construction path) now fire their side effects exactly once per `co_yield`. Falls back to 3-eval `build_suspend_protocol` when the method's return type can't be resolved (multi-overload `yield_value`, etc.). **User-level `co_await E` spilling**: the walker runs `infer_type` on the awaiter expression at rewrite time; if the type resolves, splices a per-suspend `__awaiter_K` field of that type onto the frame's `ClassBody` and uses the spilled protocol. Falls back to 3-eval otherwise. **Tier 4 ✅** control-flow flattening + generic local spilling: a new pre-pass `flatten_co_control_flow` converts `if`/`while`/`for` containing `co_*` into flat goto/label form so the resume function's top-level dispatcher can `goto` the suspend's resume label. `if (cond) { … co_* … }` becomes `if (!cond) goto __endif_K; … __endif_K: {}` (with else: `… goto __endif_K; __else_K: {} … __endif_K: {}`); `while (cond) { … co_* … }` becomes `__while_top_K: {} if (!cond) goto __while_end_K; … goto __while_top_K; __while_end_K: {}`; `for (init; cond; step) { … co_* … }` becomes `init; __for_top_K: {} if (!cond) goto __for_end_K; … __for_step_K: {} step; goto __for_top_K; __for_end_K: {}`. `break`/`continue` inside loop bodies rewrite to `goto __end_K` / `goto __continue_K` (for `while` the continue target is `__top`, for `for` it's `__step` so increment fires). After flattening, a second pass `spill_locals` walks the user body's top-level VarDecls (including ones lifted from `for`-init), splices matching `__local_<name>_K` fields onto the frame's `ClassBody`, replaces each VarDecl with `__frame->__local_<name>_K = init;`, and `rewrite_local_refs` redirects all NameRefs to the spilled Declaration through the frame. With spilling, the loop counter survives across suspends — `for (int i = 0; i < 5; ++i) co_yield i;` works. `expose_user_locals` mirrors the original Declarations into the resume scope so the lowerer's `lower_var_decl` find_direct call succeeds. Tests: [`coroutine_nested_if`](../tests/unit/tree_interp/coroutine_nested_if.in), [`coroutine_while_loop`](../tests/unit/tree_interp/coroutine_while_loop.in), [`coroutine_for_loop`](../tests/unit/tree_interp/coroutine_for_loop.in). **Tier 5 ✅** range-based-for over coroutine generators: a new [`desugar_range_for_loops`](../src/semantics/desugar_range_for.cpp) AST pass (runs before `build_scopes`) converts `for (T x : range) body` into `{ auto __range = range; auto __it = __range.begin(); auto __end = __range.end(); while (__it != __end) { T x = *__it; body; ++__it; } }`. Combined with two extra `resolve_overloads` ↔ `resolve_auto_types` cycles in the pipeline to settle the auto-chain (range → range.begin()'s return type → operator!= dispatch on iterator), plus unary-operator overload dispatch in the lowerer (`operator*` / `operator++` / etc. now route to the resolved member function, alongside the binary-op path that was already there), `for (int x : counts()) sum += x;` works end-to-end where `counts()` is a state-machine coroutine. Test: [`coroutine_range_for`](../tests/unit/tree_interp/coroutine_range_for.in) (4 co_yields → range-for sums → 10). **Tier 5 polish ✅**: `coroutine_handle<void>(void* p)` implicit ctor in [`std/coroutine`](../std/coroutine) lets the standard `await_suspend(coroutine_handle<>)` signature accept cpplet's raw-frame-pointer arg (the state-machine emission stays as a `void*` pass; the ctor handles the conversion). `std::suspend_never` / `std::suspend_always` now use the standard `await_suspend(coroutine_handle<> h)` signature; [`std/generator`](../std/generator) gets a real implementation (drives a state-machine coroutine via cpplet intrinsics rather than the standard's `coroutine_handle<P>::promise()` path) so future range-for-over-`std::generator<T>` can light up once cpplet's class-template-as-variable-type / using-alias-promise-lookup gaps are closed (separate pre-existing limitations: `Box<int> b;` doesn't yet trigger on-demand instantiation of `Box<int>` as a struct lowering target, and `using IntGen = std::generator<int>;` followed by `IntGen counts()` doesn't see the underlying class's `promise_type` member through the alias). Heap-frame deallocation is out of scope: cpplet's tree-interp doesn't free `new` allocations at all today, so `destroy()` only marks `state=-1`. |
| ✅ | B4 | **Concepts** (`concept`, `requires` clauses + expressions) | L | Language mechanism shipped across five tiers + tail-cleanup — detailed plan in [`concepts.md`](concepts.md). Tier 1: parser absorbs trailing `requires`-clauses (template head + declarator), scope-builder registers `ConceptDecl` as `DeclKind::Concept`, `Declaration::constraint_expr` threads the constraint into the picker. Tier 2: [`evaluate_constraint`](../src/semantics/constraint.cpp) handles bool-literal, `&&` / `\|\|` / `!`, and concept-id atoms; picker filters candidates whose constraint is unsatisfied (SFINAE-style). Tier 3: simple requirements inside `requires { … }` piggy-back on slice-6 `SubstitutionResult.ok`. Tier 4: type / nested / compound requirements fully wired. **Compound result-type check** (`{ expr } -> Concept;`): a fresh [`synthesise_req_param_scope`](../src/semantics/constraint.cpp) registers the requires-expr's parameters (`requires(T x) {…}`) as `Variable` Declarations in a synthetic `Function`-kind scope whose `synthesized_type` slot holds each param's substituted type — so the rest of the compiler's `infer_type` / `lookup_name_decl` machinery answers "what's the type of `x`?" inside the compound's `{ expr }` body uniformly. [`check_compound_result_type`](../src/semantics/constraint.cpp) substitutes `expr` against the outer template mapping, infers its type against that synthetic scope, then synthesises `Concept<inferred_type, …>` (or prepends to the explicit `Concept<extra-args>` form) and routes it through `eval_concept_id`. Tier 5: CNF/DNF subsumption tie-break with `||`-aware distribution (concept-ids as opaque atoms keyed by `(name, args)`). Tail-cleanup: type-constrained template parameter (`template<C T>`) reclassified during scope-binding — `TemplateNonTypeParam` mutates into `TemplateTypeParam` and the implicit `C<T>` atom is conjoined with any user-written constraint via `Declaration::synthesized_constraint`. **Abbreviated function templates** (`void f(C auto x)`): closed under M5 via the [`abbreviate_function_templates`](../src/semantics/abbreviated_templates.cpp) pass — `auto` params synthesize fresh template parameters, concept-prefixed `auto` injects an implicit `C<__auto_N>` atom into the wrapping `TemplateDecl`'s constraint. **Std `<concepts>`** (B4.5 fold-intrinsics machinery now in place): the header parses and instantiates cleanly through cpplet — typical patterns (`std::same_as<T, U>`, `std::integral<T>` via wrapping concept, `std::convertible_to<…>`, the `swappable` / `equality_comparable` family) compose, instantiate, and run. Tests: [`concepts_compound_result_type`](../tests/unit/tree_interp/concepts_compound_result_type.in) (compound `{ x } -> Concept` discriminates between admissible / non-admissible overloads end-to-end via SFINAE). **Deferred (precision items, not blockers):** (a) Strict standard subsumption with mapping-tagged atom identity (Tier 5.5) — the current opaque-atom keying handles the common cases (distinct concepts, strict supersets, `\|\|`-distribution) correctly per the comment in `normalize`; the standard's full atomic-constraint-identity rule (where two concepts aliasing the same body must still compare as different atoms via source-expression provenance) is parked behind that comment until a real std-lib header forces the discrimination. (b) Constraint evaluator's treatment of non-concept `TemplateId` (variable-template trait references like `std::is_integral_v<T>`) — they currently route through `eval_concept_id` and, finding no concept, conservatively short-circuit to `satisfied=true`; truly value-aware evaluation would need full constexpr-time variable-template instantiation + member-access fold. Practical impact: concept bodies that delegate exclusively to trait-`_v` references gate as conservatively-satisfied rather than truly discriminating on the trait. (c) Parser disambiguation between `QualifiedName<T>` (qualified TemplateId) and `Name < expr > …` in trailing-requires position — wrap with parentheses (`requires (std::integral<T>)`) until a smarter than-greater disambiguation lands. |
| ✅ | B4.5 | **Standard concept library** (`<concepts>`, `<type_traits>`) | L | Intrinsic surface covered via [`fold_intrinsics`](../src/semantics/intrinsics.cpp) (AST pass after `mark_dependent_names`) + scope-builder's [`inject_compiler_builtins`](../src/semantics/scope_builder.cpp) (synthetic Declarations at root scope, hidden from `dump_symbols` via `Declaration::is_compiler_builtin`). **Compile-time fold** rewrites recognised CallExpr's to a literal / simpler AST shape: type classifiers (`__is_class/union/enum/scoped_enum/polymorphic/empty/aggregate`) via a `classify(T)` helper; relationships (`__is_base_of`, `__is_pointer_interconvertible_base_of`, `__is_layout_compatible`) via `Declaration::bases` + `is_derived_from`; conservative-true predicates (`__is_constructible`, `__is_assignable`, `__is_trivial`, `__is_trivially_copyable`, `__is_trivially_destructible`, `__is_standard_layout`, `__has_unique_object_representations`, `__reference_constructs_from_temporary`, …); `__has_virtual_destructor` scans ClassBody for a virtual dtor; **`__is_final`** reads `Node::is_final` on the ClassDecl (parser captures the contextual `final` keyword after the class name); **`__is_abstract`** walks ClassBody for any FuncDecl with `Node::is_pure_virtual` set (parser captures the trailing `= 0`). **Runtime builtins**: `__builtin_addressof(x)` rewrites to `UnaryOp(Amp, deep_copy(x))` so any user `operator&` is bypassed; `__builtin_unreachable()` folds to an empty Block; `__builtin_LINE()` folds to an `IntegerLit` of the call-site's line. **FP specials** (`__builtin_huge_val*`, `__builtin_inf*`, `__builtin_nan*`, `__builtin_nans*`) fold to `FloatLit` carrying the host's `numeric_limits<double>::infinity()` / `quiet_NaN()` / `signaling_NaN()`. **Injected compiler-builtin Declarations**: `__builtin_va_list` as a Type, `__builtin_va_start/end/arg/copy` and `__builtin_coro_promise` as Function stubs — registered at root scope so `<cstdarg>` and `<coroutine>` resolve without choking; SymbolTable grows `adopt_synth_node` to own the synthetic AST nodes. **Deterministic dumps**: `Declaration::creation_order` (monotonic in `make_declaration`) is the final tie-break in symbol-dump sort, so the dump survives bucket-count shifts in `Scope::by_name` (the builtin injection moves the unordered_map's iteration). **`__underlying_type(E)`** is parsed as a CallExpr (func-call rule wins at the priority band) and a dedicated [`UnderlyingTypeRule`](../src/parser/rules/underlying_type.cpp) collapses it to `BuiltinType int` — `using T = __underlying_type(E);` then flows through the standard using-alias machinery (refinement: honour `enum E : long {}` explicit underlying — currently every enum reports as int). **`__make_integer_seq<Tmpl, T, N>`**: the intrinsics walker rewrites it to `Tmpl<T, 0, 1, …, N-1>` when `N` is a literal IntegerLit. **`__builtin_FILE()` / `__builtin_FUNCTION()`** now fold to interned `StringLit` text — input path comes via `fold_intrinsics(file_name=…)` plumbed from compiler.cpp, the walker tracks the enclosing FuncDef's name. **Extended floating-point types** (`_Float16/32/64/128`, `__bf16`): added as primary type keywords in the lexer's keyword table + `is_type_kw` / `is_primary_type_kw`; `lower_type` maps each to `Float(16/32/64/128)` IR widths (`__bf16` shares the 16-bit Float carrier with `_Float16` for v1). Tests: [`intrinsic_full`](../tests/unit/tree_interp/intrinsic_full.in) (~30 compile-time assertions), [`intrinsic_fp_specials`](../tests/unit/tree_interp/intrinsic_fp_specials.in), [`intrinsic_underlying_type`](../tests/unit/tree_interp/intrinsic_underlying_type.in), [`extended_fp_types`](../tests/unit/tree_interp/extended_fp_types.in). **SFINAE probes for constructibility / assignability** (`__is_constructible`, `__is_trivially_constructible`, `__is_nothrow_constructible`, `__is_assignable`, `__is_trivially_assignable`, `__is_nothrow_assignable`) implemented as [`can_construct_type` / `can_assign_type`](../src/semantics/overload.cpp) in the overload module: walk the candidate ctor / `operator=` set, rank each via `conversion_rank`, report `true` iff at least one ranks compatibly with the arg pack. Implicit copy/move ctor + assign covered via same-class fast-paths; aggregate / no-user-ctor classes report `true` for compatible arities. Trivially-X narrows to candidates without a user-written body (matches `= default` / declaration-only); nothrow-X narrows to candidates carrying `noexcept`. The probe resolves type names through `Node::resolved_decl` (phase-1 cache) so it works at AST-fold time without needing a scope cursor. Test: [`intrinsic_sfinae_constructible`](../tests/unit/tree_interp/intrinsic_sfinae_constructible.in).  **Deferred:** `__make_integer_seq` end-to-end via the std `make_integer_sequence` alias (the substituted RHS becomes the magic TemplateId, but downstream resolution of the alias's body isn't yet wired); explicit-underlying-type honouring for `__underlying_type(enum E : long {})`. |
| ✅ | B5 | **Exceptions** (`try`/`catch`/`throw`/`noexcept` spec + operator) | M | **Parser-side fully closed.** `try`/`catch (T [name]) / catch (...)` + `throw expr` / `throw;` rethrow fold cleanly; function-try-blocks land on free functions, ctors with mem-init-list, dtors (in-class and out-of-line), and methods; catch param is registered in the handler scope. Trailing exception specifications are absorbed by a single [`absorb_exception_spec`](../src/parser/rule_helpers.h) helper that covers every function-shape rule — `func-decl`, `func-def`, `ctor-decl`, `ctor-def`, `dtor-decl`, `dtor-def`, `out-of-line-dtor`, `conversion-op-decl`, `func-pointer-decl`, `func-pointer-type`, and `lambda-expr`. The helper accepts `noexcept`, `noexcept(expr)` (both as keyword + paren and as a pre-folded `NoexceptExpr` node), and the legacy C++03 dynamic spec `throw()` / `throw(T1, T2, …)` (removed in C++17 but still appears in legacy headers). **`noexcept(expr)` operator** folds via a pre-scope-builder AST pass ([`fold_noexcept_operator`](../src/semantics/fold_constants.cpp)) to a conservative `BoolLit true` — cpplet doesn't model runtime throwing, so "nothing throws" is the universal answer. Coverage test: [`exception_spec_complete`](../tests/unit/parser/exception_spec_complete.in). **Runtime / IR side shipped via unified scope-exit cleanup model** ([tree_ir.md](tree_ir.md) "Unified RAII cleanup + goto + Exceptions"): new `IrNode::cleanup` vector replaces the inline dtor children — every Block runs cleanup on *any* exit path (Normal / Return / Break / Continue / Goto / caught throw). `IrKind::Throw` / `Try` / `Catch` IR + lowering for `ThrowExpr` / `TryStmt` / `CatchClause`; exception object travels as a host-side `PendingException` C++ throw so RAII unwinding rides the C++ stack and each enclosing Block's `try`/`catch (PendingException&)` wraps its child loop in the same cleanup machinery used by every other flow status. Handler matching ([`catch_matches`](../src/backends/tree_interp/tree_interp.cpp)): wildcard / exact-type (TypeArena dedup → pointer equality) / `Struct(D)→catch(Struct(B))` via recursive [`is_base_of`](../src/backends/tree_interp/tree_interp.cpp) / `Pointer(D)→catch(Pointer(B))`. Function-try-block on free functions works after [`register_func_def`](../src/semantics/scope_builder.cpp) was extended to visit TryStmt-as-body. Rethrow `throw;` consults an `active_exceptions_` stack on Interpreter (push at handler entry, pop at handler exit even on nested throw). Uncaught throw wraps as `terminate called after throwing an instance of '<type>'` via a small `render_type` helper in tree_interp.cpp that prints source-form types (`int`, `Foo`, `Foo*`, `Foo&`) instead of `dump_type`'s S-expression. **Catch-by-reference** preserves the handler param's `Reference` type and binds to a stable storage cell living in `Interpreter::exception_storage_` (a `vector<unique_ptr<Value>>` so the cell pointer survives any `Frame::env` rehash a nested VarDecl might trigger). Push at handler entry, pop on any handler exit (including a re-throw out of the body). **By-value catch slicing**: when the catch handler's declared class is a proper public base of the thrown object's dynamic class, the runtime walks the base-subobject path via [`find_subobject_path_in`](../src/backends/tree_interp/tree_interp.cpp) and copies just that subobject into the handler's env slot — virtual dispatch through the handler binding then resolves to the base's override (rather than the derived's). **`noexcept` enforcement**: parser-side, [`absorb_exception_spec`](../src/parser/rule_helpers.h) now takes an out-param and recognises the non-throwing forms (`noexcept`, `noexcept(true)`, legacy `throw()`); each function-shape rule (func-decl, func-def, ctor-decl, ctor-def, dtor-decl, dtor-def, out-of-line-dtor, conversion-op-decl) threads the flag onto the new `Node::is_noexcept` slot. Scope_builder copies to `Declaration::is_noexcept`, lowering to `ir::Function::is_noexcept`, and `run_function` raises a separate `NoexceptViolation` host exception when a `PendingException` escapes a function with the flag set — surfaced at the top level as `terminate called: noexcept function 'f' threw an instance of '<type>'`. Tests under `tests/unit/tree_interp/`: `goto_*` (3 tests for the underlying unified-cleanup model), `try_catch_int`, `try_catch_wildcard`, `try_catch_handler_chain`, `try_catch_class_exact`, `try_catch_class_base`, `try_catch_raii_unwind` (3-level RAII unwind through block+function+try, total 111), `try_catch_nested`, `try_catch_slicing` (virtual dispatch through sliced base), `try_catch_byref_mutation` (mutation through non-const `T&` reference), `try_rethrow_basic`, `try_rethrow_with_raii`, `function_try_block_basic`, `function_try_block_rethrow`, `uncaught_throw_int`, `uncaught_throw_class`, `noexcept_violation`, `noexcept_throw_empty` (legacy `throw()`), `noexcept_no_throw`. **Parser disambiguation**: `catch (T& name)` (without `const`) used to fold as `BinaryOp(& T name)` and lose the catch-clause shape; [`CatchClauseRule`](../src/parser/rules/try_catch.cpp) now rescues both the raw `[NameRef, &/&&, NameRef]` 3-child shape and the post-fold `BinaryOp(& NameRef NameRef)` shape, synthesising a `ParamDecl(ReferenceType(T), Name)` directly — the catch context has no expression-vs-declarator ambiguity to defer to the generic rule. **Deferred:** ctor function-try-block with MemInitList — blocked by a pre-existing gap (cpplet's lower_bodies currently doesn't process `CtorDef` at all, so user-defined ctor bodies aren't lowered yet); once ctor lowering lands, the function-try-block-specific implicit-rethrow-on-handler-exit semantics is a single marker on `IrKind::Try`. |
| ✅ | B6 | **Constexpr evaluation** | L | Done via a unified Tree IR + `Backend.evaluate_expr` architecture rather than a standalone interpreter. Full plan / phase log in [`tree_ir.md`](tree_ir.md). The current [`TreeInterpBackend`](../src/backends/tree_interp/tree_interp.cpp) walks the IR with a `Place`-based lvalue model and serves BOTH `--execute` runtime AND every compile-time eval site: `static_assert` ([`evaluate_static_asserts`](../src/ir/constexpr_eval.cpp)), NTTP template-arg folding (AST-folder for literals + a second-wave backend pass for `CallExpr`-bearing args), `if constexpr` branch dropping ([`evaluate_if_constexpr`](../src/semantics/fold_constants.cpp)), and `consteval` enforcement ([`enforce_consteval_calls`](../src/semantics/fold_constants.cpp)). Folder covers `int` / `bool` / `char` / `float` / `double` constants, arithmetic / comparison / logical / bitwise / unary ops, free-function calls (with recursion). Same engine will plug into a future WASM/LLVM backend's JIT path. **Deferred:** classes / heap / exceptions in constexpr (lockstep with Phase 5+ IR coverage), full `decltype(auto)` value-category preservation, `consteval` enforcement for member-call sites. |
| ❌ | B7 | **Codegen → WASM** | XL | Nothing today. README's stated goal. The biggest single piece left for any "real compiler" outcome. |

### Mid-size pieces

| | ID | Feature | Size | Notes |
|--|----|---------|------|-------|
| ✅ | M1 | **Explicit / partial template specialization** (`template<> struct X<int>`, `template<T> struct X<T*>`) | M | Done across three phases + a trait-fold integration. **Phase 1:** function-template partial ordering tie-break in pick_best (`is_more_specialized`, deduce.cpp). **Phase 2:** explicit specialisation for both class (`template<> struct Box<int>`) and function (`template<> int f<int>(int)`) templates. SymbolTable side-table `specializations_of()` keyed by primary Declaration. **Phase 3:** class partial specialisation (`template<T> struct Box<T*>`). `select_specialization` now uses `deduce_pattern` for partials and returns a `SpecMatch` with the deduced mapping. Most-specialised tie-break across competing partial specs via `patterns_more_specialized`. `materialize_one` applies the spec's own mapping to the spec body. **Trait-fold integration**: [`fold_variable_templates`](../src/semantics/fold_variable_templates.cpp) (the AST-level pass that inlines `Cls<args>::value` for `bool_constant<…>` / `integral_constant<…>` -shaped class templates) now consults `select_specialization` before pulling the body, so `std::is_const<const T>::value`, `std::is_volatile_v<volatile T>`, `std::extent_v<int[N]>`, etc. resolve to the partial spec's answer rather than the primary's default. SpecMatch flows through the existing `extract_value_expr` + `substitute` plumbing — bindings come from the spec's deduced mapping when a spec wins, from `build_mapping` against the primary otherwise. Deferred: member specialisation, function-spec attachment when primary has multiple overloaded templates with same arity, **`Cls<args>::type` spec picking** (covers `remove_reference_t<T&>`, `make_signed_t`, `tuple_element_t`, ...) — the value-alias fold currently only recognises the `::value` shape; a sibling `::type` fold would extract `using type = …;` from the spec body and substitute. |
| ✅ | M2 | **Variadic templates / parameter packs** (`template<typename... Ts>`, `sizeof...(Ts)`, fold expressions) | L | Complete: parser, substitution, deduction, fold evaluation, mid-list packs. AST: `PackExpansion`, `SizeofPack`, `FoldExpr` + `is_pack` flag. `SubstitutionPackMap` threads through substitute / deduce / materialize_one / instantiate_on_demand. `materialize_one` pre-expands pack ParamDecls into N concrete ParamDecls with fresh identifiers (`args_0, args_1, …`); body references like `f(args...)` unfold to `f(args_0, args_1, args_2)`. `sizeof...(pack)` folds to IntegerLit. Fold expressions evaluate at substitution time — all four forms (unary right/left, binary right/left) expand into proper left/right-associative BinaryOp chains. Empty explicit `Foo<>` parses against variadic primaries. **Mid-list packs**: `template<T, ...Mid, U> f(T, Mid..., U)` and class partial specs `template<First, ...Mid, Last> struct X<First, Mid..., Last>` work via head/pack/tail split in deduce / build_mapping / select_specialization. |
| ✅ | M3 | **`if constexpr`** | S | Parser marks the IfStmt with `keyword_id == Constexpr` ([`if-stmt`](../src/parser/rules/if_stmt.cpp)). A post-instantiate AST pass [`evaluate_if_constexpr`](../src/semantics/fold_constants.cpp) folds the condition via `try_fold_constant` and splices the chosen branch into the parent's children slot (empty Block when the false branch lacks an `else`). Dead branches never reach lowering or the interpreter — verified end-to-end with `if_constexpr` golden where the dropped branch calls a declaration-only function that would otherwise crash the run. Conds that don't fold (e.g. depend on a function call beyond the AST folder's reach) are left as ordinary IfStmts. |
| ✅ | M4 | **Structured bindings** (`auto [a, b] = ...`) | M | **All three source kinds shipped end-to-end: aggregate, array, AND tuple-like.** Parser: `[const]? auto [&|&&]? [name1, name2, ...] = init ;` produces a `StructuredBindingDecl` node with the qualifier chain synthesised into the Type slot. Scope-builder's `register_structured_binding` infers the source type, walks own-fields of class aggregates (VarDecl / BitFieldDecl / FieldDecl) or steps array elements, and records each binding's per-position type on `Declaration::synthesized_type` — wrapped in `ReferenceType` / `QualifiedType` to match the user-written qualifier chain. Lowering ([`lower_structured_binding_decl`](../src/ir/lower.cpp)) emits a Block: a hidden `__sb_N` local of the init's type (bound as a reference for `auto&` / array sources, copied for plain `auto`), followed by one reference-typed binding local per name initialised with `AddrOf(FieldAccess(__sb, i))` for class aggregates or `AddrOf(Subscript(__sb, i))` for arrays. Bindings model as references uniformly at the IR level — write-through (`auto& [a, b] = p; a = 100;` mutates `p.x`) works without extra ABI machinery. Tests: [`structured_binding_class`](../tests/unit/tree_interp/structured_binding_class.in), [`structured_binding_ref_write`](../tests/unit/tree_interp/structured_binding_ref_write.in), [`structured_binding_array`](../tests/unit/tree_interp/structured_binding_array.in). Covers `std::pair` via aggregate path (public `first` / `second`). **Tuple-like sources via `std::tuple_size<T>` + `get<I>(t)`** ([dcl.struct.bind]/4.1) landed end-to-end through a new pre-build pass + four upstream parser/resolver fixes. New pass [`desugar_tuple_like_bindings`](../src/semantics/desugar_tuple_like_bindings.cpp) sits between `bind_capture_types` and `validate_designated_inits`; for each `StructuredBindingDecl` whose init has a class type AND `std::tuple_size<T>` has a matching specialisation (probed via `select_specialization`, not constexpr-evaluating `::value` — the binding count comes from the user's `[a, b, …]` arity), it rewrites the AST in place into `auto[&]? __sb_tl_K = init; auto& a = get<0>(__sb_tl_K); auto& b = get<1>(__sb_tl_K); …`. The new VarDecls' Declarations re-point the binding's existing `Declaration::ast_node` (registered by `register_structured_binding`) so the lowerer's `var_map_` keyed by ast_node still works; the hidden `__sb_tl_K` gets a fresh Declaration registered in the parent scope. The rest of the pipeline (`mark_dependent_names`, `instantiate_all`, `resolve_overloads`, `resolve_auto_types`) treats the synth nodes the same as user-written code — they hit the standard overload picker, template instantiation, and auto deduction. **Four cross-cutting upstream fixes shipped alongside**: (1) **TemplateId-callee resolution** in [`overload.cpp`](../src/semantics/overload.cpp) — `callee_path` now returns the inner NameRef for `f<args>(call_args)` callees, `pick_best` accepts an explicit-template-args `Node*` that seeds the candidate mapping before deduction (needed for non-deducible NTTPs like `template<int I>`), `resolve_callee` pins `resolved_decl` on both the TemplateId and its inner NameRef, and `spec_args_match` filters out pre-existing specs whose `specialization_args` don't match the call's explicit args (otherwise `get<0>` and `get<1>` rank identically on `Wrap&` → stalemate). (2) **`lower_call_expr`** accepts TemplateId callees uniformly with NameRef callees, reading `resolved_decl` from either node. (3) **Function-template deduction** ([`deduce.cpp`](../src/semantics/deduce.cpp)) no longer bails when the template has zero `TemplateTypeParam`s — NTTP-only templates (`template<int I>`) can now resolve, with the caller's pre-seeded mapping carrying the explicit args through. (4) **Parser**: class-head `Name<args>` disambiguation — `template-id-typed` accepts `struct`/`class`/`union` as an unambiguous leading context (so `template<> struct tuple_size<Wrap>` parses as a TemplateId, not `BinaryOp(<)`); `pack-expansion` accepts `>>` (RightShift) as a valid right-context for `Ts...`; the `template-id-typed` `has_unambig_type` set includes `PackExpansion`; `base-spec` accepts TemplateId head_names and TemplateId base classes (`: integral_constant<size_t, 2>`); `block`'s class-head walkback handles `>>`, `...`, and nested `<…>` correctly. **Side wins from this session**: forward template-class declarations inside namespaces (`namespace std { template<class T> struct tuple_size; }`) now register — `class-decl` accepts `Block` as a parent kind (namespace bodies are initially Block-shaped before `namespace-decl` rewrites them) and `expr-stmt` skips `Name ;` when the preceding sibling is a class-key keyword. Test: [`structured_binding_tuple_like`](../tests/unit/tree_interp/structured_binding_tuple_like.in) (user-defined `Wrap` with `std::tuple_size<Wrap>` spec + free `get<I>` template; tuple-like path produces `1001`, aggregate path would have produced `110`). **Deferred precision items**: standard `tuple_size<T>::value` arity check (today we lean on `get<N>` resolution to error out on count mismatch); ranges-style `auto [k, v] : map` chain end-to-end (blocked on std `<map>` body that cpplet's parser can't yet fully process). |
| ✅ | M5 | **`auto` deduction** | M | Narrow + extension + abbreviated function templates + generic lambdas + standard deduction-decay shipped. Narrow: var-decl initializer `auto x = init;` and function return `auto f() { return …; }`. Extension: qualifier variants (`auto&` / `const auto` / `const auto&`) via an auto-anchor walker that finds the bare `auto` inside `ReferenceType` / `QualifiedType` wrappers and splices the inferred type, preserving the surrounding shape; `decltype(auto)` (simplified — replaced wholesale by the inferred type, full value-category preservation deferred to B6); `template<auto N>` non-type template parameters; multiple-return-statement consistency via `types_equal`. **Abbreviated function templates** (`void f(auto x)` and `void f(Concept auto x)`): new `ConstrainedAutoType` NodeKind; a pre-scope-build [`abbreviate_function_templates`](../src/semantics/abbreviated_templates.cpp) pass rewrites every FuncDef/FuncDecl with `auto` params — synthesises `__auto_N` template parameters (names interned in SymbolTable for lifetime), replaces the type slots with dependent NameRefs, wraps the function in a TemplateDecl (or extends an existing one), and conjoins `Concept<__auto_N>` constraint atoms when an `auto` param was concept-prefixed. **Generic lambdas** (`[](auto x){…}`): closure-type synthesis in [`lower_lambdas`](../src/semantics/lower_lambdas.cpp) emits the captures-class with a templated `operator()` (auto params end up as dependent NameRefs against synthesized template params); call-site dispatch resolves `f(args)` through the closure's `operator()<T>` — see B1 Tier 3. **Deduction-decay** in [`resolve_auto`](../src/semantics/resolve_auto.cpp) follows [dcl.spec.auto.deduct]/5.1: plain `auto` strips top-level reference + cv and decays arrays / functions to pointers; wrapper variants (`auto&` / `const auto&`) strip only the outer reference so the wrapper's binding & cv apply. `decltype(auto)` follows [dcl.spec.auto.deduct]/5.2 — a conservative AST-shape `is_lvalue_expr` classification (NameRef / MemberAccess / SubscriptExpr / `*p` / prefix inc-dec / parens are lvalues) wraps the inferred type in `ReferenceType` when the initializer is an lvalue and leaves it bare for prvalues. `infer_type` ([`deduce.cpp`](../src/semantics/deduce.cpp)) now runs a rank-based [expr.arith.conv] usual-arithmetic-conversions ladder on built-in BinaryOp / UnaryOp operands (narrow ints promote to `int`, mixed widths pick the higher rank, `double` beats `float` beats integers, `long` / `long long` differentiate), models bare-function NameRefs as `FunctionType(ret, params)` so `auto fp = freefunc;` deduces `void(*)()` after decay, and infers element type for built-in `SubscriptExpr`. Coverage: [`auto_decay`](../tests/unit/resolved_ast/auto_decay.in), [`auto_promotion_ladder`](../tests/unit/resolved_ast/auto_promotion_ladder.in), [`decltype_auto_value_category`](../tests/unit/resolved_ast/decltype_auto_value_category.in), plus the qualifier-variants test. |
| ✅ | M6 | **Designated initializers** (`{.x = 1, .y = 2}`) | S-M | Parser + semantic + lowering complete. **Parser**: `DesignatedInit` NodeKind (children: NameRef field, Expr init) via `designated-init` rule that recognises `[Dot, NameRef, =, Expr]` inside Block / InitList contexts. **Semantic**: [`validate_designated_inits`](../src/semantics/validate_designated_inits.cpp) (post-`build_scopes`) verifies every `.name` resolves to a real own data member of the target class and the designator order matches the class's declaration order (C++20 forbids reordering). **Lowering**: `lower_var_decl` desugars multi-element brace-init at the IR level into a Block of (default-init VarDecl + per-field Assigns) — handles both positional `{e0, e1}` and designated `{.x = e0, .y = e1}` forms uniformly, looking each name up via the class's own-fields walk so virtual-base / nv-base slots are correctly skipped. Tests: [`brace_init_class`](../tests/unit/tree_interp/brace_init_class.in). |
| ✅ | M7 | **Attributes** (`[[nodiscard]]`, `[[deprecated]]`, `[[maybe_unused]]`, `[[noreturn]]`, `[[likely]]`/`[[unlikely]]`, `[[fallthrough]]`) | S | Parser-only support, all positions. New `AttributeList` NodeKind. `attribute-list` rule folds nested `BracketGroup{BracketGroup{…}}` (the C++ `[[…]]` shape) into a single AttributeList preserving contents verbatim. Tier 1 positions: `decl-modifier` accepts AttributeList as a modifier-style prefix, so `[[nodiscard]] int f();`, `[[deprecated("…")]]`, mixed `[[…]] static int x;` and chained `[[a]][[b]]` all produce a clean `DeclModifierList` decoration. Tier 2 positions: (a) per-param attributes inside ParamList (`void f([[maybe_unused]] int x)`), with the param-loop and shape-detection both skipping leading AttributeList; (b) class-head (`class [[deprecated]] Foo {};`), via `block`'s class-head transparent-token list plus `class-decl` skipping AttributeList between the class-key and the name; (c) branch / loop attributes (`if (..) [[likely]] stmt`, `for (..) [[likely]] stmt`, also while / do / switch / else), absorbed by each stmt rule; (d) standalone statement attributes (`[[fallthrough]];`), accepted by `expr-stmt` as a stand-alone AttributeList element wrapped uniformly as ExprStmt. **Deferred:** per-attribute semantics (actual `nodiscard` discard warnings, `noreturn` flow analysis, `deprecated` use diagnostics, branch-prediction codegen hints) — a diagnostic-time / codegen concern, no parse-side blocker. |
| ✅ | M8 | **Two-phase lookup** (strict standard) | M | Closed end-to-end. **ADL** (free functions + operators) with base-class propagation through `Declaration::bases` and template-type-arg propagation through `TemplateArgList` was already in [`adl.cpp`](../src/semantics/adl.cpp). **Phase-1 binding**: [`mark_dependent_names`](../src/semantics/resolver.cpp) captures `Node::resolved_decl` on each `NameRef` whose ordinary lookup at template-definition scope yields a single non-dependent Declaration. `deep_copy` preserves the cached binding so substituted instances inherit the phase-1 result without re-resolving against the (different) instance scope — [temp.res] / [temp.dep.candidate]. Defining-name slots (FuncDef name child etc.) skip the cache via [`is_defining_name_slot`](../src/semantics/resolver.cpp) so self-bindings don't clutter dumps. `lower_name_ref` consults the cache and short-circuits the lookup. **Post-substitute QualifiedName re-lookup**: `QualifiedName` whose head is concrete (`Container::value_type` after `T → Container`) walks through the same pass and pins the multi-component lookup result on the QualifiedName itself. **Using-directives** — `using namespace X;` populates `Scope::using_directives` (scope_builder handles UsingDirective with `keyword_id == Namespace`, including qualified targets like `using namespace outer::deep;`); [`walk_chain`](../src/semantics/lookup.cpp) unions direct hits with each `using_directives` target's direct names at the same level — [basic.lookup.unqual] / [namespace.udir]. **Hidden-friend ADL with strict invisibility**: friend functions defined inline inside a `ClassBody` are rerouted to the enclosing namespace AND immediately pulled out of its `by_name` so ordinary lookup can't reach them. The Declaration stays in `SymbolTable::decls_` (lower.cpp walks ClassBody directly to collect functions, so IR generation still picks it up) and on the class's `Declaration::hidden_friends`. The ADL machinery returns an `AdlAssociated{namespaces, classes}` struct from [`associated_entities`](../src/semantics/adl.cpp); `adl_lookup_functions` walks each class's `hidden_friends` for the called name. Forward-declared friends (`friend void f(X);` without a body) stay visible via ordinary lookup as the standard prescribes — the strict invisibility kicks in only on inline-defined friends. `collect_one_function` in lower.cpp honours `mods.is_friend` and skips synthesising an implicit `this` parameter; it also sets `current_scope_` to the function's enclosing scope so a friend rerouted to a namespace resolves its parameter types from the right place. **Inherited member lookup unified into generic `lookup()`** — `Scope::owning_decl` round-trips Class scope ↔ Class Declaration in O(1) (populated by scope_builder at class-scope creation); `walk_chain` extends to walk the transitive `Declaration::bases` chain for Class scopes, with diamond detection on `seen` set, surfacing ambiguity through `LookupResult::is_ambiguous`. lower.cpp's ad-hoc inherited-member fallback in `lower_name_ref` is gone — inherited member references now flow through the same lookup → `find_field` path used by own members. Tests under `tests/unit/tree_interp/`: [`using_namespace_basic`](../tests/unit/tree_interp/using_namespace_basic.in), [`using_namespace_qualified`](../tests/unit/tree_interp/using_namespace_qualified.in), [`friend_inline_function`](../tests/unit/tree_interp/friend_inline_function.in), [`friend_inline_in_namespace`](../tests/unit/tree_interp/friend_inline_in_namespace.in), [`friend_adl_via_base`](../tests/unit/tree_interp/friend_adl_via_base.in) (hidden friend from a base class found via ADL on the derived). |
| ✅ | M9 | **Member initializer for non-static fields** (`class C { int x = 5; };`) | S | Parsing complete: equals-form (`int x = 5;`) shapes into VarDecl inside ClassBody; brace-init (`int z{42};`, `int z{};`) folds via `init-list` running inside ClassBody / Block when prev = NameRef, prev-2 = Type, and var-decl accepts `Type Name InitList ;`. Lowering side: each Field carries side-table pointers (`Class::field_init_ast` parallel to `fields`; `nv_field_init_ast` parallel to `nv_fields`) that `flatten_class_fields` captures from `VarDecl.children[2]`. A dedicated [`lower_member_initializers`](../src/ir/lower.cpp) pass runs after function bodies, lowering each captured AST init through the regular `lower_expr` machinery (single-element InitList collapses to its child for brace-init) and storing the result in `Class::field_init_ir`. Interp side: [`default_value`](../src/backends/tree_interp/tree_interp.cpp) takes an optional `Interpreter*` and evaluates `field_init_ir[i]` via `eval_standalone` when constructing each own field — so `S s;`, `new S`, and `new S[N]` all honour the declared defaults instead of zero-init. Tests: [`member_init_defaults`](../tests/unit/tree_interp/member_init_defaults.in), [`member_init_heap`](../tests/unit/tree_interp/member_init_heap.in), [`brace_init_class`](../tests/unit/tree_interp/brace_init_class.in). **Multi-element brace-init for compound types** (`Point p = {1, 2}` as a member init) now lowers through a new `IrKind::Construct` shape — `lower_member_initializers` detects the InitList-against-class-type pattern and emits `Construct(args, class_ref=field_cls)`; the interpreter materialises a ValueList by interleaving the user-supplied own-field values with default-init values for any inherited base / vbase sub-object slots. |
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
| **C++26 parse-only completeness** | C1–C14 below (reflection, contracts, pack indexing, …) | 1-2 months on top of C++23 |

## C++26 — the next standard

C++26 was finalized **2026-03-28** at the WG21 London Croydon meeting
([Sutter trip report](https://herbsutter.com/2026/03/29/c26-is-done-trip-report-march-2026-iso-c-standards-meeting-london-croydon-uk/),
[cppreference C++26](https://en.cppreference.com/cpp/26)). Sutter's
"Fab Four": **reflection, contracts, `std::execution`, memory safety**.

cpplet's posture: most C++26 language additions are localised
parser/semantic work that sits cleanly on top of the existing
machinery. Notably, the work doesn't gate on B7 codegen — the
tree-interp can evaluate any of these end-to-end, same as the rest
of B1–B6. The two genuinely large items (reflection, `std::execution`)
have natural cpplet hooks (symbol-table-as-data; coroutine integration).

**Shared prerequisite — `-std=` flag**: a new CLI flag
`-std=c++{23,26}` (default `c++26`) gates every C++26 feature
uniformly. cpplet only models two standards: `c++23`
(the previous release — every feature shipped through M-tier and
C-tier-minus-C1 is c++23-compatible) and `c++26` (the latest,
adds reflection / pack indexing / `template for` / etc.). Finer
version gates for older standards (c++17 / c++20) deliberately
aren't modelled — that'd be re-introducing version distinctions
for features that landed years ago, with no user upside. Lands
as part of C1 Tier 0 (the smallest first patch); every subsequent
C-tier item registers its own gate against the same
`Compiler::cpp_standard()` accessor with no per-feature CLI
plumbing. Plan details in [`reflection.md`](reflection.md)
under "Prerequisite — `-std=` flag".

### C++26 language additions

| | ID | Feature | Size | cpplet hook / blockers |
|--|----|---------|------|------------------------|
| ✅ | C1 | **Static reflection** ([P2996](https://isocpp.org/files/papers/P2996R13.html)) — `^^X` operator producing `std::meta::info`; splicers `[: refl :]` / `typename[:r:]` / `template[:r:]` / `[:r:]::` / `&[:r:]`; `consteval` metafunctions (`nonstatic_data_members_of`, `members_of`, `type_of`, `name_of`, `substitute`, `define_aggregate`, …) | L | **All 16 tiers ✅** (full per-tier matrix in [`reflection.md`](reflection.md)). **Operator + splicers** (0, 1, 6, 7, 10) ✅, plus 8 / 9 🟡 (parser-side complete; runtime e2e blocked on pre-existing class-template-instance / expression-position QualifiedName lowering). **`info` is a real opaque class** with a single `int id_` payload assigned by `SymbolTable::register_reflection` (builtin types get unique ids from a parallel `register_builtin_reflection` sub-index, so `^^int != ^^char` survives runtime comparison); non-literal info routed through a `std::meta` metafunction resolves at runtime via [`Interpreter::try_dispatch_meta`](../src/backends/tree_interp/tree_interp.cpp). **Read-only metafunctions** (3, 4, 5) — name queries (`identifier_of` / `has_identifier` / `display_string_of`), `type_of(^^var)` / `parent_of(^^member)` / `dealias`, all 16+ classification predicates, all modifier predicates (now reading real `Declaration` flags hoisted by scope-builder), and the broadened indexed-access subset (`members_count` / `_at`, `static_data_members_*`, `member_functions_*`, `nonstatic_data_members_*`, `bases_*`, `enumerators_*`, `annotations_*`). **Value reflections** (11) — `reflect_constant` / `extract` round-trip literals; `reflect_object(named-lvalue)` + `object_of` + `constant_of` fold to identity-on-Declaration. **Template queries** (12) ✅ — `template_of` collapses a specialisation back to the primary via `Declaration::specialization_of` (instantiator now threads this on both canonical-name spec and bare-name alias); `substitute(^^Tmpl, {^^A, ^^B, …})` extracts the primary template's `TemplateParamList` and drives [`instantiate_on_demand`](../src/semantics/instantiate.cpp) (registry threaded through `fold_intrinsics`). **Tier 13 `define_aggregate` 🟡** — [`complete_aggregates`](../src/semantics/complete_aggregates.cpp) intercepts the call between mark_dependent_names#splice and fold_intrinsics; synth'd `VarDecl{Type, NameRef}` fields land on the target ClassBody, are grafted into the class scope via `register_declaration` (no full re-`build_scopes`), and the residual CallExpr is rewritten to `IntegerLit 0`. **Tier 14 `access_context` 🟡** — `class access_context` + `current()`/`unchecked()` exposed; `is_accessible(^^member, ctx)` folds to `true` (treats every ctx as unchecked) — real filtering deferred until the access-tracked consteval engine work goes in. **Tier 15 `annotations_of` 🟡** — indexed-access subset over `Declaration::annotations`; per-attribute reflections carry their syntax on the operand subtree and `identifier_of` peels the spelling off. **Std header**: [`std/meta`](../std/meta) ships ~55 metafunction declarations. **Tests**: 16 tree_interp + 2 parser goldens under `tests/unit/{tree_interp,parser}/reflection_*`. **Deferred items**: pack-style `substitute` (template-template params), `consteval { … }` block grammar for `define_aggregate`'s standard trigger, `data_member_options` for alignment / bit-field / is-static, scope-tracked `access_context::current()`, P3394 `[[=value]]` annotations, rich-payload reflections of computed runtime values, `source_location_of`. |
| ❌ | C2 | **Contracts** ([P2900](https://wg21.link/P2900)) — `[[pre: expr]]` / `[[post r: expr]]` on function declarators + `contract_assert(expr)` statement; multiple violation semantics | M | Attribute syntax already absorbed by M7 (silently dropped today); promote `pre`/`post` into `Declaration::contract_clauses` and emit `if (!expr) std::contract_violation(...)` at Block entry / before each `return`. `contract_assert` is a statement variant of `static_assert`'s runtime cousin. |
| ❌ | C3 | **`std::execution`** ([P2300](https://wg21.link/P2300)) — sender/receiver framework, scheduler concept, `std::execution::task`, structured concurrency | L parse / XL functional | Heavy TMP library — parse-cleanliness is L because the headers compose dozens of concepts. Functional XL because a real scheduler runtime + integration with B3 coroutines (we have them) is its own piece. cpplet's plan: parse first, defer runtime to a later push. |
| ❌ | C4 | **Pack indexing** ([P2662](https://wg21.link/P2662)) — `T...[N]` to subscript a parameter pack at instantiation | S-M | Localised: parser already produces PackExpansion; add `PackIndex(pack, N)` NodeKind, fold during `substitute` by indexing the M2 `SubstitutionPackMap` entry. NTTP `N` evaluates through the existing constexpr folder. |
| 🟡 | C5 | **`template for`** ([P1306](https://wg21.link/P1306)) — `template for (auto x : pack_or_tuple) { … }` — compile-time loop unrolled at instantiation | M | InitList range form shipped: `template for (T e : { v0, v1, … }) body` parses via [`make_template_for_stmt_rule`](../src/parser/rules/template_for_stmt.cpp) (fires before the plain-`for` rule so it consumes the `template for` token pair), and [`expand_template_for`](../src/semantics/expand_template_for.cpp) unrolls the body once per element with the loop variable substituted by the element's literal AST. The pass runs before scope-builder so each per-iteration Block registers its decls through the normal pipeline and downstream AST-fold-time metafunctions see literal arguments (e.g. `is_class(m)` folds per iteration when `m` was substituted with `^^Foo`). Pack expansion (`template for (auto x : pack…)`) and tuple-like ranges defer until M2 / M4 mature. Tests: `tests/unit/tree_interp/template_for_basic.in` + `template_for_reflection.in`. |
| ❌ | C6 | **Structured bindings introducing packs** ([P1061](https://wg21.link/P1061)) — `auto [x, ...rest] = tuple;` | M | Blocked on **M4 tuple-like** (currently 🟡). Once `tuple_size_v<T>` + `get<I>(t)` flow through scope-builder's structured-binding detector, the pack form is one extra branch in `register_structured_binding`. |
| ❌ | C7 | **`#embed`** ([P1967](https://wg21.link/P1967)) — preprocessor directive embedding a binary file as an `int`-token sequence | S-M | Preprocessor-only. cpplet's existing PP framework adds an `embed` handler that reads the file and emits a comma-separated token stream. Resource-limit clauses (`limit(N)`, `prefix(…)`, `suffix(…)`, `if_empty(…)`) are localized. |
| ❌ | C8 | **`= delete("reason")`** ([P2573](https://wg21.link/P2573)) — explanatory message on a deleted function | S | Parser already eats `= delete`; extend to capture the optional `(string-literal)` and stash on `Declaration::deleted_reason`. Diagnostics use the reason on overload-resolution failure. |
| ❌ | C9 | **Placeholder variables (`_`)** ([P2169](https://wg21.link/P2169)) — multiple `_` declarations in the same scope; lookup of `_` is an error unless qualified | S | Scope-builder special-case: skip `by_name` registration for the literal `_` identifier; allow redeclaration; `lookup_name_decl("_")` errors. |
| ❌ | C10 | **`[[indeterminate]]` + erroneous-behavior uninitialized reads** ([P2795](https://wg21.link/P2795)) — reads from uninitialized locals are EB, opt-out via `[[indeterminate]]` | S parse / M semantics | Parser already absorbs the attribute (M7). Semantics: every VarDecl without an init gets a zero-by-default value in the tree-interp; with `[[indeterminate]]` the value is left poisoned and reads diagnose. |
| ❌ | C11 | **Forbid returning reference to temporary** ([P2748](https://wg21.link/P2748)) — diagnostic, not a runtime change | S | One check in `resolve` / `lower_return`: if the returned expr is a temporary materialized in this frame and the return type is a reference, diagnose. |
| ❌ | C12 | **`constexpr` extensions** — placement new ([P2747](https://wg21.link/P2747)), virtual inheritance, exceptions in constexpr ([P3068](https://wg21.link/P3068)), structured bindings | M | Removes restrictions in the constexpr folder. The Tree IR backend (B6) already handles classes / virtual dispatch / exceptions at runtime — extending to constexpr is mostly lifting blanket bans inside `try_fold_constant`. |
| ❌ | C13 | **Character set additions** ([P2558](https://wg21.link/P2558)) — `@`, `$`, backtick in the basic character set | S | Lexer keyword/symbol table extension; cpplet's lexer is data-driven, adding three glyphs is a one-table-row change. |
| ❌ | C14 | **Formatted `static_assert`** ([P2741](https://wg21.link/P2741)) — accept any `constexpr`-formattable expression as the message | M | Replace the StringLit-only message slot with a constant-expression slot, evaluate via the constexpr folder, format using a minimal `std::format` impl (already on the radar for stdlib). |
| ⏸️ | C15 | **Pattern matching** ([P2688](https://wg21.link/P2688)) | — | Excluded from C++26 per the modernescpp overview; tracking but not scheduling. |

### C++26 library headers (parse-clean targets)

| Header | Backed by | Notes |
|--------|-----------|-------|
| `<meta>` | C1 reflection | Required for C1 to be useful end-to-end |
| `<contracts>` | C2 | `std::contracts::contract_violation` + handler hook |
| `<execution>` | C3 | Sender/receiver — heavy TMP; parse-only first |
| `<simd>` | — | Library stub; SIMD intrinsics deferred |
| `<linalg>` | — | Library stub on top of `<mdspan>` |
| `<inplace_vector>` | — | Straight container — fits cpplet stdlib pattern |
| `<hive>` | — | Container — needs node allocator |
| `<hazard_pointer>`, `<rcu>` | — | Concurrency primitives — library-only |
| `<debugging>` | — | `std::breakpoint`, `std::is_debugger_present` — trivial stubs |
| `<text_encoding>` | — | UTF tables — library-only |

### Memory-safety bundle

Cppreference groups the hardening work as a thread of changes rather
than a single feature. cpplet's tree-interp already bounds-checks
every `Subscript` and dereferences via `Place` (no raw pointer math),
so the runtime side is largely already in place — the C++26 work is
mostly tightening contracts on `std::span` / `std::string_view` /
`std::vector` / `std::array` so out-of-range access traps rather than
silently corrupting.

### Suggested C++26 attack order

1. **C9** (`_`), **C8** (`delete("reason")`), **C13** (charset),
   **C11** (no ret-ref-to-temp) — small surface, can be batched
   into one S-band session.
2. **C4** pack indexing — opens M-tier syntax for downstream tests.
3. **C2** contracts — quick win once attribute-promotion is done.
4. **C10** indeterminate / EB — pairs with M-tier diagnostics work.
5. **C7** `#embed` — independent preprocessor track.
6. **C5** `template for` — needs C4 to be useful.
7. **C12** `constexpr` extensions — relax folder restrictions.
8. **C14** formatted `static_assert` — needs `std::format`.
9. **C1** reflection — the main event. Two sub-phases: `^^` + splicers
   parser/semantics; `std/meta` metafunction surface.
10. **C3** `std::execution` parse-only — defer runtime to a later push.
11. **C6** structured-binding packs — gated on M4 tuple-like landing.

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
   enforcement (terminate on `PendingException` escape from a
   `noexcept` function) shipped end-to-end.
5. ✅ **M1 specialization**.
6. ✅ **B4 concepts** — Tier 1-5 landed (synthetic concepts).
7. ✅ **B4.5 standard concept library** — type-trait intrinsics +
   `<concepts>`-against-real-std-layer parse-cleanliness landed via
   [`fold_intrinsics`](../src/semantics/intrinsics.cpp) and
   scope-builder builtin injection.
8. ✅ **M2 variadic templates / packs**.
9. ✅ **B3 coroutines** — variant-A state-machine lowering across
   Tiers 0-5; generator-shaped coroutines work end-to-end on the
   tree-interp. See [`coroutines.md`](coroutines.md) for the
   remaining ~15% gap list.
10. ❌ **B7 codegen MVP** — first end-to-end demo (constexpr ints →
    WASM). The biggest remaining single piece for "real compiler".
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
