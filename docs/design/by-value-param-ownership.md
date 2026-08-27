# By-value class parameters: who constructs, who destroys

Status: **implementation in progress (2026-08-27) — D2' (by address), D3
funnel `pass_arg` (lower_byval.cpp), D4 frames, D6 grep done; sites
being migrated; see §8 for what landed and what the measurements said.**
Owner: the expensive model (three subsystems, one invariant — not an
agent task). Blocks: #964 (parser rung) via #977 → #983; parks #965.

## 1. The defect this settles

cpplet has never had a convention for the lifetime of a by-value class
parameter. The interpreter binds one by copying the argument's `Value`
(`cps_interp.cpp` `e.vars[p] = std::move(val)`, ~:1957). A struct `Value`
is a `ValueList` of fields with `Value*` payloads pointing into the backend
pool (ir.h:151) — so that copy is `memcpy` semantics: correct for a trivial
copy, and exactly "two objects over one heap block" for anything owning.
The lowerer sometimes builds a caller temp and registers it in
`block_locals_` (35 registration sites across src/ir/*.cpp), sometimes
passes the live object; nobody destroys the parameter in the callee. As
long as no callee MOVES OUT of its parameter the local decisions agree.
The standard sink idiom `X(V v) : m_(std::move(v))` breaks it: the callee
empties its copy, the buffer moves into `m_`, the caller's block cleanup
frees the temp — which still points at the buffer `m_` now owns.
That is #977's `reverse_view` regression, #964's `~Rule` storm, and the
whole #965 family.

The night run of 2026-08-27 proved a model (callee owns and destroys its
parameters) through four fix rounds and four independent reviews — full
std green every round — and rejected it every round because one more
argument path (ternary, comma, `operator[]`, `new`-expression ctor args,
`convert_arg_via_ctor`) reached a by-value parameter without the matching
construct/release. The lesson is not "audit harder": with ~51
`make_node(IrKind::Call)` sites, a convention enforced per site is a
convention enforced by luck. Trail: `run/local/965-trail/`, comment on #965.

## 2. Principle (decided)

**D1 — the IR is explicit and the interpreter knows no C++.** Every
construction and destruction is an IR node the lowerer emitted per the
standard's rules ([expr.call], [class.temporary], [class.copy.elision]).
The interpreter executes `Construct` / `Call` / `cleanup`; it never decides
who owns what. (The rejected alternative — the activation constructs and
destroys parameters from a descriptor on `Call` — puts a language rule into
the interpreter; see §6.)

## 3. Model (decided)

**D2 — Itanium convention: the caller constructs the parameter object as a
temporary of the full-expression and destroys it at the end of that
full-expression** ([expr.call]/7 makes either side legal). Per argument
whose parameter type is a class needing a non-trivial copy/move/dtor:

| argument value category | lowering |
|---|---|
| prvalue (`f(make())`, `f(T(1))`, `f(T{…})`, a prvalue conditional) | elision: the result IS the parameter object; no ctor, temp registered as-is |
| lvalue (`f(a)`, `f(x.m)`, `f(*p)`, `f(v[i])`, `f(c ? a : b)`, `f(r1())` with `C&`) | `Construct` copy ctor into a fresh temp |
| xvalue (`f(std::move(a))`, `f(static_cast<C&&>(a))`, `f(c ? std::move(a) : std::move(b))`) | `Construct` move ctor into a fresh temp |
| mixed conditional `c ? a : T(9)` | [expr.cond]/4: prvalue; the lvalue arm is copy-initialised — copy from the chosen arm, never move (#1000 is the return-site twin) |
| no callable copy/move ctor | `Placeholder "by-value parameter of <class>: no callable copy/move constructor"` — loud, never a raw copy |

**D2' (implementation, 2026-08-27) — the parameter object is passed BY
ADDRESS.** The design text above assumed the callee's slot could be a
`memcpy` image of the temp and still "move from the same object"; it
cannot — `enter_function` COPIES the argument `Value` into the callee's
env (`e.vars[p] = std::move(val)`), so an image moved from in the callee
leaves the caller's temp still owning the buffer: exactly the double
free D2 exists to remove. The faithful Itanium convention is the one for
a class "non-trivial for the purposes of calls": the caller builds the
temp and passes `&temp`; the callee uses the object in place. So:
  - `Class::passed_by_address` (ir.h) is stamped once per class by
    `Lowerer::class_passed_by_address` — true iff destroying it runs
    anything (`class_needs_destruction`) or a copy/move constructor is
    user-provided anywhere in its subobject graph, or all its copy/move
    ctors are spelled `= delete` (`class_has_nontrivial_copy_or_move`).
    Virtual functions do NOT count (no vptr in this IR; the lowerer
    synthesizes no copy ctor for an otherwise-trivial polymorphic class).
  - the argument child is the temp's ADDRESS (`bind_ref` shape, typed
    Reference); the callee's parameter `Variable` keeps its Struct type;
    the interpreter's two `VarRef` arms dereference a Struct-typed slot
    whose payload is a `Value*` when its class is stamped — the same
    code path a reference cell takes, nothing about C++ in it. A slot
    that holds a `ValueList` anyway (a local of that class; an argument
    an unmigrated site still passed as a value) keeps value semantics —
    i.e. TODAY's aliasing, which is a double free whenever the callee
    moves from its parameter (#977) and is now observable sooner because
    full-expression temps die on time (review 1, probe u03: the
    converting-ctor route). So D3 completeness is not optional, and
    `verify_by_value_args` asks the predicate, not the memo, so a class
    reached only by an unmigrated site is still checked.
  - `return p;` (#621 implicit move) moves from the caller's temp, which
    the caller then destroys — right. NRVO stamps and the #764 ladder
    are untouched; nothing in the callee destroys a parameter.

Trivially copyable classes and classes with a trivial dtor and trivial
copy/move keep the plain `memcpy` copy — that IS their semantics. A
class passed by address ONLY for its destructor (`struct D { int v;
~D(); }`, no synthesized copy ctor to call) gets its bitwise copy parked
in a fresh registered slot — a distinct object with its own destructor.

**D3 — one constructor for `Call` nodes.** `Lowerer::make_call(callee, args,
src)` is the only way a `Call` gets its argument children; it runs every
argument whose parameter is a by-value class through the single
`init_by_value_param(arg, param_t, src)` (the table above) and registers
the temp with the current full-expression. A site that appends children to
a `Call` directly is a build-time error (assert in the `Call` child path /
`make_node(IrKind::Call)` takes no children). Completeness is structural,
not audited. The same applies to `Construct` (ctor-call argument lists)
and the `new`-expression ctor legs — they are calls.

As implemented (2026-08-27): the funnel is `Lowerer::pass_arg(arg,
param_t, arg_ast)` — reference parameter → `bind_ref`, by-value class →
`init_by_value_param`, else decay — called at every one of the 79
producer sites (run/local/977-call-sites.md) instead of a `make_call`
wrapper; the sites' own `bind_ref`/`to_rvalue`/`slice`/`copy_construct`
tails are gone and `copy_construct_by_value_arg` is deleted. The
structural guarantee is measured, not asserted: `verify_by_value_args`
(`CPPLET_DBG_OWNERSHIP=1`) walks every lowered body and reports any
by-address class argument that is not an address. A site that bypasses
the funnel does NOT merely leak — see D2': it is today's aliasing, a
double free when the callee moves — so that census being 0 over the
unit corpus is part of the gate.

## 4. Open decisions (in order; each is one session item)

**D4 — the IR form of "temporaries of a full-expression" — DECIDED (a).**
A `cleanup` vector on the statement-level nodes that own a
full-expression, executed by the interpreter on every exit from that
statement through the same path `Block::cleanup` (ir.h:662) uses (normal
exit + unwind). Kinds, per [intro.execution]/5 "full-expression": an
expression statement; a `VarDecl` initialiser (each declarator's own);
`Return`'s operand; each of a `for`'s init / condition / increment; the
conditions of `if` / `while` / `do` / `switch`; each mem-initialiser of a
constructor; a default member initialiser when it is evaluated; a
default argument when it is evaluated. Not chosen: a wrapper node
`FullExpr { expr; cleanup }` — one more kind that shifts every
`--dump-tree-ir` golden and every statement-shape match. Today
temporaries are registered in `block_locals_` and live to the end of
the block — that deviation is what made the night's "release" step
necessary, and (a) removes its cause.

**D5 — migrating the `block_locals_` temp registrations.** The table is
done (appendix `by-value-param-ownership-d5-table.md`, 2026-08-27) and it
shrinks the question:
  - full-expression frames ALREADY exist — `VarDecl` / `ExprStmt`
    (#460/#630, lower_stmt.cpp:122-139, :2620-2637) and `lower_condition`
    (#652, :570-589). D4 generalises them to the remaining kinds
    (`Return`, `for` parts, `do`/`switch` conditions, mem-initialisers,
    default arguments); it does not invent the mechanism.
  - of the 35 sites, 23 register DECLARED objects (block by
    [basic.stc.auto] — not candidates), 12 are frames/consultations, and
    **10 create real temporaries; all 10 are full-expression by rule**;
    the D2 rows are 3 of them (lower_call.cpp:3761, :3976 by-value leg,
    :4182), all safe as written.
  - the two real risks are not sites but predicates the new frame must
    carry: (1) **reference extension** ([class.temporary]/6) is a property
    of the CONSUMER, and today's detector is `ref_decl` at
    lower_stmt.cpp:133 — the funnel `make_materialize`
    (lower_internal.h:2609) and `bind_ref` (:2286) cannot tell
    `f(T())` from `const T& r = f(T())`; (2) **alias safety** — #652's
    `give_back()` (lower_stmt.cpp:585-589) refuses to shorten a
    non-`Construct` temp because its payload may alias what it was
    copied from (:480-486); shortening those turns leaks into
    use-after-frees. Both predicates move into the one full-expression
    frame implementation, not into sites.
  - two leaks found on the way, filed: mem-initialiser prologue temps
    are never destroyed (`build_ctor_mem_init_prologue` runs after
    `block_locals_` is cleared — lower_bodies.cpp:183/232/250), and the
    `__il_arr` backing array of a braced `initializer_list` never
    destroys its elements (lower_class_init.cpp:1086). Namespace-scope
    `__ginit_` temps (lower_class_init.cpp:380) are never destroyed —
    unclear whether any rule makes that right.
  DECIDED (c): two commits — first the generalised full-expression frame
  carrying both predicates + the 3 D2 rows + `make_call`/
  `init_by_value_param` (lands with #977); second the other 7 rows plus
  #1001 (mem-initialiser temps) and #1002 (`__il_arr` elements), each
  with its own gate.

**D6 — body-less callees.** Intrinsics (`try_intrinsic`) and
`try_dispatch_meta` callees create no activation. Under D2 nothing
changes for them: the caller builds and destroys the temp; the only
requirement is that no intrinsic keeps a received `Value` beyond the
full-expression. DECIDED: no exemption by default — the caller builds and destroys the
temp for a body-less callee exactly as for any other. Step 0 of the
implementation is the grep (intrinsics / `RuntimeHost` handles / thread
payloads that retain a struct `Value` past the call); any hit becomes
an explicit, commented exemption in `init_by_value_param`, never an
implicit one.

## 5. Acceptance set (exists)

`run/local/965-trail/`: 83 three-way probes (cpplet.prefix / fixed /
clang++ -std=c++23, hand-computed ctor/copy/move/dtor counts, each also
under `CPPLET_HEAP_POISON=1`) plus seven tests from the night
(`byval_param_*.in`) and the four reviewer probe families (ternary/comma;
prvalue & mixed conditionals; `operator[]` and `new` arguments;
`convert_arg_via_ctor`). Gate: `tests/std/ranges/reverse_view` (the #977
regression), `tests/std/memory`, `vector`, `string`, `utility`,
`functional`, `optional`, `map`, `chrono`; then the full std on the
Linux gate; then `tools/self-interp-rung.sh parser` (expected to move
from the #964 trap to #983's).

Reusable from the night's patch (`run/local/965-full.patch`): the
`arm_is_glvalue` / reference-typed `Ternary` fix, `value_category::
is_lvalue_expr_shape` for `TernaryExpr`/`CommaExpr`, `bind_ref` on a
block's glvalue tail, `class_has_user_dtor` ignoring `= default`,
`peel_forwarded_addrof`. NOT reusable: `append_by_value_param_destruction`,
`release_by_value_param_object`, `collect_object_temps`,
`finish_by_value_class_arg` — all callee-ownership machinery.

## 6. Rejected: parameters constructed by the activation

A per-parameter init descriptor on `Call` (`init_ctor`, `init_from_place`),
the interpreter running the ctor into `e.vars[p]` at binding and the
destructors on `FActivation` pop. It centralises ownership in one place
and makes a missing descriptor a trap instead of corruption — but it
teaches the interpreter a C++ rule, moves the parameter's lifetime to the
callee (changing `return p;`, NRVO, unwind ordering), and still needs the
lowerer to pick the ctor. D1 rules it out; recorded so it is not
re-proposed.

## 7. Order of work

Step 0: D6 grep → prototype `make_call` + `init_by_value_param` +
full-expression cleanup WITHOUT removing old registrations → acceptance
set under POISON → migrate the by-value rows of D5 → land with #977 →
#983 (forwarding pack) → parser rung → #1000 (return-site twin).

## 8. What landed (2026-08-27) and what the instruments said

Commit 1 of D5 (§4) — `src/ir/lower_byval.cpp` plus the migration of every
argument producer (79 sites: `lower_call_args`, the ctor/`new`/mem-init/
operator/subscript legs, `append_ctor_default_args`, `convert_arg_via_ctor`):
  - D2' by-address passing; `pass_arg` / `init_by_value_param`;
    `class_passed_by_address` stamped on `Class`;
  - D4 frames: `lower_condition` shortens every registered temp (the
    #652 alias filter moved into `make_materialize`); the `for`
    iteration-expression and the `switch` subject got per-evaluation
    frames; `Return` needs none (its temps register after the block's
    locals and so die first);
  - reused from the night patch: reference-typed `Ternary` arms, the comma
    tail in `bind_ref`, `is_lvalue_expr_shape` for `TernaryExpr`/`CommaExpr`,
    `class_has_user_dtor` ignoring `= default`, the AddrOf peel;
  - D6: no exemption needed (run/local/977-d6-grep.md); two adjacent
    hazards filed as #1004 (aggregate element alias) and #1005 (coroutine
    ramp copies the parameter by assignment);
  - `CPPLET_DBG_OWNERSHIP=1` census over the 1794 unit inputs: 14 by-address
    arguments passed as values before the site migration, **0 after**;
    review 2 (70 probes + 493 std/tree_interp files): 0 bypasses. The
    verifier audits CALL-shaped nodes only — an aggregate `Construct`
    carries no parameter list, so non-call initialisation routes (#1004)
    are outside D3's completeness claim by construction, not by accident;
  - **#1004 landed the same evening** as the element half of D2:
    `own_aggregate_element` (lower_byval.cpp) shares the copy/move core
    with `init_by_value_param` (`copy_or_move_into_slot`), but builds the
    object in an UNREGISTERED slot and hands the aggregate its VALUE — the
    field is the one owner, nothing destroys the slot behind it. Applied
    at the three element sites in lower_class_init.cpp (prvalue route,
    block route, array-field loop). It was the last of the three stacked
    #964 mechanisms: every parser rule's `return {consumed,
    std::move(rep)}` had left `rep` owning the node the result held.
    Its own D6-style residue is filed: #1011 (`return T{…}` block-route
    temp destroyed), #1012 (probe-lowering temps / array-member dtors);
  - `convert_arg_via_ctor` now accepts a Reference-typed (glvalue)
    argument — `set.add(std::move(up_derived))` at a `unique_ptr<Base>`
    parameter used to bypass the conversion entirely (type confusion at a
    reference parameter, a bitwise image at a by-value one — the parser
    rung's `~Rule` storm, found in the traced run).

Acceptance: the eight night tests + four new probes are now
`tests/unit/tree_interp/byval_param_*` (one `.skip` on #1003 — a temporary
whose constructor throws is still destroyed, pre-existing) and
`tests/std/memory/byval_param_sink_moves`; two adversarial review rounds
(56 + probes, host-verified, `CPPLET_HEAP_POISON=1`), round 1 rejected on
the converting-ctor route (fixed) and on the verifier reading the memo
(fixed). Server gate: unit 1818/0/1, full std 859/0/1 (before the tests
were added).

Instruments: execution rungs p1–p7 = 42; the parser rung still traps at
#964's `skeleton.cpp:114:34` — the remaining mechanism is #983 (the
`make_unique` forwarding pack), see the traced run. Sweep / whole-program
ladder numbers: appended below when measured.

Measured on the landed tree (server, 2026-08-27 17:30): per-TU sweep
**195/195 clean**; whole-program ladder **rc=0, 976 Placeholders**
(65 753 functions, 614 with a Placeholder) against 962 at 435ad552 —
+10 are the new loud row of the D2 table, all one site:
`std/unordered_map`'s copy constructor calls `insert_or_assign(Key, T)`
with an lvalue `T` = `unique_ptr<Value>`, which is ill-formed C++ that a
real compiler never instantiates (lazy member instantiation) and cpplet
instantiates eagerly — a Placeholder in code that is never called,
where a silent bitwise copy used to be; the remaining +4 are corpus
drift (§3.3 of docs/self-interp-recon.md). Execution rungs p1–p7 = 42;
the parser rung still traps at #964's site after every argument site
is migrated and the converting-ctor xvalue path is fixed — the traced
run shows `RuleFixpointPhase` / `TreeRewriter` constructors now RUN
(the night saw none), so the remaining mechanism is past the by-value
parameter question: #983.
