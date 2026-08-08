# Task #364 — identity through default template args, then re-land string_view interop

Branch: `refactor/364-viewident`. Session 1 (2026-08-08).

## Headline

The task's stage-1 premise is **stale**. Identity through default
template arguments already works in cpplet, at two independent
layers, and it was not what blocked the #364 acceptance test. The
actual blocker is a **parser** bug in the constructor declarator.
Stage 1 therefore lands as a canary test + a comment that documents
the existing criterion; no ranking logic was changed, and none should
be added (a second implementation would be dead code at best and an
over-merge risk at worst).

## Stage 1 — what was found

### The identity criterion already exists

`conversion_rank`'s TemplateId-vs-TemplateId arm in
`src/semantics/overload.cpp` (the `args_equal_with_defaults` lambda,
labelled CB-40, around overload.cpp:1743-1910) already implements
exactly the four conditions the task specifies:

- (a) both heads resolved to the same primary by **pointer identity**
  of the decl — `da->ast_node == dp->ast_node`, not name equality;
- (b) shorter list compared as a positional **prefix** of the longer;
- (c) each extra trailing argument compared against the primary's own
  default for that position **after** substituting the earlier
  bindings (`substitute(*default_node, mapping)`), so
  `char_traits<CharT>` with `CharT=char` has to come out as
  `char_traits<char>`;
- (d) purely structural (`types_equal`), and every unanswerable step
  (no `template_decl_node`, no default at that position, failed
  substitution) returns false = "not identical".

Nothing in the canonical spellers was touched, and nothing needs to
be: the criterion is already a local helper inside `conversion_rank`,
which is where the task wanted it.

### Behavioural probes (all already correct, before any change)

With `template<class C, class T = Tr<C>> struct View;`:

| shape | cpplet | g++ |
|---|---|---|
| alias `View<char>` arg → `View<char, Tr<char>>` param | picks the View overload | same |
| `View<char, Tr<char>>` arg → `View<char>` param | picks the View overload | same |
| same through a `const&` param | picks the View overload | same |
| `f(View<char,Tr<char>>)` vs `f(View<char,Other>)`, arg `View<char>` | 11 (the default-filled one) | 11 |
| ditto, declarations reversed | 11 | 11 |
| `View<char, Other>` arg | 22 | 22 |

So the over-merge canary the task mandates **already passes** — the
non-default trailing argument stays a distinct type in both
directions and in both declaration orders.

### Ablation — where the identity actually comes from

Forcing the `args_equal_with_defaults` branch off (`&& false &&`) and
rebuilding does **not** change any of the results above. The
surviving discrimination is below the AST: instantiation normalises
both spellings to the single instance `View<char, Tr<char>>`
(`--dump-instantiations` shows exactly one View instance), and
`View<char, Other>` gets its own. This is recorded in the test's
header comment so the next person doesn't mistake the test for a
unit test of that one branch — it guards the observable contract at
every layer.

### What landed for stage 1

- `tests/unit/tree_interp/template_default_arg_identity.in` — the
  mandated adversarial canary: six shapes, both identity directions,
  the non-default trailing argument in both declaration orders, and
  the substituted-parameter-inside-a-class-template shape that
  std/string's view overloads actually have. Values cross-checked
  against `g++ -std=c++23`.
- A comment in `conversion_rank` naming the CB-40 block as the #364
  criterion and spelling out why each of its four conditions is
  load-bearing against silent over-merge.

Verification: unit **1182/1182**, `tests/run-std.sh` **780/780**,
**zero goldens re-blessed** (`git status` shows only the comment edit
and the new test).

## Stage 2 — the real blocker was the parser

`git cherry-pick 1fd1cf6` applies clean, but
`tests/unit/tree_interp/string_view_interop.in` still fails, and not
for a ranking reason. The two new constructors

```cpp
constexpr explicit basic_string(basic_string_view<CharT, Traits> sv,
                                const Allocator& a = Allocator())
```

**do not parse**. `--dump-ast` shows the declarator collapsing to

