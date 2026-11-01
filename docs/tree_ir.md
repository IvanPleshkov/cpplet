# Tree IR + constexpr eval — work plan

Living document tracking the IR layer and backend infrastructure.
Started 2026-05-16.

**Reading the phase log**: everything below "Phases / status" is a
historical record. The tree-walking `TreeInterpBackend`
(`src/backends/tree_interp/`) that the older rows name was retired;
its successor — and today's only backend — is
[`CpsInterpBackend`](../src/backends/cps_interp/cps_interp.h) in
[`src/backends/cps_interp/`](../src/backends/cps_interp/). Links in
those rows point at the successor file, so a few helper names the
prose mentions (`place_of`, `eval_virtual_call`) no longer exist
under those spellings — the CPS rewrite reified them into the
machine's explicit control stack.

**Legend**:
- ✅ implemented per the standard
- 🟡 partially implemented / simplified (deviation from the standard, but
  works for common cases)
- ❌ not implemented
- ➖ not applicable (e.g. removed from the standard before our target
  version)

Sizes used in the "What's left" tables: **S** = under one session,
**M** = one session, **L** = multi-session slice, **XL** = month-scale.

## Goal

Build a Tree IR between the resolved AST and an execution backend
([`CpsInterpBackend`](../src/backends/cps_interp/cps_interp.cpp)).
Constexpr eval is the same backend invoked at compile time — no
separate evaluator. The interpreter is permanent infrastructure (zero
native deps, runs everywhere, double-duty for `--execute` and every
compile-time eval site).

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
- **IR identity is target-independent; IR contents belong to the
  module's target** (docs/design/target-abi.md §5, #2300). A type is
  identified by what it IS — an integer or floating type by its
  `target::IntKind` / `FloatKind` (`long` and `long long` are two types
  on every target), a class by its `Class` — never by a width. What a
  type's values look like is a fact of the module's target
  (`Module::target`): widths, signedness, formats, sizes and alignments
  are asked of `TargetInfo` (`int_value_bits`, `type_byte_size`, …), and
  the contents folded from them during lowering (`sizeof`, `alignof`,
  class layouts) are that target's — legitimately, since one module is
  lowered for one target, the way clang's AST is target-specific. A
  class's layout is the target C++ ABI's (`CXXABI::layout`, the one
  engine the front end's `requires` / `offsetof` folds ask too; #2300
  T4): the IR only describes the class to it (lower_type.cpp
  `class_layout`). A pointer to member is a type of its own
  (`Type::member_of`), sized by the ABI (#2291). IR uses field indices
  for struct access.
- **`ir::Backend` abstract interface** with `compile_module()` +
  `evaluate(fn, args) → Value`. The interface is kept intentionally
  small so swapping in an additional backend later is mechanical —
  but no second backend is planned, and `CpsInterpBackend` is the
  permanent home for both runtime execution and every compile-time
  eval site.
- **No optimisations** at any backend level. Keeps complexity low.
- **No templates in IR.** Template instantiation already produces
  concrete declarations; lowering walks those instances directly.

## Module layout

```
src/ir/
  ir.h, ir.cpp        // Type, TypeArena, Value, IrNode, Variable,
                      // Field, Class, Function, GlobalVar, Module,
                      // Backend abstract interface.
  lower.h, lower.cpp  // AST + SymbolTable + InstanceRegistry → Module.
                      // The Lowerer is split across lower_*.cpp;
                      // lower_internal.h documents the phase order.
  dump.h, dump.cpp    // Module → s-expression text
  constexpr_eval.h, .cpp  // backend-agnostic compile-time eval passes
src/backends/
  interp_ops.h, .cpp   // backend-agnostic leaf ops over ir::Value
  cps_interp/
    cps_interp.h, .cpp // CpsInterpBackend : ir::Backend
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

- [src/backends/cps_interp/cps_interp.h](../src/backends/cps_interp/cps_interp.h),
  [cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp).
- Internal `Interpreter` class: per-call `Frame` with
  `Variable* → Value` env, `FlowStatus` enum (Normal / Returned)
  threaded through statement results — no exceptions for control
  flow (clean reasoning).
- Coverage matches Phase-3 lowering: scalar consts, var ref +
  lvalue-to-rvalue read, assign, arithmetic / comparison / logical
  / bitwise binary ops with short-circuit `&&` / `||`, unary neg /
  not / bit-not / pre+post inc/dec, direct calls (recursion works),
  if / while / for / return / VarDecl. Placeholder reach throws
  (today's CPS wording: `cps-interp: expression kind not yet
  supported: Placeholder`).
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
- [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp):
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
- Interpreter ([src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp))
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
- Covariant returns register as overrides since #759
  (`is_covariant_return` in
  [src/ir/lower_collect.cpp](../src/ir/lower_collect.cpp); tests
  `covariant_return_override`, `covariant_return_override_chain`).
- **Deferred**: real vtable construction (single combined table
  per class, slot assignment), virtual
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
  [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp):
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
  [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp)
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
  - ~~**Deferred**: distinguishing lvalue vs rvalue refs for overload
    resolution.~~ **Done.** `TypeKind::Reference` carries the form in
    `Type::ref_is_rvalue`, part of the type's canonical identity — so
    `int&` and `int&&` are different `TypePtr`s and ordinary pointer
    equality answers the question. `TypeArena::reference_to(pointee,
    RefKind)` takes the form as a required argument (no default: every
    construction site must state which it means) and applies
    [dcl.ref]/6 collapsing. The dump spells the rvalue form
    `(RvalueReference …)`.

    Kept as a payload BIT rather than a second `TypeKind` deliberately:
    all ~156 `kind == TypeKind::Reference` tests remain correct for
    both forms (the backend treats them identically — both are
    addresses), whereas a new kind would have silently stopped matching
    at each of them, with no compiler help (no `-Werror`, and most of
    those tests are `if` chains, not switches).

    This removed three parallel re-derivations of the same fact:
    `Variable::is_rvalue_ref_param` (the flag synthesized special
    members carried, #466), and the ParamDecl-AST peeks in
    `param_is_rvalue_ref` and `first_param_ref_kind`. An AST fallback
    survives in exactly one place — a parameter whose type failed to
    lower. It also closed the `[P10]` divergence documented in
    `callable_select.h`, where one scorer answered the question
    differently from every other site.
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
  ([src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp))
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
  ([src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp)):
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
  Type-matching ([`catch_matches`](../src/backends/cps_interp/cps_interp.cpp))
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
  [`CpsInterpBackend::evaluate`](../src/backends/cps_interp/cps_interp.cpp),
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
- [src/backends/cps_interp/cps_interp.cpp](../src/backends/cps_interp/cps_interp.cpp):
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

## What's left — execution gaps

After the Phase 5+ landings the lowerer covers most of the structural
surface (classes, inheritance, virtual dispatch, RAII, references,
heap, arrays, exceptions). The dominant blockers between cpplet and
"runs a typical cppreference snippet end-to-end" are now narrow holes
in lowering / interp, plus the wider unsolved spots in compile-time
evaluation. Source of failure-shape data: [bugs.md](bugs.md) and the
fold-intrinsics histogram across the cppreference test corpus.

### Big chunks

| | ID | Feature | Size | Why it matters |
|--|----|---------|------|----------------|
| ✅ | T1 | **Class-typed prvalues in constexpr context** (member-call / member-access on a class returned by value at compile time) | L | Closed via three parser/lowerer fixes. (a) `binary-op` defers when RHS is a type-shape node followed by `{` / `(` / `Block` / `ParenGroup` — so `constexpr auto x = Month{3} + 5;` lets `brace-construct-expr` fold `Month{3}` first instead of `binary-op` grabbing `x = Month` and stranding the `{3} + 5` chunk; same fix unblocks `constexpr auto p = add(flip(Pair{1, 2}), 100);` where the RHS is a function call still waiting for `func-call`. (b) `brace-construct-expr` parent-kind list re-extended to include `Root` / `NamespaceBody`; the existing prev-sibling expression-introducer check (now also accepts binary-op punctuators like `+ * < ? …`) still filters out declaration shapes like `enum X { … }`. (c) `lower_member_access` gained a static-member-via-instance fallback: when `find_field` misses, look up the name in the class's `introduced_scope` and fold a constexpr Variable with literal init to the IR literal — same shape as `lower_qualified_name` does for `Cls::name`. With all three in place, `chrono::July/15` style prvalues, method chains (`Builder{1}.add(2).times(3).add(4).get()`), function-call chains (`add(flip(Pair{1,2}), 10).sum()`), and static-member-via-instance (`Tag{1}.kind`) all evaluate in constant context. Test: [`t1_class_prvalue_constexpr`](../tests/unit/tree_interp/t1_class_prvalue_constexpr.in). |
| ✅ | T2 | **Constexpr evaluation of user-defined function calls** (beyond NTTP / consteval) | M | Working end-to-end. The runtime path (StaticAssert via `lower_expr` + `evaluate_static_asserts`) already exercises the tree-interp on the constexpr function bodies — `square(5)`, `fib(20)`, `gcd(48,18)`, `strlen_ce("hello")`, recursive constexpr, etc. all evaluate. Two fixes closed the cluster of shapes that previously hit placeholders: (1) `expr-stmt` parser rule defers when the previous live sibling is a binary-op punctuator, so `return p.x * p.x + p.y * p.y;` stops getting split into a `ReturnStmt(p.x*p.x)` + stranded `+` + `ExprStmt(p.y*p.y)` and folds into one ReturnStmt with the full sum. (2) `lower_global_initializers` now handles array-type `InitList` by emitting `IrKind::Construct` with `class_ref == nullptr`; the interp's Construct branch fills a ValueList. Without it, `constexpr int arr[3] = {10, 20, 30};` ended up with a default-init (zero) cell so `arr[0] == 10` would assert-fail. Test: [`t2_constexpr_user_calls`](../tests/unit/tree_interp/t2_constexpr_user_calls.in) covers compound member-access arithmetic, recursive / iterative constexpr functions, struct-typed prvalue chains, and constexpr global arrays. |
| ✅ | T3 | **Partial-specialisation picker for class templates** | L | **Migrated to [`roadmap.md`](roadmap.md) M1** — this is a semantics / instantiator slice, not an IR concern. Closed end-to-end across both shapes: `::value` (`is_const<const T>::value`, `extent_v<int[3]>`, …) and `::type` (`remove_reference<int&>::type`, `remove_const<const int>::type`, …), with alias-template inlining (`remove_reference_t<int&>`) and default-template-arg parity (`extent<int>` with `N = 0`). See roadmap M1 for the full implementation breakdown. |
| ✅ | T4 | **Standard I/O — `std::cout` + `std::cin` end-to-end** | M | Shipped. Three host-syscall intrinsics: `__cpplet_write_stdout` / `__cpplet_write_stderr` for output (read `N` cells from a `char*` payload and write to host), `__cpplet_read_stdin_byte` for input (returns next byte 0..255 or -1 on EOF). Everything else lives in [`std/iostream`](../std/iostream) as plain C++: minimal `__ostream` / `__istream` structs with `inline` `cout` / `cerr` / `clog` / `cin` globals, `operator<<` overloads for every scalar / `const char*` / pointer / nullptr_t / manipulator-fn-ptr, `operator>>` overloads for every integral + float + `char` + `char*`, hand-rolled int / float formatters + parsers. `std::endl` works as a manipulator. Surrounding wins that landed alongside: namespace-scope `GlobalVar` lowering (fix #64), `infer_type(QualifiedName)` (fix #65), ADL `resolved_decl` fast-path (fix #66), full `OperatorName` family in `collect_one_function` (fix #67), `CastExpr` / `NamedCast` lowering + `IrKind::Convert` int↔float path (fix #68), compound-assignment lowering (fix #69), FP arithmetic in `eval_bin_op` (fix #70), anon-array-param disambiguation against subscript-on-variable (fix #71). Trade-offs: `ostream& os = cout;` won't bind — V1's `__ostream` doesn't inherit from `basic_ostream`. `if (std::cin >> x)` requires `__good(cin)` / `if (!cin)` — `explicit operator bool` needs an in-class declaration that V1's struct doesn't have. `std::boolalpha` qualified-name resolution clashes with the `boolalpha` flag in `ios_base`, deferred. |

### Mid-size pieces

| | ID | Feature | Size | Notes |
|--|----|---------|------|-------|
| ✅ | T5 | **Literal init paths: `nullptr` / char / string** in `lower_expr` | S | Shipped: `IrKind::NullPtrConst` (returns `Value*=nullptr`), `CharLit` → `IntConst{int8 code, int}`, `IrKind::StringConst` (per-Interpreter `string_pool_` materialises stable byte-block on first eval). `to_bool` now honours pointer payloads per [conv.bool]. Fix #55. |
| ✅ | T6 | **Multi-element brace-init for compound types** | M | Array slice ✅ (fix #62) — `int v[3] = {1, 2, 3};` desugars to a Block of (default-init VarDecl + per-element Assign through `IrKind::Subscript`). Class slice shipped under Phase M9 (`build_class_brace_init_block`). **Prvalue brace-init** `T{args}` now ships: new parser rule [`brace-construct-expr`](../src/parser/rules/brace_construct_expr.cpp) recognises `[Type, Block]` in expression position and emits `CallExpr(Type, InitList)`; [`lower_call_expr`](../src/ir/lower.cpp) routes a CallExpr whose callee resolves to a class type through `lower_class_construct` to produce an `IrKind::Construct` value (same substrate as class member default-init and brace-init var-decls). Templated class types (`Wrap<int>{40, 2}`) and designated init (`Point{.x = 100, .y = 200}`) both work end-to-end. Function-template deduction off a brace-init prvalue (`sum_n(Wrap<int>{…})`) also ships: [`infer_type`](../src/semantics/deduce.cpp) returns the callee type for `CallExpr(Type, InitList|ArgList)`, and [`deduce_pattern`](../src/semantics/deduce.cpp) gained a `TemplateId`-vs-`TemplateId` arg-zipping case so the picker can deduce `It` from `counted_iterator<int*>` against the param pattern `counted_iterator<It>`. Test: [`brace_construct_prvalue`](../tests/unit/tree_interp/brace_construct_prvalue.in). |
| ✅ | T7 | **CPO / ADL dispatch in concept bodies** | M | Closed end-to-end, both for `std::ranges`'s CPO family AND user-defined CPOs, via a fully structural recognition (no name list). The chain across multiple semantic / parser layers: (a) **constraint.cpp `well_formed`** rejects MemberAccess on non-class bases (`BuiltinType` / `PointerType` / `ArrayType` / `ReferenceType` / `FunctionType` / `MemberPointerType`) instead of the permissive default; (b) the CPO dispatcher recognises any callee whose `resolved_decl` is a namespace-scope `DeclKind::Variable` and looks up `<obj_name>` on the arg's class; arrays still pass through the permissive path so `T (&)[N]` overloads stay well-formed; (c) [`scope.cpp::find_direct`](../src/semantics/scope.cpp) folds **inline-namespace transparency** so names declared inside `inline namespace __ranges_acc { … }` are visible from the enclosing `std::ranges` scope (per [namespace.def]/8); scope_builder marks the body scope via `is_inline_namespace`; (d) [`substitute.cpp`](../src/semantics/substitute.cpp) now propagates `resolved_decl` through to substituted concept bodies for namespace-scope Variables, so the CPO Variable handle survives the concept's per-instance substitution; (e) **two parser fixes** unblock CPO definitions that previously didn't parse: `binary-op` defers in base-spec context after `public` / `private` / `protected` / `virtual`, and `template-id-typed` recognises a nested template-id whose left neighbour is an unfolded outer `<` headed by a NameRef / QualifiedName / SpliceExpr — together these let `class derived : public base<derived<T>>` parse so class members register in the right (class, not namespace) scope. Tests: [`cpo_range_concepts`](../tests/unit/tree_interp/cpo_range_concepts.in) covers std::ranges plus a user-defined `user_ns::my_op` CPO via the structural path. |
| ✅ | T8 | **`decltype((expr))` value-category preservation** | S | Resolver in `try_fold_intrinsic_call` now unwraps one `ParenExpr` layer and, when the inner is an lvalue (NameRef / SubscriptExpr / `*p` / MemberAccess / `++/--`), wraps the inferred type in `ReferenceType`. Fix #56. |
| ✅ | T9 | **Placement new** (`new(this) Derived;`) | M | Shipped, via the planned no-alloc recognition rather than a new IrKind. The parser flags the NewExpr with `is_pack = true, int_value == 4` and prepends the placement-pointer expression as the first child; [`lower_new_expr`](../src/ir/lower_call.cpp) sees that shape, skips allocation, and runs the ctor (or a scalar assign) at the supplied pointer (CB-128). Zero-arg `T()` / `T{}` (CB-136) and a class-template TemplateId at the new-type position (CB-137) are covered too, and the placement expression is evaluated exactly once in every sub-shape (#439). Tests: [`placement_new`](../tests/unit/tree_interp/placement_new.in), [`placement_new_single_eval`](../tests/unit/tree_interp/placement_new_single_eval.in). |
| ✅ | T10 | **SFINAE member-existence check for `uses_allocator`-style traits** | S | Std-side, no new intrinsic. Full standard semantics ([allocator.uses.trait]) ships: `uses_allocator<T, Alloc>` is true iff `T::allocator_type` exists AND `Alloc` is convertible to it. Encoded in [`std/memory`](../std/memory) as a single concept `__uses_allocator_full` whose body is `requires { typename T::allocator_type; requires __is_convertible_to(Alloc, typename T::allocator_type); }`. cpplet's constraint evaluator short-circuits the conjunction so the convertibility nested-requirement never instantiates on a T without the member. Four supporting fixes: (a) constraint evaluator's `typename T::name;` requirement now checks that the trailing name actually names a member type (via `find_direct` on the base class's `introduced_scope` + Type / TypeAlias filter); previously any well-shaped substitute counted as satisfied. (b) IR lowerer's TemplateId-concept-id path consults `head.resolved_decl` before unqualified lookup — so a concept-id substituted into expression position from another namespace (std-internal `__uses_allocator_full` reaching a user-scope static_assert) resolves via the pinned Concept Decl. (c) New file-level `peel_type_alias_global` in [`intrinsics.cpp`](../src/semantics/intrinsics.cpp) peels through `using` / `typedef` aliases via `resolved_decl` AND handles the post-substitute `QualifiedName(base, member)` case where neither the QualifiedName nor its leaf is pinned but the substituted base resolves to a class type — walks the base's class scope and looks up the trailing member directly. `__is_convertible_to`'s arg processing now calls `peel_type_alias_global` before `unwrap_type` so `typename T::allocator_type` reaches the intrinsic as its underlying type. (d) New parser rule [`typename-prefix`](../src/parser/rules/typename_prefix.cpp) strips a leading `typename` keyword in arg-list / template-arg / paren / bracket contexts so `__is_convertible_to(A, typename T::nested)` folds to a clean CallExpr; Block parent is excluded so requires-body type-requirements (`typename T::name;`) stay intact for the constraint evaluator's typename-requirement branch. Test: [`typename_requirement_sfinae`](../tests/unit/tree_interp/typename_requirement_sfinae.in) covers existence path, full convertibility verdict, and the `bool_constant`-wrapped `uses_allocator_v` chain end-to-end. |

### Small chunks (low-hanging fruits)

| | ID | Feature | Size | Notes |
|--|----|---------|------|-------|
| 🟡 | T11 | **`__has_unique_object_representations` refinement** | S | Floats now correctly return `false` (fix #52); class-type answer is still optimistic. The standard says implementation-defined for classes — proper answer needs the same padding analysis we'd do for layout queries. |
| ❌ | T12 | **Temporary lifetime exactly at full-expression end** | M | Current Phase 5+ note: temps tie to the enclosing block (longer than the standard). Observable only when a reference-binding extends the temp's life — the standard already extends to match the reference. Re-tightening this needs the full-expression boundary marker through lowering. |
| ❌ | T13 | **NRVO / copy elision for value-returning functions** | M | Today the callee's local and the caller's temp are two distinct Values; copies are observable in user-visible copy-ctor counts. Targeted RVO covers the common case. |
| ❌ | T14 | **`goto` past a class-typed VarDecl** | S | Forward goto past a class local hits the cleanup-of-unconstructed-local trap; the standard forbids this anyway, but cpplet should diagnose rather than crash. Backward goto rerunning class VarDecls would leak the prior instance (also non-portable in standard C++). |
| ❌ | T15 | **Mismatched `delete` vs `delete[]` diagnostics** | S | The runtime currently accepts either form on either allocation shape (cells leak either way; element-dtor only fires for the matching form). Per [expr.delete]/3 the mismatch is UB — we can opportunistically diagnose since the side table tracks each array allocation's extent. |
| ❌ | T16 | **Double-free / use-after-free diagnostics** | S | Same side table as T15. After `delete p`, flip a "freed" bit on the cell; later access / re-delete raises a clear diagnostic. |
| ✅ | T17 | **`sizeof(arr)` against the non-decayed array form** | S | Already worked: `sizeof(int[5])` returns 20, `sizeof` on the array lvalue keeps the array type. Verified during the audit, no change needed. |
| ✅ | T18 | **Multi-dim arrays** (`int m[3][4]`) | S | Already worked via the existing `ArrayType` nesting + subscript chain. `m[1][2] = 42; return m[1][2];` returns 42 end-to-end. Verified during the audit. |
| ✅ | T19 | **Reference-to-array / pointer-to-array params** (`void f(int (&a)[N])`, `int (*a)[N]`) | S | New `array-pointer-param` parser rule fires inside the function's ParenGroup, emits `ParamDecl(Reference/Pointer(ArrayType…))`. `lower_subscript_expr` and the interp's `Subscript` now peel a top-level `Reference` so `a[i]` works through the reference. Fixes #60-61. |
| ✅ | T20 | **Function-try-block on ctor with MemInitList** | S | Already worked: ctor with `try : x(0) {…} catch(...) { x = -1; }` runs and the constructed object reads `x == 0`. Verified during the audit. |

### Suggested order of attack

Driven by ROI on the cppreference corpus (parse-only currently
≈87% / 2050 tests; remaining failures cluster on these items):

1. **T5** (literal init paths). Tiny, unblocks `int* p = nullptr;`
   shapes that crash before main even starts. Frees up later tests
   that incidentally use the pattern.
2. ✅ **T6** (multi-element brace-init for compound types) — shipped
   across array (#62), class-named (M9 `build_class_brace_init_block`),
   and prvalue (`brace-construct-expr` rule + class-callee routing in
   `lower_call_expr`).
3. ✅ **T3** value-alias spec picker (shipped in [`fold_variable_templates`](../src/semantics/fold_variable_templates.cpp);
   see [roadmap.md](roadmap.md) M1). Outstanding: `Cls<args>::type`
   sibling path (`remove_reference_t`, `make_signed_t`,
   `tuple_element_t`).
4. **T4** ✅ (basic `std::cout` lowering, std-side). One byte-write
   intrinsic; the rest is hand-rolled std/iostream. Crosses from
   "compiles" to "produces expected stdout" for run-with-stdout
   tests — biggest visible win.
5. **T1** (class-typed prvalues in constexpr context). The biggest
   single placeholder cluster; unlocks chrono / array-get tests.
6. **T2** (constexpr eval of arbitrary `constexpr` functions). Sits
   on top of the existing `try_fold_via_backend` path — extend it
   to fire from any `constexpr`-evaluated context, not just NTTP /
   consteval.
7. ✅ **T9** (placement new) — shipped; see the T9 row above.
   Specifically unblocks the launder cluster.
8. ✅ **T3-`::type`** — shipped together with alias-template
   inlining and default-template-arg parity; `Cls<args>::type` /
   `_t` aliases / `extent<int>` all fold via
   [`fold_variable_templates`](../src/semantics/fold_variable_templates.cpp).

## Audit — intrinsics → std

Governing principle: **the IR is an interpreter instruction set;
intrinsics are escape hatches**. Anything reachable from a
well-formed C++ surface (concepts, requires, operator overloads,
inline globals, function pointers) should live in
[`std/`](../std/), not on the cpplet side. Intrinsics are reserved
for two cases:

1. **Compile-time type-info access** that no amount of std-side C++
   can express — every `__is_*` trait, `__builtin_LINE` /
   `__builtin_FILE` / `__builtin_FUNCTION`, `__underlying_type`.
2. **Host syscall escape hatches** — writing bytes to stdout,
   reading time, accessing the file system. Currently we have none;
   T4 will add the first.

Everything else that today crosses the cpplet/std boundary as an
intrinsic or as a hand-recognised Function name in the interpreter
is a candidate for migration into pure C++ inside
[`std/`](../std/). Below is the audit; sizing is the move
itself, not the originating feature.

### Intrinsics / Function-name hooks to remove

| | ID | Item | Size | Why move |
|--|----|------|------|----------|
| ❌ | A1 | **Coroutine intrinsic cluster** (`__cpplet_set_current_frame`, `__cpplet_current_frame`, `__cpplet_coro_resume`, `__cpplet_coro_done`, `__cpplet_coro_destroy`) | M | Five Function-name-recognised hooks in [`cps_interp.cpp`](../src/backends/cps_interp/cps_interp.cpp). All five are expressible in pure C++ with a single `inline thread_local void* __cpplet_current_frame;` global plus one extra field per frame — a `void (*resume_fn)(void*)` populated at frame-construction time by [`synth_coroutine_frames`](../src/semantics/lower_coroutines.cpp). `coroutine_handle::done()` reads `frame->state == -1`; `resume()` calls `frame->resume_fn(frame)`; `destroy()` sets `state = -1`. Removes the entire `__cpplet_coro_*` dispatch block from the interp + the matching stub Function* synth in lowering. Gated on cpplet supporting `inline thread_local` variables. |
| ❌ | A2 | **`__builtin_addressof`** | S | Already implemented as an AST rewrite to `&x`. Either fold it into the standard library's `std::addressof` (already present) using a `reinterpret_cast` round-trip that side-steps user `operator&`, OR keep the rewrite but stop registering the builtin Declaration — `__builtin_addressof` is a g++/clang spelling that no cpplet-target std header actually needs to invoke. |
| ❌ | A3 | **FP specials** (`__builtin_huge_val{,f,l}`, `__builtin_inf{,f,l}`, `__builtin_nan{,f,l}`, `__builtin_nans{,f,l}`) | S | 13 intrinsic names today, all of which just materialise an FP literal. `std::numeric_limits<T>::infinity()` / `quiet_NaN()` / `signaling_NaN()` can return the value directly from a `constexpr` member without bouncing through the builtin — once cpplet's interpreter understands a bit-cast (`__builtin_bit_cast` ✅ in C++26) or even a hard-coded `static constexpr double infinity_v = 0x1p1023 * 2.0;` style literal. Cosmetic but removes a long allow-list from intrinsics.cpp. |
| ❌ | A4 | **Heap (`IrKind::New` / `IrKind::Delete`)** behind `operator new` / `operator delete` overloads | L | Today the IR has first-class `New` / `Delete` opcodes that the interp implements via its `heap_` pool + element-count side table. The standard model is: the compiler synthesises a call to `::operator new(size_t)` + the ctor sequence (and dtor + `::operator delete(void*)` for delete). With **one** byte-allocation intrinsic (`__cpplet_alloc(size_t, align_t)` returning a Value* into the interp's pool), every other layer collapses into pure C++ inside [`std/new`](../std/new): `void* operator new(size_t s) { return __cpplet_alloc(s, alignof(max_align_t)); }`. cpplet's lowerer rewrites `new T(args)` into `T* p = static_cast<T*>(::operator new(sizeof(T))); new (p) T(args); return p;` and similarly for `delete`. Big refactor — defer until the small wins land. |
| ✅ | A5 | **Hard-coded CPO allow-list in `well_formed`** ([`constraint.cpp`](../src/semantics/constraint.cpp)) | M | Removed. The CPO check now recognises customization-point objects structurally: callee's `resolved_decl` is a namespace-scope `DeclKind::Variable`. See T7 for the full layered fix (resolver + lookup inline-NS transparency + substitute Variable-pin + base-spec parser). |

### IR shapes worth revisiting

These aren't intrinsics; they're IR primitives that today encode
behaviour the std could in principle express. Migration is a bigger
investment but worth flagging.

| | ID | Shape | Size | Note |
|--|----|-------|------|------|
| 🟡 | B1 | **`IrKind::New` / `Delete` + heap side table** → call `operator new` / `delete` | L | See A4. The IR shrinks; std grows. The heap's pool + size table become an implementation detail of `__cpplet_alloc` / `__cpplet_free`. |
| 🟡 | B2 | **`std::endl` / `flush` recognition** when T4 lands | S | If we treat manipulator function pointers as ordinary `basic_ostream& (*)(basic_ostream&)` callbacks (which they are per [ostream.manip]), no IR work is needed — std-side `cout.operator<<(endl)` invokes the manipulator pointer-to-function. Just calling out for completeness. |

### What stays as intrinsic (deliberate)

- All 41 type-shape `__is_*` traits — they need the compiler's
  view of the AST; std-side surface can't replicate it.
- `__builtin_LINE` / `__builtin_FILE` / `__builtin_FUNCTION` —
  call-site compile-time info.
- `__has_unique_object_representations` / `__has_virtual_destructor`
  — class-layout / member-list queries.
- `__make_integer_seq` — TemplateId rewrite at parse-fold time.
- Anything labelled "host syscall escape hatch" as we add them
  (T4's stdout write being the first).

### What stays as IR (deliberate)

- The structural operations: `BinaryOp`, `UnaryOp`, `Assign`,
  `FieldAccess`, `Subscript`, `Materialize`, `Construct`,
  `VirtualCall`, `Try` / `Throw` / `Catch`. These ARE the
  interpreter's instruction set; moving them to std would mean
  having std code interpret std code.

## Open questions / TODO log

(Populated as we go.)
