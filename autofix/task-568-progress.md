# Task #568 — EH gap cluster (stages A–F): progress log

Branch `refactor/568-eh`. Hand-off log for the multi-session container run.
Read this first, then re-run the stage repros.

## Status

| Stage | What | State |
|---|---|---|
| A | std-hierarchy handler matching (+A2 catch-param registration) | **DONE** 7318a8e |
| B | stdexcept string ctors + owned what() | **DONE** a01667f |
| C | throw as sub-expression | **DONE** 4852815 |
| D | ctor function-try-block | **DONE** c710c25 |
| E | std tail (uncaught_exceptions, exception_ptr, terminate) | **DONE** a6568ae |
| F | conformance + docs + IR contract | **DONE** (this commit) |

All six stages landed. Gates at close: unit 1317 pass / 0 fail,
std 824 pass / 0 fail.

## Session 2 (2026-08-12) — verification + close-out

No code changes. Session 1 landed all six stages; this session
independently re-verified them and closed the loop on the issue.

- Rebuilt from a clean tree; issue repro (`throw std::runtime_error` /
  `catch (const std::exception&)`, `-I std`) exits 7 as designed.
- Re-ran both gates from scratch: **unit 1317 / 0**, **std 824 / 0**.
- Confirmed every stage has the tests the plan asked for, and that the
  `.exit` goldens encode real success signals (`try_catch_namespaced_base`
  expecting 7 is the handler's `return b.tag`, not a broken state).
- **Ablation check of the stage-A fix**: stubbed out the `current_scope_`
  anchor in `resolve_class_bases`, rebuilt, and both stage-A tests went
  red with the issue's exact headline output — `terminate called after
  throwing an instance of 'runtime_error'` — plus a Placeholder lvalue
  trap on the no-std repro. The one-line anchor is genuinely
  load-bearing and the tests pin it. Fix restored, tree clean, both
  green again.
- Posted the per-stage close-out on #568 (comment 5272510794): stage
  table with commits, the stage-A root cause, why stage F item 1 was
  fixed rather than BLOCKED, how the IR-structural veto was respected,
  and the residual/adjacent gaps below. Issue left OPEN and untitled-
  changed, per the run rules.

Nothing is BLOCKED. Residual work, none of it in #568's scope:
`nested_exception`/`throw_with_nested`/`rethrow_if_nested` are still
`throw 0;` stubs, and the three adjacent pre-existing gaps recorded in
the stage C/E sections above (parenthesised comma expr in a var-decl
initialiser; `= default` copy-assignment has no synthesized body;
calling a function pointer straight out of a call expression) remain
open and un-filed.

## Stage A — diagnosis (the gold; do not rediscover)

The matcher, the unwinder, slicing and rethrow were all FINE. The bug was
one line earlier in the pipeline: **`Lowerer::resolve_class_bases`
(src/ir/lower_collect.cpp) ran with a stale `current_scope_`.**

`resolve_one_base` → `resolve_class_decl(name)` walks the scope CHAIN
starting at `current_scope_`. Nothing anchored it per class, so it held
whatever the previous phase left behind — usually the ROOT scope. An
unqualified base name declared in an enclosing NAMESPACE (`namespace n {
class E{}; class R : public E {}; }`) is not reachable from root, so
`resolve_one_base` recorded a **null base** silently. Consequences:

- `flatten_class_fields` skips null bases → the derived class gets **no
  base subobject slot**, so it loses every inherited field and method;
- `Class::bases` has a null entry → `is_base_of` (cps_interp.cpp) sees no
  edge → `catch (const Base&)` never matches a thrown `Derived`.

The **entire std exception hierarchy was flat** for this reason — that is
the issue's headline symptom (`terminate called after throwing an
instance of 'runtime_error'`). Not a matcher bug, not a canonical-name
bug, not an alias-spelling bug.

Minimal trigger (verified): namespace + base class with BOTH a
user-declared constructor AND a virtual destructor — i.e. the shape of
`std::exception`. Other shapes happened to leave `current_scope_` inside
the namespace by accident and worked. `--dump-tree-ir | grep "Field Base"`
is the cheap oracle: a derived class with a resolved base has a
`(Field <BaseName> (Struct <BaseName>))` slot as its FIRST field.

Fix: save/anchor/restore `current_scope_` at `st_.scope_for(&class_ast)`
around each class's base resolution.

### A2 — "use of undeclared identifier 'ex'"

Not a scope_builder gate after all. `catch (E* ex)` lost the classic
`Name * Name` ambiguity: the expression rules folded the paren contents
into `ParenExpr(BinaryOp * (NameRef E)(NameRef ex))`, so the catch-clause
rule's shape check failed, the **whole try-stmt never folded**, and the
handler param never reached the scope builder. The catch-clause rule
already had a rescue for `&`/`&&`; generalised it to `*` (→ PointerType).
scope_builder.cpp:~2306's `children.size() >= 2` gate is fine as-is: a
1-child ParamDecl is a genuinely anonymous handler.

### A3 — pointer handler matched a thrown value

Found while testing A2. `catch_matches` (cps_interp.cpp) tested
`handler.class_ref` against a Struct thrown type without checking the
handler's OWN kind, and `class_of_catch_type` peels the pointer — so
`catch (const B*)` caught a thrown `B` object. Added the Struct gate.

Commits: see `git log`. Tests:
`tests/unit/tree_interp/try_catch_namespaced_base.in` (A),
`tests/unit/tree_interp/try_catch_pointer_param.in` (A2+A3),
`tests/std/stdexcept/catch_hierarchy.in` (the issue repro + ancestor
levels + by-value + exact-beats-base). All red-before / green-after.

Gates at stage A close: unit 1313 pass / 0 fail, std 821 pass / 0 fail.

## Stage B — diagnosis

`<stdexcept>` now stores the message in an owned `string` member (both
ctor spellings feed it; `what()` returns `msg.c_str()`). Reusing
`std::string` rather than hand-rolling a buffer keeps ownership,
copying and the throw/catch round trip on already-tested machinery.
`std/string` includes `stdexcept` and vice versa, but `#pragma once`
plus the include order means `string` is fully parsed before the
stdexcept class bodies, so a `string` member is legal there.

**That needed a compiler fix first**, and it is the reusable gold:
`build_ctor_mem_init_prologue` (lower_bodies.cpp) hand-builds its ctor
Call and was the ONLY ctor-call site that never called
`append_ctor_default_args`, so a member mem-init dropped every trailing
DEFAULT argument. `: msg(w)` for a `std::string` member left
`basic_string(const CharT*, const Allocator& = Allocator())`'s
allocator slot empty → "use of uninitialised reference"; a plain
`int n = 5` default bound 0. 12-line no-std repro is in the test.

## Stage C — diagnosis

`lower_expr` had no `ThrowExpr` case. Added one producing the same
structural `IrKind::Throw`, typed void ([expr.throw]/1), plus the
[expr.cond]/2 rule (a throw arm contributes no type and is never a
glvalue). Interpreter: `exec_stmt` and `eval_rv` now share one
`begin_throw`.

Two PARSER legs were needed for `throw T{...}` — both pre-existing and
independent of expression position:
1. throw-expr took the bare type name and orphaned the brace group, so
   even `throw E{7};` as a statement was a Placeholder. The rule now
   defers when the operand is a name followed by a Block/InitList.
2. brace-construct-expr did not list `throw` as an expression
   introducer (it lists `return`, `case`, `=`, …).

Golden `tests/unit/parser/stmt_try_catch.expected` encoded the OLD
broken shape (`ThrowExpr(NameRef Worse)` + orphaned `(Block)` +
`(TokenPunct ;)`); updated BY HAND to the correct
`ExprStmt(ThrowExpr(CallExpr(Worse, InitList)))`.

Adjacent pre-existing gap, NOT caused by this work and left alone:
`int y = (c ? 0 : (0, 1));` — a parenthesised comma expression inside a
var-decl initialiser fails to parse ("use of undeclared identifier
'y'"). Reproduces without any throw.

## Stage D — diagnosis

Two sites, both keyed on "the ctor body slot can hold a TryStmt":
- `lower_bodies.cpp` body-job loop only looked for a `Block` child of
  CtorDef → no body found → "function 'W' has no body".
- `register_ctor_or_dtor` (scope_builder.cpp) only recursed into a
  `Block` body → the handler's param was never declared → "ambiguous or
  unresolved name" in the handler. The FuncDef path (line ~197) already
  had the TryStmt leg; the ctor path was copied from it.

Semantics: the mem-init prologue is spliced into the TRY BODY (child 0
of the Try node), not ahead of the try ([except.ctor]/1), and each
handler block gets an appended operand-less `IrKind::Throw` for the
implicit rethrow ([except.handle]/15). Both are structural IR, per the
architectural veto — no interpreter-side special case.

## Stage E — diagnosis

`uncaught_exceptions()` is NOT the depth of `active_exceptions_`. That
vector holds the exceptions currently BEING HANDLED (it backs `throw;`);
[except.uncaught]/1 counts the opposite population — thrown but not yet
handled. Added a dedicated `uncaught_count_`: ++ where an
`Unwind::Throw` is raised (KThrow, bare-rethrow, rethrow_exception),
-- where a handler is activated (FTry match) or the contract guard
swallows a throw.

`exception_ptr` is a 1-based handle into `captured_exceptions_`
(copies of {Value, dynamic TypePtr}); `current_exception` captures
`active_exceptions_.back()`, `rethrow_exception` re-raises from the
table. `make_exception_ptr` needed NO new primitive — the standard's
own throw-and-capture formulation works. `set_terminate`/`get_terminate`
needed no interpreter support at all (a handler slot plus a call).
All primitives are `extern "C" __cpplet_*` calls, i.e. ordinary IR
Call nodes.

**Pre-existing bug found on the way:** `unwind_one` had no
`KPopException` case, so returning or throwing OUT of a catch block
discarded the pop and left the exception on `active_exceptions_`
forever — a later bare `throw;` would re-raise a stale exception.

Not done (never in scope, still `throw 0;` stubs): `nested_exception`,
`throw_with_nested`, `rethrow_if_nested`.

Adjacent pre-existing gaps observed, NOT caused by this work:
- `= default` copy-assignment gets no synthesized body ("function
  'operator=' has no body"); spell the operator out in std/ headers.
- Calling a function pointer straight out of a call expression
  (`std::get_terminate()()`) lowers to a Placeholder; bind it to a
  named variable first.

## Stage F — what landed

1. **Private/protected-base catch** was NOT invasive after all, so it
   is fixed rather than BLOCKED-noted. The parser already parks the
   access keyword on `BaseSpec::keyword_id` (Invalid = unspecified).
   Added `Class::base_is_public` parallel to `bases`
   (unspecified ⇒ public for `struct`, private for `class`,
   [class.access.base]/2) and a separate `is_public_base_of` walk used
   ONLY by `catch_matches` — every other consumer of `bases` (lookup,
   layout, vtables) still walks all edges. Accessibility is gated per
   edge, so a public base of a private base is unreachable too.
2. **roadmap.md**: the B5 row's runtime half described the removed
   tree-interp backend (host-side `PendingException` C++ throw,
   `tree_interp.cpp` anchors, `find_subobject_path_in`) and claimed
   ctor function-try-blocks were deferred. Corrected to cps_interp
   reality; all 7 dead `src/backends/tree_interp/` links repointed.
3. **IR EH contract** documented in the ir.h Try/Catch/Throw comment
   block and mirrored in roadmap: structural Try/Catch/Throw +
   `IrNode::cleanup` is what a backend implements unwinding from; the
   CPS `Unwind` register and `FTry` frames are backend-private,
   because the planned IR→C99 transpiler must emit setjmp/longjmp
   from exactly this tree.
