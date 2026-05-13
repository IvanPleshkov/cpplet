# Step 7 — C with classes

Following [`../semantics/step6-name-lookup.md`](../semantics/step6-name-lookup.md).
After step 6 the parser handles a usable C-like subset plus namespaces
and qualified names; the semantics layer can resolve simple lookups.
We deliberately deferred templates and modules. Step 7 grows the
grammar towards proper *C++ classes* — methods, constructors,
destructors, references, single inheritance, access control, and
out-of-line member definitions. The scope is wide, the architectural
challenges are small: every construct here fits the rule-rewriting +
ambiguity-as-data model we've already validated.

## Why now

- After step 5/6 the AST has rich enough shapes (`QualifiedName`,
  scope tree, deep-copy, Ambiguous-as-data) that adding methods and
  inheritance is mostly more rules, not a paradigm shift.
- `class` is the foundational structure for almost every real C++
  codebase, including ours. Without it the parser can't approach our
  own sources.
- Step 8+ (templates) absolutely needs methods, `const`, references,
  and out-of-line definitions to exist. The earlier we land those,
  the cleaner template work will be.

## Target inputs

```cpp
// (1) Class with inline methods, ctor, dtor, access control.
class Point {
public:
    Point(int x, int y);
    ~Point();
    int distance_sq() const;
private:
    int x_;
    int y_;
};
```

```cpp
// (2) Out-of-line method/ctor/dtor definitions with init list.
Point::Point(int x, int y) : x_(x), y_(y) {}
Point::~Point() {}

int Point::distance_sq() const {
    return x_ * x_ + y_ * y_;
}
```

```cpp
// (3) References as parameters and locals.
int read(const int& v) {
    return v;
}

int main() {
    int x = 5;
    int& r = x;
    return read(r);
}
```

```cpp
// (4) Single inheritance, `this`, member call.
class Base {
public:
    int value() const;
};

class Derived : public Base {
public:
    int doubled() const {
        return this->value() * 2;
    }
};
```

```cpp
// (5) Default arguments on a free function.
int add(int a, int b = 0) {
    return a + b;
}
```

## In scope

### Class scaffolding
- `class` keyword as a counterpart to `struct`. Both produce the same
  AST shape; the keyword is recorded on the declaration so semantics
  can interpret the access default (private vs public).
- **Rename**: `StructDecl` / `StructBody` → `ClassDecl` / `ClassBody`,
  with a `keyword_id` payload distinguishing class from struct. Two
  existing golden files (`struct_decl`, `target_step3`) get one-line
  updates.
- Single inheritance: `class D : public B { … }`. AST node
  `BaseSpecList` with `BaseSpec(access, NameRef|QualifiedName)`
  children. Optional — absent on un-inherited classes.

### Access control
- `public:`, `private:`, `protected:` as top-level entries inside a
  `ClassBody`. New AST kind `AccessSpec` carrying the keyword.
- A no-op for parsing beyond carrying the marker forward; semantics
  walks the body in source order and tracks visibility for each
  member.

### Methods
- **Method declaration**: `Type NameRef ParenGroup [const] ;`.
- **Method definition (inline)**: `Type NameRef ParenGroup [const] Block`.
- **Method definition (out-of-line)**: `Type QualifiedName ParenGroup [const] Block`.
- New AST kind `MethodDecl` for declarations. Definitions reuse
  `FuncDef` with an optional `is_const_method` flag (or trailing
  qualifier child).

### Constructors and destructors
- **Ctor decl in class body**: `NameRef ParenGroup ;`. We recognise
  it inside `ClassBody` — semantics later validates the name matches
  the class.
- **Ctor def (inline)**: `NameRef ParenGroup [: init-list] Block`.
- **Ctor def (out-of-line)**: `QualifiedName ParenGroup [: init-list] Block`.
- **Dtor decl**: `~ NameRef ParenGroup ;`.
- **Dtor def**: `~ NameRef ParenGroup Block` (or QualifiedName for
  out-of-line: `~ Foo::~Foo() {}` — note the funky `Foo::~Foo` shape
  needs care; deferring this peculiar form, see Out of scope).
- New AST kinds: `CtorDecl`, `CtorDef`, `DtorDecl`, `DtorDef`,
  `MemInitList`, `MemInit` (name + arg list).

### References
- `T&` as a type. New AST kind `ReferenceType`, mirroring
  `PointerType`. Rule `rule_reference_type` parallels
  `rule_pointer_type`, with the same left/right-context discipline
  (don't fire in expression position, don't grab a multiplication).

### `this`
- `this` keyword → `ThisExpr` node. Treated as an `is_expr_kind`,
  composes with `->` for `this->x_`.

