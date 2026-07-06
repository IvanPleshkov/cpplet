# Slice 4 — Instantiation work queue

Turn the slice-3 `substitute` primitive into a real instantiator.
Walk the AST collecting requests, expand each via `substitute`, run a
fresh `build_scopes` + `resolve_ambiguous` + `mark_dependent_names`
pass over the result, register the instance as a Declaration in the
symbol table under a mangled name, and rescan the substituted subtree
for nested TemplateIds. Cache by canonical-name so the same
instantiation request is served once.

## Why slice 4 alone

- Slice 3 left the substitute primitive working but without any
  long-lived state: each `--dump-instantiations` run materialised
  trees, printed them, and threw them away. Nothing else in the
  compiler could see that `identity<int>` "exists" as a real
  declaration; nothing could resolve a call to it.
- A separate work queue layer cleanly separates "what to instantiate"
  from "how to instantiate." Slices 5-6 (overload resolution +
  SFINAE) plug into the request side; today's substitute machinery
  stays untouched on the expand side.
- Caching by canonical spelling avoids a quadratic blow-up when a
  template is used many times (every `vector<int>` call site
  re-instantiating the body would be unworkable for any non-trivial
  program).

## In scope

### `InstanceRegistry`

```cpp
class InstanceRegistry {
public:
    // Look up an existing instance by canonical name. nullptr if absent.
    const Node* find(std::string_view canonical_name) const;

    // Register a new instance. Takes ownership of `tree`. The string
    // is copied into the registry's storage so callers' string_views
    // become valid for the registry's lifetime.
    const Node* add(std::string canonical_name, NodePtr tree);

    // Stable iteration order = registration order. Used by the dump.
    const std::vector<Entry>& entries() const;
    struct Entry { std::string name; NodePtr tree; const Declaration* decl; };
};
```

Owned by `SymbolTable` (it already owns Declarations and scopes; the
instance ASTs are the same shape of long-lived semantic state).

### `Instantiator`

```cpp
class Instantiator {
public:
    Instantiator(SymbolTable& st, int max_depth = 1024);

    // Walk `root`, find every TemplateId resolving to a template
    // declaration, push instantiation requests, drain the queue.
    // Returns the number of instances created.
    int run(Node& root);
};
```

Internally:
1. Collect all `TemplateDecl` nodes from the resolved AST, indexed
   by the wrapped declaration's name (same approach as slice 3's
   `collect_templates`).
2. Walk the AST. For every `TemplateId` whose head is a `NameRef` (or
   `QualifiedName` ending in a NameRef) matching a known template,
   push `(template-decl, template-id)` onto the queue. Skip if the
   TemplateId has any `is_dependent` arg — that's a dependent
   instantiation, deferred until the outer template is itself
   instantiated.
3. Loop:
   - Pop the next request. Compute its canonical name via the slice-3
     `spell()` helper.
   - If the registry already has this name, skip (cache hit).
   - Build a `SubstitutionMap` pairing TemplateParam → TemplateArg.
   - Call `substitute(wrapped-decl, mapping)`.
   - Register the instance Declaration in the *original* outer scope
     where the template lived, named by the canonical spelling. Wire
     `ast_node` to the substituted subtree.
   - Call `register_declaration(symbol_table, substituted_root,
     outer_scope)` to build a fresh scope tree under the instance —
     this is the slice-2 register-template-decl path but for the
     wrapped form. Then `resolve_ambiguous` and
     `mark_dependent_names` over the substituted subtree (rare —
     nested templates with dependent args).
   - Walk the substituted subtree for nested TemplateIds (depth
     tracker + skip dependent args), push more requests.
4. Stop when queue empty or current request's depth exceeds
   `max_depth`. Excess depth is a hard diagnostic.

### Scope-builder hook

Add a public helper:

```cpp
// scope_builder.h
void register_declaration(SymbolTable& st, const Node& decl, Scope* parent);
```

…which dispatches to the existing internal `visit()` for a single
node. Lets the instantiator graft an instance's scopes onto the
existing tree without rerunning the whole `build_scopes`.

### String interning

The registry stores the mangled `std::string` next to the tree. Pass
`std::string_view` into the rest of the symbol-table API via the
registry's `entries()[i].name` view — same lifetime as the symbol
table itself.

