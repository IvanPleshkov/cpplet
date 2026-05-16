# Tree IR + constexpr eval — work plan

Living document tracking the IR layer and backend infrastructure.
Started 2026-05-16.

## Goal

Build a Tree IR between the resolved AST and any execution backend
(constexpr eval, future WASM / LLVM codegen). One IR, multiple
backends. Constexpr eval is just a usage mode of a `Backend`'s
JIT-execution capability — no separate evaluator.

## Architecture decisions (frozen)

- **Tree IR**, not SSA. Structured control flow.
- **Medium granularity**: structured CF stays first-class. Overload
  resolution / conversions / dispatch decisions all become explicit.
- **Canonical types** via `ir::TypeArena`. Pointer equality on
  `TypePtr` implies type equality.
- **Implicit stack** for local vars. Explicit `Alloc` only for heap
  (`new` / `malloc`) — deferred until needed.
- **Explicit conversions**: every implicit C++ conversion materialises
  as a `Convert` or `LValueToRValue` node at lowering time.
- **SourceLocation + AST back-pointer** on every IR node for
  diagnostics.
- **AST-fallback nodes** (`IrKind::Placeholder`): unsupported /
  not-yet-lowered constructs become Placeholders that point back to
  source. Backends emit errors when they hit one during execution.
  Lets us extend lowering coverage incrementally without blocking
  end-to-end work.
- **Target-independent IR.** Layout (alignment, byte offsets, packing)
  is a backend concern. IR uses field indices for struct access.
- **`ir::Backend` abstract interface** with `compile_module()` +
  `evaluate(fn, args) → Value`. Concrete backends:
  `TreeInterpBackend` is the first and remains permanent (zero native
  deps, great for debugging, runs everywhere).
- **Constexpr-first**: TreeInterpBackend is V1. WASM/LLVM later.
- **No optimisations** at any backend level. Keeps complexity low.
- **No templates in IR.** Template instantiation already produces
  concrete declarations; lowering walks those instances directly.

## Module layout

```
src/ir/
  ir.h, ir.cpp        // Type, TypeArena, Value, IrNode, Variable,
                      // Field, Class, Function, GlobalVar, Module,
                      // Backend abstract interface.
  lower.h, lower.cpp  // AST + SymbolTable + InstanceRegistry → Module
  dump.h, dump.cpp    // Module → s-expression text
src/backends/
  tree_interp/
    tree_interp.h, .cpp  // TreeInterpBackend : ir::Backend
```

## Phases / status

### Phase 0 — Foundation skeleton
✅ done

- [src/ir/ir.h](../src/ir/ir.h): Type, TypeArena, Value, IrNode,
  Variable, Field, Class, Function, GlobalVar, Module, Backend.
- [src/ir/ir.cpp](../src/ir/ir.cpp): TypeArena dedup stubs
  (linear-search; Phase 1 swaps in hash maps).
- 506/506 tests still pass; build clean.

### Phase 1 — TypeArena
❌ not started

Canonicalisation for all kinds. Pointer-equality post interning.
Unit-test parity on nested types.

### Phase 2 — Dump printer
✅ done

- [src/ir/dump.h](../src/ir/dump.h), [dump.cpp](../src/ir/dump.cpp)
  — `dump_module` + helpers (`dump_type`, `dump_node`,
  `dump_function`, `dump_class`, `dump_global`). Style matches
  parser/ast.cpp's `print_ast` (parens-wrapped, 2-space indent,
  closing paren on last child's line).
- [src/ir/lower.h](../src/ir/lower.h),
  [lower.cpp](../src/ir/lower.cpp) — stub returning empty Module
  so the dump pipeline is exercisable end-to-end. Phase 3 fills it
  in.
- CLI: `--dump-tree-ir` flag, [Compiler::dump_tree_ir](../src/compiler.cpp)
  runs the full semantic prelude, lowers, dumps.
- Test harness: `tests/unit/tree_ir/` directory registered in
  [run-unit.sh](../tests/run-unit.sh).
- First golden under `tests/unit/tree_ir/`.

### Phase 3 — Minimal lowering
✅ done