### `const` qualifier
- Prefix on a type: `const T`. New rule `rule_const_qualified_type`
  matches `[Keyword(const), Type]` → `QualifiedType(Const, T)`.
  Accepted everywhere a `Type` was accepted (param positions, var
  decls, return types, references).
- Suffix on a member function: `void f() const;` and `void f() const { … }`
  — handled in the method rules above.
- Suffix on a type (`T const`) deferred (uncommon style, mostly
  cosmetic; will fold in when needed).

### Default arguments
- Parameter shape extends: `Type NameRef [= Expr]`. The init expr
  attaches as the `ParamDecl`'s third child. Param-list rule grows
  the per-pair recogniser; rest of the system unaffected.

### Member-initializer list
- After the ctor's parens and before its body block:
  `: name(args) [, name(args)]*`. New AST kinds `MemInitList`
  containing `MemInit(name, ArgList)` children.

## Out of scope (later)

- `static` members (separate small step).
- `virtual` / `override` / `final` / pure-virtual `= 0` — own step
  for virtual dispatch.
- Operator overloading and `operator T()` conversion functions —
  own step (parser needs an `OperatorId` shape).
- `friend` declarations.
- Multiple inheritance, virtual base classes.
- `mutable` member modifier.
- `T const` (suffix const) and `volatile` / `constexpr` / `consteval`
  on members.
- Braced-init-list syntax `{1, 2}` for ctor calls / aggregate init.
- Member access without explicit `this->` (implicit member lookup) —
  resolver work for step 8 once template scaffolding lands.
- Pseudo-destructor expressions `Foo::~Foo`.
- Type-id grammar inside `sizeof` / `decltype` / cast.

## New AST kinds

- `ClassDecl`, `ClassBody` (replacing `StructDecl`/`StructBody`).
  `keyword_id` records `class` vs `struct`.
- `BaseSpecList`, `BaseSpec`.
- `AccessSpec`.
- `MethodDecl`. (Definitions reuse `FuncDef` with a flag/child.)
- `CtorDecl`, `CtorDef`, `DtorDecl`, `DtorDef`.
- `MemInitList`, `MemInit`.
- `ReferenceType`.
- `ThisExpr`.
- `QualifiedType` (for prefix `const T`; payload says which
  qualifier).

## New rules (priority order, high → low)

After the existing structural / leaf rules:

1. `qualified-type-const` — `[Keyword(const), Type]` → `QualifiedType`.
   Fires above pointer-type so `const T *` parses as `Pointer(Const T)`.
2. `reference-type` — analog of pointer-type, for `T&`.
3. `this-expr` — `Keyword(this)` (leaf) → `ThisExpr`.
4. `access-spec` — `[Keyword(public|private|protected), :]` inside
   `ClassBody` → `AccessSpec`. Disambiguates the `:` from ternary,
   inheritance, init-list (each of those has different left context).
5. `base-spec-list` — between `[Keyword(class|struct), NameRef]` and
   the body Block, recognise `[:, access?, Name(s)…]`. Emits
   `BaseSpecList`. Treated as an optional fourth element by the
   class-decl rule.
6. `mem-init-list` — after ctor's `[NameRef, ParenGroup]` (or
   `[QualifiedName, ParenGroup]`): a leading `:` followed by
   comma-separated `Name(args)` pairs. Output `MemInitList`.
7. `method-decl` / `method-def` — inside `ClassBody`:
   `[Type, NameRef, ParenGroup, const?, ;]` and `[Type, NameRef, ParenGroup, const?, Block]`.
8. `ctor-decl` / `ctor-def` — inside `ClassBody`:
   `[NameRef, ParenGroup, ;]` and `[NameRef, ParenGroup, MemInitList?, Block]`.
9. `dtor-decl` / `dtor-def` — inside `ClassBody`:
   `[~, NameRef, ParenGroup, ;]` / `[~, NameRef, ParenGroup, Block]`.
10. Extend `func-def` to accept `QualifiedName` in the name slot and
    optional `const` qualifier. This handles all out-of-line
    definitions (methods, ctors via `Foo::Foo`, dtors via `Foo::~Foo`).
11. Extend `param-list` per-pair recogniser to accept `[Type, NameRef, =, Expr]`.

## Rule ordering considerations

- `qualified-type-const` runs ahead of `pointer-type` so the latter
  sees `const T` already wrapped.
- `access-spec` is **above** the existing label-style usages of `:`,
  but we don't have label statements (`goto`, switch-case
  labels) yet — no conflict for now. Document so the future
  step-with-labels can think about it.
- `mem-init-list` must fire **after** `paren-group` (parens around
  init expressions need to form) and **before** `ctor-def` consumes
  the whole shape.
- `method-decl` / `method-def` parent-guard on `ClassBody` keeps them
  from misfiring in function bodies or namespaces.

## Risks

