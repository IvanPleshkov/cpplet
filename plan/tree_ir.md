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

- ✅ **Nested subobject layout for non-virtual bases.** Each class's
  `fields` now allocates ONE slot per direct non-virtual base (a
  Value of struct-base-type, recursively populated) instead of
  inlining the base's fields flat. Virtual bases keep the front-slot
  position (one slot per vbase, shared at the most-derived). Member
  access becomes a chain of `FieldAccess` steps that
  `build_field_chain` materialises from the path returned by the
  new path-based `find_field` in
  [src/ir/lower.cpp](../src/ir/lower.cpp). Non-virtual method calls
  navigate to the method's owning-class subobject via
  `path_to_subobject` before taking `AddrOf` so inherited methods
  receive a properly-shaped `this`. Subobject Values are constructed
  with the same complete layout as freestanding ones (vbase slots
  duplicated inside each subobject — leak-on-construction, but their
  dtors never fire because subobject destruction skips vbases per
  [class.dtor]). The interpreter's `FieldAccess` adds a runtime
  translation step in
  [src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp):
  when the static class (from the IR's `class_ref`) differs from
  the dynamic class on the parent payload, look up the slot's
  meaning (own field by name, or base subobject by origin class) in
  the dynamic class and walk the translated path. This makes
  polymorphic field access through a non-first base pointer work —
  `B* b = derived_ptr; b->field` no longer reads the wrong slot, and
  polymorphic `delete b` correctly fires `~Derived → ~B subobject →
  ~A subobject` along the nested path.
  New regression test:
  `tests/unit/tree_interp/multi_inheritance_polymorphic_delete.in`.
  Existing tests carried over after a minor rewrite to
  `raii_vbase_diamond.in` — vbase fields are now reached only at
  the most-derived's direct body, with each base storing its own
  pointer copy (the previous test relied on accessing the vbase's
  field from a subobject's dtor body, which the layout does not
  support without runtime vbase-pointer infrastructure).
  - **Deferred**: vbase-field access from a non-most-derived
    method body (requires real vbase-pointer machinery), more
    nuanced `this` adjustment for virtual dispatch when the
    override's owning class isn't the receiver's static class
    (works today for the common single-inheritance chain case).


- ✅ **References + temporary lifetimes.** Reference variables /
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

  Prvalue-bound references and prvalue-receiver member access /
  method calls work via a new `IrKind::Materialize` —
  `make_materialize` allocates a synthetic local in the enclosing
  function, registers it for scope-exit dtor, and yields an lvalue
  pointing at it. `bind_ref` invokes Materialize when its source is
  a non-lvalue prvalue; `lower_member_access` / `lower_call_expr`'s
  member-call branch invoke it via `materialize_if_class_prvalue`
  when the receiver is a class-typed prvalue. `lower_return`
  snapshots `block_locals_` depths before lowering the expression
  so transient temps added during expr lowering aren't dtor'd by
  this return's cleanup (the standard would destroy them at full-
  expression end which is after the return jumps out; for V1 they
  leak past the return).
  Tests under `tests/unit/tree_interp/`: `reference_basic`,
  `reference_param_swap`, `reference_return`,
  `reference_method_call`, `temp_rvalue_ref_literal`,
  `temp_member_on_prvalue`, `temp_method_on_prvalue`,
  `temp_rvalue_ref_class_dtor`. 561/561.
  - **Deferred**: lifetime exactly at full-expression end (V1 ties
    temps to the enclosing block — strictly longer than the
    standard says, but the only observable difference is when a
    reference binding extends the temp's lifetime, which the
    standard already extends to match the reference). NRVO / copy
    elision for value-returning functions (callee's local and
    caller's temp count as two distinct objects today).
  - **Deferred**: distinguishing lvalue vs rvalue refs for overload
    resolution.
- ✅ **RAII — destructors fire at scope exit / early return / break /
  continue.** Implicit destructors are synthesised for every class
  without a user-defined `~T()` (empty body, with member-destruction
  tail appended below). User-defined dtor bodies lower normally;
  `append_member_destruction_to_dtors` then appends, in reverse
  order, dtor calls for each class-typed own field and then each
  direct non-virtual base — so `~Derived` ends with `~Base(this)`
  transparently. Per-block local tracking in
  [src/ir/lower.cpp](../src/ir/lower.cpp) (`block_locals_` stack)
  drives three dtor-injection points: `lower_block` appends
  scope-exit dtor calls as extra Block children (run only on normal
  completion because the existing `Block` interp loop bails on
  non-Normal flow); `lower_return` prefixes the Return with dtor
  calls for every live local in the whole scope chain; `lower_break`
  / `lower_continue` (new `IrKind::Break`/`Continue` +
  `FlowStatus::Broken`/`Continued`) emit cleanup for the frames
  inside the current loop body only, bounded by a parallel
  `loop_frames_` stack.
  For virtual bases, the "most-derived runs the dtor" rule is
  honoured by emitting vbase dtor calls at the *complete-object*
  level (scope-exit + member destruction) — never inside a subobject
  dtor body. `build_complete_destruction` builds the sequence
  `Call(~T)` then one `Call(~V)` per virtual base in reverse
  construction order, sharing one helper between
  `emit_local_dtor_call` and `emit_member_dtor_call`. Subobject
  base-dtor calls inside a derived dtor's tail intentionally skip
  vbases — preventing double-fire along diamonds.
  For-init locals are scoped to the for-statement via a synthetic
  wrap Block in `lower_for` (the init's frame catches the local; the
  wrap emits its dtor when the For exits, normally or via break).
  Tests under `tests/unit/tree_interp/`: `raii_scope_exit`,
  `raii_early_return`, `raii_member_destruction`,
  `raii_base_destruction`, `raii_break`, `raii_continue`,
  `break_basic`, `continue_basic`, `raii_for_init_scope`,
  `raii_vbase_single`, `raii_vbase_diamond`. 552/552.
  - **Deferred**: `goto` cross-scope cleanup, temporary-lifetime
    destruction at full-expression end (couples with prvalue→
    reference binding), exception unwinding, this-pointer
    adjustment for multi-vbase (single-vbase diamonds work; layout
    constraints from Phase 5e still apply).
- ✅ **Heap — `new T` / `delete p`.** Two new IR kinds in
  [src/ir/ir.h](../src/ir/ir.h) (`IrKind::New`, `IrKind::Delete`)
  lower from `NewExpr` / `DeleteExpr` in
  [src/ir/lower.cpp](../src/ir/lower.cpp) (`lower_new_expr`,
  `lower_delete_expr`). Interpreter side
  ([src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp))
  owns a `std::vector<std::unique_ptr<Value>>` heap pool — each
  `new` pushes a default-initialised Value at a stable address and
  returns its raw pointer; `delete` looks up the pointee's dynamic
  class, runs the dtor (with the most-derived vbase tail mirroring
  the static stack-local sequence) via `run_complete_destruction`,
  and leaks the cell. Polymorphic delete works: `Base* b = new
  Derived; delete b` dispatches to `~Derived` because the runtime
  `Value::type` records the actual class at `new` time.
  Tests under `tests/unit/tree_interp/`: `heap_basic`,
  `heap_int`, `heap_dtor`, `heap_virtual_delete`,
  `heap_vbase_delete`. 557/557.
  - ✅ **Array `new` / `delete[]`.** `new T[N]` reuses
    `IrKind::New` with a count child; `delete[]` sets `int_value=1`
    on `IrKind::Delete`. Interpreter switched to a block-shaped heap
    pool — each entry owns a `std::vector<Value>` whose `data()` is
    pointer-stable across `heap_` growth, so `Value*` pointer
    arithmetic walks contiguous elements. An `unordered_map<Value*,
    std::size_t>` side table records each array allocation's
    extent; `delete[]` consults it to fire the dtor on every
    element (with the most-derived vbase tail per element). Parser
    fix in [src/parser/rules/new_delete.cpp](../src/parser/rules/new_delete.cpp)
    rescues `new T[N]` when `T` is a class name — the subscript-
    expr rule eats `T[N]` before new-expr otherwise, so we
    reinterpret the resulting `SubscriptExpr(T, N)` as
    `ArrayType(T, N)`.
    Tests under `tests/unit/tree_interp/`: `heap_array_basic`,
    `heap_array_dtor`, `heap_array_pointer_arith`. 572/572.
  - **Deferred**: ctor calls (the `new T(args)` form), placement
    new, `operator new` overloads, double-free / use-after-free
    diagnostics, mismatched `delete` vs `delete[]` diagnostics.
    The cell leak is intentional for V1 — switch to a free list
    when a real program shows memory pressure.
- ✅ **C-arrays + pointer arithmetic.** `int a[N]` lowers to a
  `TypeKind::Array` local whose Value payload is a flat
  `std::vector<Value>` (contiguous storage with stable addresses).
  Lowering: [src/ir/lower.cpp](../src/ir/lower.cpp) handles
  `ArrayType` in `lower_type`, `SubscriptExpr` via the new
  `IrKind::Subscript`, and binary `+` / `-` recognise pointer
  operands to compute pointer-typed (or ptrdiff) results. The
  `lower_unary_op` rule now sets `AddrOf` result type to
  `Pointer(operand)` and `Deref` to `pointee` — previously both
  reused the operand's type, which silently worked through variant
  payload coincidence but broke pointer inc/dec.
  Interpreter
  ([src/backends/tree_interp/tree_interp.cpp](../src/backends/tree_interp/tree_interp.cpp)):
  `place_of(Subscript)` indexes the array's ValueList for array
  bases, advances `Value*` for pointer bases. `eval_bin_op`
  detects pointer payloads on either operand and dispatches to
  pointer arithmetic — `p + i`, `i + p`, `p - i` advance by Value
  cells; `p - q` returns the cell-count difference; ==/!=/</≤/>/≥
  compare addresses. `eval_unary_op` PreInc/PostInc/PreDec/PostDec
  step the pointer payload by one cell when the operand's type is
  Pointer. `default_value(Array)` sizes the ValueList to the type's
  declared extent.
  Array-to-pointer decay fires implicitly in rvalue contexts: an
  array lvalue passed through `to_rvalue` is rewritten as
  `AddrOf(Subscript(arr, 0))`, so `int* p = a;`, `a + 1`, and
  `sum(a, n)` all work without an explicit `&a[0]`. Overload
  resolution recognises `T[N]` → `T*` as an exact-match conversion
  via a new branch in `conversion_rank`
  ([src/semantics/overload.cpp](../src/semantics/overload.cpp)),
  matching [over.ics.scs]'s lvalue-transformation rank.
  Tests under `tests/unit/tree_interp/`: `array_basic`,
  `pointer_arith_add`, `pointer_iterate` (canonical `while (p <
  end) ++p` walk), `pointer_diff`, `pointer_subscript`,
  `array_decay_init`, `array_decay_arg`, `array_decay_arith`.
  569/569.
  - **Deferred**: array `new[]` / `delete[]`, multi-dim arrays,
    designated array initialisers, reference-to-array params
    (`void f(int (&a)[N])`), `sizeof(arr)` against the
    non-decayed form.
- ✅ **Unified RAII cleanup + `goto` + Exceptions (`try` / `catch` /
  `throw`).** Three closely-related slices that share one runtime
  mechanism — the scope-exit cleanup now fires on *every* exit path
  out of a Block, not just normal completion.

  **Step 1 — Unified cleanup model.** `IrNode::cleanup` (separate
  from `children`) on every Block carries that block's reverse-order
  dtor calls. The interpreter's `IrKind::Block` evaluator runs
  `cleanup` on Normal completion *and* on any non-Normal flow
  (Returned / Broken / Continued / Goto) *and* on a caught host-side
  `PendingException`. `lower_return` / `lower_break` / `lower_continue`
  stopped emitting inline cleanup before each jump — the path-walking
  cleanup is the unified Block-on-exit cleanup that propagates
  status-unchanged. Also unblocks **standard-correct return order**:
  dtors fire after the return value is evaluated, not before. The
  `raii_break` test was restructured around this — its outer Tracker
  needs an inner block to make the +100 observable before `return`
  captures `count`.

  **Step 2 — `goto` / labels.** New `IrKind::Goto` + `IrKind::Label`
  + `label_name` field on IrNode + `FlowStatus::Goto` carrying the
  target label. The Block evaluator routes: when a child returns
  `Goto{label}`, it scans its children for a matching `Label` and
  resumes at that index (intra-block; no cleanup, locals stay in
  scope). Miss → bail with cleanup, propagate up. Cross-scope goto
  (label in an outer block) thus runs the inner Block's cleanup on
  the way out — same plumbing as break/continue cleanup, without
  needing a new code path. While/For propagate Goto out of their
  body like Returned. Unresolved-at-function-exit goto raises a
  host-side runtime_error. Tests:
  [`goto_forward_basic`](../tests/unit/tree_interp/goto_forward_basic.in),
  [`goto_backward_loop`](../tests/unit/tree_interp/goto_backward_loop.in)
  (a hand-rolled loop via `goto loop;`),
  [`goto_cross_scope_cleanup`](../tests/unit/tree_interp/goto_cross_scope_cleanup.in)
  (inner Block's dtor fires while Goto-flow propagates past it).

  **Step 3-7 — Exception runtime.** `IrKind::Throw` + `IrKind::Try` +
  `IrKind::Catch` IR. **C++ exception over the host stack** does the
  unwinding instead of a FlowStatus::Throwing — the original
  FlowStatus-throwing plan was scrapped after step 3 in favour of a
  host-side `struct PendingException { Value thrown; TypePtr
  thrown_type; }` thrown directly from `IrKind::Throw`. Every Block
  wraps its child-iteration loop in `try`/`catch (PendingException&)`
  so cleanup runs on caught throws and the exception is rethrown —
  reusing the same cleanup loop we already had for non-Normal flow
  statuses. `IrKind::Try` wraps the body in `try`/`catch
  (PendingException&)`, on caught walks handlers and dispatches to
  the first whose declared type matches the thrown object.
  Type-matching ([`catch_matches`](../src/backends/tree_interp/tree_interp.cpp))
  covers: wildcard (`catch(...)`); exact-type (TypeArena dedup → pointer
  equality); public-base-of for `Struct(D) → catch(Struct(B))`; and
  pointer-to-base. Handler param binding: store thrown value by-value
  in `env[handler_var]`, dropping the top-level Reference wrapper so
  member access works uniformly. Function-try-block on free functions
  works because FuncDef-body=TryStmt is now visited by
  [`register_func_def`](../src/semantics/scope_builder.cpp) (was
  skipping when body wasn't a Block).
  **Rethrow** `throw;` uses an `active_exceptions_` stack on
  Interpreter: pushed at handler entry, popped at handler exit
  (including the case where the handler itself throws — guarded by
  `try`/`catch (...) { pop; throw; }` around the handler body); bare
  throw outside any handler raises a clear `throw; outside an active
  exception handler` diagnostic.
  **Uncaught throw** propagates up out of `run_function` (frame
  popped via `try`/`catch (...)` guard) and reaches
  [`TreeInterpBackend::evaluate`](../src/backends/tree_interp/tree_interp.cpp),
  which wraps it in `std::runtime_error("terminate called after
  throwing an instance of '<rendered type>'")`. A small
  source-form `render_type` helper prints types as `int`, `Foo`,
  `Foo*`, `Foo&` instead of `dump_type`'s S-expression.
  Tests: [`try_catch_int`](../tests/unit/tree_interp/try_catch_int.in),
  [`try_catch_wildcard`](../tests/unit/tree_interp/try_catch_wildcard.in),
  [`try_catch_handler_chain`](../tests/unit/tree_interp/try_catch_handler_chain.in)
  (first-match-wins),
  [`try_catch_class_exact`](../tests/unit/tree_interp/try_catch_class_exact.in),
  [`try_catch_class_base`](../tests/unit/tree_interp/try_catch_class_base.in)
  (public-base matching through nested subobject layout),
  [`try_catch_raii_unwind`](../tests/unit/tree_interp/try_catch_raii_unwind.in)
  (three-level RAII unwinding through block + function + try, 1+10+100
  = 111),
  [`try_catch_nested`](../tests/unit/tree_interp/try_catch_nested.in)
  (inner handler-miss → propagates to outer try),
  [`try_rethrow_basic`](../tests/unit/tree_interp/try_rethrow_basic.in),
  [`try_rethrow_with_raii`](../tests/unit/tree_interp/try_rethrow_with_raii.in)
  (rethrow + RAII between handlers),
  [`function_try_block_basic`](../tests/unit/tree_interp/function_try_block_basic.in),
  [`function_try_block_rethrow`](../tests/unit/tree_interp/function_try_block_rethrow.in),
  [`uncaught_throw_int`](../tests/unit/tree_interp/uncaught_throw_int.in),
  [`uncaught_throw_class`](../tests/unit/tree_interp/uncaught_throw_class.in)
  (diagnostic text captured via stderr-merge in the runner).

  **Step 8 — true catch-by-reference + slicing + noexcept
  enforcement.** Three follow-ups closing the V1 simplifications.
  *Catch-by-reference*: `IrKind::Catch::var_ref` keeps the declared
  Reference wrapper now; at handler entry the interpreter allocates
  a stable `unique_ptr<Value>` cell holding the thrown copy
  (pushed onto a new `exception_storage_` stack) and binds the env
  slot as `Value{Reference, .ref = cell.get()}`. Pop on handler
  exit — normal completion and re-throws both go through the same
  cleanup. *Slicing*: for by-value catches where the handler's
  static class is a public base of the thrown object's dynamic
  class, `find_subobject_path_in` returns the base-subobject path
  through `Class::fields`; the runtime walks the path on the
  thrown Value and copies just that subobject into the env slot.
  Virtual dispatch through the handler binding now resolves to
  the base's override (verified in
  [`try_catch_slicing`](../tests/unit/tree_interp/try_catch_slicing.in)).
  Self-assignment hazard worth flagging: `sliced = *cursor` where
  `cursor` aims INTO `sliced` corrupts the variant — copy out via
  a temp first. *`noexcept` enforcement*:
  [`absorb_exception_spec`](../src/parser/rule_helpers.h) now takes
  an out-param `bool*` and detects non-throwing forms (`noexcept`,
  `noexcept(true)`, legacy `throw()`); each function-shape rule
  threads the flag onto a new `Node::is_noexcept` slot, which
  scope_builder copies to `Declaration::is_noexcept` and lowering
  to `ir::Function::is_noexcept`. `run_function` wraps `run_stmt`
  in a `try`/`catch (PendingException&)` that pops the frame and,
  when `fn.is_noexcept` is set, raises a `NoexceptViolation` C++
  struct (separate from `PendingException` so it bypasses any
  intermediate `try`/`catch` chain). The top-level evaluator turns
  it into `terminate called: noexcept function 'f' threw an
  instance of '<type>'`. Tests:
  [`try_catch_slicing`](../tests/unit/tree_interp/try_catch_slicing.in),
  [`noexcept_violation`](../tests/unit/tree_interp/noexcept_violation.in),
  [`noexcept_throw_empty`](../tests/unit/tree_interp/noexcept_throw_empty.in)
  (legacy `throw()`),
  [`noexcept_no_throw`](../tests/unit/tree_interp/noexcept_no_throw.in).
  603/603.
  - **Deferred**: ctor function-try-block with MemInitList. The
    parser parses it cleanly and the existing `IrKind::Try`
    machinery (plus a single marker flag for implicit-rethrow
    semantics) would be enough at lowering time — but the upstream
    blocker is that cpplet's `lower_bodies` doesn't process
    `CtorDef` at all today, so user-defined ctor bodies aren't
    lowered. That's a separate slice (`collect_one_ctor` +
    MemInitList lowering + this-init) that gates not just
    function-try-block but every user-written ctor.

  **Parser disambiguation rescue (B5 follow-up).** The generic
  binary-op rule used to claim `catch (T& name)` as `BinaryOp(& T
  name)` before catch-clause could examine it (the reference_type
  rule intentionally bails on single-param `(NameRef & NameRef)`
  shapes to avoid mis-claiming `(a & b)` as a declarator). Inside
  a catch's `(...)` that ambiguity is null — catch never holds an
  expression — so [`CatchClauseRule`](../src/parser/rules/try_catch.cpp)
  now also accepts ParenExpr at the bracket slot and synthesizes
  a `ParamDecl(ReferenceType(T), Name)` directly when it sees the
  raw `[NameRef T, &/&&, NameRef N]` shape or the folded
  `BinaryOp(& NameRef NameRef)` shape. Both lvalue-ref (`Err&`) and
  rvalue-ref (`Err&&`) handler params now parse without needing
  `const`. Tested in
  [`try_catch_byref_mutation`](../tests/unit/tree_interp/try_catch_byref_mutation.in),
  which mutates `caught.code` through the non-const reference and
  reads back the updated value — exercising both the parser fix
  and the stable-storage binding from step 8.
- Strings (needs storage model)
- Templates — already concrete after instantiate; lower each instance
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
