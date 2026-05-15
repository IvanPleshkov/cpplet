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

### Phase 5d — Virtual methods (vtable dispatch)
❌ not started

Adds a vtable pointer to struct values, virtual-method override
tracking, dynamic dispatch in `Call`. Separate big chunk because
the infrastructure changes Module / Class / Value shape.

### Phase 5e — Virtual inheritance
❌ deferred — rare in real code; revisit if a std-lib header forces it.

### Phase 5+ — Other incremental coverage
❌ not started

- References, pointer arithmetic
- Strings (needs storage model)
- Templates — already concrete after instantiate; lower each instance
- Heap (`new` / `delete`) — adds `Alloc` IR node + heap pool
- RAII / destructors at scope exit
- Exceptions (`try` / `catch` / `throw`)
- Coroutines (way later)

### Phase N — Constexpr hooks
❌ not started

Wire `Backend::evaluate` into the rest of the compiler:
- `static_assert(expr)` evaluation
- NTTP arithmetic at template-arg substitution
- `if constexpr` branch dropping
- `consteval` enforcement

### Phase ∞ — WASM backend
❌ not started

After TreeInterp is mature.

## Open questions / TODO log

(Populated as we go.)
