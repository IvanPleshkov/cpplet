# Slice 6 — SFINAE

Substitution-failure-is-not-an-error. When a template candidate's
substituted form is structurally nonsensical, treat it as a pruned
candidate rather than a hard error: drop the instance from the
registry, leave a diagnostic note, let the overload resolver pick a
different candidate.

For slice 6 we cover the cases that the current AST + substitute()
machinery can detect without a real type system: structural shape
failures introduced by substitution. Type-mismatch SFINAE (a
substituted argument doesn't match a typed parameter) waits for
slice 7's type machinery.

## Why slice 6 alone

- Slice 4 left `instantiate_all` cheerfully producing every requested
  instance, even when substitution produced nonsense like
  `int::value_type` (a qualified name with a built-in type on its
  LHS). Slice 6 closes that loop: substitute now reports failure;
  the instantiator skips registration.
- Slice 5's overload resolution already filters Function candidates
  by argument count and tie-breaks non-template-wins. Slice 6's
  pruning slots into the same code path — failed instances simply
  don't end up in the symbol table, so the overload-set view of the
  callsite shrinks naturally.
- Without SFINAE, real-world templates (anything using
  `typename T::iterator`, `decltype`, member-pointer types, etc.)
  produce hard parse-only errors. Even partial SFINAE gives us
  access to most of std::-shaped headers.

## In scope

### `SubstitutionResult` API

```cpp
struct SubstitutionResult {
    NodePtr tree;     // always populated, even on failure (for diagnostics)
    bool ok = true;   // false → substitution produced an ill-formed shape
};

SubstitutionResult substitute(const Node& subtree,
                               const SubstitutionMap& mapping);
```

`substitute` keeps walking after detecting a failure (so the
returned tree is useful in dumps) but flips `ok = false` on the
result. Multiple failures within one substitution still yield one
`ok = false`.

The signature change requires updating substitute's one in-tree
caller, `instantiate.cpp`. (Slice 3's CLI now also goes through the
instantiator, so there's only one caller in production.)

### SFINAE-failure patterns detected

A single class of shape failures is in scope: ill-formed
`QualifiedName`s introduced by substituting a template parameter
into a qualifier position.

After substitute walks into a `QualifiedName`:
- The **first** child must be a `NameRef`, `QualifiedName`, or
  `TemplateId`. Otherwise (a `BuiltinType`, `PointerType`, etc.
  produced by substitution) we flip `ok = false`.
- **Non-first** children must remain `NameRef`. They're member-
  name slots; replacing them is also nonsense.

This catches the canonical SFINAE pattern:

```cpp
template <typename T>
typename T::value_type get(T x);
```

For `T = int`, the return type becomes `QualifiedName(BuiltinType
int, NameRef value_type)` — fails the first-child check.

Future slices will detect more shapes (pointer-to-member that ends
up not pointing into a class, function signature with a void
parameter, etc.); slice 6 ships the framework with one detector.

### Instantiator updates

`instantiate_all`:
1. Call `substitute(...)`; capture the `SubstitutionResult`.
2. If `result.ok` is false:
   - Emit a diagnostic note: `instantiation pruned: <canonical
     name> (substitution failure in immediate context)`.
   - **Do not** register the Decl, **do not** add scopes, **do
     not** rescan the failed subtree for further requests.
   - Optionally record the failed instance in a separate list so
     dumps can show `== Pruned: <name> ==` blocks.
3. Otherwise: continue with the existing slice-4 flow.

For the dump, slice 6 adds a `== Pruned: <name> ==` block right
after the successful `== Instance:` blocks. The pruned tree IS
printed (so authors can see WHY it failed) — the AST contains the
ill-formed `QualifiedName` literally.

### Diagnostic plumbing

Use the existing `Diagnostics` infrastructure. SFINAE pruning is a
**note**, not an error or warning: the program might still compile
fine (another candidate gets picked). Make it visible enough that
"my template wasn't picked" debugging is possible but not so loud
that legitimate SFINAE-heavy code becomes diagnostic-soup.

## Out of scope

- **Type-mismatch SFINAE.** `template <T> void f(typename T::v);`
  called with `f(5)` deduces `T = int` (slice 7), then substitutes
  to `void f(int::v)` — slice 6 catches this *after* slice 7 makes
  it reachable. Today the call doesn't even fire because of the
  arity tie-breaker (slice 5).
- **`requires` clauses, concepts.** Not parsed at all yet.
- **Detection in deep context.** The standard distinguishes
  immediate-context failures (prunable) from deep-context failures
  (hard errors). Slice 6 treats all detected failures as prunable;
  refine when real input shows the difference.
- **Other shape detectors.** Pointer-to-member-with-non-class-LHS,
  reference-to-void, function-with-void-by-value-arg, … each is a
  separate detector. Slice 6 ships one; the framework accepts more.
- **Re-resolving overload sets after pruning.** Slice 5's overload
  resolver runs *after* the instantiator. So by the time it
  inspects a CallExpr callee, the failed instance is already
  absent from the symbol table. No additional change is needed
  in `resolve_overloads`.

## Risks

**R1. Partial-walk failure attribution.** The substituter keeps
walking after detecting a failure so the resulting tree is useful
in dumps. The `ok = false` flag aggregates ALL failures into one
boolean. A future SFINAE engine wanting to attribute "this specific
node failed" would need a per-node marker. Slice 6's surface is
"one bool per substitution attempt"; that's enough for
candidate-level pruning, which is all overload resolution needs.

**R2. Shadow-decl handling.** `register_declaration` creates a
bare-name shadow Decl alongside the mangled instance. For failed
instances we skip the register call entirely — no Decl, no shadow.
But the failed AST IS still owned by the Instance entry; we just
flag it. The slice-5 dedup-by-`ast_node` filter in overload
resolution still works because failed instances aren't in the
symbol table to participate.

**R3. The `T::v` rule and qualified-call disambiguation.** Today's
`QualifiedName` is built from `NameRef-only` parts. After
substitution, the first part can be replaced with any type-shape
node. We don't re-canonicalise — the substituted tree carries the
non-standard QualifiedName shape until it's discarded. Dump code
already handles a generic mix of children, so the ill-formed shape
prints harmlessly. The failure detector fires before any consumer
that might misinterpret the shape.

**R4. Diagnostic noise.** A template heavily abused with SFINAE
(think `std::enable_if` overload sets) could produce many failed
substitution attempts. Use `note` severity (not `warning` /
`error`) and accept that the test output may grow. Slice 7's
deduction will gate substitution by deducibility, cutting the
volume.

## Test coverage

Under `tests/unit/instance_symbols/`:

- `sfinae_qualified_failure.in` — `template <T> typename T::v get(T x);`
  called as `get<int>(5)`. The instance fails substitution; symbol
  dump shows the original template only.
- `sfinae_qualified_ok.in` — same template, called as `get<MyType>`
  with `MyType` providing the qualified-name target shape (no
  validation of the contents — we still don't have a real type
  system, but the *shape* is preserved, so SFINAE doesn't fire).

Under `tests/unit/instantiations/`:

- `instantiate_sfinae_dump.in` — verifies the `== Pruned: <name>
  ==` block appears in the dump with the ill-formed tree.

## Exit criteria

- [x] `substitute()` returns `SubstitutionResult`; its one caller
      (`instantiate.cpp`) uses the new API.
- [x] `QualifiedName` shape failure detection is implemented in the
      substituter.
- [x] `instantiate_all` skips registration of failed instances and
      emits a `note` diagnostic.
- [x] The `--dump-instantiations` mode emits `== Pruned: <name> ==`
      blocks for failed instances.
- [x] All slice-6 goldens pass; no regressions in the 326 prior
      tests (now 329).
- [x] This file gets a "Slice 6 results" section.
- [x] Decision recorded: **proceed to slice 7 (deduction)**.

---

## Slice 6 results

3 new tests (2 `instance_symbols/`, 1 `instantiations/`),
329/329 passing. Binary 505 KB (unchanged — the SFINAE detector is
~20 lines).

### What worked first try

- **`SubstitutionResult { tree, ok }` plumbing.** The original
  signature `NodePtr substitute(...)` was used in exactly one
  production path (`instantiate.cpp`), so the migration was three
  call-site lines. Internal walker takes `bool& ok` and never
  short-circuits — failures inside one subtree don't suppress
  substitution of unrelated parts, and the returned tree always
  shows the full post-substitute shape.
- **QualifiedName SFINAE detector.** A 15-line check inside the
  walker: after copying a `QualifiedName`'s children, verify
  the first slot holds a name-like kind (`NameRef`, `QualifiedName`,
  `TemplateId`) and that non-first slots are still `NameRef`. The
  canonical `template <T> T::value_type f(T x)` with `T = int`
  produces `QualifiedName(BuiltinType int, value_type)` and trips
  the check on the very first iteration.
- **Instance.pruned flag + dump split.** Failed instances stay in
  the registry under their canonical name (so cache hits on
  re-requests don't re-attempt) but are partitioned out of the
  successful-block dump. The `== Pruned: name ==` section prints
  the ill-formed tree literally so the reader can see *what*
  failed, not just *that* it failed.
- **Diagnostic noise control.** Used `note` severity, which our
  test harness captures into stdout via `2>&1`. The note message
  format `instantiation pruned: <name> (substitution failure in
  immediate context)` stays terse — three-test golden coverage
  was straightforward.
- **No overload-resolver changes needed.** Because failed
  instances aren't registered as `Declaration`s, slice 5's
  overload pass naturally sees a smaller candidate set. The
  `dedupe-by-ast_node` filter that slice 5 added handles every
  case the SFINAE-pruner doesn't.

### What needed mid-slice fixing

Nothing notable. One test-input typo (initially used `MyClass{}`
in the OK case, which our parser doesn't support yet for temporary
construction) — switched to a named local. The substitute machinery
and detector worked on the first attempt against both the failure
and OK paths.

### What slice 7+ picks up

- **Template-argument deduction.** Today SFINAE only fires when
  the user wrote `<args>` explicitly. With deduction (slice 7),
  `f(5)` against `template <T> T::v f(T)` would substitute
  `T = int` during candidate evaluation, fail SFINAE, and prune
  the candidate before overload picks. The current detector is
  reusable as-is.
- **More shape detectors.** Reference-to-void, function-with-array-
  by-value-param, member-pointer-with-non-class-LHS — each is a
  small addition to the walker.
- **Failure attribution.** Today one `ok` bool aggregates every
  failure within one substitution. For diagnostics that point at a
  specific source range, a per-node failure marker would be
  needed. Deferred until a diagnostic consumer demands it.
- **Deep-context vs immediate-context distinction.** The standard
  prunes only the former; the latter is a hard error. Slice 6
  treats both as prunable. Revisit when real input exposes the
  difference.

### Verdict — proceed to slice 7

The SFINAE-pruner is small and slots in between substitute and
register without disturbing the slice-5 overload pass. Slice 7's
template-argument deduction will hook into the same `build_mapping`
step that the instantiator already uses — substitution will then
fire for `f(5)` as well as `f<int>(5)`, and the pruner is ready.
