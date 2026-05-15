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
❌ not started

`dump_module(out, Module)` → s-expression text. CLI flag
`--dump-tree-ir`. Golden tests.

### Phase 3 — Minimal lowering
❌ not started

Walk resolved AST, emit `ir::Module`. Initial coverage:
- Free functions, `int` / `bool` params, return
- Arithmetic, comparisons, logical
- `if` / `while` / `for`
- Local variables
- Direct function calls

Anything else → `Placeholder`.

### Phase 4 — TreeInterpBackend
❌ not started

Implement `Backend::evaluate` over the Phase-3 subset. CLI flag
`--execute` runs `main` via TreeInterp end-to-end.

### Phase 5+ — Incremental coverage
❌ not started

Each item adds: lowering rule + backend support + tests.
- Classes, methods, member-call dispatch
- References, pointers
- Strings (needs storage model)
- Templates — already concrete after instantiate; lower each instance
- Heap (`new` / `delete`) — adds `Alloc` IR node + heap pool
- RAII / destructors at scope exit
- Exceptions (`try` / `catch` / `throw`)
- Virtual dispatch (vtable)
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
