# Step 6 — semantics scaffolding & name lookup

Following [`../parser/step5-namespaces.md`](../parser/step5-namespaces.md).
The parser now emits enough shape — `NamespaceDecl`, `QualifiedName`,
`Ambiguous`, `FuncDef`, `StructDecl`, `VarDecl` — that the next layer of
the compiler can begin. Step 6 stands up that layer: a `src/semantics/`
directory with a scope tree, a symbol table, and a lookup API. Then it
puts the API to immediate use by resolving the `Ambiguous` nodes that
have been riding through the AST since step 4.

## Why now

Three motivations:

1. **`Ambiguous` is a debt.** Step 4 introduced the node and left
   resolution for later. The longer it sits, the more passes will be
   written to be Ambiguous-aware. Resolve now, while the cascade is
   still small.
2. **Lookup is required for almost every future feature.** Type-
   checking, overload resolution, member access, ADL, template
   instantiation, modules — every one of them queries the symbol
   table. Building it once, correctly, is cheaper than retrofitting it
   into each feature.
3. **We've chosen to target a modern C++ compiler.** That means
   modules and templates **must** be representable in our design — not
   necessarily implemented now, but the data structures and the API
   shape must not lock them out. Without templates, even `std::vector`
   is off the table; without modules, real C++20 code is.

## Target outcomes

After step 6 the compiler can:

- Build a scope tree mirroring the AST's namespace / function / block
  structure.
- Record each declaration (variables, functions, types, namespaces)
  with its enclosing scope.
- Resolve an unqualified or qualified name to a list of declarations,
  via a single `lookup()` entry point.
- Use that lookup to collapse `Ambiguous { CastExpr-via-NameRef,
  BinaryOp-via-ParenExpr }` into whichever interpretation the inner
  name supports.

## Target inputs

```c++
// (1) Cast disambiguation — name is a type.
struct T {};
int f(int x) {
    return (T) * x;
}
```

```c++
// (2) Multiplication disambiguation — name is a value.
int g(int a, int b) {
    return (a) * b;
}
```

```c++
// (3) Unresolved — Ambiguous stays.
int h(int b) {
    return (undeclared_thing) * b;
}
```

```c++
// (4) Qualified name in a value position resolves cleanly.
namespace n {
    int x;
}
int q() {
    return n::x;
}
```

## In scope

- `src/semantics/` directory.
- `Scope` tree with kinds covering everything we currently parse, plus
  reserved kinds for what we will parse soon.
- `Declaration` record with placeholder fields for module attachment,
  exported-ness, and dependent-name handling.
- `SymbolTable` that owns scopes and declarations.
- A scope-building pass over the parser's AST output.
- A `lookup()` API — qualified and unqualified ordinary lookup.
- An Ambiguous-resolution pass that calls `lookup()` and rewrites
  the AST in place when a unique interpretation is selected.
- A `--dump-symbols` CLI flag for golden-style tests of the scope
  tree itself (independent of any AST-mutation result).

## Out of scope

- Type-checking (the *kinds* of declarations are recorded, but
  expression types are not yet computed).
- Overload resolution (`lookup()` returns the overload set;
  picking one is a later step).
- ADL — sibling function `lookup_for_call`, to be added when call
  expressions need it for real.
- Member-access lookup (`obj.field`, `ptr->member`) — same machinery,
  added when struct fields become first-class.
- Using directives / declarations (`using namespace`, `using foo::x`).
- Module *semantics* — the placeholder fields exist, but no filtering
  by visibility, no BMI, no `import` parsing.
- Template *semantics* — `TemplateParams` scope kind is reserved, but
  no dependent-name handling or instantiation logic.
- Diagnostics for unresolved names (we go with the lenient option for
  step 6 — unresolved leaves the AST untouched).

## Architecture — three layers

### Layer 1 — Scope tree

A parallel structure to the AST that describes name visibility.

```cpp
enum class ScopeKind {
    Global,            // file / TU root — matches NodeKind::Root
    Namespace,         // body of a NamespaceDecl
    Class,             // body of a StructDecl (reserved; not built yet)
    Function,          // function params + outer locals scope
    Block,             // inner brace-delimited block
    // Reserved for future steps:
    TemplateParams,    // template-parameter-list scope
    ModulePurview,     // after `export module Foo;` (may not be needed
                       // as a distinct scope — under review)
};

struct Scope {
    ScopeKind kind;
    Scope* parent = nullptr;
    const Node* ast_node = nullptr;          // back-pointer
    std::vector<Scope*> children;            // nested scopes
    std::unordered_map<std::string_view,
                       std::vector<Declaration*>> by_name;
    // Reserved extension points (not populated yet):
    std::vector<Scope*> using_directives;    // `using namespace foo;`
    ModuleId module = ModuleId::Global;      // attachment
};
```