[src/ir/lower.cpp](../src/ir/lower.cpp) — `Lowerer` class. Two-phase
walk: collect free functions (Root + NamespaceBody + NamespaceDecl
descent), then lower each FuncDef body. Coverage shipped:

- Free functions with int / bool / char / float / double / void
  scalar params + return.
- Local variables (`VarDecl` → fresh `ir::Variable` in `fn->locals`
  + `IrKind::VarDecl` node with init child).
- Name lookups via SymbolTable's `scope_for` thread-through; var
  references resolve to `IrKind::VarRef`.
- Arithmetic / comparison / logical / bitwise binary ops.
- Unary `-`, `!`, `~`, `&`, `*`, prefix / postfix `++` / `--`
  (lvalue preservation for inc / dec / addr-of).
- Assignment (`=`) as its own `IrKind::Assign` (not a BinaryOp).
- `if` / `while` / `for` with cond-stmt unwrapping for `for`.
- `return` (with or without operand), `ExprStmt`, `ParenExpr` peel.
- Direct function calls via NameRef callee whose `resolved_decl`
  (set by overload resolution) points to a Function we collected.
- `LValueToRValue` insertion at every rvalue-context use of an
  lvalue node (VarRef / GlobalRef / FieldAccess / Deref).

Everything else (classes, member access, references in compound
init, templates, strings) → `Placeholder` with reason + source loc.

Tests: `tests/unit/tree_ir/` — `minimal_main`, `free_functions_call`,
`control_flow`, `unary_ops`, `placeholder_for_classes`. 511/511.

### Phase 4 — TreeInterpBackend
✅ done

- [src/backends/tree_interp/tree_interp.h](../src/backends/tree_interp/tree_interp.h),
  [tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp).
- Internal `Interpreter` class: per-call `Frame` with
  `Variable* → Value` env, `FlowStatus` enum (Normal / Returned)
  threaded through statement results — no exceptions for control
  flow (clean reasoning).
- Coverage matches Phase-3 lowering: scalar consts, var ref +
  lvalue-to-rvalue read, assign, arithmetic / comparison / logical
  / bitwise binary ops with short-circuit `&&` / `||`, unary neg /
  not / bit-not / pre+post inc/dec, direct calls (recursion works),
  if / while / for / return / VarDecl. Placeholder reach throws
  `tree-interp: placeholder hit: …` with source location.
- `--execute` CLI: runs full semantic prelude, lowers, creates
  backend, evaluates `main`, prints int result to stdout and uses
  it as process exit code (clamped to 8 bits).
- Tests: `tests/unit/tree_interp/` — `return_42`, `fibonacci`,
  `for_loop_sum`, `while_inc`, `short_circuit`. 516/516 (release
  + debug-with-asserts).
- **First milestone**: cpplet now runs C++ programs end-to-end.

### Phase 5 — Classes + non-virtual inheritance (single, multi, diamond)
✅ done

- [src/ir/ir.h](../src/ir/ir.h): `Class` carries flattened `fields`
  in C++ layout order (bases-first / own-last), parallel
  `field_origin` for diamond detection, `methods` (own + inherited),
  `bases` (direct).
- [src/ir/lower.cpp](../src/ir/lower.cpp): four-sweep pipeline —
  collect_classes → resolve_bases → flatten_fields →
  collect_functions (methods get synth `this` param of
  `Pointer(Struct(C))`) → flatten_methods → lower_bodies. NameRef
  inside a method body that resolves to a class member (own or
  inherited, including diamond search) desugars into
  `FieldAccess(Deref(VarRef(this)), idx)`.
- MemberAccess `obj.field` → `FieldAccess(obj, idx)` preserving
  lvalue chain. Member call `obj.method(args)` →
  `Call(method, AddrOf(obj), args…)`.
- Diamond detection: counting flat-list indices works without a
  separate path-tracking structure — linear inheritance produces
  one slot; diamond produces two slots with the same name →
  diagnostic + Placeholder.
