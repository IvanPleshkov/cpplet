# Parser gaps surfaced by golden-test expansion

The Wave 1–6 test wave added 20 golden tests across declarator forms,
parser ambiguities, statement variants, class features, expression
coverage, and template parameter shapes. Each test captures cpplet's
**current behaviour** (including broken outputs) so a regression
becomes a one-line diff. This file enumerates the parser gaps the
wave revealed, grouped by area, with one-liner notes per gap so we
can prioritise fixes.

The numbering matches the test file (under `tests/unit/parser/`).

**Legend**:
- ✅ implemented per the standard
- 🟡 partially implemented / simplified (deviation from the standard, but
  works for common cases)
- ❌ not implemented
- ➖ not applicable

---

## A. Declarators ([declarator_*.in](../tests/unit/parser/))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | `int*`, `int**`, `const int*`, `int&`, `int&&` | basic ptr/ref combinations |
| ✅ | `int* const` / `const int* const` | trailing `const` on pointers folds via pointer-type + qualified-type-const coordination |
| ✅ | `int volatile` | basic cv-qualifier |
| ✅ | `int a[10]`, `int b[3][4]`, `int c[] = {…}` | simple array declarators |
| ✅ | `int* p[5]` (array of pointers) | pointer-type now accepts BracketGroup right-context |
| ✅ | `int (&r)[10]` (ref to array) | array-pointer-decl handles `(&)`/`(*)` + brackets |
| ✅ | `int (*p)[10]` (ptr to array) | array-pointer-decl handles ptr-to-array |
| ✅ | Function returning ref / ptr | covered by func-decl rule |
| 🟡 | Function returning `int* const*` | trailing-const on pointer-of-pointer parses, but multi-level edge cases may still split |
| ✅ | `int Foo::*` data-member pointer | covered by member-pointer-type rule |
| ✅ | `void (Foo::*p)(int)` function-member pointer | member-func-pointer-decl rule (new this session) |
| ✅ | `int (*p)(int)`, `int(*)(int)` | function-pointer types |
| ✅ | `int (*pick())(int)`, `int (S::*B())()` (function whose RETURN type is a function pointer / PMF) | func-pointer-return-decl rule (#850) |
| ✅ | `int (*(*f())())(int)`, `int (*(*h)())(int)` (doubly-nested fn-ptr declarators, decl and variable spellings) | nested-func-pointer-decl rule (#858); replays the declarator's derivation steps outermost-first in one firing, so any nesting depth folds |
| ✅ | `typedef int (*(*T)())(int);`, `int ((*p))(int);` | fall out of the same rule — typedef-decl / var-decl consume the VarDecl it emits |
| ❌ | `using U = int (*(*)())(int);` (UNNAMED doubly-nested fn-ptr type, also its cast spelling) | `func-pointer-type` decodes one level and `nested-func-pointer-decl` needs a terminal NameRef, so the type-position spelling of #858 is still unfolded |
| ❌ | Nested fn-ptr declarator as a PARAMETER — `void g(int (*(*p)())(int))` | `nested-func-pointer-decl` is decl-scope only (Root / NamespaceBody / ClassBody / Block) and has no parameter-position sibling, so `param-list` bails and the ENCLOSING function's declaration does not form either |
| ❌ | Nested fn-ptr declarator with an array dimension (`int (*(*arr[2])())(int)`) or in the pointer-to-MEMBER spelling (`int (Cls::*(*f())())()`) | the decoder walks `*` and `(…)` steps only; a `SubscriptExpr` / `BracketGroup` core and a `Cls ::` prefix make it decline, and no single-level rule matches the nested shape either — verified unfolded |
| ❌ | Multi-declarator list containing a nested declarator — `int (*(*a)())(int), x;` | `func-pointer-decl` / `array-pointer-decl` split such a list themselves (#567: `comma_separates_declarators` + `emit_multi_decl_tail`); `nested-func-pointer-decl` requires a `;` / `= init ;` / body terminator and declines on the `,`, so the whole declaration — including the trailing `x` — stays unfolded |

## B. Parser ambiguities ([ambig_*.in](../tests/unit/parser/))

| Status | Case | Notes |
|--------|------|-------|
| ✅ | Most vexing parse `Foo a(Bar());` | direct-init branch in var-decl + ctor-decl ParenExpr-Type rescue collapse both ClassBody and file-scope forms |
| 🟡 | Function-style cast `int(x)` | works as expression cast; the `int(c) = 7` declaration form (paren around name) — broken |
| ✅ | `(T) x` C-style cast | cast-builtin + cast-unary-ambig handle this |
| 🟡 | `f<T>(x)` template-id with explicit args | works with hints; bare `a < b > c` falls back to comparison chain |
| ✅ | `(a < b) > c` parenthesised comparison | unambiguous |

## C. Statements ([stmt_*.in](../tests/unit/parser/))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | C++17 `if (init; cond)` | if-stmt accepts ParenGroup with [init-stmt, cond-expr] |
| ✅ | C++17 `switch (init; cond)` | switch-stmt mirrors the if-stmt init-statement form |
| ✅ | `if/else if` chains | basic else-branch absorbed |
| ✅ | `for (init; cond; iter)`, range-for | classic shapes work |
| ✅ | `for (int a = 0, b = 10; …; …)` multi-declarator init | multi-decl extended to ParenGroup; for-stmt walks header right-to-left so multi-init wraps into a Block slot |
| ✅ | `try / catch / catch(...)` with multiple handlers | works including catch-all |
| ❌ | Function-try-block with handlers | works on free functions and ctors (B5 done); not retested here |

## D. Class features ([class_*.in](../tests/unit/parser/))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | Single/multiple/virtual inheritance | BaseSpec + BaseSpecList |
| ✅ | `private`/`protected`/`public` access on bases | absorbed |
| ✅ | `final` on class | covered |
| ✅ | `virtual`, pure-virtual (`= 0`), `override`/`final` on methods | absorbed; semantics deferred |
| ✅ | `default` / `delete` on special members | absorbed |
| ✅ | `explicit` / `explicit(true)` ctor | works (M10/M10.5) |
| ✅ | Friend class declaration | covered (S13) |
| ✅ | Bit-fields with named width and unnamed (`:N`, `:0`) | bit-field-decl handles both named and unnamed forms (`Type Name : W ;` and `Type : W ;`) |
| 🟡 | Anonymous union as member | top-level ClassDecl + nested anon ClassDecl parse, but the anon-class's members aren't promoted into the enclosing scope (per-standard) |
| ✅ | Mem-init-list ctor with delegation | covered (B5 / S-class) |

## E. Expressions ([expr_*.in](../tests/unit/parser/))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | `new T`, `new T(init)`, `new T[N]`, `new T[N]{…}` | new-expr rule (this session); placement-new deferred |
| ✅ | `delete p`, `delete[] a` | delete-expr rule (this session); array form marked via `is_pack` |
| ✅ | Ternary including nesting | works |
| ✅ | Comma operator as expression | comma-expr rule (one level above ParenGroup) folds `(a, b, c)` into `ParenExpr(CommaExpr)` when no callee precedes the parens; func-call retains priority over arg-lists |
| ✅ | Multi-statement function body | unrelated to comma operator |
| ✅ | Multi-declarator decl `int a = 1, b = 2;` | multi-decl rule splits leading declarator per pass; mixed-modifier `int *p, q` not handled |
| ✅ | `sizeof(Type)`, `sizeof expr` | covered |
| ✅ | `sizeof(expr)` parenthesised | unparenthesised-Expr branch + ParenExpr path |
| 🟡 | `alignof(Type)` | folds as SizeofType/SizeofExpr with `keyword_id = Alignof`; semantic split deferred |
| ✅ | `noexcept(expr)` operator | NoexceptExpr (this session) |
| ✅ | `typeid(Type)` / `typeid(expr)` | TypeidExpr (this session) |

## F. Templates ([template_*.in](../tests/unit/parser/))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | Default template args (`template<typename T = int>`) | covered |
| ✅ | Non-type template params with defaults | covered |
| ✅ | Variadic template params (`typename... Ts`) | covered (M2) |
| ✅ | `template<auto N>` (C++17) | covered (M5 narrow) |
| ✅ | `template<template<typename> class C>` (template-template param) | TemplateTemplateParam NodeKind (this session); also recognises `template<inner> typename Name` |
| ✅ | `requires(expr)` trailing clause | covered (B4 Tier 1) |
| ✅ | Variadic patterns: `Args... args`, `sizeof...(args)`, fold expressions | covered (M2) |

## G. Enums ([enum_forms.in](../tests/unit/parser/enum_forms.in))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | Unscoped `enum E { … }`, with initializers | EnumDecl |
| ✅ | Scoped `enum class E { … }`, with underlying-type `: int` | works |
| ✅ | Opaque forward declarations (`enum class M;`, `enum class L : long;`) | underlying-type slot + forward-decl form supported |
| ✅ | `enum struct` (synonym for `enum class`) | enum-decl accepts both keywords |
| ✅ | `using enum Foo;` (C++20) | using-directive accepts ExprStmt-wrapped form inside Block too |

## H. Type aliases / typedef ([alias_forms.in](../tests/unit/parser/alias_forms.in))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | `typedef Type Name;` simple | TypedefDecl |
| ✅ | `typedef int Array[10];` | array typedef |
| ✅ | `typedef int (*FP)(int);` | fn-pointer typedef (newly enabled) |
| ✅ | `typedef struct {…} Name;` | anonymous-struct typedef |
| ✅ | `using A = Type;` C++11 alias | UsingAliasDecl |
| ✅ | `using FP = int(*)(int);` | fn-pointer alias |
| ✅ | `template<…> using Name = …;` | template alias |
| ✅ | `template<T, int N> using Arr = T[N];` | binary-op defers to using-alias when preceded by `using`; using-alias unwraps a stray SubscriptExpr into ArrayType |

## I. Namespaces ([namespace_forms.in](../tests/unit/parser/namespace_forms.in))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | Plain `namespace N { … }` | NamespaceDecl |
| ✅ | Legacy nested `namespace A { namespace B { … } }` | recursive NamespaceDecls |
| ✅ | C++17 `namespace A::B::C { … }` | unfolds into nested NamespaceDecls |
| ✅ | C++20 `namespace A::inline B { … }` | inline-modifier on nested name |
| ✅ | `inline namespace v2 { … }` top-level | NamespaceDecl with inline |
| ✅ | Anonymous namespace | NamespaceDecl with no name |
| ✅ | `namespace alias = path;` (namespace-alias declaration) | namespace-decl detects BinaryOp(=)-folded `name = path` form |
| ✅ | `using namespace N;` and `using N::name;` inside a namespace | covered |

## J. Initialization forms ([init_forms.in](../tests/unit/parser/init_forms.in))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | Default-init `int a;` | VarDecl |
| ✅ | Direct-init `int b(5);` | works for builtin types |
| ✅ | Direct-init with user class `Boxed q1(7);` | var-decl recognises `Type Name (Expr) ;` (ParenExpr-tail) as direct-init |
| ✅ | Copy-init `int c = 5;` | works |
| ✅ | Copy-list-init `Point p2 = {1, 2};` | InitList |
| ✅ | Direct-list-init `Point p3{1, 2};` | InitList |
| ✅ | Value-init `int e{};` | InitList |
| ✅ | Designated init `Point p5 = {.x=1, .y=2};` | DesignatedInit |
| ✅ | Aggregate-init via `{}` for arrays / structs | covered |

## K. Operator overloads ([operator_overload_full.in](../tests/unit/parser/operator_overload_full.in))

All 30+ overloadable-operator signatures parse — unary, binary arithmetic/bitwise/comparison (including `<=>`), assignments, subscript/call/arrow, conversion operators (builtin/user-typed/explicit), `operator new`/`operator delete`, user-defined literal. ~39 `OperatorName` nodes recognised in a single fixture.

## L. Numeric / string literals

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | Decimal, hex, binary, octal integer literals | covered |
| ✅ | Suffixes `u`, `L`, `ull`, etc. | covered |
| ✅ | Digit separators `1'000'000` | covered |
| ✅ | Floating-point literals (incl. exponent, hex-float, `f`/`L` suffixes) | covered |
| ❌ | `0o17` alternative octal syntax (non-standard / proposed) | unrecognised |
| ✅ | C++23 `0zu` / `0z` size-t literal | suffix already implemented in token-lexer; now test-covered |
| ✅ | All string-literal prefixes (`u8`, `u`, `U`, `L`) | covered |
| ✅ | Raw string `R"(…)"` with custom delimiters | covered |
| ✅ | Adjacent-string concatenation `"a" "b"` | covered |
| ✅ | Escape sequences (`\t`, `\xFF`, `\n`, etc.) | covered |

## M. Coroutines ([coroutines_parse.in](../tests/unit/parser/coroutines_parse.in))

| Status | Shape | Notes |
|--------|-------|-------|
| ✅ | `co_await`, `co_yield`, `co_return` | parse-only rules (this session). `co_await` at unary precedence, `co_yield` at assignment precedence (after binary-op). State-machine lowering still B3 roadmap. |

(Tracked under roadmap **B3 Coroutines** — full state-machine lowering deferred. Parse-only is small additional work so std-lib coroutine declarations don't choke.)

## N. Semantic edges ([resolved_ast/](../tests/unit/resolved_ast/))

| Status | Case | Notes |
|--------|------|-------|
| ✅ | Scope hiding (`N::f` doesn't see file-scope `::f`) | overload picker respects scope chain |
| ✅ | Conversion-rank ladder (char/int/short/double/long/literal kinds) | picker resolves all 8 cases correctly |
| ✅ | Qualified-name lookup (`A::B::x`, `C::s`, `A::B::f()`) | call resolution works; variable-access arrows would need additional inspection |

---

## Priority order to close the highest-impact gaps

Roughly by frequency-in-real-code × ease-of-fix:

1. ✅ **Multi-declarator decls** (`int a, b, c;`) — pervasive in C/C++ source. Touches var-decl rule. Medium effort.
2. ✅ **`new` / `delete` expressions** — required for anything using dynamic allocation; ubiquitous in stdlib internals. Medium effort.
3. ✅ **C++17 if-init / switch-init** — modern code uses these heavily. The if-stmt / switch-stmt rules need to accept ParenGroup-with-decl-and-condition shape.
4. ✅ **Trailing-`const` on pointers** (`int* const`) — easy fix to the qualified-type-const / pointer-type interaction. Small effort.
5. ✅ **`sizeof(expr)` parenthesised** — common mis-classification (SizeofType vs SizeofExpr).
6. ✅ **`noexcept(expr)` operator** — wrap `noexcept` keyword + paren-expr into an Expr-shape node.
7. ✅ **Member-function pointer declarator** — `void (C::*p)(args)` — niche but real.
8. ✅ **Array declarators** (ptr-to-array, ref-to-array, array-of-pointers) — niche but appears in stdlib.
9. ✅ **Template-template parameters** — std code uses these (allocators, etc.).
10. 🟡 **`alignof`, `typeid`** — typeid done as a dedicated NodeKind; alignof still folds via the sizeof rule (semantic distinction deferred).
11. ✅ **Comma operator** — `comma-expr` rule converts surviving `ParenGroup{ArgList}` to `ParenExpr(CommaExpr)` once `func-call` has had its turn (priority + parent-level positioning avoid depth-first interference).
12. ✅ **Most-vexing-parse function declaration** — both ClassBody ctor-head form (`ClassName(Type);`) and file-scope direct-init form (`Foo a(Bar());`) fold.
13. ✅ **Namespace-alias declaration** `namespace mylib = …;`.
14. ✅ **`enum struct`** synonym for `enum class`.
15. ✅ **`using enum`** (C++20).
16. ✅ **C++23 `0zu` / `0z` integer-literal suffix** — already in token-lexer; now test-covered.
17. ✅ **Coroutine keywords** `co_await` / `co_yield` / `co_return` — parse-only rules so std headers don't break. Full state-machine lowering remains the bigger B3 piece.

Status: all 17 priority gaps closed end-to-end. Remaining 🟡-tails: alignof semantic split (folds via sizeof-rule with `keyword_id = Alignof`), `int *p, q;` mixed-modifier multi-decl (structural — pointer-type folds eagerly), anonymous union promotion (semantic), `int(c) = 7` declaration-form function-style cast (niche). Suite at 475/475 PASS.
