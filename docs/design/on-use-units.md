# On-use units — one model for "is this instantiated?"

Status: landed (#2241, phases 1–4). This file is the design record; each phase
below carries its commit and its verdict.

## 1. The problem

C++ instantiates a member of a class-template specialisation only when it is
USED ([temp.inst]/3). That covers a member function, a default member
initializer (NSDMI), a default argument, a static data member's initialiser,
and every lambda written inside one of them. A statement that an `if constexpr`
discards is not instantiated at all ([stmt.if]/2). cpplet instead instantiates
everything EAGERLY, so a diagnostic that is valid only for used code has to be
DEFERRED and emitted only once the code is proven used.

Before this work, "used?" was answered by five unrelated mechanisms:

- **One deferral key.** It was a `const Function*` "owner" (`deferred_deleted_diags_`),
  plus a separate GlobalVar queue (`cmp_global_diags_`).
- **The owner by name and scope.** `eager_instance_owner` walks the scope chain.
  It recognises an instance by a `'<'` in the class name or a trailing `'>'` on
  the function name (`is_eagerly_materialised_instance_member`).
- **NSDMIs had no identity.** They are lowered with `current_fn_ == nullptr`, so
  a report was either hard or swallowed by per-site rules (`cmp_nsdmi_class_`
  gates, the L6 r4 "an instance's NSDMI is never diagnosed"). A USED NSDMI with
  an ill-formed call silently zero-filled.
- **Default arguments.** The default argument's IR is lowered at each call site
  that omits it, but its report was owned by the CALLEE (`g<int>`), which every
  call reaches.
- **Lambdas.** A closure reached its owner only through `Scope::lambda_enclosing`.
  That edge exists only for a lambda written inside a Block, so a lambda in an
  NSDMI, a default argument or a static-member initialiser had no owner and its
  report was hard (#2241). A hidden friend was never recognised as instance code.

## 2. The model

**Unit.** A unit is one piece of code that C++ instantiates as a whole, on use.
`UnitKey { kind, entity, index }`:

| kind | entity | index |
|---|---|---|
| `Function` | the IR `Function` (a body) | — |
| `Nsdmi` | the IR `Class` that DECLARES the member (field origin; the class's own slot index) | field slot |
| `DefaultArg` | the IR `Function` whose parameter it is | parameter index |
| `Global` | the `GlobalVar` (a static data member instance initialiser) | — |
| `Closure` | the closure `Class` (its `operator()` body) | — |
| `None` | code lowered in no unit context | — |

A unit is ON-USE when it is instance code: its declaration lies in an
`InstanceRegistry` tree (`Lowerer::from_instance`, stamped as `Function::on_use`
/ `Class::on_use`), or it is a special member that is implicitly declared or
defaulted on its first declaration — defined only when odr-used, in ANY class
([class.copy.ctor]/12, [dcl.fct.def.default]/5; `is_defined_on_use`). Every
other unit is ALWAYS instantiated: its reports are emitted at once.

**Local classes (CWG1484).** The members of a local class — bodies, NSDMIs,
default arguments — are instantiated with the function the class is written
in, so their unit IS that function's (`local_class_unit`, `canonical_unit`).
Implicit / defaulted special members of a local class stay their own on-use
units.

**Current unit.** The Lowerer carries `current_unit_`, set by every lowering
context:
- body jobs → `Function`, or `Closure` for a closure's `operator()`;
- `lower_member_initializers` → `Nsdmi`;
- the sibling and aggregate NSDMI re-lowers → `Nsdmi`;
- default-argument lowering at a call site → `DefaultArg`;
- global initialisers → `Global`.

`report_lowering_error` and the class-comparison writer file the report under
`current_unit_`. Nothing else decides an owner.

**Use edges.** "U uses V" means that V is instantiated because U is. There are
two sources.

- Static edges, recorded while lowering:
  - call site in U omits parameter i of f → `U → DefaultArg(f,i)`;
  - U re-lowers the NSDMI (c,i), sibling or aggregate → `U → Nsdmi(c,i)`;
  - U lowers the lambda-expression of closure K → `U → Closure(K)`.
    This is the lambda's instantiation, not its invocation: a lambda that is
    instantiated but never called is still diagnosed (the 03b6f19 lesson).
- Dynamic edges, from the ReachWalker over the IR:
  - reached function f → `Function(f)`;
  - reached `NsdmiInit(c,i)` → `Nsdmi(c,i)`;
  - a live class whose NSDMIs the storage build evaluates eagerly (not
    `nsdmi_ctor_owned`) → `Nsdmi(c,*)`;
  - reached `GlobalRef g` → `Global(g)`.

**Roots.** The walk starts from `main`, the static-storage initialisers and
static-local destructors, AND every always-instantiated unit: each body that is
not on-use and each NSDMI of a class that is not ([temp.inst]: an odr-use in
any instantiated definition instantiates what it names, called or not — an
instance named only by an uncalled plain function is checked).

**Attached code.** What is instantiated WITH a body is reached whenever that
body is (`ReachWalker::attach` / `attach_nsdmis`): a local class's member
bodies and NSDMIs, and a lambda's bodies — attached to the bodies of the unit
whose lowering instantiated the lambda-expression (a function or an enclosing
closure), invoked or not.

**Used.** A unit V is used when it is not on-use, OR a dynamic edge reaches it,
OR some static edge `U → V` has U used. This is a least fixpoint over the
static edges.

- A closure with NO recorded `U → Closure` edge was never instantiated as an
  expression: it sits in a discarded `if constexpr` arm, or in an unevaluated
  operand. It is used only if it is not on-use. (Known gap: an ill-formed
  lambda inside `decltype` in an instance is not diagnosed.)

**Emission.** `flush` emits the reports of every used unit. The rest stay
PENDING.

**Census.** The `deferred-error` exemption of the untyped census holds for a
site of body f when a pending report sits in f's unit, or in a unit reachable
from it by static edges. The second clause covers a closure written in f, for
example the unused `S<int>::bad()` whose lambda is ill-formed. This is today's
rule, re-keyed (decision recorded 2026-10-21: the ratchet counts must not
move).

**Drop.** `drop_unreferenced_instance_bodies` keeps its own question ("can the
body still be named?"). Its candidates become the on-use `Function` units (the
origin flag), not the name tell.

## 3. Phases

1. **Refactor** (fae2f9e). Add `UnitKey`, `current_unit_` and one per-unit
   report store. Units are still keyed to today's owners. Verdict: unit, std
   and sweep identical.
2. **Edges and reach** (fb4c28a, 2a8c829). Record the static edges, collect the
   dynamic ones in the ReachWalker, compute "used" by fixpoint, and emit by
   unit. Fixes #2241. 2a8c829 roots every always-instantiated unit; implicit /
   defaulted special members stay on-use (a local class's implicit
   `operator=` had rooted `vector<unique_ptr>`'s copy and rejected
   specialize.cpp / overload.cpp). Verdict: unit 3120/0 plain and strict,
   std 995/0 strict, sweep 199/199.
3. **Explicit origin.** `Function::on_use` / `Class::on_use` stamped
   unconditionally in `lower()` from ONE predicate (`function_on_use`). Deleted:
   the name tell `is_eagerly_materialised_instance_member`,
   `eager_instance_owner(_of_scope)`, `class_definition_on_use`, the
   `cmp_nsdmi_class_` gates (lower_call ×2, lower_byval), the L6 r4 "an
   instance's NSDMI is never diagnosed" rule and the writer's `force_on_use`.
   `drop` reads `Function::on_use` (keeping the synthesised members of a class
   that is not instance code, as it always has). Hidden friends of instances
   are instance code. Also: local-class units (CWG1484) and attached code (the
   review of phase 2 found the local-class NSDMI regression; a never-invoked
   lambda's callees were never reached, an older gap). A USED NSDMI with an
   ill-formed call is now diagnosed instead of zero-filled. `std/algorithm`
   swaps by move (the CB-59 copy workaround, #61 closed, rejected any
   uncalled function sorting `unique_ptr`s once 2a8c829 rooted it).
4. **Census.** `has_pending_deferred_diag` is keyed by unit and static edges
   (landed with phase 2). The census still walks function bodies only — NSDMI
   and global-initialiser IR are not census sites — so the ratchet counts do
   not move (the rule recorded above).

## 3a. Known gaps (filed separately)

- A default argument is lowered only at a call site that OMITS it, so an
  always-instantiated function's default argument that no call omits is never
  checked (`int g(int a = h<int>())` with only `g(42)`), nor is one of a
  local-class member / lambda parameter.
- No Global → Closure edge for a variable template's initialiser lambda.
- An explicit instantiation definition (`template struct S<int>;`) does not
  make its members always instantiated.
- An aggregate initialisation that supplies every member still evaluates (and
  diagnoses) an on-use NSDMI.
- Emission order is unit order, not source order.

## 4. Invariants (carried over; each has broken before)

- **The ReachWalker over-approximates what runs.** An under-reach lets an
  ill-formed running body escape both the report and the census (c8 r4).
- **A class is live only where an object is created** (c8 r6, r7).
- **No by-name virtual fan-out** (c8 r5).
- **A non-template class's NSDMI is always instantiated**, whatever its ctors do
  (the 03b6f19 review).
- **Lambdas.** A lambda is instantiated with its lambda-expression, never "when
  invoked" (the 03b6f19 review; type erasure hides invocations).
- **Deferral never changes IR shape.** A deferred report keeps today's lowering
  and adds no Placeholder (#1337).
- **`drop` must root everything the interpreter enters without a `callee`
  edge**: `field_init_ir`, vtables, destructors, by-name helpers.