- Method shadowing: own method always wins (per standard).
- [src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp):
  Place-based lvalue model (`Value*` into env or into a struct
  ValueList). `default_value` recurses into struct payload. New
  ops: `FieldAccess` (lvalue + rvalue), `AddrOf` (Place → pointer
  Value), `Deref` (both lvalue + rvalue paths).
- Tests under `tests/unit/tree_interp/`: `class_basic`,
  `single_inheritance`, `multiple_inheritance`, `method_shadowing`,
  `diamond_ambiguous`. 521/521 (release + debug-with-asserts).

### Phase 5d — Virtual methods (dynamic dispatch)
✅ done

- `Function::is_virtual` carried through the DeclModifierList
  unwrap: parser already recognises the `virtual` keyword; the
  `DeclMods` collector in lower.cpp now propagates it onto
  the resulting ir::Function. Dump prints `virtual` after the
  function name.
- New `IrKind::VirtualCall` (children: [this_ptr, args...],
  callee = the statically-resolved method for name + return type).
  `lower_call_expr` emits VirtualCall instead of Call whenever
  the bound method is virtual.
- Interpreter ([src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp))
  `eval_virtual_call`: derefs the `this`-pointer, reads the
  receiver Value's `type->class_def` (the dynamic class), runs
  `dynamic_method_lookup` (own > inherited search by name), and
  invokes the actual override. Pure-virtual (declaration-only
  override) fails with `"pure virtual function … called"`.
- **No explicit vtable** is built; dynamic dispatch is a per-call
  linear search through the receiver class's flattened methods.
  Cheap, correct, and trivially extends to a real vtable when
  a backend (LLVM / WASM) needs the per-class lookup table laid
  out in memory.
- Tests under `tests/unit/tree_interp/`: `virtual_dispatch`
  (Dog overrides Animal::sound, dispatched through Animal\*),
  `virtual_multi_derived` (three subclasses), `virtual_no_override`
  (inheritance falls back to base implementation). 533/533
  (release + debug-with-asserts).
- **Deferred**: real vtable construction (single combined table
  per class, slot assignment, covariant returns), virtual
  inheritance (Phase 5e), `override` / `final` keyword checks.

### Phase 5e — Virtual inheritance
✅ done (v1: diamond dedupe; no this-pointer adjustment).

- Parser: [src/parser/rules/base_spec.cpp](../src/parser/rules/base_spec.cpp)
  accepts optional `virtual` keyword in either order relative to
  the access-specifier (`virtual public A` / `public virtual A`).
  The flag rides on `BaseSpec.int_value`.
  [src/parser/rules/block.cpp](../src/parser/rules/block.cpp) treats
  `virtual` as transparent when scanning back for class-head
  context so the body still folds to `ClassBody`.
- IR: [src/ir/ir.h](../src/ir/ir.h) — `Class` gains
  `base_is_virtual` (parallel to `bases`), `virtual_subobjects`
  (transitive shared-base set, deterministic DFS order), and
  `nv_fields` / `nv_field_origin` (non-virtual portion, used when
  this class is embedded as a non-virtual base of some derived).