### Layer 2 — Declaration record

A canonical record of "what was declared, where, of what kind".

```cpp
enum class DeclKind {
    Variable,
    Function,
    Type,              // struct / class / enum / typedef / using-alias
    Namespace,
    // Reserved:
    Concept,
    TemplateParam,
    TypeAlias,
    Enumerator,
};

struct Declaration {
    std::string_view name;
    DeclKind kind;
    Scope* owning_scope = nullptr;
    const Node* ast_node = nullptr;
    SourceLocation location;

    // Module-aware placeholders (carry default values until step 8+):
    ModuleId module = ModuleId::Global;
    bool is_exported = false;
    bool is_imported = false;                // brought in by `import`
    bool is_using_decl = false;              // brought in by `using foo::bar`

    // Template-aware placeholders:
    bool is_dependent = false;               // for two-phase lookup
    bool is_template = false;                // it itself names a template
};
```

`ModuleId` is its own tiny abstraction so future expansion is
trivial:

```cpp
struct ModuleId {
    enum Kind { Global, Named };
    Kind kind = Global;
    std::string_view name;                   // empty for Global
    std::string_view partition;              // empty when not a partition
    // operator==, hash, etc.
};
```

### Layer 3 — Lookup API

A single entry point. Internal details (scope walking, module
filtering when added, overload-set assembly) are hidden behind it.

```cpp
enum class LookupKind {
    Ordinary,          // ordinary unqualified / qualified lookup
    TypeOnly,          // after `typename`, in elaborated-type-specifier
    NamespaceOnly,     // after `namespace foo = ...`
    // Reserved:
    TagOnly,           // after `class`/`struct`/`enum` tag
    MemberAccess,      // after `.` / `->` — starts in a class scope
    ADL,               // collected from associated namespaces
};

struct LookupRequest {
    std::vector<std::string_view> path;      // 1 entry = unqualified
    Scope* from_scope = nullptr;
    LookupKind kind = LookupKind::Ordinary;
    // Reserved for modules:
    // ModuleId requesting_module;
    // std::span<const ModuleId> visible_modules;
};

struct LookupResult {
    std::vector<const Declaration*> candidates;
    bool is_ambiguous = false;               // multiple non-overloadable

    bool found_any() const;
    bool is_type_only() const;               // all candidates are types
    bool is_value_only() const;              // all are variables/funcs
    bool is_namespace_only() const;
};

LookupResult lookup(const SymbolTable&, const LookupRequest&);
```

The dispatch inside `lookup()` is small for now (walk scope chain,
match name, optional kind filter), and grows naturally:

- Modules add a `filter_by_module_visibility(...)` post-step.
- Templates add a "mark dependent" branch when `from_scope` is inside
  a `TemplateParams`.
- ADL is a sibling function that calls `lookup()` with
  `LookupKind::ADL` against multiple scopes and merges results.

## Construction pipeline

After the parser's fixpoint completes:

