# By-value class parameters: who constructs, who destroys

Status: **design, decisions D1–D3 taken 2026-08-27; D4–D6 open.**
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

The callee's parameter slot is then the `memcpy` image of that temp: it
may be read and MOVED FROM (moving empties the temp — same object), and
the caller destroys the temp — already moved-from — at the end of the
full-expression. Exactly one object, exactly one destruction, and the
interpreter's binding stays what it is. `return p;` (#621 implicit move),
NRVO stamps, the #764 member-unwind ladder are untouched.

Trivially copyable classes and classes with a trivial dtor and trivial
copy/move keep the plain `memcpy` copy — that IS their semantics.

**D3 — one constructor for `Call` nodes.** `Lowerer::make_call(callee, args,
src)` is the only way a `Call` gets its argument children; it runs every
argument whose parameter is a by-value class through the single
`init_by_value_param(arg, param_t, src)` (the table above) and registers
the temp with the current full-expression. A site that appends children to
a `Call` directly is a build-time error (assert in the `Call` child path /
`make_node(IrKind::Call)` takes no children). Completeness is structural,
not audited. The same applies to `Construct` (ctor-call argument lists)
and the `new`-expression ctor legs — they are calls.

A site that lowers an argument WITHOUT the helper cannot corrupt memory
under D2: it degrades to today's behaviour (the callee moves out of an
alias of the caller's object — a semantic leak, not a use-after-free),
because only the creator of a temp ever destroys it.

## 4. Open decisions (in order; each is one session item)

**D4 — the IR form of "temporaries of a full-expression".** Today the
only cleanup scope is `Block::cleanup` (ir.h:662), and temporaries are
registered in `block_locals_`, so `f(T())` keeps `T` alive to the end of
the enclosing block — already a deviation, and the reason the night's
"release" step existed. Options:
  (a) a `cleanup` vector on the statement-level nodes that own a
      full-expression — `ExprStmt`, `VarDecl`'s initialiser, `Return`,
      the conditions of `if`/`while`/`for`/`switch`, mem-initialisers —
      executed by the interpreter on every exit from that statement,
      the same code path `Block::cleanup` uses (normal + unwind);
  (b) a wrapper node `FullExpr { expr; cleanup }` inserted around every
      full-expression that created a temp.
  Recommendation: (a). It reuses the one cleanup mechanism, adds no
  wrapper that shifts every `--dump-tree-ir` golden, and matches the
  standard's own vocabulary (the statement owns the full-expression).
  Cost of (a): the interpreter's `ExecStmt` for those kinds must scope
  a cleanup frame (`FScope`-like) — one case per kind, ~6 kinds.
  Decision needed: (a) vs (b), and the exact kind list.

**D5 — migrating the 35 `block_locals_` temp registrations.** Which of
them are genuinely block-scoped (the `__tmp_` a by-value parameter used
to get — now full-expression; operator operand temps — full-expression;
`const T& r = f(T())` — [class.temporary]/6 extends the temporary to the
REFERENCE's scope, so those stay block-scoped BY RULE, not by accident;
range-for's range temp — the loop's scope). The migration is a table,
one row per site, with the standard's clause; sites that relied on
"lives to the end of the block" without a rule are bugs this fixes.
Decision needed: do the table first (recon, agent-able) or migrate
the by-value-parameter rows only and leave the rest for a follow-up.
Recommendation: table first, migrate only rows the table justifies.

**D6 — body-less callees.** Intrinsics (`try_intrinsic`) and
`try_dispatch_meta` callees create no activation. Under D2 nothing
changes for them: the caller builds and destroys the temp; the only
requirement is that no intrinsic keeps a received `Value` beyond the
full-expression. Decision needed: confirm (one grep of intrinsics that
store a struct `Value` across calls — `RuntimeHost` handles, thread
payloads) or exempt them from `init_by_value_param` explicitly.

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

D4 → D5 table → prototype `make_call` + `init_by_value_param` +
full-expression cleanup WITHOUT removing old registrations → acceptance
set under POISON → migrate the by-value rows of D5 → land with #977 →
#983 (forwarding pack) → parser rung → #1000 (return-site twin).
