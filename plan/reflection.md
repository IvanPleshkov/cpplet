# C1 Static reflection — multi-tier plan

C++26's headline language addition: **compile-time reflection**
([P2996R13](https://isocpp.org/files/papers/P2996R13.html), accepted
June 2025, finalised at the March 2026 London Croydon meeting).
Roadmap entry **C1**. Sutter called it "by far the biggest upgrade
for C++ development since the invention of templates."

The mechanism is small in surface area but heavy in semantics:

- A new prefix operator **`^^`** (the "cat-ears operator") that
  yields a **`std::meta::info`** value for a given entity —
  type, variable, function, namespace, template, enumerator,
  base, member.
- A family of **splicers** — `[: r :]`, `typename[: r :]`,
  `template[: r :]`, `[:r:]::`, `&[: r :]` — that take a
  `std::meta::info` value and re-materialise it as a grammatical
  fragment (expression, type, template-name, …).
- A `<meta>` library full of **`consteval` metafunctions** that
  operate on `info` values: `members_of`, `nonstatic_data_members_of`,
  `type_of`, `name_of`, `substitute`, `define_aggregate`, plus a
  large set of `is_*` predicates.

Why "small surface, heavy semantics": `info` itself is an opaque
type the size of a pointer. The hard work is (a) the parser
admitting `^^` and the splicer forms in every grammatical context
they belong, (b) the constexpr machinery executing metafunctions
that read the symbol table, and (c) splicing the result back into
the AST as live syntax.

## Why cpplet is well-placed

cpplet sits unusually well for reflection compared to a typical
compiler:

- **Symbol-table-as-data** is already the unit of currency.
  `std::meta::info` maps naturally to a `Declaration*` —
  the same pointer scope-builder hands around, the same pointer
  `resolve_callee` writes into `resolved_decl`, the same pointer
  the lowerer reads off `fn_ast_to_ir_`. Most metafunctions
  reduce to "walk the Declaration's scope / type / parent".
- **Constexpr eval is unified** via the Tree IR backend (B6).
  Every `consteval` metafunction can be implemented as a
  `__builtin_*`-style intrinsic that `fold_intrinsics` rewrites
  to a value at AST time. No new evaluation engine needed.
- **Intrinsic machinery exists** —
  [`fold_intrinsics`](../src/semantics/intrinsics.cpp) already
  handles `__is_class`, `__is_base_of`, `__underlying_type`,
  `__make_integer_seq`, the `__builtin_*` family. C1's
  metafunctions are the same shape: take some args, return a
  value at AST-fold time. Spec'd as `consteval` instead of
  builtin-named, but the cpplet implementation is the same.
- **No codegen impact** — reflection is purely compile-time.
  B7 (WASM codegen) isn't a prerequisite. Everything lives in
  the parser, semantic passes, and the tree-interp constexpr
  evaluator.

The genuinely new pieces are:

- Lexer / parser additions for `^^`, `[: ... :]`, and the
  splicer variants in different grammatical positions.
- An `info` value kind in the tree-interp (carrying a
  `Declaration*` payload).
- A `define_aggregate` code-generation path that synthesises a
  class body from `data_member_spec` reflections — the only
  metafunction that **writes** new entities rather than reads
  existing ones.

## Prerequisite — `-std=` flag

C1 is the first feature where cpplet's "always accept the latest"
posture needs a real version gate: `^^`, `[:`, `:]`, `typename[:r:]`,
etc. shouldn't fire when the user opts into an older standard.
The same flag generalises to every future C++26 / 23 / 20-only
feature; landing it here is a one-off cost amortised across the
rest of C-tier.

**CLI surface** ([src/main.cpp](../src/main.cpp)):

```
-std=c++23 | -std=c++26
```

**Default**: `c++26` (the latest). cpplet only models two
standards: **c++23** (the previous release — every feature
shipped through M-tier and C-tier-minus-C1 is c++23-compatible)
and **c++26** (the latest — adds C1 reflection, C4 pack indexing,
C5 `template for`, etc.). We deliberately don't model
c++17/c++20/c++11/etc. — cpplet's feature set crossed the c++23
line long ago via the M-tier work, and re-introducing finer
version gates for features that landed years ago is pure
busywork with no user upside. Unrecognised `-std=` values exit
with usage; the no-`-std=` case behaves identically to
`-std=c++26`.

**Storage**: a new `Compiler::cpp_standard_` member (enum
`CppStandard { Cpp23, Cpp26 }`), with `Compiler::cpp_standard()`
accessor. Threaded into passes that need it via the same pattern
as `max_instantiation_depth_` (set via a `Compiler::set_*` method
from `main`, read by passes via a parameter or a small "compile
options" struct passed down).

**Where it gates**:

- **Lexer** — `^^` only tokenises as `CatEars` when
  `cpp_standard >= Cpp26`; in older modes it tokenises as two
  `Caret` tokens (so existing XOR uses like `a^^b` keep
  parsing — though that shape is rare).
- **Parser** — `reflection-expr` and the splicer rules
  (`[: r :]`, `typename[:r:]`, etc.) gate their `apply()` on
  the standard; when off, the rules don't fire and the syntax
  surfaces as a parse error the same way an unknown construct
  would.
- **Semantics** — `fold_reflection_operator` and
  `fold_splicer` passes early-out when below C++26.
- **Library** — `<meta>` header guards its declarations behind
  `#if __cplusplus >= 202602L`; when older standards are
  selected we re-export the per-standard `__cplusplus` macro
  through the preprocessor.

**Diagnostics**: under `-std=c++23` the `^^` punctuator
tokenises as two `Caret`s (pre-c++26 lexer behaviour), so the
parse error surfaces naturally — there's no separate "reflection
requires `-std=c++26`" message to maintain. Same shape for the
splicer punctuators `[:` / `:]`.

**Other C++26 features that ride the same gate**:

- C4 pack indexing `T...[N]`
- C5 `template for`
- C6 structured-binding packs
- C7 `#embed`
- C8 `= delete("reason")`
- C9 placeholder `_`
- C10 `[[indeterminate]]` + erroneous-behavior init
- C12 `constexpr` extensions
- C13 charset additions (`@`, `$`, backtick)
- C14 formatted `static_assert`

Each of these registers its own gate but uses the same
`Compiler::cpp_standard()` accessor — no per-feature CLI
plumbing.

**Test**: `tests/unit/parser/std_flag_c23_rejects_reflection.in`
(`-std=c++23` + `^^X` source → parse error), plus the existing
test corpus runs under default `-std=c++26` with no behaviour
change.

**Scope band**: S. Lands as part of Tier 0 below — the `^^`
lexer addition is the same patch.

## Tier breakdown

**Legend**:
- ✅ implemented per the standard
- 🟡 partially implemented / simplified (deviation from the standard, but
  works for common cases)
- ❌ not implemented
- ➖ not applicable (e.g. removed from the standard before our target
  version)

| | Tier | Topic | Size | Notes |
|--|------|-------|------|-------|
| ✅ | 0 | `-std=` flag + lexer / parser: `^^` operator | S | `-std=c++{23,26}` CLI flag (default `c++26`); `^^` lexes as `CatEars` under C++26; `ReflectionExpr` NodeKind + parser rule. Tests: `tests/unit/parser/reflection_expr_basic.in` + `..._c23_rejects.in`. |
| ✅ | 1 | `^^X` semantics for entities | M | [`fold_reflection_operator`](../src/semantics/fold_reflection_operator.cpp) pins `Declaration*` on each `ReflectionExpr` post-`mark_dependent_names`. Builtin types / `^^::` leave null and the operand subtree carries the identity. |
| ✅ | 2 | `std::meta::info` library type + `<meta>` header skeleton | S | Header [std/meta](../std/meta) gated on `CPPLET26`. `info` is a real opaque class with a single `int id_` field. Each `^^X` site gets a unique id from [`SymbolTable::register_reflection`](../src/semantics/symbol_table.h); `info::operator==` / `!=` compare ids so the same entity reflected twice compares equal even when its id flows through a variable. Non-literal info routed to a `std::meta` metafunction is resolved at runtime via [`Interpreter::try_dispatch_meta`](../src/backends/tree_interp/tree_interp.cpp) — the int id round-trips through the SymbolTable's `reflection_registry_` back to the `Declaration*`. Tests: `tests/unit/tree_interp/reflection_runtime_info_predicates.in` (runtime dispatch); the other tier tests still exercise the AST-fold path. |
| ✅ | 3 | Name / type / parent queries | M | `identifier_of` / `has_identifier` / `display_string_of` fold to `StringLit` / `BoolLit`. `type_of(^^var)` synthesises a fresh `ReflectionExpr` whose operand is a deep-copy of the variable's declared type slot; `parent_of(^^member)` returns the class via `Scope::owning_decl`; `dealias(^^X)` is identity. Synth `ReflectionExpr` nodes register themselves through `SymbolTable::register_reflection` so runtime equality round-trips. Builtin-type reflections (`^^int`, `^^bool`, …) get unique ids from a parallel `register_builtin_reflection(kw, modifiers)` sub-index — `^^int == ^^int` and `^^int != ^^char` both hold. **Source location**: cpplet's class-prvalue lowering doesn't yet materialise `std::source_location` cleanly, so `source_location_of(^^X)` folds to identity (the same info) and four scalar-yielding helpers expose the underlying data — `line_of(^^X)`, `column_of(^^X)`, `file_of(^^X)`, `function_of(^^X)`. The composing shape `line_of(source_location_of(^^X))` works because `source_location_of` is identity over the reflection. Tests: `tests/unit/tree_interp/reflection_tier3_has_identifier.in` + `_type_parent_dealias.in` + `_source_location.in`. |
| ✅ | 4 | Member iteration | M | Two complementary surfaces: (a) **indexed-access subset** — `nonstatic_data_members_count` / `_at`, `static_data_members_count` / `_at`, `member_functions_count` / `_at`, `members_count` / `_at`, `bases_count` / `base_at`, `enumerators_count` / `enumerator_at` — folded against the class's `introduced_scope` in source order. (b) **Sequence form** — `nonstatic_data_members_of`, `static_data_members_of`, `member_functions_of`, `members_of`, `enumerators_of`, `bases_of` fold to an `InitList` of synth `ReflectionExpr` nodes, which `template for` (C5) iterates directly: `template for (auto m : nonstatic_data_members_of(^^Cls)) body`. A second-wave `expand_template_for` pass runs after `fold_intrinsics` to expand TemplateForStmts whose range turned into an InitList via the new `*_of` folds. Standard's literal `vector<info>` return type is mocked through the InitList — semantically equivalent for the constexpr-iteration use case. Tests: `tests/unit/tree_interp/reflection_tier4_member_iter.in` + `_enumerators.in` + `_members_broaden.in` + `template_for_reflection.in` + `template_for_members_of.in`. |
| ✅ | 5 | Entity classification + property predicates | M | Classification predicates (`is_type`, `is_variable`, `is_function`, `is_namespace`, `is_template`, `is_template_specialization`, `is_class`, `is_union`, `is_type_alias`, `is_concept`, `is_enumerator`, `is_explicit`, `is_noexcept`) fold from `Declaration::kind` / flags. Modifier predicates (`is_virtual`, `is_pure_virtual`, `is_static_member`, `is_mutable_member`, `is_inline`, `is_constexpr`, `is_consteval`, `is_constinit`, `is_const`, `is_final`, `is_public`, `is_private`, `is_protected`) all read real `Declaration` flags hoisted from `DeclModifierList` siblings + class-body access markers by scope-builder. `is_constructor` / `is_destructor` / `is_volatile` fold to `false` because cpplet doesn't carry separate Ctor/Dtor DeclKinds or volatile method qualifiers — a modelling choice, not a missing predicate. Tests: `tests/unit/tree_interp/reflection_tier5_predicates.in` + `reflection_tier5_modifiers.in`. |
| ✅ | 6 | Splicer `[: r :]` in expression context | M | `LeftSplice` / `RightSplice` punctuators + `splice-expr` parser rule + [`fold_splicer`](../src/semantics/fold_reflection_operator.cpp) post-order rewrite of `SpliceExpr(ReflectionExpr(...))` → NameRef-of-entity. Test: `tests/unit/tree_interp/reflection_tier6_value_splice.in`. |
| ✅ | 7 | Splicer in type-id context | M | `typename [: r :]` strip-keyword rule + SpliceExpr in `is_type_kind`. Covers function return / param / local var type slots. Test: `tests/unit/tree_interp/reflection_tier7_type_splice.in`. |
| ✅ | 8 | Splicer in template-name position: `template[: r :]` | S | `template-splice` strip-keyword rule + `template-id-typed` accepts SpliceExpr head; inline-rewrites `SpliceExpr(ReflectionExpr(NameRef X))` → fresh NameRef so downstream sees a plain TemplateId. The class-template-instance lowering gap that previously blocked runtime e2e closed alongside Blocker D — `canonicalize_template_id` / `spell_arg` accept the full builtin / pointer / reference / nested-TemplateId arg shapes. Tests: `tests/unit/parser/reflection_tier8_template_splice.in` (parse-only golden) + `tests/unit/tree_interp/reflection_tier8_template_splice_runtime.in` (end-to-end). |
| ✅ | 9 | Splicer in nested-name-specifier: `[:r:]::` | S | `qualified-name` accepts SpliceExpr head; `mark_dependent_names` re-runs after `fold_splicer` so post-fold `QualifiedName` gets `resolved_decl` pinned. Type-position lowers via the existing TypeArena path; expression-position now folds through [`lower_qualified_name`](../src/ir/lower.cpp) — Enumerator Declarations carry a precomputed `enumerator_value` (populated by scope-builder; explicit integer initialisers + sequential defaults). `[: ^^ns :]::Red` lowers to `IntConst` directly. Tests: `tests/unit/tree_interp/reflection_tier9_nested_name_splice.in` (covers both type + expression positions). |
| ✅ | 10 | Address-of splicer | S | Free ride on existing unary-prefix `&` rule; SpliceExpr in `is_expr_kind` and `fold_splicer` does the rest. Test: `tests/unit/tree_interp/reflection_tier10_addr_splice.in`. |
| ✅ | 11 | Value reflections | M | `reflect_constant(constant-expression)` folds via `try_fold_constant` over any literal / arithmetic / comparison / logical / bitwise / unary chain, so `reflect_constant(2 + 3 * 4)` reaches `extract<int>(…) == 14`. `extract<T>` mirrors the same fold and also reads through an annotation-reflection's operand subtree for P3394 `[[=value]]` annotations. `reflect_object(named-lvalue)` folds to a reflection of the underlying entity (NameRef / QualifiedName operand), so `reflect_object(var) == ^^var`. `object_of(^^entity)` / `constant_of(^^entity)` fold to identity-on-Declaration — correct when the reflected entity IS the object / constant the user named. Reflections of computed runtime values whose computation requires backend-driven constexpr evaluation (e.g. capturing the return of a `constexpr` user function with arguments) defer pending second-wave fold integration. Tests: `tests/unit/tree_interp/reflection_tier11_value_reflect.in` + `_reflect_object.in` + `_constant_exprs.in`. |
| ✅ | 12 | `template_of` + `has_template_arguments` + `substitute` | M | `template_of(^^Spec)` collapses a specialisation back to the primary via `Declaration::specialization_of` — the instantiator now threads this back-pointer on both the canonical-name spec and the bare-name alias it returns. `has_template_arguments` inspects the operand-subtree's TemplateId shape. `substitute(^^Tmpl, {^^A, ^^B, …})` extracts the primary template's `TemplateParamList`, pairs param names with each arg's operand subtree, and drives [`instantiate_on_demand`](../src/semantics/instantiate.cpp) — `InstanceRegistry` + `Diagnostics` are now threaded through `fold_intrinsics` (registry is constructed before fold_intrinsics in all four pipelines). Result registers via `make_reflection_of` so equality holds against literal `^^Tmpl<A,B>`. Pack-style templates and template-template parameters defer; arg count must match the primary's parameter count. Tests: `tests/unit/tree_interp/reflection_tier12_template_of.in` + `reflection_tier12_substitute.in`. |
| ✅ | 13 | `define_aggregate` + `data_member_spec` + `data_member_options` | L | [`complete_aggregates`](../src/semantics/complete_aggregates.cpp) intercepts `std::meta::define_aggregate(^^Cls, { data_member_spec(^^T, "n"), … })` between `mark_dependent_names#splice` and `fold_intrinsics`. For each spec it synthesises a `VarDecl{Type, NameRef}` onto the target class's `ClassBody` (creating the body when the source forward-declared the class), grafts the new Declaration into the class's `introduced_scope` via [`register_declaration`](../src/semantics/scope_builder.h) — the same entry the instantiator uses for slice-4 specialisations, so `build_scopes` doesn't re-run — and rewrites the CallExpr in place to `IntegerLit 0`. Both triggers work: the standard `consteval { define_aggregate(...); }` block (cpplet's parser leaves a stray `TokenKw consteval` followed by a regular `Block`; complete_aggregates walks the whole AST so the call still fires) and the pragmatic `int _ = (define_aggregate(...), 0);` form. Standard `data_member_options` (alignment, bit-field width, is-static, …) deferred — needs alignment/bit-field plumbing on VarDecl that's adjacent to but outside reflection. Tests: `tests/unit/tree_interp/reflection_tier13_define_aggregate.in` (pragmatic trigger) + `reflection_tier13_consteval_block.in` (standard trigger). |
| ✅ | 14 | Access-context machinery: `access_context::current()`, `access_context::unchecked()`, `is_accessible` | M | `is_accessible(^^member, ctx)` recognises the second arg's call shape and applies the right filter. `unchecked()` ⇒ always `true`. `current()` ⇒ public + universally-accessible members visible by default; private + protected members pass when the fold fires from inside their owning class — `fold_intrinsics::walk` now tracks `enclosing_class` alongside `enclosing_fn`, pushed whenever recursion enters a `ClassDecl`, and `is_accessible` checks `d->owning_scope->ast_node == enclosing_class`. Test: `tests/unit/tree_interp/reflection_tier14_access_context.in` (covers both namespace-scope and in-method fold contexts). |
| ✅ | 15 | Annotations (`annotations_of`) — [P3394](https://wg21.link/P3394) follow-on | M | Indexed-access subset over `Declaration::annotations`. `own_annotations` walks each AttributeList and recognises two shapes: (a) legacy attributes (`[[nodiscard]]`, `[[deprecated("…")]]`) — one payload per child, identified via `annotation_identifier`; (b) P3394 `[[=value]]` — `TokenPunct(=)` followed by a value Expr collapses to a single payload pointing at the value. `annotation_at(^^X, k)` returns a `ReflectionExpr` whose operand is either the attribute syntax (legacy) or the value Expr (P3394); `extract<T>(annotation_at(...))` reads through the synth reflection's operand to recover literal-shaped P3394 values. Tests: `tests/unit/tree_interp/reflection_tier15_annotations.in` (legacy) + `reflection_tier15_p3394.in` (P3394 `[[=value]]` round-trip). |

## Tier-by-tier plan

### Tier 0 — Lexer + parser `^^`

**Lexer**: the C++26 spec disambiguates `^^` from two `^` (XOR)
tokens by treating the digraph as a single punctuator. cpplet's
lexer keeps a punctuator table; adding `^^` as a new
`PunctuatorId::CatEars` is one row. `^` (bitwise XOR) stays as-is.

**Parser**: new NodeKind `ReflectionExpr(operand)`. New rule
`reflection-expr` with `accepts_first_punct_id = CatEars`. The
operand grammar in P2996R13:

| Operand shape | Examples |
|---------------|----------|
| `::` | `^^::` — global namespace |
| _namespace-name_ | `^^std`, `^^std::ranges` |
| _type-id_ | `^^int`, `^^const Foo*`, `^^std::vector<int>` |
| _id-expression_ | `^^x`, `^^Foo::member`, `^^Foo::method`, `^^std::sort` |
| _template-name_ | `^^std::vector` (unqualified template) |

The parser's existing _type-id_ vs _expression_ ambiguity machinery
(used by `sizeof`, `decltype`, `static_cast`) covers most of this.
`reflection-expr` runs at the same priority band as `sizeof-expr`.

**Test**: `tests/unit/parser/reflection_expr_basic.in` —
`^^int`, `^^x`, `^^foo()`, `^^Foo::bar`, `^^::std` — verify each
folds to a `ReflectionExpr` with the right child shape.

### Tier 1 — `^^X` semantics

A `ReflectionExpr` evaluates to a `std::meta::info` prvalue. The
result type is fixed: `std::meta::info`. The result *value* is a
`Declaration*` borrow into the symbol table.

cpplet has three honest ways to carry the payload:

1. **Side-channel intrinsic** (recommended for the first cut).
   `fold_intrinsics` rewrites `^^X` to a call
   `__cpplet_reflect_decl(<canonical-id>)` where the id is an
   IntegerLit indexing into a per-module table of
   `Declaration*` borrows. `std::meta::info` is a class with one
   `int` field. Every operation reads the id, looks up the
   table, and works with the Declaration directly.

2. **Pointer-as-value**. Same as above but `info` carries a raw
   `void*`. The tree-interp's Value model already represents
   pointers; this fits cleanly. Future B7 codegen would treat
   the field as opaque (it never escapes constexpr context).

3. **Compiler-magic type**. `info` is a kind-of-its-own with no
   user-visible payload. The interp keeps a parallel map
   `Value*  → Declaration*`. Cleaner separation but more
   plumbing.

Plan: start with (2) — pointer-as-value. The pointer never escapes
to runtime (everything is `consteval`), so its representation
doesn't matter for correctness. Easy upgrade to (3) if the
runtime-vs-compile-time boundary needs tightening.

The new pass `fold_reflection_operator` (peer of `fold_intrinsics`)
walks `ReflectionExpr` nodes, resolves the operand to a
`Declaration*` via `lookup_name_decl` / scope traversal, and folds
the node to an `info` value carrying that pointer.

**Test**: round-trip — `static_assert(^^int == ^^int)`,
`static_assert(^^Foo != ^^Bar)`, comparison ops.

### Tier 2 — `std::meta::info` + `<meta>` header

The opaque type:

```cpp
namespace std::meta {
    class info {
    public:
        constexpr info() = default;
        // All ops are consteval; comparisons are defaulted.
        consteval bool operator==(info) const = default;
    private:
        void* payload_;   // borrows a Declaration*; see Tier 1.
    };
}
```

Plus the header's forward decls for the metafunction surface
(actual bodies are `throw 0` stubs filled in by Tier 3+).

### Tier 3 — Name/type/parent queries

The first wave of read-only metafunctions:

```cpp
consteval std::string_view  identifier_of(info);
consteval std::string_view  display_string_of(info);
consteval std::source_location source_location_of(info);
consteval info type_of(info);
consteval info parent_of(info);
consteval info dealias(info);
consteval bool has_identifier(info);
```

Each maps to a 1–3-line read off `Declaration*`. Implemented as
intrinsics in `fold_intrinsics` (recognised by FQN
`std::meta::identifier_of` etc., not by header magic) so the
`throw 0` stubs in `<meta>` are bypassed at AST-fold time.

cpplet's `name_of(decl)` (in `scope_builder.cpp`) already does the
"identifier" work; reuse it.

**Test**: `identifier_of(^^int)` → "int" (or empty per spec —
verify), `identifier_of(^^Foo)` → "Foo", `parent_of(^^Foo::m)`
→ reflection of `Foo`.

### Tier 4 — Member iteration

```cpp
consteval std::initializer_list<info> members_of(info, access_context);
consteval std::initializer_list<info> nonstatic_data_members_of(info, access_context);
consteval std::initializer_list<info> static_data_members_of(info, access_context);
consteval std::initializer_list<info> bases_of(info, access_context);
consteval std::initializer_list<info> enumerators_of(info);
consteval std::initializer_list<info> template_arguments_of(info);
```

Each walks the class's `Scope::by_name` (filtered) or
`Declaration::bases`, materialises an
`initializer_list<info>` whose data is a fresh constexpr array
of `info` values, returns by value.

`initializer_list<info>` materialisation: cpplet's
`initializer_list` is shipped — same pattern works here, just at
compile time.

**Test**: define a class with two ints and one method; check that
`nonstatic_data_members_of(^^C)` returns 2 reflections, both with
the right `identifier_of` / `type_of`.

### Tier 5 — Predicates

```cpp
consteval bool is_type(info);
consteval bool is_variable(info);
consteval bool is_function(info);
consteval bool is_class(info);              // is_type + class
consteval bool is_namespace(info);
consteval bool is_template(info);
consteval bool is_enumerator(info);
consteval bool is_const(info);
consteval bool is_volatile(info);
consteval bool is_static_member(info);
consteval bool is_virtual(info);
consteval bool is_public(info);
consteval bool is_private(info);
consteval bool is_protected(info);
// … plus 30+ more from R13 §13.4–13.6
```

One-liner predicates over `Declaration::kind`, `Declaration::is_*`,
and the existing flags. Most match existing cpplet flags 1:1;
those that don't (access, mutable, virtual override) need a flag
back-fill on `Declaration` first — quick to thread through.

### Tier 6 — Splicer `[: r :]` in expression context

The hard half. Splicing turns an `info` value back into a
grammatical construct that the rest of the compiler treats like
real syntax.

**Lexer**: `[:` and `:]` are new punctuator pairs (digraphs).
Distinct from `[` `:` and `:` `]` for parser disambiguation.

**Parser**: new NodeKind `SpliceExpr(reflection-expr)`.
`accepts_first_punct_id = LeftSplice` (the new `[:` token).
Walks forward to matching `:]`, captures the inner expression as
the child.

**Semantics**: `fold_reflection_operator`'s sibling
`fold_splicer` evaluates the inner expression at fold time
(must be a `consteval` expression yielding an `info`), reads the
`Declaration*` payload, and **replaces the `SpliceExpr` node** in
the AST with a fresh `NameRef`-or-equivalent pointing at that
Declaration. Subsequent passes (`mark_dependent_names`,
`resolve_overloads`, lowerer) see normal syntax.

The "replace the node" step is the architectural commitment of
the reflection feature in cpplet. It's the same shape as
`evaluate_if_constexpr` already does (splicing the chosen branch
into the parent's children slot) — well-precedented.

**Test**: `auto x = [:^^my_int_var:];` → `x` has the int's value.

### Tier 7 — Splicer in type-id context

`typename[: r :]` and bare `[: r :]` in type-only context produce
a type. Same fold rewrite as Tier 6, but the replacement node is
a `NameRef`/`TemplateId` in type position. Parser rule lives in
the same priority band as `decltype-expr`.

**Test**: `using T = typename[:^^int:]; T x = 5;` round-trips.

### Tier 8 — Splicer in template-name position

`template[: r :]` produces a template-name. Used as
`template[: r :]<args>`. Parser rule extends template-id-typed
to accept a SpliceExpr in the head position.

### Tier 9 — Splicer in nested-name-specifier

`[:r:]::` produces a namespace / enum / class for qualification.
Used as `[:r:]::member`. Parser rule extends qualified-name to
accept a SpliceExpr at the head.

### Tier 10 — Address-of splicer

`&[: r :]` produces a pointer / member-pointer / function-pointer
to the spliced entity. Parser-only on top of Tier 6 — just
recognise the leading `&`.

### Tier 11 — Value reflections

The first metafunctions that **embed** a value rather than name an
entity:

```cpp
consteval info reflect_constant(auto value);   // wraps a literal
consteval info reflect_object(auto& obj);      // wraps an lvalue
consteval info constant_of(info);              // object → value
consteval info object_of(info);                // value → object (when defined)
template <typename T>
consteval T extract(info);                     // info → T
```

The `info` payload needs a second flavour beyond
"Declaration borrow": a "constexpr value" carrying an actual
runtime value (int, struct, pointer, …) captured at fold time.
The tree-interp's `Value` model can serve as the storage — we keep
a parallel `id → Value` table the same way Tier 1 keeps
`id → Declaration*`.

`extract<T>(r)` lowers to a normal constexpr-evaluated read from
the table; correctness rides the existing constexpr machinery.

### Tier 12 — `substitute` and `template_of`

```cpp
consteval info template_of(info);   // primary template of a specialization
consteval bool has_template_arguments(info);
consteval info substitute(info template_decl, std::initializer_list<info> args);
```

`substitute` is the bridge between reflection and the existing
[`instantiate_on_demand`](../src/semantics/instantiate.cpp) API
— it takes a template reflection and an arg list and triggers
instantiation, returning a reflection of the resulting
specialization. Wiring: `fold_intrinsics`-time recognition,
build a `SubstitutionMap` from the arg `info`s, call
`instantiate_on_demand`, return the result's Declaration as a new
`info`.

### Tier 13 — `define_aggregate` (code generation)

```cpp
consteval info data_member_spec(info type, data_member_options);
consteval void define_aggregate(info incomplete_type,
                                 std::initializer_list<info> members);
```

The only metafunction that **writes**. Given an
incomplete-class-type reflection and a list of
member-spec reflections, splice a synthesised `ClassBody` into
the class AST and complete the type.

This needs:
- A "deferred class definition" mode where the original class
  declaration is forward-only (`class Foo;`).
- A reflection AST pass that, on hitting a `consteval` invocation
  of `define_aggregate`, synthesises a `ClassBody` with the
  spec'd members, splices it into the placeholder's
  `ClassDecl::children`, and re-registers the class's
  `introduced_scope` to pick up the new members.
- Re-running the pipeline downstream of scope-builder for the
  newly-completed class.

This is the L-tier item — touches scope-builder, lowerer, and the
backend's class layout. But the underlying mechanism (synth a
ClassBody + register) is what `lower_lambdas` already does for
closure types; the new piece is the trigger (a `consteval` call
result) rather than a parse-time event.

### Tier 14 — Access-context

```cpp
namespace std::meta {
    class access_context { /*...*/ };
}
consteval access_context access_context::current();
consteval access_context access_context::unchecked();
consteval bool is_accessible(info member, access_context);
```

The current access context propagates through `consteval`
evaluation — the scope from which the metafunction was called.
`members_of` and friends take an `access_context` arg and filter
to accessible members. Implementation: thread a "calling-scope"
parameter through the constexpr evaluator (the tree-interp
already tracks a scope-stack; same idea).

### Tier 15 — Annotations (P3394 follow-on)

```cpp
consteval std::initializer_list<info> annotations_of(info);
```

Annotations are attributes with arguments. cpplet's M7 attribute
work already absorbs `[[…]]` syntax; the new piece is storing the
attribute's args on the `Declaration` and exposing them through
`annotations_of` as `info` reflections of the argument values.

## Known reflection use-cases — design checkpoints

cpplet's plan should land each tier with a concrete real-world
pattern as the validation target:

1. **Enum-to-string** (Tier 4 + 5 sufficient):
   ```cpp
   constexpr std::string_view name_of(Color c) {
       for (auto e : std::meta::enumerators_of(^^Color))
           if (std::meta::constant_of(e) == ^^c)
               return std::meta::identifier_of(e);
       return "<unknown>";
   }
   ```

2. **Generic struct printing / serialization** (Tier 4 + 6 + 7):
   iterate `nonstatic_data_members_of(^^T)`, splice each member
   into a print statement.

3. **Tuple-like access from a struct** (Tier 4 + 6 + 11):
   produce `get<I>` overloads that splice the I-th
   `nonstatic_data_member_of` and `extract` its address.

4. **Mapping a JSON struct to C++** (Tier 13 — `define_aggregate`):
   given a list of `(name, type)` pairs at compile time, generate
   a struct with those fields.

5. **Qt-style property system without `moc`** (Tier 4 + 5 + 13):
   reflect a class, inspect annotations (Tier 15), generate
   meta-object data, define a sibling registration class.

## Standard gaps cpplet won't close in C1

Out of scope for the M4-shaped first close — flagged so we know
what's deferred:

- **Reflection of lambdas / lambdas as `info`** — closure types
  are already heavily synth'd in cpplet (B1); they have
  Declarations and would show up naively in `^^my_lambda`, but
  the spec's interaction between closure-type reflection and
  generic-lambda template-arg-lists is subtle.
- **`reflect_function`** — wrapping a function pointer as
  reflection. Needs a notion of "callable info" distinct from
  "name info".
- **Reflection of bit-fields** — cpplet has bit-fields (S9) but
  the spec's bit-offset / bit-size queries are tier-3-ish only
  once the rest is in.
- **Module-aware reflection** — `has_module_linkage` etc. assume
  B2 modules; cpplet has no modules yet, so these predicates
  return `false` uniformly.

## Sequencing inside C1

Tiers 0–5 stand alone — they ship a useful read-only reflection
surface. Tiers 6–10 (splicers) gate every "write code that uses
the reflected info" pattern, and they're cross-cutting parser
work, so they go in one bundled push. Tier 11 (value
reflections) is a small extension. Tier 12 (substitute) wraps
the instantiator and is genuinely useful for any non-trivial
metaprogramming. Tier 13 (`define_aggregate`) is the
heaviest piece and lands last.

A reasonable session-by-session attack:

1. **Session 1**: Tiers 0–2 + Tier 3 (lexer/parser, info, first
   wave of read-only metafunctions). Validation: `name_of` /
   `type_of` round-trip tests.
2. **Session 2**: Tiers 4–5 (member iteration + predicates).
   Validation: enum-to-string golden.
3. **Session 3**: Tiers 6–7 (splicer in expression + type-id).
   Validation: `typename[:^^int:]` round-trip + generic print.
4. **Session 4**: Tiers 8–10 (template / nested-name / address-of
   splicers). Validation: tuple-like-access pattern.
5. **Session 5**: Tiers 11–12 (value reflections + substitute).
   Validation: a `for_each_member` pattern that instantiates a
   per-member visitor.
6. **Session 6**: Tier 13 (`define_aggregate`). Validation:
   define-a-struct-from-name-type-list golden. **L-tier session.**
7. **Session 7**: Tiers 14–15 (access-context + annotations) —
   polish. Validation: private-member skip in `members_of`,
   attribute-arg readback.

Total: ~7 sessions across ~5–6 weeks at cpplet's pace.

## References

- [P2996R13 — Reflection for C++26](https://isocpp.org/files/papers/P2996R13.html)
  — the main proposal, voted in June 2025.
- [P3687R0 — Final Adjustments to C++26 Reflection](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2025/p3687r0.html)
  — Croydon final polish.
- [cppreference — reflection operator](https://en.cppreference.com/cpp/language/operator_reflection)
  — operator semantics + splicer forms.
- [Bloomberg clang-p2996 fork](https://github.com/bloomberg/clang-p2996)
  — reference implementation for cross-checking behaviour on
  ambiguous corner cases.
- [Sutter trip report — C++26 is done](https://herbsutter.com/2026/03/29/c26-is-done-trip-report-march-2026-iso-c-standards-meeting-london-croydon-uk/)
  — context on the finalised feature.