**R1. `:` overloading.** The colon now means: ternary middle, label
end (future), inheritance start, mem-init-list start, access-spec
end, and bitfield separator (deferred). We rely entirely on left
context to disambiguate. Audit pattern: every rule that consumes `:`
must check its left sibling kind and its parent kind. Risk realised
if we accidentally match an inheritance `:` inside a function body
or vice versa.

**R2. Constructor decl pattern `[NameRef, ParenGroup, ;]` is
generic.** Same shape as a no-return-type function call statement
(`f();`) or a typed declaration that lost its type. The parent-kind
guard (`ClassBody` only) is what saves us. Outside ClassBody, the
same shape stays as an `ExprStmt(CallExpr)`. Verify with a test that
has both shapes adjacent.

**R3. Out-of-line definitions extend `func-def` ambitiously.** The
existing `func-def` rule consumed `[BuiltinType, NameRef, ParenGroup,
Block]`. Adding `QualifiedName` in the name slot and `const` between
parens and body widens the pattern significantly. Worry: it may now
fire on shapes it shouldn't (e.g., a stray sequence at file scope).
Mitigations: keep the parent guard tight (`is_decl_scope_kind`), and
require the `ParenGroup` to be the function-shape (empty or holding a
ParamList/single Expr), not an ArbitraryExpr context.

**R4. `Foo::~Foo` shape.** Out-of-line dtor definitions look like
`Foo::~Foo() {}`. After leaves the token stream has
`[NameRef(Foo), ::, ~, NameRef(Foo), ParenGroup, Block]`. The `::`
between NameRef and `~` is the new pattern — `qualified-name`
currently expects `[NameRef|QN, ::, NameRef]`. Two options: extend
the qualified-name rule to also accept `[NameRef|QN, ::, ~, NameRef]`
producing a special `QualifiedName` variant, OR add a separate
`OutOfLineDtorName` rule. Defer this peculiar form (see Out of scope)
unless we hit a target that needs it; ordinary inline dtors and
out-of-line method/ctor cover most of our use cases.

**R5. Renames.** `StructDecl` → `ClassDecl`, `StructBody` →
`ClassBody`. Test goldens that mention these need updating. Risk
sized at "5 minutes of grep + edit"; tracked as part of the step.

**R6. Termination.** Every new rule consumes >0 children and produces
1, with parent-kind guards. No new self-match opportunities. The
fixpoint property remains.

## Semantic-layer impact

- **Scope build**: `ClassDecl` produces a `Scope{kind=Class}` (we
  already do this for struct). Fields, methods, ctors, dtors land in
  it. AccessSpec entries are noted but don't change scope (yet).
- **Out-of-line method binding**: deferred — for step 7 we just
  *parse* out-of-line definitions; semantics ignores them. Binding to
  the in-class declaration is a step-8 semantic check.
- **`this` resolution**: a `ThisExpr` carries no extra information at
  parse time. In step 8 lookup, when inside a method's scope, the
  resolver can substitute `this->x_` for bare `x_` (implicit member
  access). For step 7 we only parse `this->...` explicitly.
- **References as types**: scope builder treats `ReferenceType` like
  `PointerType` — irrelevant to lookup, recorded as the variable's
  type.
- **`const` qualifier**: treated like ReferenceType — recorded,
  ignored by lookup.
- **Default arguments**: the init Expr lives under the ParamDecl;
  semantics ignores it for now. Overload resolution will care later.

## Test coverage

Under `tests/unit/parser/`:

- `class_basic.in` — target (1).
- `out_of_line_methods.in` — target (2).
- `references_basic.in` — target (3) without inheritance.
- `inheritance_basic.in` — target (4).
- `default_args.in` — target (5).
- `const_method.in` — focused: a single class with one `const` method.
- `dtor_basic.in` — focused: inline + out-of-line dtor.
- `meminit_list.in` — focused: ctor body with init list.
- `target_step7.in` — the four targets above as one program.

Under `tests/unit/symbols/`:

- `symbols_class_members.in` — verifies class scope contains
  Methods, Variables (fields), CtorDecl, DtorDecl entries.

Under `tests/unit/resolved_ast/`:

- One regression test: an Ambiguous inside a method body resolves
  correctly via the method's scope chain (proves the scope cursor
  walks through Class scope properly).

## Exit criteria

- [x] All new goldens written and passing.
- [x] StructDecl → ClassDecl rename complete; affected goldens
      updated.
- [x] No regressions: 259 → 273 (14 new tests; 259 originals
      unchanged).
- [x] This file updated with a Step-7-results section.
- [x] Decision recorded: **extend to step 8** (`static` / `virtual`
      family, or templates scaffolding — pick when we run a stress
      test on a real C++ file).

---

## Step 7 results