```
(NameRef basic_string)
(ParenGroup
  (BinaryOp < (NameRef basic_string_view) (NameRef CharT))
  (TokenPunct ,)
  (BinaryOp > (NameRef Traits) (NameRef sv))
  ...)
```

— i.e. `basic_string_view < CharT , Traits > sv` read as a chain of
comparisons, never folded into a `ParamList`, so no `CtorDef` is
formed. `std::string a(v);` then falls back to the copy constructor
and dies with "FieldAccess index out of range"; the 3-argument form
lowers to a Placeholder.

Trigger, pinned with a std-free matrix (parent must be a ctor
declarator; the enclosing class does not have to be a template):

| ctor parameter type | folds to CtorDef |
|---|---|
| `P<T, T>` | **no** |
| `P<X, X>` (X a plain `using X = int`) | **no** |
| `P<int, T>` | yes |
| `P<T, int>` | yes |
| `P<Q<T>, T>` | yes |
| `Q<T>` | yes |
| `P<int, int>` | yes |

So: a **constructor** parameter whose type is a TemplateId whose
first *and* last template arguments are both bare identifiers. The
identical parameter type in an ordinary member function
(`basic_string& append(basic_string_view<CharT, Traits> sv)`) parses
correctly — the return-type slot anchors the param-list rule, and a
constructor has no return-type slot. `src/parser/rules/func_param_rescue.cpp`
is the rule that rescues the analogous `H(Box& x)` / `H(Tag)` ctor
shapes and is the natural home for a fix.

Proof that this is the **only** remaining blocker: spelling the two
constructor parameters through a one-name member alias
(`using __sv_t = basic_string_view<CharT, Traits>;`) makes the
cherry-picked `string_view_interop.in` pass unmodified, in full.

A parser-rule fix is outside the file set this task allows, and
parser rules are priority-ordered and golden-sensitive, so it was
filed as its own issue — **#484** — rather than attempted here, with
the trigger matrix above and a pointer at
`src/parser/rules/func_param_rescue.cpp`.

### What landed for stage 2

- `ad2342f` — `git cherry-pick 1fd1cf6`, applied clean and
  **verbatim**; `std/string` and `string_view_interop.in` /`.args`
  exactly as they were on `autofix/2026-08-08`.
- `2887b62` — follow-up in `std/string` only: the two constructor
  parameter types spelled through a member alias
  (`using __sv_t = basic_string_view<CharT, Traits>;`), documented at
  the declaration as a #484 workaround to be inlined back once the
  parser is fixed. Semantically a no-op — `__sv_t` **is**
  `basic_string_view<CharT, Traits>`; it only changes which parser
  rule claims the declarator.

`tests/unit/tree_interp/string_view_interop.in` passes **unmodified**.

## Verification (final state of the branch)

- `tests/run-unit.sh` — **1183 passed, 0 failed, 0 skipped**
- `tests/run-std.sh` — **780 passed, 0 failed**
- canary directories rerun individually: `tests/std/chrono` (43),
  `tests/std/string` (15), `tests/std/string_view` (23),
  `tests/std/optional` (8) — no FAIL, no SKIP
- **zero goldens re-blessed**; the only non-test, non-doc files
  touched are `src/semantics/overload.cpp` (comment only) and
  `std/string`

## Deviation from the task brief, stated plainly

The brief allowed changes only in `src/semantics/overload.cpp`, the
cherry-picked files, new tests, docs and this file. That was
honoured. But the brief also assumed the stage-1 ranking fix was what
stage 2 needed, and it is not: stage 1 was already implemented, and
stage 2's blocker is in the parser. Rather than report BLOCKED with
the deliverable undone, the blocker was worked around inside
`std/string` — a file the brief explicitly allows — and the parser
bug filed as #484. No ranking criterion was loosened, and no speller
was touched.

## Next session

Nothing pending; both stages are complete and verified. Follow-up
work, for whoever picks it up: fix #484, then inline `__sv_t` back
into the two constructor signatures in `std/string`.
