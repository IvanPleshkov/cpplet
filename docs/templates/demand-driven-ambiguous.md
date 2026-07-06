# Demand-driven Ambiguous — design for Slice 5

A design document, not a slice. Written up-front so the architecture
we land in slices 1-4 is consistent with what slice 5 will require.
No code is written from this until slice 5.

## Today's Ambiguous (eager)

```
Ambiguous { Alt0, Alt1, …, AltN }
```

- Each `AltK` is a full AST subtree (one syntactic interpretation).
- After the parser fixpoint, the `Resolver` walks the AST, finds each
  Ambiguous, calls `lookup()` for the discriminating name, picks one
  alt, and **mutates the Ambiguous node in place** to be the chosen
  alt's contents.
- "Stuck" (no info to resolve) → Ambiguous stays.

Properties:
- One-shot: resolution happens once, post-parse.
- Mutation-in-place: the original Ambiguous identity is lost.
- No state on the Ambiguous itself — the AST mutation IS the state.

## What Slice 5 needs

Overload resolution and SFINAE produce a different kind of
Ambiguous:

```
OverloadSet {
  Candidate0,   // function decl, possibly template
  Candidate1,
  …
}
```

- Resolution requires *substitution* — for each template candidate,
  try substituting deduced args, check substitution success, prune
  failures (SFINAE), then pick the best survivor by overload rules.
- Resolution is **per-call-site**: each call resolves its own
  Ambiguous in isolation.
- Resolution is **lazy**: defer until type-checking demands a
  concrete type for the expression.
- Resolution may **trigger further work**: a chosen candidate may
  require a fresh template instantiation, which adds to the
  work queue.

Eager resolution doesn't fit because:
- We can't substitute without concrete arguments, which only
  appear at the call site.
- We can't blanket-resolve at AST-build time — type-checking is a
  separate phase that needs the deferred decisions.

## The extension

Two state-bearing fields on the `Ambiguous` node:

```cpp
enum class ResolutionState : std::uint8_t {
    Unresolved,   // not yet attempted
    Resolved,     // chose `chosen_child`
    Stuck,        // attempted; not enough info
};

struct Node {
    // existing fields …
    ResolutionState resolution_state = ResolutionState::Unresolved;
    std::uint8_t    chosen_child      = 0xff;  // index when Resolved
};
```

Plus a registry that maps Ambiguity-kind → strategy:

```cpp
class AmbiguityStrategy {
public:
    virtual ~AmbiguityStrategy() = default;
    // Attempt to resolve. Returns true on success (and writes the
    // chosen index); false on Stuck.
    virtual bool try_resolve(Node& amb,
                              const SymbolTable& st,
                              const Scope* from_scope,
                              ResolutionContext& ctx) = 0;
};
```

The Ambiguous node's `keyword_id` or a new `ambiguity_kind` field
selects which strategy applies (`CastVsBinaryOp`,
`TemplateIdVsLessThan`, `OverloadSet`, `DependentName`, …).

## The two access patterns

### Eager pass (current Resolver, generalised)

```cpp
// Walks the AST and tries to resolve every Unresolved Ambiguous.
// Sets state to Resolved or Stuck. Idempotent.
void run_eager_resolution(SymbolTable& st, Node& root);
```

Used for: cast-vs-binop, template-id-vs-less-than — everything
where the decision depends on already-available lookup info.

Importantly, **does not mutate the AST structure**. The Ambiguous
node remains; only its `resolution_state` and `chosen_child` change.

### Demand-driven force

```cpp
// Returns the concrete (resolved) AST for this subtree. If it's an
// Ambiguous, returns the chosen child. Triggers resolution if
// Unresolved. Returns a reference to the Ambiguous itself if Stuck.
const Node& force(const Node& node,
                  const SymbolTable& st,
                  const Scope* from_scope,
                  ResolutionContext& ctx);
```

Used by: type-checker, code-gen, future consumers that need a
concrete answer.

