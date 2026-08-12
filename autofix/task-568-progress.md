# Task #568 — EH gap cluster (stages A–F): progress log

Branch `refactor/568-eh`. Hand-off log for the multi-session container run.
Read this first, then re-run the stage repros.

## Status

| Stage | What | State |
|---|---|---|
| A | std-hierarchy handler matching (+A2 catch-param registration) | **DONE** |
| B | stdexcept string ctors + owned what() | todo |
| C | throw as sub-expression | todo |
| D | ctor function-try-block | todo |
| E | std tail (uncaught_exceptions, exception_ptr, terminate) | todo |
| F | conformance + docs + IR contract | todo |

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

## Next

Stage B — `std/stdexcept`: every `explicit X(const string&)` is declared
but never defined (lines ~14–73), and the `const char*` ctors store the
raw pointer so `what()` has no owned storage. Repro:
`throw std::runtime_error(std::string("x"))` → "Subscript on null pointer".