### CLI

- `--dump-instance-symbols`: runs the full pipeline including the
  instantiator and prints `SymbolTable::dump()` after instances are
  registered. Lets goldens verify the symbol tree shape.
- The existing `--dump-instantiations` continues to work — and now
  internally goes through the instantiator (so the substituted trees
  match what got registered). Output format unchanged from slice 3.

## Out of scope

- **SFINAE.** Substitution still always succeeds. A failed
  substitute (e.g. `int::value` would resolve to something we don't
  understand) is a hard error at use time, not a candidate prune.
  Slice 6.
- **Argument deduction.** `f(x)` where `f` is `template <T> f(T)`
  still needs an explicit `<T>` to instantiate. Slice 7.
- **Out-of-line member templates.** `template <T> void Box<T>::foo()
  { ... }` — would need to attach to a Box instance. Slice 4 only
  handles top-level templates.
- **Partial / explicit specialisations.** A second template
  declaration matching specific args. Slice 8+.
- **Demand-driven Ambiguous.** Overload sets stay shape-resolved by
  the existing eager resolver. Slice 5.

## Risks

**R1. Instance Declaration name collisions.** Two instances of the
same template with the same args produce the same canonical name —
the cache check covers this. Two *different* templates with the
same canonical-name suffix wouldn't collide because the head differs
(`Foo<int>` vs `Bar<int>`). But two templates with the *same* head
name in different namespaces (`a::Foo<int>` vs `b::Foo<int>`) would
collide. Slice 4 leaves namespaces out of the canonical name — a
known shortcoming for which we'll add full mangling when it bites.

**R2. Re-resolution corrupts the substituted subtree.** The
substituted subtree is a fresh AST not attached to Root. Running
`build_scopes` against an outer-scope parent registers locals as
new Declarations. We must NOT call `build_scopes` (which would
re-set `st.root().bind_node_scope`) — we call only the per-decl
hook. Tested via the dump-instance-symbols goldens.

**R3. Depth limit semantics.** "Depth" here means request-chain
depth. `Box<int>` requires no nested instantiation → depth 1.
`Box<Box<int>>` produces a nested `Box<int>` request from inside →
depth 2. `Inf<T>` -> `Inf<T*>` -> `Inf<T**>` -> ... grows without
bound. The check happens when popping a request: if its enqueuing
depth exceeded `max_depth`, abort with a diagnostic and don't
expand. Cache covers cycles between *finite* template families.

**R4. Dependent-arg instantiations.** An outer-template instance
may contain a TemplateId whose args reference the outer template's
parameter (e.g. inside the body of `template <U> outer { inner<U>
}`). We MUST NOT instantiate `inner<U>` while still in the outer
template — `U` is dependent. We skip TemplateIds with any
`is_dependent` arg. When the outer template is later instantiated
as `outer<int>`, the substitute pass rewrites `U → int`; the
rescan inside the instance picks up `inner<int>` (non-dependent)
and queues it normally.

**R5. AST ownership.** Substituted subtrees live in the registry's
`Entry::tree` (`NodePtr`). The instance's Declaration's `ast_node`
points into that tree. Lifetime: tied to the SymbolTable's
lifetime. Same pattern as Scope ownership today.

## Test coverage

Under `tests/unit/instance_symbols/`:

- `instance_func_template.in` — verifies a `Decl Function
  identity<int>` lands in Global with a Function sub-scope holding
  the substituted parameter `x`.
- `instance_class_template.in` — `Pair<int, int>` produces a
  `Decl Type Pair<int, int>` with a Class sub-scope holding fields
  `first`, `second` typed `int`.
- `instance_nested.in` — `Box<Box<int>>` produces *two* instance
  Decls, with `Box<Box<int>>` registered after `Box<int>` (cache
  order).
- `instance_dedup.in` — three call sites with `identity<int>`
  produce one Decl.
- `instance_depth_limit.in` — `Inf<T*>` recursion hits the depth
  limit, dump records the cutoff diagnostic.

The existing `tests/unit/instantiations/*` goldens continue to pass
(slice 3 dump format unchanged).

## Exit criteria

- [x] `InstanceRegistry` + `instantiate_all()` live in
      `src/semantics/instantiate.{h,cpp}` and reuse `substitute()`.