1. **Scope build pass.** Walk the AST; for each scope-introducing
   node create a `Scope`, link to its parent. For each declaration
   node create a `Declaration` and register it in the current scope.
   Mapping:
   - `Root` → `Scope{kind=Global}`.
   - `NamespaceDecl` → `Declaration{kind=Namespace}` + new
     `Scope{kind=Namespace}` for the body.
   - `FuncDef` → `Declaration{kind=Function}` + new
     `Scope{kind=Function}` holding its params + outer locals.
   - `Block` (inside a function body) → `Scope{kind=Block}`.
   - `VarDecl` → `Declaration{kind=Variable}`.
   - `StructDecl` → `Declaration{kind=Type}` (+ a `Scope{kind=Class}`
     placeholder, even if we don't populate fields yet).
   - `ParamDecl` → `Declaration{kind=Variable}` in the function's
     scope.
2. **Ambiguous-resolution pass.** Walk the AST a second time. For each
   `Ambiguous` node whose alternatives are
   `CastExpr(NameRef) / BinaryOp(ParenExpr(NameRef))`, extract the
   shared inner name, query `lookup()` in the enclosing scope:
   - Result is type-only → replace `Ambiguous` with the cast
     alternative.
   - Result is value-only → replace with the binary-op alternative.
   - Result is mixed or empty → leave `Ambiguous` in place.
3. **QualifiedName classification (optional, depending on test set).**
   For each `QualifiedName` used in expression position, run
   `lookup()` to confirm the path resolves; no rewrite yet, but
   surface as a diagnostic test later. (May fold into step 7.)

## Lookup algorithm (step-6 subset)

Pseudocode:

```
function lookup(st, req):
    if req.path.empty: return empty
    
    # First component: walk up from from_scope.
    candidates = walk_chain(req.from_scope, req.path[0])
    if candidates is empty: return empty
    
    # Subsequent components: each must name a scope.
    for part in req.path[1:]:
        scope = unique_scope_of(candidates)  # namespace or class
        if scope is null: return empty       # not a scope-introducing decl
        candidates = scope.by_name[part]
        if candidates is empty: return empty
    
    return filter_by_kind(candidates, req.kind)
```

`walk_chain` follows `parent` links upward, returning the first
non-empty match. Future additions:

- Apply `using_directives` at each scope before moving up.
- Apply module-visibility filter on the result.
- Mark `is_dependent` when `from_scope` is template-context and
  `path[0]` matches a template parameter.

## Ambiguous resolution — concrete shape

For each `Ambiguous` node:

1. Identify the pattern: children = `[CastExpr, BinaryOp]`,
   `CastExpr.children[0]` is a NameRef (or a QualifiedName — extends
   naturally), `BinaryOp.children[0]` is a `ParenExpr(NameRef)`.
2. Extract the inner name (as a path).
3. `req = { .path = name, .from_scope = enclosing(amb),
            .kind = LookupKind::Ordinary }`.
4. `res = lookup(st, req)`.
5. Decide:
   - `res.is_type_only()` → cast alt (children[0]).
   - `res.is_value_only()` → binop alt (children[1]).
   - else → unchanged.

The enclosing-scope query is itself a pass through the AST: every
node ends up associated with its enclosing scope by the scope-build
pass (back-pointer on the `Node` is **not** added; instead, the
scope-build pass produces a side-map `Node* → Scope*` for the
resolver to consult).

## Extension points — concrete reservations

To make sure modules and templates land cleanly later, step 6
already includes these (unused) constructs:

- `ModuleId` struct, default-constructed to `Global`.
- `Declaration::module`, `Declaration::is_exported`,
  `Declaration::is_imported`, `Declaration::is_using_decl` fields.
- `Scope::module` field.
- `Scope::using_directives` field.
- `ScopeKind::TemplateParams`, `ScopeKind::ModulePurview` reserved.
- `Declaration::is_dependent`, `Declaration::is_template` reserved.
- `LookupRequest` carries `LookupKind`, the natural slot for future
  variants.

When modules ship (step 8 or later), the changes are:
- Add `ModuleId::Named` enum variant + the import-resolution pass.
- Implement `filter_by_module_visibility` inside `lookup()`.
- Parse `import` / `export module` (step 7-ish).

When templates ship (step 9 or later), the changes are:
- Build `TemplateParams` scopes when a `TemplateDecl` is parsed.
- Mark template-parameter-derived lookups as `is_dependent`.
- Add an instantiation pass that re-runs lookup with dependent names
  substituted.

## Risks

**R1. Side-map vs back-pointer for `Node → Scope`.** A back-pointer
on `Node` would bloat every node by 8 bytes for a field used only
during semantics. A side-map (`std::unordered_map<const Node*,
Scope*>`) keeps the parser AST clean at the cost of one lookup per
resolution. We prefer the side-map; revisit only if profiling
shows it as the bottleneck.

**R2. Ambiguous still nested.** If an Ambiguous contains an inner
`Ambiguous` (e.g., from a cascade we haven't seen yet), the
resolver must recurse. The pattern matcher is written for the
single shape we currently emit; future shapes will need their own
patterns. Document the explicit pattern in the resolver header.

**R3. Block scopes vs function-param scopes.** In `int f(int x)
{ ... }`, both `x` (param) and any local in the block are visible
inside the body. We represent this as a `Function` scope (holding
the param) with a child `Block` scope (holding locals) — locals
shadow params but params remain in the chain. Verified by the
test where a param `b` is used in `(a) * b`: the lookup of `b`
walks Block → Function → ... and finds it.

**R4. Struct as a Type but with no fields yet.** We register the
StructDecl as `kind=Type` and create a placeholder `Class` scope.
For step 6 the Class scope stays empty (no field lookup needed).
This means a future `obj.x` lookup will need the field-population
work — flagged for step 7+.

**R5. The lenient unresolved choice.** Real C++ would diagnose
`undeclared` as an error. We don't, yet — unresolved leaves the
AST as-is. This is fine while we're parsing fragments, but once
self-host parsing kicks in we'll need to flip to strict mode
(probably a CLI flag, then a default).

## Test coverage

Under `tests/unit/semantics/`:

- `resolve_cast_type.in` — target (1); the dump shows a `CastExpr`,
  no remaining `Ambiguous`.
- `resolve_binop_value.in` — target (2); the dump shows a `BinaryOp
  *`, no remaining `Ambiguous`.
- `resolve_unresolved_stays.in` — target (3); the dump still shows
  an `Ambiguous`.
- `qualified_value.in` — target (4); the dump shows the
  `QualifiedName` unchanged but a `--dump-symbols` view confirms
  `n::x` resolves to `Variable n::x`.

Under `tests/unit/symbols/` (driven by `--dump-symbols`):

- `symbols_basic.in` — small program; dump shows nested scopes
  with their declarations.
- `symbols_namespace_nested.in` — `namespace a::b { int z; }` —
  dump shows two nested Namespace scopes.

## Exit criteria

- [x] `src/semantics/` exists with: `scope.{h,cpp}`,
      `declaration.{h,cpp}`, `symbol_table.{h,cpp}`,
      `lookup.{h,cpp}`, `scope_builder.{h,cpp}`, `resolver.{h,cpp}`,
      plus a header-only `module_id.h`.
- [x] `--dump-symbols` and `--dump-resolved-ast` flags wired in
      `main.cpp` / `Compiler`.
- [x] Ambiguous-resolution tests pass for all four targets.
- [x] Existing 253 parser tests still pass (now 259 total with the
      six new semantics tests).
- [x] This file updated with a Step-6-results section.
- [x] Decision recorded: **extend to step 7** — parsing
      `import` / `export module` to make the module placeholders
      start carrying real data.

---

## Step 6 results

### What worked first try

- The three-layer separation (scope tree / declaration records /
  single `lookup()` entry) translated to code without seams: each
  layer has its own header and tiny test surface. Adding the
  `--dump-symbols` and `--dump-resolved-ast` flags was a one-line
  affair per flag.
- Re-opened namespaces (`namespace foo { … } … namespace foo { … }`)
  fell out naturally: the scope builder checks for an existing
  `Namespace` declaration with the same name in the current scope and
  reuses its body scope. Two `Declaration` records can point to the
  same `Scope` — fine for the data model, no special-casing needed.
- The resolver's in-place replacement (move the chosen alternative's
  payload onto the Ambiguous node) preserves the parent's child slot
  without any tree-surgery on the parent. Works for both `is_type_only`
  → cast and `is_value_only` → binary-op cases, and leaves Ambiguous
  alone on unresolved/mixed.
- Class scopes get populated by simply recursing into `StructBody` —
  no field-decl rule needed at this step. Fields show up as
  `Decl Variable …` inside `Scope Class`, which is the right shape
  for future member-access lookup to consume.

### What I had to fix

**Lifetime bug after extracting a phase-runner helper.** The first
implementation hoisted the preprocess → lex → parse boilerplate into
a shared helper that returned just the AST root. The intermediate
`Preprocessor` / `LiteralEscapeResolver` / `…` objects went out of
scope at the helper's return, taking the storage that backed every
`Token`'s `string_view` with them. The next thing the AST tried to
print was empty `NameRef` text. Diagnosed in one round-trip and
fixed by inlining — the three `dump_*` functions repeat the phase
boilerplate, which is fine: lifetime of the lexer state must out-live
the AST that references it, and inlining makes that obvious.

**`--dump-symbols` omitted Block-scope locals.** The first dump
implementation walked only `scope.by_name`, missing anonymous
sub-scopes (Block scopes for function bodies). Local variables
declared in those blocks (`int sum = a + b;`) were registered into
the SymbolTable correctly — they were findable by lookup — they just
weren't visible in the dump, which is exactly the kind of silent
mismatch we want to catch early. Fixed by also emitting any child
scope that isn't already reached through a Declaration's
`introduced_scope`.

### What we deliberately deferred

- **Strict diagnostics for unresolved names.** Per the plan, lenient.
  Self-host parsing will need strict-mode (probably a CLI flag, then
  a default), but day-one strict would have failed half our existing
  test inputs (they use names declared elsewhere or implicitly).
- **Using directives and using declarations.** The `Scope::using_directives`
  field exists; nothing populates it.
- **Member-access lookup.** `LookupKind::MemberAccess` is reserved;
  not implemented. Class scopes have fields populated, so the
  machinery is ready for step 8 or 9 to query.
- **ADL.** Reserved as `LookupKind::ADL`. The sibling
  `lookup_for_call` is unwritten.
- **Module visibility and template dependent-name handling.** The
  placeholder fields on `Declaration` (`module`, `is_exported`,
  `is_imported`, `is_using_decl`, `is_dependent`, `is_template`) are
  carried but unused. `ModuleId` exists as a struct with `Global` and
  `Named` variants — step 7+ flips declarations into `Named` when an
  `export module` is parsed.

### Verdict — extend to step 7

The Ambiguous debt from step 4 is paid down, the scope tree is solid
and observable, and lookup is a one-function surface that future
features extend rather than reshape. 259/259 tests pass. The natural
next move is **step 7: parse `import` / `export module` / `export`
declarations**, putting the first real data into the module
placeholder fields. After that, templates scaffolding (step 8) — the
`vector` argument is hard to ignore.