`ResolutionContext` is the catch-all for state that depends on the
current overload resolution attempt (current candidate args,
substitution map, instantiation depth, …). It's threaded through so
SFINAE can attribute failures correctly.

## Why state lives on the Ambiguous node (not in a side map)

- Locality: walking the AST tells you everything about a node's
  resolution status without consulting external state.
- Stability: the Ambiguous's identity is preserved across passes —
  callers can hold references safely.
- Trivial serialisation: dump-resolved-ast can be a one-line walker
  that consults `resolution_state`.

Cost: two bytes per Ambiguous node. Trivial.

## Caching and idempotency

`force` may be called many times on the same Ambiguous. The state
field acts as the cache: once Resolved, all subsequent forces return
the same child. Once Stuck, all subsequent forces return the
Ambiguous (the consumer decides what to do — defer further, error,
or treat as an opaque value).

**Re-resolution**: if a later pass adds new declarations (e.g., a
forward-decl shows up after the use site), we don't re-attempt
automatically. A caller that knows new info is available can reset
the state to `Unresolved` and call `force` again. Slice 4
(instantiation) needs this for substituted ASTs.

## Pruning candidates (SFINAE-shape)

For OverloadSet specifically, we need a candidate-pruning step
before resolution picks one:

```cpp
struct OverloadCandidate {
    const Declaration* decl;       // function or template
    Substitution        subst;      // deduced template args, empty for non-template
    std::optional<...>  failure;    // set after a failed SFINAE attempt
};
```

The OverloadSet's strategy:
1. For each candidate, attempt substitution.
2. If substitution fails in the immediate context, set
   `candidate.failure`. (Immediate context: signature, return type,
   `requires` clause, default args.)
3. Among non-failed candidates, pick best per C++ overload rules.
4. If unique best → Resolved. If no survivors → Stuck (with a
   failure log). If multiple equally-best → error.

The failure log is attached to the Ambiguous for diagnostics.

## How slices 1-4 stay consistent

Slices 1-4 land Ambiguous instances that are well-served by eager
resolution. To preserve forward compatibility:

1. Resolver in slice 1+ uses the eager `run_eager_resolution` path
   but **does not mutate the AST structure** — it sets state +
   chosen_child as in the design above. Today's "mutate in place"
   becomes a separate consumer that runs after eager resolution to
   "compact" Resolved Ambiguous nodes (collapse them to the chosen
   child).
2. Dump rules consult `resolution_state` instead of looking for
   missing Ambiguous nodes.

This way slice 1 ships the state-based Ambiguous storage now; we
just keep the eager path active and skip strategy dispatch for the
known-simple cases.

Decision deferred: do we ship the state-based storage in slice 1, or
wait until slice 5 and refactor then? **Vote: wait until slice 5.**
The cost of refactoring 286 tests + the resolver in slice 5 is
moderate; the cost of carrying unused infrastructure through 4
slices and risking design-by-speculation is higher. Slices 1-4
continue with today's "mutate in place" Ambiguous.

## What this means for slice 1

Nothing changes operationally. `Ambiguous { TemplateId, BinaryOpChain }`
gets mutated in place by the eager resolver, exactly like cast-vs-
binop today. The strategy abstraction, state field, and
demand-driven `force` are not added.

What slice 1 DOES need: keep the AST shape of Ambiguous flexible
enough that slice 5 can retrofit state without changing existing
code. Concretely, the `Ambiguous` node's children are alternatives;
slice 5 adds metadata to the node, not new child kinds. As long as
slices 1-4 don't put non-alternative children on Ambiguous, we're
fine.

## Open questions for slice 5

- How does SFINAE-failure log get surfaced through diagnostics?
- What's the canonical form of `Substitution` (a map from template-
  param-declarations to AST subtrees, with cv/ref qualifiers)?
- Is the demand-driven mode a per-Ambiguity-kind decision, or
  globally a function of the consumer?
- How does instantiation depth limit interact with the work queue?

Answers come when slice 5 is real code.