- [x] `register_declaration()` exposed in `scope_builder.h`.
- [x] `--dump-instance-symbols` mode produces the post-instantiation
      symbol table.
- [x] All slice-4 goldens pass; no regressions in the 317 prior
      tests (now 322).
- [x] Depth-limit test triggers the diagnostic, dump still finishes.
- [x] This file gets a "Slice 4 results" section.
- [x] Decision recorded: **proceed to slice 5 (demand-driven
      Ambiguous + overload resolution)**.

---

## Slice 4 results

5 new `instance_symbols/` goldens, 5 regenerated `instantiations/`
goldens (label change from `Substitution` to `Instance`), one new
CLI flag `--max-instantiation-depth=N`. 322/322 tests passing.
Binary 504 KB (unchanged from slice 3 — the instantiator is small
and the shared `spell()` / `collect_templates()` helpers replaced
the compiler-side duplicates).

### What worked first try

- **Append-only `InstanceRegistry`** (~30 lines). `unique_ptr<Instance>`
  for stable storage, `unordered_map<string_view, Instance*>` for
  by-name cache. Each instance owns its substituted AST and its
  canonical-name string.
- **`register_declaration()` hook in scope-builder.** Exposes the
  internal `visit()` so the instantiator can graft a single
  declaration onto an existing scope tree without rerunning
  `build_scopes`. Six lines of API.
- **Reusing `substitute()` from slice 3.** Zero changes needed.
  The slice-3 deep-copy semantics already preserve `is_dependent`
  on uneval'd dependent NameRefs, which the instantiator uses to
  recognise dependent-arg TemplateIds and skip them until the
  outer template is itself materialised.
- **Depth-limit diagnostic.** A single check inside the request-
  pop loop. The CLI flag plumbing is three lines in `main.cpp`
  plus a setter on `Compiler`. The test exercises a known-infinite
  recursion (`Inf<T*>`) with `--max-instantiation-depth=3` and
  observes exactly 3 instances + one error.
- **Cache by canonical spelling.** Slice 3's spell helper already
  produced deterministic strings; moving it into `instantiate.cpp`
  lets both the registry's by-name map and the dedup logic share
  one implementation.
- **Mangled-name AST.** Renaming the wrapped declaration's NameRef
  text to the instance's canonical name (a view into the long-
  lived registry storage) made the dump-output naturally show
  `(NameRef identity<int>)` etc. without any extra plumbing.

### What needed mid-slice fixing

**P1. The first version pre-created the canonical-named Declaration
and then called `register_declaration`, which then re-registered the
bare-name Declaration too.** Result: duplicate Decls in Global plus
the instance scope hanging off the bare-name Decl, not the canonical-
name one. Fix: drop the pre-creation, rename the wrapped's NameRef
*before* the visit call, and look up the canonical-named Decl
afterwards. The visitor naturally creates the right thing with the
right introduced_scope.

**P2. Label drift.** Slice 3 dumped `== Substitution: name ==`;
slice 4's `print_instances()` uses `== Instance: name ==`. Five
slice-3 goldens regenerated. No semantic change.

### What slice 5+ picks up

- **Overload resolution.** Today `identity<int>` and `identity` both
  live in Global as same-namespace Function declarations. Calling
  `identity(5)` would hit both. Slice 5 introduces the demand-
  driven Ambiguous mechanism to handle this cleanly.
- **SFINAE.** Substitution can still produce nonsense (`int::value`)
  without complaint. Slice 6 turns these into candidate-pruning
  signals.
- **Argument deduction.** Slice 7 — `f(x)` without explicit
  `<int>` requires deducing `T` from `x`'s type.
- **Mangling that includes namespaces.** Today `Foo<int>` from
  namespace `a` and namespace `b` would collide in the registry.
  Fix when the multi-namespace case actually appears in real input.
- **Out-of-line template member definitions.** Member templates
  (slice 1's R4) remain deferred — the parent-guard keeps
  TemplateDecl out of ClassBody.

### Verdict — proceed to slice 5

The instantiator wraps slice 3 thinly and the resulting symbol-
table dumps show real Declarations with proper scopes. The pieces
overload resolution will need (overload sets in the symbol table,
per-instance Decls a caller can lookup) are now in place.