14 new tests, 273/273 passing, no regressions. Every checklist item
from the in-scope list landed. The architecture absorbed everything
without a paradigm shift — the rule-rewriting + ambiguity-as-data
model continues to scale.

### What needed un-planned mid-flight work

**Block → ClassBody must classify at creation time.** The original
plan implicitly assumed that `class-decl` could rename `Block` to
`ClassBody` after the body's contents reduced. In practice the
driver's post-order recursion let `func-call` fire on `Foo();` inside
the still-`Block` body *before* `class-decl` could re-classify it,
turning a constructor declaration into a `CallExpr`. The fix:
`rule_block` now looks at its left context (`[class/struct, NameRef,
…]`, possibly with intervening inheritance shape) and produces
`ClassBody` directly when warranted. The eventual `rule_class_decl`
then expects the `ClassBody` rather than a `Block`. Cleaner overall.

**`at_member_decl_start` left-context helper.** Without it,
`ctor-decl` matched the *name slot* of `int read();` (treating `read`
as a ctor named "read"). Pattern: a member-shape rule that doesn't
have a Type prefix (ctor, dtor) must check that nothing Type-shaped
sits to its left.

**dtor-decl priority and the `~` peek.** Because `ctor-decl` also
matches `[NameRef, ParenGroup, ;]`, it would greedily consume the
name of a dtor after `~` had been skipped. Two guards together fix
it: dtor rules run *before* ctor rules in priority, **and**
`at_member_decl_start` returns false when the immediately-preceding
sibling is `~`.

**`mem-init-list` must precede `func-call`.** An init entry
`x_(arg)` has the exact shape of a function call. If `func-call`
fires first, the `name+args` split is lost inside a `CallExpr` and
`mem-init-list` can't recover. Moved mem-init-list to the priority
slot just before func-call.

**Reading args through both `ParenGroup` and `ParenExpr`.** Once we
got the priorities right, `paren-expr` still fires before mem-init
extracts args (it's an early structural rule), so `name(x)` shows up
to mem-init-list as `[NameRef, ParenExpr]`. The rule accepts both
shapes and unwraps consistently into an ArgList. The empty / multi-
arg cases stay as ParenGroup and are handled in the same code path.

**`is_type_kind` widened.** Pointer-type and reference-type used to
accept only `BuiltinType | NameRef`. With QualifiedName and
QualifiedType joining the family (and `const T` wrapping arbitrary
inner types), it was simpler to delegate to the central
`is_type_kind` helper everywhere and let it grow with the system.

### Deliberately deferred

- **Out-of-line dtor `Point::~Point() {}`.** The `[NameRef, ::, ~,
  NameRef]` shape doesn't match `qualified-name` (which expects
  `[NameRef, ::, NameRef]`). Real C++ uses this form; we'll need a
  variant rule. Removed from `target_step7.in` and left for a focused
  follow-up.
- **`static`, `virtual`, `override`, `final`.** Own step.
- **Operator overloading, conversion operators, friend.** Own steps.
- **Multiple inheritance and `BaseSpecList`.** Single base only;
  comma-separated bases will need a wrapper node.
- **Implicit member access (bare `x_` inside a method).** Today only
  `this->x_` works. Implicit `x_ → this->x_` is a resolver job that
  pairs with proper class-scope lookup.
- **Binding out-of-line definitions to in-class declarations.**
  Currently `scope_builder` skips out-of-line FuncDef whose name is a
  `QualifiedName` — it doesn't add a new declaration, but doesn't
  cross-link to the in-class one either. A step-8 semantic pass will
  do that.

### Two-line summary

The rewriting model handled the full breadth of "C with classes"
without surprises beyond the timing fix in `rule_block` and the small
member-decl-start guard. Trees stay readable; the dump for
`target_step7.in` has zero loose `TokenPunct` / `TokenKw` nodes;
class scope contains member declarations after `scope_builder` was
extended to recognise FuncDecl / CtorDecl / DtorDecl / CtorDef /
DtorDef. Ready for the next step.

## Notes on what we can prune

The plan above is the *maximum reasonable scope* for one step. If
you'd rather slice this finer, the natural cut points are:

- **Drop inheritance** — defer target (4). Saves `BaseSpecList` /
  `BaseSpec`, one rule, and the inheritance-`:` ambiguity entirely.
- **Drop out-of-line definitions** — defer target (2). Keeps the
  step focused on in-class shapes only.
- **Drop default arguments** — defer target (5). Tiny scope but
  modular.
- **Drop references** — defer target (3). Removes `ReferenceType`
  and one rule. (Cost: `vector<T>&` and similar will block templates
  later, so probably keep.)
- **Drop dtor** — keep ctor only. Saves two rules, one node-kind
  pair.

I'd recommend keeping the full scope: each piece is small in
isolation and the integration is what we want to validate. But if
the line count looks too aggressive, we can carve and revisit.