- Lowering: [src/ir/lower.cpp](../src/ir/lower.cpp)
  `flatten_class_fields` now builds the non-virtual portion (skip
  direct virtual bases; only their `nv_fields` flow up via
  derived's non-virtual chain) and assembles `fields` =
  (virtual subobjects' nv_fields) ++ (own nv_fields). `flatten_
  class_methods` and `build_vtables` dedupe `Function*` reached
  through multiple paths so a shared virtual base contributes its
  methods exactly once.
- Tests: `tests/unit/tree_interp/virtual_inheritance_single.in`
  (single-chain), `virtual_inheritance_diamond.in` (diamond field
  dedup), `virtual_inheritance_method.in` (diamond method dedup),
  `tests/unit/parser/class_inheritance.in` covers the parser
  permutations. 536/536.
- **Deferred**: this-pointer adjustment for casts through
  non-leading virtual bases (`D*` → `C*` when D has multiple
  virtual bases) — needs runtime offset table + IR support for
  base-conversion expressions. Field/method access through the
  most-derived class works correctly today.

### Phase 5+ — Other incremental coverage

- ✅ **References (lvalue, with caveats).** Reference variables /
  parameters / return-by-ref work end-to-end on top of the existing
  pointer machinery — a reference cell stores `Value*` and
  `place_of` auto-derefs. Wiring lives in
  [src/ir/lower.cpp](../src/ir/lower.cpp) (`bind_ref` helper +
  reference-aware `lower_var_decl`, `lower_call_args`,
  `lower_return`) and
  [src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp)
  (`place_of(VarRef)` deref for `TypeKind::Reference`; `Call` /
  `VirtualCall` with reference return type usable as lvalue).
  Parser-side, `&` and `&&` both fold to `ReferenceType` (no
  lvalue/rvalue distinction in IR yet).
  Tests under `tests/unit/tree_interp/`: `reference_basic`,
  `reference_param_swap`, `reference_return`,
  `reference_method_call`. 541/541.
  - **Deferred**: binding `T&&` / `const T&` to a *prvalue* (needs
    temporary-lifetime materialisation — synthesise a hidden local
    in the enclosing scope; couples with RAII work). Lvalue→T&&
    binding works today.
  - **Deferred**: distinguishing lvalue vs rvalue refs for overload
    resolution.
- Pointer arithmetic
- Strings (needs storage model)
- Templates — already concrete after instantiate; lower each instance
- Heap (`new` / `delete`) — adds `Alloc` IR node + heap pool
- RAII / destructors at scope exit
- Exceptions (`try` / `catch` / `throw`)
- Coroutines (way later)

### Phase N — Constexpr hooks
🟡 in progress

**v1 (`static_assert`) — ✅ done.**
- [src/ir/ir.h](../src/ir/ir.h): `StaticAssert` struct + `Module`
  vector. `Backend::evaluate_expr(IrNode&)` — new pure-virtual for
  standalone expression eval.
- [src/ir/lower.cpp](../src/ir/lower.cpp): new Phase-D sweep
  collects `StaticAssertDecl` at root + namespace scope, lowers
  cond + captures optional message. Runs after bodies so cond can
  call already-lowered functions.
- [src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp):
  `evaluate_expr` opens an empty frame and calls `rvalue()` —
  literally reuses the same interpreter, no separate eval engine.
- [src/ir/constexpr_eval.h](../src/ir/constexpr_eval.h),
  [.cpp](../src/ir/constexpr_eval.cpp): `evaluate_static_asserts`
  pass walks `Module::static_asserts`, hands each cond to the
  backend, emits diagnostic on false / on evaluation failure.
- [src/compiler.cpp](../src/compiler.cpp): pass runs after lowering
  in both `--dump-tree-ir` and `--execute`. `--execute` short-
  circuits to exit 1 if compile-time asserts fail.
- Tests under `tests/unit/tree_interp/`: `static_assert_pass`
  (literals + function calls in cond), `static_assert_fail`
  (diagnostic surfaces). 523/523 (release + debug-with-asserts).
- **Second milestone**: TreeInterp now plays both roles —
  compile-time evaluator AND runtime executor — exactly as the
  unified-backend architecture predicted.

**v2 (NTTP arithmetic) — ✅ done.**
- [src/semantics/fold_constants.h](../src/semantics/fold_constants.h),
  [.cpp](../src/semantics/fold_constants.cpp): standalone AST
  folder for literals + arithmetic / comparison / logical / bitwise
  / unary on literal operands. `fold_template_arg_constants` walks
  TemplateArgList nodes and replaces non-literal args with their
  folded literal form.
- Wired BEFORE `instantiate_all` in every compile pipeline so the
  instantiator sees concrete-int args. `Buf<3+4>` becomes
  `Buf<7>`; structurally-different but value-equal sites share
  the same instance.
- Lowering extended to walk `InstanceRegistry::entries()` —
  instances live there, not in the AST root, so the previous
  collect_classes / collect_functions missed them.
- New `lower_type` case for `TemplateId`: canonicalises to the
  instance's spelling (`Buf<7>`) and looks up the matching
  ir::Class by name.
- **Limitation**: function calls in NTTP cond aren't yet folded —
  AST folder can't call functions, and the IR-based path needs a
  pipeline reorder (chicken-and-egg with instantiation order).
  Tracked as v2.5.

**v3 (`if constexpr`) — ✅ done.**
- Parser ([src/parser/rules/if_stmt.cpp](../src/parser/rules/if_stmt.cpp)):
  the previously-silent `constexpr` keyword now tags the IfStmt
  via `keyword_id == Constexpr`.
- [src/semantics/fold_constants.cpp](../src/semantics/fold_constants.cpp):
  new `evaluate_if_constexpr` pass walks the AST; for every
  tagged IfStmt it folds the condition (via `try_fold_constant`)
  and splices the chosen branch into the parent's children slot,
  dropping the other entirely. Empty Block when the false branch
  has no `else`.
- Wired AFTER `instantiate_all` in every compile pipeline so
  conds depending on template params have been substituted by
  the time we evaluate them.
- Dead branches never reach the interpreter — verified via the
  `if_constexpr` golden where the dropped branch calls a
  declaration-only `never_defined()` that would otherwise crash
  the run.
- **Side fix**: `BoolLit`'s truth value lives in `keyword_id`
  (True / False), not `int_value` — both the AST folder and IR
  lowering now read the right field.

**v2.5 (NTTP function-call folding) — ✅ done.**
- Pipeline picks up a **second wave** after the first
  `lower_to_ir` + `backend.compile_module`. Backend is now ready
  to evaluate arbitrary IR expressions referencing the lowered
  functions.
- [src/semantics/fold_constants.cpp](../src/semantics/fold_constants.cpp):
  new `fold_template_arg_constants_with_backend` first tries the
  cheap AST folder, falls back to `try_fold_via_backend` which
  lowers the expression standalone (`lower_for_fold` — local mini
  lowerer handling literals / arith / unary / `CallExpr` to free
  functions) and dispatches to `Backend.evaluate_expr`.
- Caller (compiler.cpp): if anything new folded, re-runs
  `instantiate_all` + `evaluate_if_constexpr` + `resolve_auto_types`
  + `resolve_overloads` + `lower_to_ir` + `backend.compile_module`
  so the freshly-canonicalisable instances land in the Module.
- Tests: `nttp_function_call` golden — `compute()`,
  `helper() * helper() + 1`, mixed expressions all resolve and
  produce expected exit codes. 526/526 (release + debug-with-asserts).
- **No pipeline reorder** of existing passes — the second wave is
  additive, so dump-resolved-ast / dump-instantiations / etc.
  paths are unchanged.

**v4 (`consteval`) — ✅ done.**
- **Side fix**: lowering used to skip every function wrapped in
  `DeclModifierList` (anything with `constexpr` / `inline` /
  `static` / `friend` / `consteval`) — those were invisible to
  the Module. Now `lower.cpp::collect_classes` and
  `collect_functions` both unwrap modifiers via a tiny `DeclMods`
  helper that propagates `is_constexpr` / `is_consteval` /
  `is_inline` onto `ir::Function`.
- New `ir::Function::is_consteval`. Dump prints `constexpr` /
  `consteval` / `inline` flags after the function name.
- [src/semantics/fold_constants.cpp](../src/semantics/fold_constants.cpp)
  adds `enforce_consteval_calls`: walks the whole AST, for every
  `CallExpr` whose callee's ir::Function is `is_consteval`, tries
  `try_fold_via_backend`. Success → replace with literal in
  parent's children slot. Failure → diagnostic
  ("consteval function call could not be evaluated at compile
  time"). Skips the bodies of `consteval`-wrapped functions so
  recursive calls inside the definition aren't flagged.
- Wired in the second-wave block of both `dump_tree_ir` and
  `execute`; combined with NTTP fold under one re-instantiate +
  re-lower if anything changed.
- Tests: `consteval_basic` (recursive `factorial(5)` + `sq(3)`
  → 129), `consteval_runtime_arg` (diagnostic surfaces).
  528/528 (release + debug-with-asserts).

### Phase ∞ — WASM backend
❌ not started

After TreeInterp is mature.

## Open questions / TODO log

(Populated as we go.)
