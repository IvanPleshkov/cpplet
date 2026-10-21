# On-use units — one model for "is this instantiated?"

Status: in progress (#2241). This file is the design record. Each phase below
gets its commit and its verdict here.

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
| `Nsdmi` | the IR `Class` that DECLARES the member (field origin) | field slot |
| `DefaultArg` | the IR `Function` whose parameter it is | parameter index |
| `Global` | the `GlobalVar` (a static data member instance initialiser) | — |
| `Closure` | the closure `Class` (its `operator()` body) | — |
| `None` | code lowered in no unit context | — |

A unit is ON-USE when it belongs to an instance, i.e. it was collected from an
`InstanceRegistry` tree. Phase 3 replaces the name tells with that origin flag.
Every other unit is ALWAYS instantiated: its deferred reports are emitted
unconditionally, which is today's "hard error".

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

1. **Refactor.** Add `UnitKey`, `current_unit_` and one per-unit report store.
   Units are still keyed to today's owners. Gate: unit, std and sweep identical.
2. **Edges and reach.** Record the static edges, collect the dynamic ones in the
   ReachWalker, compute "used" by fixpoint, and emit by unit. Fixes #2241 and
   the silently zero-filled used NSDMI.
3. **Explicit origin.** Add `Function::on_use` / `Class::on_use`, stamped by the
   registry walk in `lower()`. Delete the name tells,
   `eager_instance_owner(_of_scope)`, `class_definition_on_use`, the
   `cmp_nsdmi_class_` gates and the L6 r4 rule. Move `drop` to the origin flag.
   Hidden friends become instance code.
4. **Census.** Key `has_pending_deferred_diag` by unit and static edges.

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
