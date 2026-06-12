# Open compiler blockers (CB-187+)

Active tracker for tree-interp / resolver limitations the std-
implementation session is currently working around. Companion files
(archived):

- [`compiler-blockers.md`](compiler-blockers.md) — CB-1..CB-111.
- [`open-blockers-cb112-cb140.md`](open-blockers-cb112-cb140.md) —
  CB-112..CB-140 (all resolved).
- [`open-blockers-cb141-cb186.md`](open-blockers-cb141-cb186.md) —
  CB-141..CB-186 (nearly all resolved; the open subset was migrated
  verbatim into this file with the original CB IDs preserved).

**Per project rules:** the std side does NOT route around these
with non-conformant hacks. Bodies stay `throw 0;` or
correct-but-blocked code until the compiler session lifts the
limitation. Repros below all fail against the current binary.

**Naming:** new CB IDs start at **CB-187**. Pre-existing IDs migrated
from the archive (CB-97, CB-105, CB-145, CB-178, CB-183) keep their
original numbers so `.skip` files and commit-message links still
resolve.

**Currently open:** CB-215 (non-deterministic "call target
unresolved" on shared `std::get<I>` instances across multiple
`template for` blocks over the same tuple-like type — filed
2026-06-09; address-value-dependent, ASan-clean, distinct from
the CB-212 UAF). Plus **CB-219, CB-221, CB-222, CB-236**
(filed from the `std::tuple` / `<compare>` / variadic effort): BARE
dependent-member-typedef pack `Trait<A>::type...` (the `_t`-alias
form works), pack-into-recursive-member ctor / reference element
storage, `tuple_element`/`tuple_size` member reads, and (CB-236) a
member-value as an explicit NTTP arg to a pack-deducing function
template.

**Resolved 2026-06-10** (same `std::tuple` effort): the ternary-
with-class-typed-branches parser bug (`cond ? T{} : T{}`, fixed
in `brace_construct_expr.cpp` — unblocked `std::minmax`);
recursive NTTP-arithmetic instance collapse + the template-id-
with-arithmetic-arg parser cluster (`a + X<I-1>::m`,
`X<I-1>::f()` — fixed across `substitute.cpp`/`canonical_name.cpp`
and `binary_op.cpp`/`func_call.cpp`/`qualified_name.cpp`);
`const T&...` parameter-pack deduction/expansion (`deduce.cpp`/
`instantiate.cpp`); and **CB-217** — deducing a class-template
pack through a `const X<Types...>&` parameter (`deduce.cpp`:
thread `pack_mapping` through the QualifiedType branch; unblocks
`get<I>` on const tuples); and **CB-223** — a second
class-template-pack parameter re-accumulated the same pack instead
of consistency-checking (`deduce.cpp`; unblocks tuple
`operator==`); and **CB-224** — multi-declarator paren-init
`Type a(…), b(…)` mis-parse (`multi_decl.cpp` + `func_call.cpp`).
These landed the `std::tuple` core (construction, `get<I>` incl.
const, structured bindings, `make_tuple`) plus same-type
`operator==` / `!=`.

**Resolved 2026-06-11:** **CB-218** both layers — the ternary-`:`-in-
class-member parser bug AND the pack-in-constexpr-member-value fold
(`fold_variable_templates.cpp` now carries `spec_match.
spec_pack_mapping`); `sizeof...(T)` / recursive `index_of` member
values fold. `std::get<T>`'s `index_of` helper now works; get<T>
itself stays stubbed on CB-236. Also **CB-216** — a user
`operator<=>` returning a `strong/weak/partial_ordering` from a
builtin `x <=> y` (`lower_return` now constructs the ordering struct
from the int); and **CB-237** — the C++20 relational rewrite
`a < b` → `(a <=> b) < 0` (overload.cpp `try_relational_rewrite` +
`lower_operators.cpp`). Together these COMPLETE `std::string_view`
comparisons (`==`, `!=`, `<`, `>`, `<=`, `>=`). And **CB-220** — the
comma fold expression `(expr, ...)` (`fold_expr.cpp` accepts the
comma op; `substitute.cpp` expands it to `CommaExpr`). And **CB-240**
— a parenthesised assignment `(name = expr)` mis-parsed as a one-param
param-list: `param_list.cpp` treated the raw `=` (CB-163's call-arg-vs-
param signal) as a param-list marker; now a bare-NameRef ParenGroup
that is not a function-declarator (`!is_pack`), has the `=` directly
after the name, and no comma defers to expression parsing. tuple `<=>`,
`get<T>`, `tie`, and heterogeneous / empty-tuple `==` remain stubbed.

CB-214 steps 1,
2, and 3 all closed 2026-06-09. Full
`v | views::transform(lambda)` end-to-end iteration's
remaining gap is a runtime-side issue in cps-interp's
handling of the iterator's `parent_` binding when
`begin()`'s `iterator_impl(*this, …)` route binds the
`Parent&` ctor param through a `(UnaryOp AddrOf (UnaryOp
Deref (LValueToRValue this)))` indirection — separate
from CB-214's substitution plumbing.

CB-209 (transform_view's
`iterator_t<conditional_t<…>>` inside an outer-instance class
scope) was resolved 2026-06-06; see the CB-209 entry below.
CB-210 (callable-object dispatch on a foreign-namespace
auto-deduced closure) resolved 2026-06-06 — see CB-210 entry +
[`tests/std/algorithm/callable_via_auto_from_fn_return.in`](../../tests/std/algorithm/callable_via_auto_from_fn_return.in).
CB-211 (CRTP-injected hidden friend `operator|` not discoverable
via ADL) resolved 2026-06-07 — see CB-211 entry +
[`tests/std/algorithm/crtp_hidden_friend.in`](../../tests/std/algorithm/crtp_hidden_friend.in).
CB-212 (alias-template TemplateIds in friend operator|'s return
type, pipe form `v | views::all`) resolved 2026-06-08 —
canonical-name reduction wiring across `spell_canonical` +
`lower_type::spell_arg`, mapping-VALUES reduction before body
substitute, plus a UAF fix in `try_reduce_qname_member`. See
CB-212 entry below +
[`tests/std/ranges/pipe_size_then_iterate.in`](../../tests/std/ranges/pipe_size_then_iterate.in).
CB-213 (`Declaration::constraint_expr` dangling after
`fold_variable_templates`, ASan-found UAF in
`evaluate_constraint`) resolved 2026-06-08 — new
`rebind_constraint_exprs(SymbolTable&)` pass runs after every
`fold_variable_templates` call site to refresh raw pointers. See
CB-213 entry below +
[`tests/std/concepts/constraint_on_var_template.in`](../../tests/std/concepts/constraint_on_var_template.in).
The `conditional_t<true, T, F>` reduction was a sibling of
CB-206 and is fixed too — see the CB-206 note below.

~~**CB-235**~~ *(constructor with a member-init list `: Base(args)`
fails to fold into a `CtorDef` AST node when the base name is a
`QualifiedName` or a `TemplateId` — the parser leaves the ctor
head, `:`, qualified base, args ParenExpr, and Block as loose
sibling children of the `ClassBody`, so no ctor body ever gets
collected and the dtor reads garbage at runtime as
"FieldAccess parent is not a struct value")*. Filed and resolved
2026-06-11 in
[`src/parser/rules/mem_init_list.cpp`](../../src/parser/rules/mem_init_list.cpp).
Root cause: `mem-init-list`'s slot-name predicate accepted only
`NameRef`, so `n::B(0)` / `Base<T>(0)` mem-inits failed the loop
and the rule bailed without forming a `MemInitList` — which the
downstream `ctor-def` rule needed to see in order to gather the
ctor head + body. Fix: extend the predicate to also accept
`QualifiedName` and `TemplateId` slot names (the surrounding
ArgList extraction already handles either wrap shape via the
`ParenGroup` / `ParenExpr` branches).

```cpp
namespace n { struct B { B(int) {} }; }
struct M { int x_; };
template<class T>
class C : public n::B {
public:
    C(int v) : n::B(0) { m_.x_ = v; }     // exit=0 after fix
private:
    M m_;
};
int main() {
    C<char> c(42);
    return 0;
}
```

Unblocks `std::basic_ifstream` / `basic_ofstream` /
`basic_fstream` bodies — Phase 4 file I/O is now live. Golden:
[`tests/std/filesystem/fstream.in`](../../tests/std/filesystem/fstream.in)
exercises `is_open`, `write`, `read`, `tellp`/`tellg`, `seekg`,
`get`, `put`, and `app` / `trunc` mode bits end-to-end through
the `__cpplet_fs_file_*` intrinsics.

---

**CB-239** *(class-scope `static constexpr int N = ...;` used as
the bound of a sibling member-array zeroes out the array's
declared length — every subsequent `arr[i]` reports "Subscript
index out of range")*. Filed 2026-06-12.

```cpp
class T {
    static constexpr int N = 64;
    long arr[N] = {};   // interpreter treats as length-0
public:
    T() { arr[0] = 42; }  // crashes: Subscript index out of range
};
```

Inlining the literal (`long arr[64] = {};` and `i < 64` at
comparison sites) bypasses it cleanly. The bug is specifically
about referencing a static constexpr class member as the array
bound — file-scope `constexpr int N = 64;` works, and a plain
literal works. std status: `std/filesystem`'s
`recursive_directory_iterator` keeps its 64-deep handle stack
but spells the literal `64` in both the array bound and the
descent guard; the original `kMaxDepth` constant is commented
out with a CB-239 marker so it can be restored once this lifts.
Goldens:
[`tests/std/filesystem/recursive.in`](../../tests/std/filesystem/recursive.in).

---

**CB-238** *(member-operator picker prefers a `(const T&)`
overload reachable through a user-defined conversion to a
`(CharT)` overload that's an exact match for the arg type — so
`r += s[i]` (where `s[i]` returns `char&`) silently routes
through `operator+=(const basic_string&)` and corrupts at
runtime as "FieldAccess parent is not a struct value")*. Filed
2026-06-11. Same shape pattern surfaced as a separate gap in
`vector<std::string>::push_back("x")` — `(const T&)` and
`(T&&)` both seen as viable for a `const char*` arg, leading
to the same "non-virtual inheritance yields multiple
subobjects" misleading-error wrap.

```cpp
#include <string>
int main() {
    std::string s("xy");
    std::string r;
    r += s[0];      // wrong overload chosen
    return (int)r.size();  // expect 1
}
// cps-interp: FieldAccess parent is not a struct value
```

Workaround at every call site: bind the value to a named
temporary first (`char c = s[0]; r += c;`) or cast
(`r += (char)s[0];`). std status: `std/filesystem`'s
`path::lexically_normal` and friends walk byte-by-byte via
named temporaries to dodge this; flagged inline.

---

~~**CB-225**~~ *(`std::string::operator+=(char)` crashes
"FieldAccess parent is not a struct value" once the source
string crosses the SBO boundary into heap storage)*. Filed
and resolved 2026-06-11 in
[`std/string`](../../std/string). Misdiagnosed at filing time
as a heap-vs-SBO interpreter bug; the actual root cause was
**std-side**: the `basic_string` header had only the
`(const basic_string&)` overload of `operator+=` exposed (the
`(const CharT*)` / `(CharT)` overloads had been
intentionally dropped earlier on suspicion of a picker gap).
With no `+=(CharT)` overload available the picker accepted
`s += '/'` against the basic_string overload by materialising
`'/'` as `IntConst 47` and addressing it — `&47` then reached
`append`'s body where the FieldAccess on `s._data` blew up
because the materialised int isn't a struct. Re-introduced
both the `(const CharT*)` and `(CharT)` overloads; the picker
now correctly disambiguates among the three at every call
site we exercise. Unblocked +2 std goldens that the dropped
overloads had been masking. Goldens: `tests/std/string/*`
(existing), plus the path test in
[`tests/std/filesystem/path_basics.in`](../../tests/std/filesystem/path_basics.in)
that already exercises `path += value_type` via `operator/=`.

---

**CB-226** *(by-value return of a struct whose only field is a
`std::string` aliases the caller's prior result's heap buffer
once the SBO boundary is crossed)*. Filed 2026-06-11. Two
consecutive calls each return their own struct by value; if
the contained string is heap-allocated, both result variables
end up sharing one `_data` pointer — mutating the second
silently overwrites the first.

```cpp
#include <string>
struct W { std::string s; };
W join(W lhs, char tag) {           // by-value param
    lhs.s.push_back(tag);
    return lhs;
}
int main() {
    W base; base.s = "/tmp/abcdefghijklm";
    W a = join(base, 'A');         // expected: "/tmp/abcdefghijklm" + 'A'
    W b = join(base, 'B');         // expected: same prefix + 'B'
    return (a.s == b.s) ? 99 : 0;  // observes 99 — `a.s` was overwritten with `b.s`
}
// exit=99 (a and b share heap buffer)
```

Doesn't reproduce on SBO-sized strings or on raw `std::string`
(no wrapping struct). Likely lives in the return-by-value /
move-on-return path interaction with `std::string`'s heap
buffer ownership. std status: `std/filesystem`'s
`friend operator/` keeps the standard `(const path&, const path&)`
shape but assembles the joined path in a fresh local via
default-construct + `=` instead of returning a mutated copy of
`lhs` — workaround inside the body, signature unchanged.

---

~~**CB-227**~~ *(`it->method()` chained member-access through a
user-defined iterator lowers to `Placeholder "member-call on
non-class type"`)*. Filed and resolved 2026-06-11 in
[`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp). The
arrow-form member-CALL path raw-Deref'd the receiver instead of
chasing `operator->` recursively until the result was a
pointer / reference. The matching arrow-form member-FIELD path
in `lower_member_access` (CB-123) already had the chase; the
fix lifts the same loop into the member-call branch — when the
receiver is class-typed with a `operator->`, materialize it,
build `(this&).operator->()`, and recurse. Standard
`[expr.ref]/2` semantics. Surfaced as a follow-on: the
`I() : e_{42} {}` ctor in the repro had a brace-init mem-init
that the parser didn't fold — extended
[`init-list`](../../src/parser/rules/init_list.cpp) to fire on
the ctor-head shape (`ParenGroup : Name { ... }`) and
[`mem-init-list`](../../src/parser/rules/mem_init_list.cpp) to
accept `InitList` as a slot-args wrapper. Tests:
[`tests/std/filesystem/iteration.in`](../../tests/std/filesystem/iteration.in)
keeps its explicit ref-temp shape (not required any more but
left for documentation of the pre-fix idiom); the canonical
`it->path()` form now works directly. Aggregate-init for
class-typed fields whose ctor's mem-init uses brace-init is
still a separate IR-side gap — the brace-init case parses and
forms a MemInit, but `lower_bodies`' field-init pass doesn't
emit aggregate-init when `field_cls` has no matching ctor.
Tracked separately if it surfaces in std code; the ctor in the
canonical CB-227 repro stays working via either paren-init or
body assignment.

---

**CB-229** *(`operator=(const T&) = default` on a class whose
only field is a `std::string` surfaces as "function
'operator=' has no body" at runtime)*. Filed 2026-06-11.
The synthesised body never gets emitted; the call lands on a
bodyless Function.

```cpp
#include <string>
struct E {
    std::string s;
    E() = default;
    E(const E&) = default;
    E& operator=(const E&) = default;
};
int main() {
    E a; a.s = "hello";
    E b; b = a;            // crashes
    return (int)b.s.size();
}
// cps-interp: function 'operator=' has no body
```

Likely the synth-defaulted-op pass doesn't fire for class-with-
string-only-field shapes. Writing the body out by hand
(`{ if (this != &other) s = other.s; return *this; }`) works.
std status: `std/filesystem`'s `path::operator=` and
`directory_entry::operator=` keep the standard signature and
spell the body explicitly with a CB-229 reference; the
`= default` shape is preserved as a commented-out marker.

---

**CB-230** *(static method called from a non-static member
function receives the caller's `this` as an extra leading
argument)*. Filed 2026-06-11. The IR for `add(2, 3)` from
inside `S::call() const` lowers to `(Call add this 2 3)` —
three args to a two-arg function — and the static body reads
stack slots that aren't where it expects them.

```cpp
struct S {
    static int add(int a, int b) { return a + b; }
    int call() const { return add(2, 3); }
};
int main() {
    S s;
    return s.call() == 5 ? 0 : 99;   // observes 99
}
// exit=99 (qualified `S::add(2,3)` doesn't fix it either)
```

std status: `std/filesystem`'s `path::_path_rfind` reverse-
search helper would naturally be a `static` member but lives
at namespace scope until this lifts; CB-230 cited in the
header comment.

---

**CB-231** *(reading a `static constexpr` member from inside
the SAME class's other member functions fails:
`Placeholder "unsupported expression kind"` — for both the
unqualified shape `c == sep` and the qualified `c == S::sep`)*.
Filed 2026-06-11.

```cpp
struct S {
    static constexpr char sep = '/';
    bool test(char c) const { return c == sep; }       // Placeholder
    // bool test(char c) const { return c == S::sep; } // Placeholder
};
int main() {
    S s;
    return s.test('/') ? 0 : 99;
}
// cps-interp: expression kind not yet supported: Placeholder
```

Read from non-member code (`return S::sep == '/';`) works,
so the gap is the in-class member-function lookup path. std
status: `std/filesystem::path` spells the path separator
inline as `'/'` inside its own methods and exposes the proper
`static constexpr value_type preferred_separator` to
external callers; CB-231 cited inline.

---

**CB-232** *(post-decrement in a `for`-loop condition
`i-- > 0` lowers to `Placeholder "unsupported expression
kind"`)*. Filed 2026-06-11.

```cpp
int main() {
    int count = 0;
    for (int i = 5; i-- > 0; ) ++count;
    return count == 5 ? 0 : 99;
}
// cps-interp: expression kind not yet supported: Placeholder
```

Reverse-iteration is the canonical `[start, end)` walk in the
`size_t`-indexed direction (so the loop body always sees the
valid index — pre-decrement would underflow). std status:
`std/filesystem`'s `_path_rfind` uses a `while` loop with
explicit `--i` instead and cites CB-232.

---

**CB-216** *(user `operator<=>` returning an ordering class
crashes)*. Filed 2026-06-10 as a `type_identity_t<T>` dispatch
problem; **root re-diagnosed and resolved 2026-06-11**. The
`type_identity_t` framing was a red herring — `operator==` with a
`type_identity_t` second operand already works, as do ordinary
function templates. The real failure was the `operator<=>` body
`return x <=> y;`: a builtin `<=>` on arithmetic operands lowers to
a plain `-1/0/1` int (cpplet doesn't model the ordering classes in
the IR), so returning it where the declared type is
`strong/weak/partial_ordering` made the by-value return do a
FieldAccess on a non-struct ("FieldAccess parent is not a struct
value"). Fixed in
[`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp)`::lower_return` — a
scalar return value is wrapped in an `IrKind::Construct` of the
ordering class. User `operator<=>` (with or without
`type_identity_t`) and direct `(a <=> b) < 0` now work; unblocks
`std::string_view` `==` / `<=>`. Test
[`tests/std/compare/user_spaceship_return.in`](../../tests/std/compare/user_spaceship_return.in).

---

**CB-237** *(C++20 relational rewrite `a < b` → `(a <=> b) < 0`
not synthesised)*. Filed 2026-06-11, **resolved 2026-06-11**. A
class with `operator<=>` but no explicit relational operator now
rewrites `a < b` (and `>`, `<=`, `>=`) per [over.match.oper]/3.
[`overload.cpp`](../../src/semantics/overload.cpp) `try_relational_
rewrite` (mirrors `try_ne_rewrite`) pins `operator<=>` and sets the
new `Node::is_rewritten_spaceship`;
[`lower_operators.cpp`](../../src/ir/lower_operators.cpp) lowers the
spaceship call and emits `result.value <op> 0` (reading the ordering
result's single `value` field — what the classes' own
`operator<(_, int)` friends do), recovering the relational from the
op's `punct_id`. Completes `std::string_view` comparisons. Test
[`tests/std/compare/relational_spaceship_rewrite.in`](../../tests/std/compare/relational_spaceship_rewrite.in).

---

**CB-217** *(`get<I>(t)` on a const tuple — really: deducing a
class-template PACK through a `const X<Types...>&` parameter)* —
**RESOLVED 2026-06-10**. The filed symptom was `std::get<I>(t)`
Placeholdering for a dependent `I`; the root was narrower and
not about the index at all. Deducing a parameter pack from a
`const X<Types...>&` function parameter against a const argument
failed outright (no instance produced) — `deduce_pattern`'s
QualifiedType (cv) branch dropped `pack_mapping` in its three
recursive calls, so a `const` wrapper reaching the
`X<Types...>` vs `X<concrete…>` variadic-head match left
`pack_mapping == nullptr` and the match bailed. Non-pack
`const X<T>&` and non-const `X<Types...>&` both worked; only
const + pack broke, and `get<I>(const tuple&)` /
`operator==`-style readers all route through it. Fixed in
[`deduce.cpp`](../../src/semantics/deduce.cpp) (thread
`pack_mapping` through the QualifiedType branch). Test
[`tests/unit/tree_interp/const_class_template_pack_deduce.in`](../../tests/unit/tree_interp/const_class_template_pack_deduce.in).

---

**CB-223** *(deducing the SAME pack from two class-template-pack
parameters re-accumulated instead of consistency-checking)*.
Filed 2026-06-10, **resolved 2026-06-10**. A function with two
parameters that share one pack — `f(const X<T...>&, const
X<T...>&)` — deduced the wrong arity: the second parameter's
TemplateId-vs-TemplateId pack match APPENDED onto the slot the
first parameter had already filled (`int,int` → `int,int,int,
int`), so the call instantiated nothing. Fixed in
[`deduce.cpp`](../../src/semantics/deduce.cpp): when the pack
slot is already bound from an earlier parameter, compare the new
args against it with `types_equal` and reject on mismatch rather
than re-accumulate (mirrors the bare-T already-bound check).
Unblocks `std::tuple` `operator==`. Test
[`tests/unit/tree_interp/const_class_template_pack_deduction.in`](../../tests/unit/tree_interp/const_class_template_pack_deduction.in).

The originally-filed repro used `tuple<int,int> a(1,2), b(1,2)`
(multi-declarator paren-init) and so ALSO tripped a SEPARATE,
still-open parser bug — see CB-224. Two SEPARATE packs
(`const X<T...>&, const X<U...>&`) always worked; the "separate
packs fail" note in the original filing was that parser bug, not
deduction.

---

**CB-224** *(multi-declarator paren-init mis-parses the second
declarator)*. Filed 2026-06-10, **resolved 2026-06-10**. `Type
a(args), b(args);` — the declarator after the comma was folded by
func-call into a bare CallExpr before multi-decl could split the
declaration (multi-decl's post-comma NameRef check then saw the
CallExpr), so the second object never got a value. Fixed in
[`multi_decl.cpp`](../../src/parser/rules/multi_decl.cpp) (accept a
`ParenGroup{ArgList}` / `ParenExpr` direct-init as the leading
declarator's initialiser) +
[`func_call.cpp`](../../src/parser/rules/func_call.cpp) (defer a
`Name(args)` inside a `Type a(…), b(…)` declarator chain —
declaration-scope parents only, so call-arg lists / comma
expressions are unaffected). Test
[`tests/unit/tree_interp/multi_declarator_paren_init.in`](../../tests/unit/tree_interp/multi_declarator_paren_init.in).
Unblocks `std::tuple<int,int> a(1,2), b(1,2); a == b`.

---

**CB-218** *(recursive metafunction whose member value uses a
ternary + a parameter pack)*. Filed 2026-06-10; **both layers
resolved 2026-06-11**. Was reduced to two distinct bugs:

1. **Parser (resolved).** The `:` of a ternary in a class-member
   initializer (`static constexpr int v = c ? x : y;`) was eaten by
   the bit-field rule (`Type Name : Width`), stranding the `?` and
   parsing `x : y` as a bit-field. Fixed in
   [`bit_field_decl.cpp`](../../src/parser/rules/bit_field_decl.cpp)
   (bail when a matching `?` sits to the left). Fixed-arity
   recursive metafunctions through a ternary now work
   (`walk<I,Stop>::value = (I==Stop) ? I : walk<I+1,Stop>::value`).
   Test
   [`tests/unit/tree_interp/ternary_in_class_member_init.in`](../../tests/unit/tree_interp/ternary_in_class_member_init.in).

2. **Pack in a static constexpr member VALUE (resolved).** Reading
   `X<…, T…>::value` on a PARTIAL spec whose member value uses the
   pack (`value = sizeof...(T)`, or recursive `next<I+1,
   T…>::value`) didn't expand the pack. The read folds the spec's
   member init through the trait-value fold
   `fold_variable_templates.cpp::try_inline_class_member`, which took
   the spec's scalar bindings (`spec_match.spec_mapping`) but left
   `pack_map` EMPTY — so `substitute` never expanded the spec body's
   pack. Fixed by carrying `spec_match.spec_pack_mapping` (which
   `select_specialization` already populates with the spec's own
   pack, not the primary's wrong-arity tail). `sizeof...(T)` and the
   recursive `index_of<U,0,Ts...>::value` (is_same through a ternary
   branch) now fold. Test
   [`tests/unit/tree_interp/pack_in_constexpr_member_value.in`](../../tests/unit/tree_interp/pack_in_constexpr_member_value.in).

`index_of` for `std::get<T>` now computes correctly, but get<T> is
still stubbed by a SEPARATE blocker (filed as **CB-236**): forwarding
the computed index as `get<index_of<…>::value>(t)` — a member-value
passed as an EXPLICIT non-type template argument to a function
template that ALSO deduces a pack from its call argument — does not
resolve.

---

**CB-236** *(member-value as an explicit NTTP arg to a function
template that also deduces a pack)*. Filed 2026-06-11. Surfaced
finishing `std::get<T>` (`get<index_of<T,0,Types...>::value>(t)`).

```cpp
template<unsigned long I, class... Types> auto& byidx(tup<Types...>& t) { return /*…*/; }
// byidx<iof<int,0,int,double,char>::value>(t)  → Placeholder
```

`g<iof<…>::value>()` (no argument, so no pack deduction) folds fine,
and the member value computes correctly on its own; only the
combination — an explicit non-type arg that is a `X<…>::value`
member-read TOGETHER with a pack deduced from the call argument —
fails. Blocks `std::get<T>` (the `index_of` helper now works; only the
forward to `get<I>` is stuck).

---

**CB-219** *(BARE dependent-member-typedef pack
`typename Trait<A>::type...` is not reduced)*. Filed 2026-06-10,
**narrowed 2026-06-11**. The ALIAS form works:
`Box<std::decay_t<A>...>::n` (and any `_t`-alias pack) reduces and
folds. Only the BARE qualified-name-member form fails:

```cpp
template<class... U> struct Box { static constexpr int n = sizeof...(U); };
template<class... A> int f() { return Box<typename std::decay<A>::type...>::n; }
int main() { return f<int,long,char>() == 3 ? 0 : 1; }   // Placeholder
```

After pack expansion each element is `typename decay<int>::type`
(a QualifiedName), which needs `try_reduce_qname_member` (an
`st`-aware instantiate-side reduction) — but substitute is a pure
AST transform without `st`, and the reduction isn't applied to
pack-expanded type args the way alias-template-ids are. Modern std
uses `_t` aliases, so the practical impact is small; `make_tuple`
(also entangled with a forwarding-ref-ctor issue) ships a
by-value-deduction form.

---

**CB-220** *(comma fold expression `(expr, ...)`)* — **RESOLVED
2026-06-11**. Arithmetic / logical folds already worked; the comma
fold didn't because `op_precedence(Comma)` is 0 (comma is parsed by
its own rule) so fold-expr's `is_op` rejected it. Fixed in
[`fold_expr.cpp`](../../src/parser/rules/fold_expr.cpp) (accept the
comma) + [`substitute.cpp`](../../src/semantics/substitute.cpp)
(expand a comma fold to `CommaExpr`, not `BinaryOp(Comma)` — the
lowerer models comma only via `CommaExpr`). Test
[`tests/unit/tree_interp/comma_fold_expression.in`](../../tests/unit/tree_interp/comma_fold_expression.in).
A comma-fold operand that is a plain `(name = expr)` was also fixed —
see CB-240.

---

**CB-240** *(a parenthesised assignment `(name = expr)` mis-parses
as a one-parameter param-list)* — **RESOLVED 2026-06-11**. `(x = y)`
anywhere — not just in a fold — parsed as `ParamList(ParamDecl(type
x, no name, default y))` instead of an assignment expression:

```cpp
int main() { int acc = 0, xs = 5; int y = (acc = xs); return y == 5 ? 0 : 1; }
// before: cps-interp: statement kind not yet supported: Placeholder
```

Root cause: [`param_list.cpp`](../../src/parser/rules/param_list.cpp)'s
CB-163 `has_default_eq` logic treats a raw `=` as a param-list marker
(true vs a call-arg list, which never holds a raw `=`) but the same
`=` is the assignment operator of `(var = expr)`. Fix: for a bare
NameRef "type" in a ParenGroup that is NOT a function-declarator
(`!p.is_pack`), where the `=` directly follows the name (no param
name) and there is no comma (single "param"), defer to expression
parsing. Real unnamed-defaulted single params with a bare-name type
live in `is_pack`-marked declarator ParenGroups (unaffected), as do
multi-param lists and defaults after a NAMED param. Test
[`tests/unit/tree_interp/paren_assignment_not_param_list.in`](../../tests/unit/tree_interp/paren_assignment_not_param_list.in).
Surfaced via the comma fold `((acc = acc*10 + xs), ...)` (CB-220).

---

**CB-221** *(pack forwarded into a recursive member's ctor /
reference element storage)*. Filed 2026-06-10. `tail_(t...)` in a
mem-init, constructing a recursive class member from a
pack, substitutes correctly (`tail(t_0)`) but Placeholders in
member-init LOWERING; and a default-member-init `H head_{}`
cannot hold a reference. Together these block reference-element
tuples — `std::tie`, `std::forward_as_tuple`. (std/tuple's
value-element construction uses a default-storage +
struct-method `assign<Types...>` path that sidesteps this.)

```cpp
template<class... Ts> struct s; template<> struct s<>{ constexpr s(){} };
template<class H, class... T> struct s<H,T...> { H head; s<T...> tail; constexpr s(){} constexpr s(H h, T... t):head(h),tail(t...){} };
int main() { s<int,int> v(1,2); return v.head==1 ? 0 : 1; }
// cps-interp: Placeholder (member-init lowering)
```

---

**CB-222** *(`tuple_element<I, tuple<…>>::type` and
`tuple_size<tuple<…>>::value` reads Placeholder)*. Filed
2026-06-10 (pre-existing). The class-template specialisations
resolve for `std::array` (concrete `N`) but not for `std::tuple`
(`sizeof...(Types)` value / the `I-1` recursive `tuple_element`
chain) when their members are READ:

```cpp
#include <tuple>
int main() { return std::tuple_size<std::tuple<int,int,int>>::value==3 ? 0 : 1; }
// cps-interp: expression kind not yet supported: Placeholder
```

Structured bindings on a tuple still work (cpplet's built-in
binding path doesn't route through these traits).

---

**CB-215** *(non-deterministic `Placeholder "call target
unresolved"` when several `template for` blocks iterate the
same tuple-like type: the shared `std::get<I>` function-
template instance is occasionally not resolved at a later
call site, so the per-iteration `<Type> x = get<I>(__range)`
loses its initializer and the body's `x` then lowers to
`Placeholder "ambiguous or unresolved name"`. Address-VALUE-
dependent — not a UAF; distinct from the CB-212 lifetime
bug)*. Filed 2026-06-09.

**Symptom.** `tests/unit/tree_interp/template_for_tuple.in`
fails ~5–6 % of runs with `cps-interp: expression kind not
yet supported: Placeholder` (exit 1). Each test is a separate
`cpplet` process, so "passes manually, fails in the parallel
suite" is NOT a shared-resource race (there is none — `--
execute` writes no `out.wasm`); it is a low-probability per-
process flake that the ~1700-test suite simply samples often
enough to surface. Minimal repro (≈2 % per run; deterministic-
green when run alone):

```cpp
#include <utility>
int main() {
  { std::pair<int,int> p{10,20}; int total=0;
    template for (auto x : p) { total += x; } if (total!=30) return 1; }
  { std::pair<int,int> p{100,200}; int total=0;
    template for (int x : p) { total += x; } if (total!=300) return 2; }
  return 0;
}
// ./cpplet -I std --execute repro.cpp ; echo $?   # 0 ~98%, 1 ~2%
```
A single `template for` over a tuple-like is deterministic;
the flake needs ≥2 blocks over the SAME type so they share
the `get<0>/get<1>` instances.

**Nature (why ASan is silent).** AddressSanitizer finds
nothing across 60+ runs, AND under an ASan build the flake
disappears entirely (80/80 pass) — the ASan allocator's
address layout masks the trigger. `-ftrivial-auto-var-
init=pattern` does not change the rate either (7/100), so it
is not an uninitialized *stack* read. The outcome depends on
absolute pointer VALUES (ordering / hashing / address-keyed
choice somewhere in the picker→materialise chain), which is
invisible to ASan. This is the opposite of CB-212/CB-213,
which were genuine UAFs that ASan localised in one line — so
the documented "ASan is the first stop" lesson does NOT close
this one.

**Exact chain** (failing run of the repro above, block 2 /
2nd iteration over `pair<int,int>`):

1. `int x = get<1, int, int>(__range)` lowers its initializer
   to `Placeholder "call target unresolved"` —
   [`src/ir/lower_call.cpp:1146`](../../src/ir/lower_call.cpp#L1146).
   (Block 1's `get<0>/get<1>` and block 2's `get<0>` all
   resolve fine on the same run; only this one misses.)
2. The picker never pinned the callee: `callee.resolved_decl`
   stayed null because `picked` came back null at
   [`src/semantics/overload.cpp:3219`](../../src/semantics/overload.cpp#L3219).
3. `materialise_pick` →
   [`instantiate_on_demand`](../../src/semantics/instantiate.cpp#L3068)
   → **`materialize_one` returned `nullptr` or `inst->pruned`**
   for the shared `get<1, int, int>` instance
   ([`src/semantics/instantiate.cpp:2054`](../../src/semantics/instantiate.cpp#L2054);
   the null/prune exits are at 2085 / 2177 / 2628). The
   registry is keyed by canonical-name STRING
   (`InstanceRegistry::by_name_`), and the lookup itself is
   deterministic, so the divergence is upstream — either
   `spell_canonical` / the deduced `pick.template_mapping`
   for this call site, or an address-dependent SFINAE prune.
4. Downstream: the `VarDecl x` has no usable initializer, so
   the body's `x` NameRef has no bound Variable and lowers to
   `Placeholder "ambiguous or unresolved name"`
   ([`src/ir/lower_expr.cpp:1697`](../../src/ir/lower_expr.cpp#L1697))
   — the surface error.

Only reproduces through the `execute()` pipeline;
`--dump-instantiations` never shows the Placeholder across
150 runs, so the trigger is sensitive to the execute-path
pass ordering (`expand_template_for_tuple_like` →
`instantiate_all` → `resolve_auto` → `resolve_overloads` →
lower), not just the instance set.

**Partial fix landed (peripheral, not the root).** An earlier
manifestation of the SAME flake hit the RAW-ARRAY branch:
the hidden range alias `auto& __tfor_range_K = arr` depended
on a later, occasionally-skipped `resolve_auto` pass and the
subscript `__tfor_range_K[i]` then came up with
`Placeholder "subscript: base has no type"`.
[`src/semantics/expand_template_for.cpp`](../../src/semantics/expand_template_for.cpp)
now stamps the alias with a concrete lvalue-reference type
built from the already-inferred `src_type`, removing that
dependency. That closed the array sub-case; the tuple-like
`get<I>` sub-case (this CB) remains.

**Suspected root / where to look next.** The picker's deduced
`pick.template_mapping` for an explicit-template-arg function
template (`get<I>`) shared across several same-type call
sites, OR `materialize_one`'s SFINAE-prune / `spell_canonical`
path. Reproduce on a NORMAL (`-O2`) build only — the ASan and
the `make_pair_basic`/`pipe_size_then_iterate` paths look
clean. Likely fix: make whatever choice currently depends on
pointer ordering key on a stable field (`creation_order` /
source location), the same pattern already used to stabilise
`print_scope`'s sort in `symbol_table.cpp:226`.

**Investigation 2026-06-09 (probes via `CB215_TRACE` env
var).** Confirmed:
- Flake rate 0.3–0.6 % on `cb215_repro.cpp` (5–20 / 3000
  runs); each cpplet process is fully independent so this
  is per-invocation pointer-layout sensitivity, not a
  shared-resource race.
- ASan is silent across thousands of runs even with
  `detect_container_overflow=0` — no UAF, no out-of-bounds.
- `materialize_one` returns a valid instance Declaration on
  the failing run (`mat OK inst=get<1, int, int> decl=0x…`),
  picker's `pick_best` produces a non-empty `survivors=4`
  including a rank-0 candidate, and `materialise_pick`
  returns a non-null `picked` via the cache hit path. So
  the failure is NOT in materialisation or registry lookup.
- The IR-side Placeholder (`call target unresolved` at
  `lower_call.cpp:1146`) fires on a CallExpr whose CALLEE
  POINTER is DIFFERENT from any callee pointer
  `resolve_callee` was ever invoked on (the picker pins
  `resolved_decl` on the original AST node; the IR is
  looking at a different node at the same source location).
- All four iter VarDecls (one per template-for iteration ×
  two blocks) reach `lower_var_decl` with matching
  `d->ast_node == &n` and populate `var_map_` correctly,
  so the iter Blocks themselves are present in the lowered
  tree. The divergence is on the `get` CALLEE node only.

This rules out an SFINAE prune or canonical-name divergence
(both would surface inside `materialize_one`). The shape is
"two AST nodes at the same source location; resolve_overloads
pinned one, IR lowered the other". Likely a deep_copy
somewhere between scope-build and IR lowering that produces
a shadow tree, with the chain choosing between original /
shadow by an address-keyed criterion. Candidate spots to
audit next session:
- `instantiate_all`'s `scan_for_requests` + queue-loop:
  walks `entry->tree` for every materialised instance;
  `template for`'s iter Block could be picked up if some
  instance's body references it.
- `synthesize_pack_capture_closures` and
  `expand_structured_binding_packs`: both can replace
  subtrees within main's body.
- `evaluate_if_constexpr`: rewrites conditionally-disabled
  branches in place; if the iter Block sits inside a
  trivially-true `if constexpr` it could be re-emplaced.

**Test handling:** `template_for_tuple.in` is left in the
suite (it passes ~95 % and the behaviour it checks is
correct); mark it `.skip` under CB-215 if the intermittent
red becomes disruptive in CI.

**CB-213** *(ASan-found heap-use-after-free in
`evaluate_constraint` reached through `pick_best`'s template-
candidate ranking: `Declaration::constraint_expr` holds a raw
pointer into the parser-allocated AST, which
`fold_variable_templates` later rewrites — inlining
`is_integral_v<X>::value`-shaped variable-template usages —
and the rewrite frees the pointed-to Node, leaving
`constraint_expr` dangling)*. Filed 2026-06-08.

Detected by AddressSanitizer (`-fsanitize=address` build,
`./cpplet --execute -I std /tmp/min_av.cpp`); the trace
points at `constraint.cpp:1112` reading through
`fold_variable_templates.cpp:1446`-freed memory whose
original allocation came from
`parser/rules/template_id_typed.cpp:372`. Not currently
observable as a test failure: `constraint_expr`'s freed-but-
still-readable bytes happen to evaluate to the right answer
under the allocator's reuse pattern, but the read is
formally UB and any future tweak to the allocator / a
parallel fold pass / a slight ordering shift can crystallise
it into a real crash.

**Resolved 2026-06-08** via the post-fold rebind pass:

- New `rebind_constraint_exprs(SymbolTable&)` in
  [`src/semantics/scope_builder.cpp`](../../src/semantics/scope_builder.cpp)
  walks `st.all_decls()` and re-extracts each
  Declaration's `constraint_expr` from the CURRENT
  `template_decl_node` via the existing
  `trailing_requires_of` helper. Skips slots where
  `synthesized_constraint` is already populated — those
  own their tree via `unique_ptr` and aren't reached by
  fold rewrites.
- Wired into all five `fold_variable_templates` call sites
  in [`src/compiler.cpp`](../../src/compiler.cpp) — both
  the dump-instantiations / dump-tree-ir code paths and
  the execute pipeline get the rebind immediately after
  the fold.
- New `SymbolTable::all_decls()` accessor in
  [`src/semantics/symbol_table.h`](../../src/semantics/symbol_table.h)
  exposes the existing private `decls_` vector — the
  rebind is the first consumer; future post-pass refreshers
  (resolved_decl pins, owning_decl back-references) can
  reuse the same accessor.

Verification: with the rebind disabled, the new golden test
[`tests/std/concepts/constraint_on_var_template.in`](../../tests/std/concepts/constraint_on_var_template.in)
hits the same `heap-use-after-free` at `constraint.cpp:1112` ←
`pick_best:2403` under ASan. With it enabled, all 747 std +
973 unit tests pass and ASan finds no UAFs on the CB-212
repro path (min_av.cpp + make_pair_basic + pipe_size_then_iterate).

This keeps the optimisation that makes concepts efficient
(variable templates pre-folded to `BoolLit(true|false)` so
`evaluate_constraint` is constant-time on them — which is
the whole point of `is_integral_v` & friends), AND fixes
the lifetime issue. Two alternative approaches were
considered and rejected:

- **deep_copy into `synthesized_constraint` at scope-build
  time** (the "obvious" one-liner): captures the constraint
  BEFORE the resolver pass pins `resolved_decl` on its
  NameRefs, so concepts like `HasInner<T>` evaluate against
  a copy with null `resolved_decl` and silently succeed for
  arguments that should be rejected. Two concept tests
  (`concepts_tier3_simple_req.in`,
  `concepts_tier3_neg_req.in`) broke under this approach —
  attempted and reverted 2026-06-08.
- **Skip variable-template folding inside requires-clauses**:
  simplest mechanically, but `evaluate_constraint` doesn't
  re-implement variable-template inlining. `same_as<T,U>`,
  `convertible_to`, `derived_from` and most of `<concepts>`
  / `<ranges>` are built on `is_*_v` variable templates —
  without pre-folding they evaluate as opaque TemplateIds
  and silently fail. This would reduce standard coverage
  meaningfully.

The same post-fold rebind pattern likely applies to other
raw-pointer-into-AST caches that survive fold rewrites
(`resolved_decl` pins, `owning_decl` back-references in IR
classes). Treat CB-213 as the precedent and extend if ASan
surfaces further UAFs in those caches.

**CB-214** *(`v | views::transform(lambda)` pipe form: the
friend `operator|`'s body produces a
`static_cast<D&&>(closure)(static_cast<R&&>(r))` call shape
during substitution; the NamedCast callee blocked both the
semantic picker's callable-object dispatch and the IR
lowerer's call-target resolution, so the closure's templated
`operator()<R>` never instantiated for the call-site range
type and pipe form left `auto tv` as a `?`-typed
placeholder)*. Filed 2026-06-09. **Step 1 resolved
2026-06-09**:

- [`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)
  — `callee_path` peels `NamedCast(Type, NameRef)` callees so
  the semantic picker reaches its callable-object dispatch
  with the inner Variable. CB-135's outer-class-instance
  search then finds the closure's class instance in the
  registry and `materialise_pick_with_outer` materialises
  the substituted `operator()<vector<int>>`.
- [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp) —
  `lower_call_expr` peels the same shape at IR-lowering
  time, copying the outer NamedCast's `resolved_decl` (the
  picker's pinned operator() Function) onto the synthesised
  NameRef callee so `resolve_call_target_free`'s
  `fn_ast_to_ir_` lookup hits the materialised method
  instead of the original closure ParamDecl. Restricted to
  NameRef-wrapped casts so unrelated cast-of-prvalue shapes
  (`static_cast<F>(make_fn())(x)`) keep their existing
  prvalue-callable handling.

Goldens covering step 1:
- [`tests/std/ranges/transform_closure_operator_call.in`](../../tests/std/ranges/transform_closure_operator_call.in)
  — direct closure invocation `closure(v)` materialises the
  substituted `__transform_closure<F>::operator()<vector<int>>`
  and constructs a well-typed `transform_view`.
- [`tests/std/ranges/transform_pipe_size.in`](../../tests/std/ranges/transform_pipe_size.in)
  — full pipe form `v | views::transform(lambda)` with
  `tv.size()` exercising the friend-`operator|` →
  callable-object dispatch path end-to-end up to the view
  type's size CPO.

**Step 2 resolved 2026-06-09**:

- [`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)
  — `resolve_member_call` falls through to a field-as-callable
  branch when the member-lookup found a `DeclKind::Variable`
  (a Field) but no `DeclKind::Function`. Mirrors the bare-
  `NameRef` callable-object dispatch in `resolve_callee`
  (~line 2841): peel the Field's type slot to the class
  TID/NameRef, look up its class scope, surface
  `operator()` candidates, and run the picker. The IR layer
  already had the matching MemberAccess-callee field branch
  in `lower_call.cpp:2212-2251`; the semantic gap was the
  only missing piece. Source shape:
  `parent_->fun_(*current_)` in every range-adaptor view's
  iterator dereference.

The semantic + IR layers now lower
`transform_view::iterator_impl<false>::operator*`'s body
cleanly: `(Call operator() (&FieldAccess fun_) (LValueToRValue *current_))`,
pinning `__lambda::operator()(int)` as the target.

**Step 3 resolved 2026-06-09** across two coordinated
pieces:

- [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
  — `Request` gained an `outer_use_site` field that captures
  the outer TID when the inner TID is reached through
  `TemplateId(QualifiedName(OuterTID, NameRef Inner),
  InnerArgs)`. The queue loop in `instantiate_all` resolves
  `outer_use_site` to the materialised outer Instance and:
  (a) swaps in that instance's LOCAL inner template (whose
  body already has V, F substituted from the outer's prior
  materialisation) in place of the global primary, so
  references to the outer's injected class name (`Outer`,
  `transform_view`) inside the inner's typedefs resolve to
  the concrete instance; (b) passes the outer instance as
  `outer_class_inst` to `materialize_one` so its existing
  outer-args augment branch binds V, F into the inner's
  `effective_mapping`.
- [`src/ir/lower_collect.cpp`](../../src/ir/lower_collect.cpp)
  — `collect_one_constructor` anchors `current_scope_` at
  the owning class scope before lowering ctor param types,
  mirroring what `flatten_class_fields` does for fields and
  `collect_one_function` does for non-ctor methods. Without
  this, a substituted ctor's `Parent& parent` (where
  `Parent` is a class-scope `using`-alias) lowered with
  whatever stale `current_scope_` the caller left set —
  typically the outer namespace — from which the alias
  isn't reachable, and emitted `(Reference ?)`.

Goldens:
- [`tests/std/ranges/nested_tmpl_outer_args.in`](../../tests/std/ranges/nested_tmpl_outer_args.in)
  — the minimal repro: a nested class template inside an
  outer class template uses a `using Parent = Outer;`
  typedef and its ctor takes `Parent&`. Pre-fix this lowered
  the ctor param as `(Reference ?)` and the runtime
  null-dereffed on the first field access through `p_`.

The full `v | views::transform(lambda)` end-to-end iteration
chain is unblocked semantically and at IR-collect time — the
iterator class's fields and ctor param types now resolve
correctly. A runtime gap remains specifically on
`tv.begin(); *it;` — separate from Step 3's substitution
plumbing — and likely lives in the cps-interp side around
how the iterator's `parent_` Pointer gets bound when the
ctor's reference param itself was bound through a
`(UnaryOp AddrOf (UnaryOp Deref (LValueToRValue (VarRef
this))))` indirection from `begin()`'s
`return iterator_impl(*this, ...)`. Filed as a separate
follow-up; not blocked on CB-214 step 3.

**CB-212** *(alias-template TemplateIds in a friend operator|'s
return type don't reduce post-substitute; pipe form produces
a duplicate `ref_view<remove_cvref_t<vector<int>>>` instance
keyed differently from the user-written
`ref_view<vector<int>>`, and the duplicate's `size()` /
`begin()` recurse infinitely at runtime)*. Filed 2026-06-07.

After CB-211 wired up the CRTP-friend pipe path, `v |
views::all` resolves to `operator|<vector<int>&>` whose body
returns `ref_view<remove_cvref_t<vector<int>>>(r)`. The
substitute pass replaces R but leaves
`remove_cvref_t<vector<int>>` as a literal alias-template
TID. The resulting instance lands in
`module_->classes` under the unreduced name. Its `size()`
method body's call to `__size_fn{}(*r_)` doesn't find the
substituted-for-vector overload (no
`__size_fn::operator()<vector<int>&>` exists for it — the
existing `__size_fn::operator()<R&>` was materialised in a
different chain where R was tied to the reduced-form
ref_view), and the runtime call falls back to the primary's
recursive `(this->operator()(t))` body.

Minimal repro:

```cpp
#include <ranges>
#include <vector>
int main() {
    std::vector<int> v;
    v.push_back(1);
    auto av = v | std::ranges::views::all;
    return av.size() - 1;       // SIGKILL — infinite recurse in size()
}
```

The IR class for `av` is `ref_view<remove_cvref_t<std::
vector<int, allocator<int>>>>` (unreduced); the explicit-
construct path produces `ref_view<std::vector<int, allocator
<int>>>` (reduced), which works end-to-end. Direct
construction `std::ranges::ref_view<std::vector<int>> rv(v);
rv.size()` is the working baseline.

**Status as of 2026-06-08:** all four phases landed; CB-212
fully closed. Phases 1-3 detail below; Phase 4 (mapping-VALUES
reduction before substitute) followed the same day and is the
last entry in this CB.

**Phase 1 — null-safety in tree walkers.** Landed.
[`src/parser/ast.cpp`](../../src/parser/ast.cpp) +
[`src/semantics/substitute.cpp`](../../src/semantics/substitute.cpp)
make `deep_copy` and `substitute`'s `walk` skip-on-null in the
`children` loop. Both passes used to deref `*c` unconditionally;
tombstone-aware AST mutations (parser recovery slots, post-fuse
param-list gaps, mid-pipeline substituted trees) leave nullptr
children that existing semantics walkers skip defensively but
these two crashed on. Standalone improvement — no behavioural
diff on the current test surface but unblocks any future
caller of `deep_copy` / `substitute` from a fresh entry point.

**Phase 2 — single ST-aware canonical-spelling entry point.**
Landed.
[`src/semantics/canonical_name.h`](../../src/semantics/canonical_name.h) +
[`src/semantics/canonical_name.cpp`](../../src/semantics/canonical_name.cpp)
add a `PreSpellHook` plumbing point. The new
`canonical::spell(node, out, hook)` overload routes each
template-arg through an optional hook before spelling; the
hook may return a replacement tree (e.g. an alias-template
reduction) and the canonicaliser spells the replacement
THROUGH the same hook so nested arg positions keep reducing.
The no-hook `spell` overload is unchanged.
[`src/semantics/instantiate.h`](../../src/semantics/instantiate.h) +
[`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
expose `try_reduce_alias_template_id` (the reducer) and
`alias_reduce_hook` (a `PreSpellHook` factory over the
SymbolTable). The reducer owns a private `deep_copy(tid)`
before handing pointers to `substitute`'s mapping (so the
chain-reduce recursion doesn't deref stale borrowed pointers
when an inner frame's tree dies), and commits the reduction
only when the result is "fully reduced" — no
`typename TID::member` residue, no further alias TID head.
Currently unused by the registration / lookup paths; held
ready for the Phase 3 attempt below.

**Phase 3 — wire the hook into spell_canonical + lower_type.**
**Landed 2026-06-08.** Two changes:

- Wiring `alias_reduce_hook` into
  [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)'s
  `spell_canonical` arg-emission AND
  [`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp)'s
  `Lowerer::spell_arg` so both the registration-side and the
  lookup-side canonical agree on the alias-reduced form. The
  reducer also chain-reduces (`remove_cvref_t<T>` →
  `typename remove_cvref<T>::type` → `remove_cv_t<remove_
  reference_t<T>>` — another alias TID).
- A heap-use-after-free fix in
  [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)'s
  `try_reduce_qname_member`. `SpecMatch::spec_mapping` holds
  raw `const Node*`s into trees that
  `SpecMatch::mapping_storage` deep-owns; the previous code
  `std::move`'d `spec_mapping` out of `sm` but let
  `mapping_storage` die at end-of-block, leaving the mapping
  pointers dangling. AddressSanitizer pinpointed it directly:
  `heap-use-after-free` in `deep_copy(Node const&)` at
  `ast.cpp:164`, freed by `SpecMatch::~SpecMatch()` at
  `specialize.h:19`. The fix is one line — move
  `mapping_storage` into a call-scoped local alongside the
  mapping move, so storage lifetime tracks usage.

This UAF was the root of the non-determinism that the initial
Phase 3 wiring attempt hit: 20 prior runs of `make_pair_basic`
gave a `0 0 134 0 0 0 0 0 0 0 0 0 0 134 134 0 0 0 139 0` mix
of OK + SEGV / SIGABRT depending on allocator reuse. Post-fix,
30 runs return `0` deterministically.

The lesson: when investigating non-deterministic compiler
behaviour, AddressSanitizer is the first stop — not deeper
tracing or hand-audits of mutable state. ASan localised the
exact line that took two days of investigation in
[`src/semantics/instantiate.cpp:341`](../../src/semantics/instantiate.cpp#L341)
from a single failing run.

**Phase 4 — reduce mapping VALUES before substitute.**
**Landed 2026-06-08.** Phase 3 made the registration KEY
agree across paths, but the substitute-input MAPPING still
carried alias-template TIDs: when
`operator|<vector<int>&>`'s body's call
`ref_view<remove_cvref_t<R>>(r)` was materialised with
R = vector<int>&, the resulting `materialize_one` saw
`[R → remove_cvref_t<vector<int>&>]`. Substituting the
ref_view body with that mapping typed
`r_` as `remove_cvref_t<vector<int>&>&` and the body's
`ranges::size(*r_)` then failed to instantiate
`__size_fn::operator()<vector<int>&>` — the picker can't
match a templated `operator()` against an alias-TID arg,
so it gave up silently and the runtime hit the CPO primary's
recursive stub.

The fix lives in
[`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
just before the body-substitute call: walk
`effective_mapping`, run each TemplateId-shaped value
through `try_reduce_alias_template_id`, and substitute the
reduced shape (storage for the owned reduced trees lives
in a call-scoped `mapping_reduced_storage` vector). After
this, `R` substitutes as `vector<int>&` everywhere in the
body, the `ranges::size(*r_)` call resolves to
`__size_fn::operator()<vector<int>&>`, and the picker
materialises it. The `size()` IR Function gains its
`(Returns (Int 64 unsigned))` clause and the runtime call
goes through the CPO's substituted body instead of the
primary's stub.

End-to-end pipe form now works:
`tests/std/ranges/pipe_size_then_iterate.in` is
unskipped and green — `v | views::all` produces an `av`
whose `.size()` returns 3 and whose `begin()/end()` iterate
correctly through `1 + 2 + 3 = 6`.

**CB-211** *(CRTP-injected hidden friend `operator|` declared
inside a class template was unreachable via ADL on a derived
class — `Derived : Base<Derived>`; the friend never got
substituted with `D = Derived` AND the base inheritance link
itself was broken for TemplateId-shaped bases)*. Filed
2026-06-06. **Resolved 2026-06-07** across five pieces:

- [`src/semantics/scope_builder.cpp`](../../src/semantics/scope_builder.cpp)
  — base-spec resolution now handles
  `BaseSpec(TemplateId(Head, Args))`. Without this,
  `Derived : Base<Derived>` left `Declaration::bases` with a
  null slot; both inherited method lookup and hidden-friend
  ADL reachability went dead at the CRTP boundary.
- [`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp) —
  `resolve_class_decl` lowers a `TemplateId` base by calling
  `lower_type` on it, pulling the resulting `class_def->
  ast_back` back to the instance's Declaration via the
  class scope's `owning_decl`. This is what
  `flatten_class_methods` reads to thread inherited methods
  through the IR-side `Class::bases`.
- [`src/semantics/substitute.cpp`](../../src/semantics/substitute.cpp)
  — rerouted-friend bodies don't see the class template's
  params via ordinary name lookup (the friend Declaration
  was moved to the enclosing namespace by scope_builder's
  ADL-invisibility logic), so `mark_dependent_names` never
  flags `D` references as `is_dependent`. Added a narrow
  fallback: when a NameRef has NO `resolved_decl` AND its
  text matches a mapping key AND it sits in a type-shape
  parent (`Reference`/`Pointer`/`QualifiedType`/`TemplateArgList`,
  the same gate the existing injected-class-name path uses),
  substitute as a template-param use. Skips bare ParamDecl
  name slots and other non-type contexts so non-CRTP
  templates keep their pre-CB-211 behaviour.
- [`src/semantics/symbol_table.{h,cpp}`](../../src/semantics/symbol_table.h)
  + [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
  — added a side table `instances_of(primary)` (separate from
  `specializations_of`, which only carries USER-WRITTEN
  partial/explicit specs). `instantiate_one` registers each
  implicit instance after pinning `specialization_of`.
  Without the split, the partial-spec picker would treat
  implicit instances as competing user-written specs and
  mis-match against them (`inplace_vector`'s `operator==`
  ambiguity, `numeric_limits<size_t>`'s `size_t` typedef
  override, etc.).
- [`src/semantics/adl.cpp`](../../src/semantics/adl.cpp) — ADL
  now walks `instances_of(d)`'s `hidden_friends` and PREFERS
  them over the primary's when any instance has substituted
  friends (the primary's `(const D&, const D&)`-style
  signature collides with the instance's
  `(const Cls<int>&, const Cls<int>&)` substituted form, and
  the picker's tie-break wins the wrong one half the time).
  Falls back to the primary's `hidden_friends` when no
  instance contributes — preserves the pre-CB-211 path for
  non-template classes and class templates with no
  friend-bearing instances.

Regression:
[`tests/std/algorithm/crtp_hidden_friend.in`](../../tests/std/algorithm/crtp_hidden_friend.in)
— CRTP base injects `template<R> friend auto operator|(R, const
D&);`. Two derived classes (`AddOne`, `TimesTwo`); ADL on
`(int, AddOne)` picks the `AddOne`-bound substituted friend;
ADL on `(int, TimesTwo)` picks the `TimesTwo`-bound one. Both
return the closure's `operator()` result with correct
arithmetic.

Follow-on landed 2026-06-07: pipe-syntax for the no-arg
adaptors (`v | views::reverse`, `v | views::all`,
`v | views::common`, …) and for explicit-construct closures
(`v | __take_closure<int>{2}`) now resolves to the right
view type. Three pieces in [std/ranges](../../std/ranges):

- Forward declaration of `range_adaptor_closure` near the top
  of the file so the CRTP-derived `__*_fn` types — which sit
  hundreds of lines BEFORE the full definition — resolve
  their base at scope-build time. Without the forward
  declaration, `__all_fn::bases` got a null slot and
  hidden-friend ADL went dead at the CRTP boundary; the
  previous CB-211 fixes for `__filter_fn` / `__transform_fn`
  appeared to work for the user-namespace minimal repros
  because the closure type was defined BEFORE the derived
  classes there.
- Removal of the namespace-scope stub
  `template<class R, class C> requires (range<R>) constexpr
  auto operator|(R&&, C&&) { throw 0; }`. The stub was
  meant as a fallback while the friend was unreachable; now
  that the CRTP friend resolves, the stub silently won
  pick_best (two template params vs the friend's one,
  fewer constraints needed) and `throw 0`'d at runtime. The
  hidden-friend pair on `range_adaptor_closure<D>` is the
  source of truth.
- Closure types for the 1-arg adaptors (`__filter_closure`,
  `__transform_closure`, `__take_closure`,
  `__take_while_closure`, `__drop_closure`,
  `__drop_while_closure`) each derive from
  `range_adaptor_closure<…>`. The corresponding
  `__filter_fn::operator()(Pred)` / `__transform_fn::
  operator()(F)` / `__take_fn::operator()(D)` / … unary
  forms now return the closure instead of `throw 0`, so
  `views::transform(lambda)` produces a real piping closure.

Regression:
[`tests/std/ranges/pipe_syntax.in`](../../tests/std/ranges/pipe_syntax.in)
— asserts the binary pipe expression resolves to a concrete
view type for `views::reverse`, `views::all`, `views::common`
and explicit-closure construction. Static-asserts on
`decltype(rv)` confirm the type isn't the `?`-typed
placeholder that `BinaryOp BitOr` produces when `operator|`
fails to dispatch.

Remaining at the time of this entry was runtime iteration
over the resulting views (`rv.size()`, `rv.begin()`, deref) —
CB-212 closed the `views::all` path 2026-06-08
([`tests/std/ranges/pipe_size_then_iterate.in`](../../tests/std/ranges/pipe_size_then_iterate.in)
exercises full `size()` + iteration end-to-end). The
`views::transform(lambda)` chain still needs the templated
`operator()` of the closure to instantiate for the specific
call-site range type — separate work, no CB filed yet.

**CB-210** *(callable-object dispatch went inert when a variable's
type was deduced by `auto` from a function return whose return type
is a class template defined in a foreign namespace — the templated
`operator()` never got instantiated and `cl(v)` lowered to a
placeholder)*. Filed 2026-06-06. **Resolved 2026-06-06** in
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp).

The callable-object branch of `resolve_callee` built a `tpath`
from the variable's type-slot TemplateId head and re-ran
`lookup` with `from_scope = d->owning_scope`. When the deduced
type was a bare `TemplateId(NameRef ClosureCls, args)` whose
`ClosureCls` lives in another namespace, lookup from the call
site's scope missed and the branch quietly fell through —
leaving the call's `resolved_decl` pinned to the receiver
Variable itself, not to its `operator()`. The downstream
`lower_call` then walked the receiver class's method list,
found no `operator()` (still un-instantiated for the requested
arg pack), and emitted `(Placeholder "call callee shape not
yet lowered")`. The explicit-construct shape
(`ns::Cls<int> cl{1};`) sidestepped this because the type slot
was a `QualifiedName` carrying the path, so the `tpath` walk
crossed the namespace boundary cleanly.

The fix short-circuits the re-lookup by reading
`resolved_decl` off the type-slot's head NameRef (or the
QualifiedName's leaf NameRef) — the resolver pins it during
prior passes, so it carries the right class Declaration
regardless of the call site's namespace. The original
`tpath`-based lookup still runs when the head carries no pin
(preserves the pre-CB-210 path for unqualified bare names in
the same scope).

**CB-207** *(`static_cast<T&&>(t)` synthetic AddrOf wrap leaked
into value-operand positions, so transparent `<void>` functor
bodies compared parameter-slot addresses)*. **Resolved 2026-06-06**
across two pieces:

- [`src/ir/lower_expr.cpp`](../../src/ir/lower_expr.cpp) — the
  reference-target cast branch now marks the synthetic AddrOf
  node produced by `bind_ref` with `int_value = 1`, distinguishing
  it from user-written `&x` (which leaves the flag at the default
  0). The marker lets downstream value-context consumers peel
  only the synthetic wrap.
- [`src/ir/lower_operators.cpp`](../../src/ir/lower_operators.cpp)
  — `lower_binary_op` peels the marked AddrOf before
  `to_rvalue`, so the surrounding `==` / `<` / `+` / … reads
  through the underlying reference lvalue and gets the
  referent's value. Reference-binding sites (move ctor
  forwarding, `__builtin_addressof(static_cast<T&>(u))`,
  reference-typed param init) ignore the marker and consume the
  AddrOf as-is. Mirrors the same shape Spaceship has had since
  CB-96.

Regression test:
[`tests/std/functional/transparent_void_compares.in`](../../tests/std/functional/transparent_void_compares.in)
covers equal_to / not_equal_to / less / greater / less_equal /
greater_equal / plus / minus / multiplies / divides on
literals, lvalues, and across distinct vs identical operands.
Unblocks every `<void>`-spec functor as a generic predicate
(boyer_moore-shape searchers, transparent container lookups).

**CB-208** *(parameter with a non-literal default-argument
expression followed by another parameter dropped the whole
declaration — function / ctor never got collected on its class)*.
Filed 2026-06-06. **Resolved 2026-06-06**.

Root cause: `binary-op` fires for the inner sub-expressions of
the default (e.g. `get99()` → `CallExpr`, `1 + 1` → `BinaryOp(+,
1, 1)`, `H()` → `CallExpr`), consuming and tombstoning the
original tokens. The outer `name = init` then fuses to
`BinaryOp(=, NameRef, InitExpr)` at the slot. When
[`src/parser/rules/param_list.cpp`](../../src/parser/rules/param_list.cpp)'s
unfuse path (lines 198-203) extracts the children and
`insert()`s the init at `j+1`, the original `=` token's slot
(now `j+2`) carries an inner-fuse tombstone. The post-slot
comma check at line 287 used the 2-arg raw `peek(p, j)` which
returns `null` on tombstones, so the slot loop broke early and
the rule rejected the whole declaration because of the
trailing live children.

Fix in
[`src/parser/rules/param_list.cpp`](../../src/parser/rules/param_list.cpp)
(two pieces, both small):

- A `skip_tombs(jj)` helper advances `jj` past null slots. Use
  it ONLY on the comma-check walk — slot indices (`slot.type` /
  `slot.name` / `slot.init`) stay raw so the post-loop
  ParamList build reads the correct positions. Adding the skip
  at the slot-start was the wrong move (broke ~690 tests in
  the first attempt): the slot.type RAW index is fed to
  `fresh(NodeKind::ParamDecl, *p.children[s.type], …)` and
  advancing past the live type slot pointed at the wrong node.
- After the loop, `*p.children[consume - 1]` is the
  ParamList's end-position argument to `fresh`. When the loop
  consumed a tombstoned tail (which is exactly the new state
  after the skip_tombs lets the loop walk further), `consume -
  1` indexes a null slot and segfaults on dereference. Walk
  `end_pos` back to the nearest live child before the `fresh`
  call.

Regression test:
[`tests/std/algorithm/param_default_call_expr.in`](../../tests/std/algorithm/param_default_call_expr.in)
covers all the trigger shapes — non-trailing call expression
defaults (`int b = get99()`), arithmetic-chain defaults (`int b
= 1 + 1`), brace-init defaults (`H h = H{}`), paren-construct
defaults (`H h = H()`), plus the multi-default-in-a-row shape.

Unblocks: `boyer_moore_searcher` /
`boyer_moore_horspool_searcher` construction (4-param ctor with
`Hash = Hash(), BinaryPredicate pred = BinaryPredicate()`
defaults). The `operator()` bodies were already implemented
during the previous `<algorithm>` pass and waited on this fix.

**CB-207** *(`static_cast<T&&>(t)` in transparent-functor body
lowers as `AddrOf(t)`, so the subsequent built-in `==` / `<` /
`+` compares or operates on REFERENCE addresses instead of
dereferenced values)*. Filed 2026-06-06. Affects every `<void>`
transparent specialisation in
[`std/functional`](../../std/functional): `equal_to<void>`,
`not_equal_to<void>`, `less<void>`, `greater<void>`,
`less_equal<void>`, `greater_equal<void>`, `plus<void>`,
`minus<void>`, … — every body spelled as
`static_cast<T&&>(t) op static_cast<U&&>(u)`.

Minimal repro:

```cpp
#include <functional>
int main() {
    std::equal_to<void> eq;
    return eq(3, 3) ? 10 : 20;  // expect 10, got 20
}
```

IR for the instantiated body shows the forwarding-cast operand
encoded as `(UnaryOp AddrOf (VarRef t))` rather than an
LValueToRValue of the dereferenced reference:

```
(Function equal_to<void>::operator()<int, int>
  (Param t (Reference (Int 32 signed)))
  (Param u (Reference (Int 32 signed)))
  (Body (Block (Return (Convert (BinaryOp Eq
    (UnaryOp AddrOf (VarRef t))
    (UnaryOp AddrOf (VarRef u))))))))
```

So `eq(3, 3)` compares the addresses of t's and u's parameter
slots (always distinct) rather than their values — returns
`false` for any input pair. `plus<void>` reaches "cannot add two
pointers" at runtime for the same reason; `less<void>` returns
the wrong ordering.

The trigger is the `static_cast<T&&>(...)` lowering when T deduces
to a reference type (so `T&& = int& && = int&` after reference
collapsing). The standard says the cast produces an lvalue / xvalue
expression referring to the same object as `t`, so the subsequent
built-in operator should see int-valued operands; cpplet's IR
treats the casted Reference operand as if it were the underlying
`Value*` pointer payload. Likely in
[`src/ir/lower_expr.cpp`](../../src/ir/lower_expr.cpp)'s
NamedCast / CastExpr branch when the target type is `ReferenceType`
of an existing reference variable — needs an LValueToRValue
emission instead of (or before) the AddrOf encoding.

Workaround: drop the `static_cast<T&&>(…)` and rely on plain
`t op u` — the operands already are forwarded references with
correct value category. Mirror tactic the resolver passes already
take elsewhere. Until the cast lowering is fixed, the
`<void>`-spec bodies should be respelled this way so they actually
return the value-compare result the standard requires.

Blocks: any `<void>`-spec functor used as a predicate / binary
op (sort with `less<>`, partition with `less_equal<>`,
boyer_moore searchers using `equal_to<>`'s pred path, transform
with `plus<>`, …). Concretely surfaced while implementing
boyer_moore's operator() — `pred_(*a, *b)` via `equal_to<void>`
never matched and the search returned `{last, last}` for every
input.



**CB-209** *(`iterator_t<conditional_t<bool, …>>` inside an
outer-class-template instance scope — the substituted iterator
body's `Base` alias chase rejected in `lower_type` because the
recursive call ran with `current_scope_` still anchored at the
INNER caller's scope, so the alias chain
`iterator → pointer → T*` never reached the substituted
instance's class-scope aliases)*. Filed 2026-06-06.
**Resolved 2026-06-06** in
[`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp) across
three pieces:

- The CB-202(c) `decltype(ranges::CPO(declval<T&>()))` path
  re-anchors `current_scope_` to the enclosing
  substituted-instance class scope before recursing into a
  member-alias body. Without the swap the chain
  `vector<int>::iterator → pointer → T*` lost track of the
  enclosing vector<int> by the time it dereferenced the next
  member alias, fell back to the PRIMARY's pinned
  `resolved_decl` for `pointer` (target `T*` is dependent),
  and `alias_scope_eligible` declared it ineligible — null
  result, `(Field current_ ?)`.
- The QualifiedName `Cls<args>::leaf` path (`iter_f`,
  `iter_t` lookups at the user site) applies the same
  scope-swap so further class-scope aliases the body
  references resolve against the substituted-instance scope,
  not the original caller's.
- The TemplateId lookup adds a "prefer-current-scope" pass
  that joins `current_scope_`'s owning-class name with the
  canonical (e.g. `TView<vector<int>>::iter<false>` for
  bare `iter<false>`). Resolves the suffix-match ambiguity
  when multiple outer instances exist (here both
  `TView<vector<int>>` and `TView<vector<int, allocator<int>>>`
  carry an `iter<false>`); the bare suffix-match used to fall
  through as ambiguous.

Regression:
[`tests/std/ranges/transform_view_iterator_t.in`](../../tests/std/ranges/transform_view_iterator_t.in)
— exercises `user::TView<std::vector<int>>::iter_f`/`iter_t`
where each `iter<Const>` carries `iterator_t<conditional_t<…>>`
and the `p` field is read/written/incremented end-to-end.
Direct-ctor construction of
`std::ranges::transform_view` now also lowers cleanly
(`(Field current_ (Pointer (Int 32 signed)))`); the pipe-syntax
form `v | views::transform(...)` still hits the closure-object
stubs (`__transform_fn::operator()(F)` and
`range_adaptor_closure::operator|` are `throw 0;` placeholders)
— that's view-pipeline machinery, separately tracked under
the std/ranges TODO surface, not a compiler blocker.

**CB-206** *(an inner class template instantiated as a concrete
specialization from inside an outer-class-template instance
binds with the OUTER template's params still dependent — broken
instance carries `?`-typed fields)*. Filed 2026-06-05.
**Resolved 2026-06-06** across three pieces, plus a sibling
follow-on 2026-06-06 that fixed `conditional_t<true, T, F>`
reduction (see the bottom of this entry):

- [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
  — `scan_for_requests` now takes an optional `local_templates`
  map; the per-instance scan loops in `instantiate_all` build
  the map from the substituted body and pass it. When a
  TemplateId reference inside an instance body names a
  template that's also in the local map, the request's
  `template_decl` switches to the SUBSTITUTED local copy
  (where the outer mapping is already woven in). For our
  `Wrap<int>` instance, the body carries `template<int N>
  class Iter { using Picked = pick_t<N, int, int>; };`
  (V→int already applied), so `Iter<1>` instantiates from
  this local copy and produces a fully concrete
  `Wrap<int>::Iter<1>` instance.
- [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp)
  — `scan_for_requests` also takes a
  `surrounding_template_names` set, threaded down the
  recursion. When descending into a TemplateDecl with
  DEPENDENT params, the set is extended with all templates
  declared inside the body. Inner TemplateIds whose name is
  in the set are skipped at root-scan queueing — without the
  shadow the root scan would create the broken
  `Wrap::Iter<1>` (primary-prefixed, V still dependent) from
  the primary's `iterator = Iter<1>` alias and that would
  shadow the correctly-substituted instance later. The set
  shadows only INNER templates; references to external
  templates (`integral_constant<size_t, 0>` in `rank<T>`'s
  base-spec) still queue normally so primary bodies that
  alias external concrete TemplateIds keep producing their
  instances.
- [`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp) — a
  suffix-match fallback in the class-template-id lookup
  path. The TemplateId reference's resolved_decl still pins
  at the primary's nested class, so
  `canonicalize_template_id` spells the BARE leaf
  (`Iter<1>`) — not the outer-prefixed
  `Wrap<int>::Iter<1>`. After the bare lookup and existing
  default-arg / strip-defaults fallbacks miss, walk
  `module_->classes` and accept any class whose name ends
  with `"::" + bare_canonical`. Single-match wins; ambiguous
  matches fall through, so a sibling `Other<int>::Iter<1>`
  wouldn't accidentally hijack the resolution.

Regression test:
[`tests/std/algorithm/nested_template_instance.in`](../../tests/std/algorithm/nested_template_instance.in)
covers the `Wrap<V>::Iter<N>`-shape access pattern with the
`pick_t`-based selector, multiple specialization arities
(`Iter<1>` / `Iter<0>`), and field round-trip.

Unblocks: the iterator_impl-instance build for
`transform_view`'s `template<bool Const>
class iterator_impl` — the substituted
`transform_view<vector<int>, F>::iterator_impl<false>`
instance now correctly types `parent_` as `Pointer(Struct
transform_view<vector<int>, F>)`. Filter_view / take_view /
drop_view / reverse_view already worked end-to-end after CB-205
/ CB-202(c).

**Follow-on (2026-06-06): `conditional_t<true, T, F>`
reduction.** The primary-template-body fallback in
`lower_type`'s QualifiedName branch (line ~699+) was over-broad:
the `primary_has_partial_specs` gate skipped the body walk
whenever ANY partial spec existed on the primary, even when none
matched the requested args. For `conditional<true, const X, X>`
the `<false, T, F>` partial spec doesn't match B=true, so the
primary IS the canonical pick per C++ rules and should drive the
fallback. Two pieces:

- [`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp) —
  `primary_has_partial_specs` renamed and re-cast as
  `primary_has_matching_spec`. Calls
  `select_specialization` (with the existing truncated-arity
  retry) and only sets the flag when a partial spec actually
  matches the requested args. No partial match → fall through to
  the primary body walk.
- [`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp) —
  removed the identity-stub gate inside the primary-body walk
  that bailed when the body was `using type = T;` and the arg
  was ref/cv qualified. The gate was a workaround predating the
  matching-spec narrowing; with the narrower outer guard, the
  inner gate's "decay-style fallback" concern doesn't apply
  (decay traits handle their ref/cv cases in partial specs, so
  those don't reach this branch).

Regression test:
[`tests/std/algorithm/conditional_t_true_branch.in`](../../tests/std/algorithm/conditional_t_true_branch.in)
exercises `conditional_t<true, const V, V>` inside a nested
template, plus `conditional_t<true, A, V>` /
`conditional_t<false, A, V>` at outer-template level.

**CB-205** *(`auto` inside a class with an inner-iterator having
`operator*` plus callable-class fields called as `pred_(x)` lose
implicit `this`, plus `it != e` skip the `==`-rewrite when `it` is
auto-deduced to a nested ClassDecl)*. Filed and **resolved
2026-06-05** across six pieces — root cause turned out to be a
stack of independent bugs that all surfaced when filter_view's
`begin()` body, `iterator::operator++`, and the surrounding
`while (it != e) { … ++it; }` loop were exercised end-to-end:

- [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp) —
  `spell_strip` (the receiver-class spelling used by
  `MemberAccess` → `infer_type` to find the registered instance):
  spell the TOP-LEVEL head BARE (leaf-only) but spell argument
  paths FULLY (with namespace prefix). Matches the form
  `InstanceRegistry::by_name` stores under (`fv<std::vector<int>,
  IsEven>`) so receiver-class lookup for a cross-namespace
  TemplateId arg actually hits. A qualified-path retry was also
  added for QualifiedName-headed bases.
- [`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp) —
  `resolve_class_decl` for a bare `NameRef` previously walked the
  scope chain first and only consulted `name.resolved_decl` as a
  last-resort fallback. Inside a class whose name shadows a
  same-name local typedef alias (e.g. `iterator` inside the inner
  iterator class shadows the outer `using iterator = ...`), the
  scope walk wins and never peels. Fix: keep the walk, but if the
  pinned `resolved_decl` is itself a `UsingAliasDecl` /
  `TypedefDecl`, prefer the pin — narrow gate keeps the original
  walk-first behaviour for non-alias decls intact.
- [`src/ir/lower_operators.cpp`](../../src/ir/lower_operators.cpp)
  — `lower_unary_op` now compares the lowered operand's class to
  the pinned operator's `owning_class` and falls back to the
  free-operator path when they mismatch (with a cached operand
  IR to avoid double-lowering side effects). Required for the
  `*current_` dispatch when the pinned operator targeted the
  wrong class.
- [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp) — new
  callable-class FIELD branch in the post-target arm of
  `lower_call_expr`. When the call resolves to some other class's
  `operator()` and the callee `NameRef` matches a FIELD of the
  enclosing class, synthesise `&((*this).field)` as the implicit
  `this`. Fields aren't in `var_map_` so the existing recv-var
  scope walk left the call with no `this`, and the IR emitted a
  `Call(operator(), arg)` whose lone arg was bound to the
  callee's `this` slot — silently producing wrong return values
  (or crashes for stateful predicates). Surfaces in
  `filter_view::begin()`'s `while (it != e && !pred_(*it)) ++it;`.
- [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp) — mirror
  branch for the MemberAccess-callee shape `obj->field_(args)` /
  `obj.field_(args)`. Inside `iterator::operator++`,
  `parent_->pred_(*current_)` lowers with `callee.kind ==
  MemberAccess`, the existing find_field path only handled
  function-pointer fields, and a class-typed field with
  `operator()` fell through to "method not found". Fix: when
  `find_field` yields a struct-typed field with `operator()`,
  build the FieldAccess chain on the receiver and emit a member
  call with `&field` as the implicit `this`.
- [`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)
  — `operand_is_class_typed` now treats a `NameRef` whose pinned
  `resolved_decl` is a `ClassDecl` as class-typed without going
  through ordinary lookup. Required for the `!=` → `==` rewrite
  path: `auto`-deduction stashes the inner `iterator` class name
  as the var's type slot, but `iterator` isn't visible via
  ordinary lookup at the outer call site (it's nested in the
  template instance), so the rewrite gate failed and `it != e`
  silently degraded to a bitwise BinaryOp Ne on structs — every
  `while (it != e)` loop ran zero iterations.

Unblocks: `filter_view`, `take_view`, `drop_view`, `reverse_view`,
`iota_view`, `repeat_view` end-to-end iteration. New regression
tests:
[`tests/std/ranges/filter_view.in`](../../tests/std/ranges/filter_view.in)
covers stateless + stateful predicates plus the empty / all-pass
edge cases;
[`tests/std/ranges/take_drop_view.in`](../../tests/std/ranges/take_drop_view.in)
extends to drop_view iteration.

**CB-202(c)** *(open part of CB-202: drop_view iteration /
chained ranges::begin + iterator arithmetic inside `std::ranges`
classes)*. **Resolved 2026-06-05**. Root cause: `infer_type`'s
`BinaryOp` branch did not peel using-alias / typedef chains on
its operand types before classifying them, so when a CPO call
expression's `auto`-return slot came back as the member alias
(e.g. `vector<int>::iterator`) the lhs of `ranges::begin(v) + 2`
failed the pointer check and the whole expression's inferred
type fell back to `nullptr`. That left the surrounding `auto`
unresolved (`auto it` typed `?` in IR), and `++it` / `*it` then
null-dereffed at runtime.

Fix in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp):
peel each operand through `unwrap_alias` after `infer_type`
returns, before the pointer-arithmetic and rank ladders run. Same
trick the existing MemberAccess branch uses on the receiver — now
applied uniformly to BinaryOp operands so iterator-typed CPO
results compose correctly. Unblocks `drop_view`-style begin()
bodies and any other `auto fn() { return CPO(v) + n; }` shape.

Partial mitigation from earlier sessions
([`src/ir/lower_type.cpp`](../../src/ir/lower_type.cpp):
`decltype(ranges::CPO(declval<T&>()))` → member alias) was the
prerequisite that made `iterator_t<T>` resolve to a concrete
pointer at variable-declaration sites; this session's fix closes
the remaining `auto`-deduce gap.

**CB-204** *(forwarding-ref deduction wraps the arg twice when
the arg's type is a reference)*. **Resolved 2026-06-04**. A
function `void f(R&& r)` called with an lvalue arg `r` whose
declared type is `vector<int>&` (e.g. a reference parameter
upstream, a function returning `T&`, or `auto&`-deduced local)
bound `T` to `ReferenceType(ReferenceType(vector<int>))`
instead of `vector<int>&` (the correct lvalue-ref form). The
substituted parameter became a degenerate value at IR time —
the CPO's `operator()(T&& t)` body would later try to call
`t.begin()` on what the interpreter saw as null.

Fix in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp):
in the forwarding-ref deduction branch, when the call arg's
type is itself a `ReferenceType`, peel that outer reference
first; the arg's value category (lvalue/rvalue) drives the
binding via `arg_is_lvalue`, and the declared reference-ness is
absorbed by P's reference binding per [temp.deduct.call]/3.

Unblocks the range-form overloads of `ranges::find` /
`find_if` / `find_if_not` / `for_each` / `count` / `count_if`
/ `all_of` / `any_of` / `none_of` in `std/algorithm` — all
landed in this session alongside the fix.

**CB-203** *(default-arg fill on a class-template-id used as
another template's argument leaks across instance lookup)*.
**Resolved 2026-06-04** across three pieces:
- [`src/semantics/intrinsics.cpp`](../../src/semantics/intrinsics.cpp)
  — `__is_same` recursively fills missing trailing args from
  each TemplateId head's primary parameter defaults before
  comparing.
- [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp)
  — `MemberAccess → infer_type`'s receiver-class lookup picks
  up a strip-default-filled fallback canonical when the
  regular `tid_canonical` spelling misses. `build_mapping`
  mutates use-site TIDs in place to fill defaults, while
  `spell_canonical` at registration time spells the pre-
  mutation form, so the strip-filled retry is what bridges
  the two. The picked method's return-type NameRef is then
  repointed from the primary's nested class Decl to the
  instance's same-named member when they differ, so
  downstream `lower_type` finds the per-instance ir::Class.

Regression test:
[`tests/unit/template/nested_class_default_arg.in`](../../tests/unit/template/nested_class_default_arg.in)
covers `auto i = h.make()` on `H<mvec<int>>` plus
`__is_same` agreement with the explicit-default form
`H<mvec<int, int>>`.

Note: this only addresses the receiver-class-lookup +
nested-type return-type path. The full `filter_view` /
`transform_view` iteration tests still fail upstream of CB-203
on a different bug (cps-interp "FieldAccess parent is not a
struct value"), to be separated under its own CB if pursued.

**CB-202** *(in-namespace name-lookup family)*. Originally three
symptoms with the same family of in-namespace name-lookup faults.
All three resolved (full CB-202(c) writeup is up at the top of
this file alongside the CB-205 stack).

**(a) Partial-qualifier CPO call uses uninitialised reference.**
Resolved 2026-06-03. Inside a class whose enclosing namespace is
`std::ranges`, calling a CPO via the partially-qualified
`ranges::begin(base_)` form (i.e. dropping the `std::` prefix
because we are already inside `std::ranges`) tripped
`cpplet: cps-interp: use of uninitialised reference`. Root cause
in [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp): the
QualifiedName-walker for callable-object `this`-recovery anchored
the walk at the global root, so an unqualified prefix like
`ranges` — visible from `std::ranges` itself, but not from
the root namespace — never resolved and `recv_var` stayed null.
Fix: anchor the walk at the nearest scope along the current-
scope's parent chain that has a direct match for the leading
NameRef; fall back to root only when nothing matches up the chain.
`find_direct`'s existing inline-namespace transparency now does the
right thing for callable-object `this` recovery too.

**(b) Template-id alias in C-style cast leaks Placeholder.**
Resolved 2026-06-03. A cast `(range_difference_t<V>)x` (template-
id alias name in a C-style cast) was unrecognised as a cast, so
the Ambiguous (cast vs paren-expr) introduced by
`cast-named-primary-ambig` never collapsed and a Placeholder
survived into IR. Two parser/resolver fixes:
- [`src/parser/rules/cast_named_primary_ambig.cpp`](../../src/parser/rules/cast_named_primary_ambig.cpp) —
  also accept `TemplateId` (not just `NameRef` / `QualifiedName`)
  inside the cast's ParenGroup. Added the same `(T)foo(x)` /
  `(T)foo[i]` postfix-binds-tighter guard the `cast-builtin` rule
  already had so the cast doesn't eat just the name.
- [`src/semantics/resolver.cpp`](../../src/semantics/resolver.cpp) —
  `path_of` recurses through `TemplateId(NameRef|QualifiedName, …)`
  so `try_resolve_cast_ambig` can look the template-name up the
  normal way.

**(c) `ranges::begin(base_) + arith` in a class in `std::ranges`
yields a degenerate iterator.** **Resolved 2026-06-05** — see
the full CB-202(c) writeup higher up in this file. Was: returning
the result of `ranges::begin(base_) + N` from a member function
of a class in `std::ranges` produced an iterator value whose
subsequent `++` / `*` hit cps-interp's null-pointer-deref. Root
cause was `infer_type`'s `BinaryOp` branch not peeling using-
alias chains on its operand types before classifying them. Fix
in [`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp).

**CB-201** *(default-filled args lose their mark across deep_copy)*
**Resolved 2026-06-02** across three files:
- [`src/parser/ast.h`](../../src/parser/ast.h) +
  [`src/parser/ast.cpp`](../../src/parser/ast.cpp) — added a
  Node-level `is_default_filled_arg` flag; deep_copy carries it
  through (the existing `default_filled_tids()` pointer-set in
  instantiate.cpp intentionally does NOT propagate per CB-120,
  to keep the TID-level skip marker per-Node so each substituted
  body's own default-fill still runs).
- [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp) —
  `build_mapping`'s default-arg append site now sets the flag on
  the appended-arg root alongside inserting into
  `default_filled_tids()`. `template_arg_is_default_filled` ORs
  both signals.
- [`src/semantics/overload.cpp`](../../src/semantics/overload.cpp) —
  added `spell_tid_canonical_arg_strip_filled` (mirror of
  lower_type.cpp's CB-167 helper). CB-135's receiver-type
  spelling now strips default-filled args in nested TIDs.
- Plus the earlier-landed CB-135 QualifiedName(ns, TID) peel
  fix in the same file.

What I initially thought was a separate (b) — aliased iterator
types — turned out to be the same root cause: the substituted
`searcher` param's AST was a deep_copy whose appended defaults
lost their original mark; once the flag survives, the
strip-defaults pass produces a registry-matching canonical.
Goldens: [`tests/std/algorithm/search_searcher.in`](../../tests/std/algorithm/search_searcher.in)
now runs the canonical `searcher(first, last).first` body
through `std::search`; `default_searcher`'s
`pat_begin`/`pat_end`/`predicate` accessors retired.

**Recently resolved (this session):**
- CB-195 (`T*&` reference-to-pointer parameter folding inside
  partial-spec class bodies — `atomic<T*>::compare_exchange_*`
  now folds).
- CB-196 (conversion-operator declarator for pointer-returning
  conversions — `operator T*() const` parses; the IR-lowering
  variable-init path also routes class-typed init through the
  conversion operator when assigning to a primitive pointer var).
- CB-200 transitive residual (lazily-materialised value-form
  instance's inner `any_cast<T>(&operand)` call now binds, via
  pinned `specialization_args` on both the mangled spec Decl
  and its bare-name alias).
- CB-200 multi-T residual (a TU mixing `any_cast<T>` value-form
  for two different T's now binds the inner pointer-form call
  via arg-typed disambiguation in bind_callsites' CB-184
  suffix-match fallback; treats two pointer-form candidates
  with structurally-identical signatures as equivalent rather
  than ambiguous).
- CB-198 (operator-assignment picker excluded templated
  `operator=` from competition whenever any concrete `operator=`
  existed; canonical `any g(1); g = 2.5;` now picks the template
  form).
- CB-199 (`auto* p = …` not deduced — `contains_auto_anchor`
  didn't descend through `PointerType`; `std::any::emplace` now
  works).
- CB-200 picker side (qualified-name arg `QualifiedName(ns, A)`
  vs param `NameRef A` no longer mis-charges cv-adjust when
  there's no actual cv-difference).
- CB-197 (variable-template-instance as function-template arg lost
  type info during fold; class-call with deducible template ctor
  at arity ≥ 2 never tried template-ctor instantiation — both
  blocked `std::make_any<T>(args...)` which forwards through
  `any(in_place_type<T>, args...)`).

## Index

| ID | One-line | Severity |
|----|----------|----------|
| ~~[CB-97]~~ | ~~`using T = typename trait<It>::value_type; T()` value-init through pointer alias.~~ **Resolved 2026-05-31** in [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp). The CB-29 / CB-60 functional-cast branch only ranged over Int / Float / Bool aliases, so a using-alias chain that resolved to a pointer type (`iter_traits<T>::value_type` for `T = int*` via the primary `{ using value_type = T; }` spec, or any std-side `using` chain peeling to `T*`) fell through to `Placeholder "call target unresolved"`. Extended the value-init switch to also accept `TypeKind::Pointer` and emit `NullPtrConst` of the resolved type. Bool / Int / Float paths unchanged. The std-side `__init(T*)` helper workaround can be retired at leisure — the canonical alias spelling now lowers. Golden: `cb97_using_alias_value_init.in`. | — |
| ~~[CB-105]~~ | ~~`vector::insert(pos, ptr, ptr+n)` mis-picks the `(size_type, const T&)` overload through three coupled layers of broken machinery.~~ **Resolved 2026-05-31** in three commits:<br>1. **CB-165** (28-05) — `pick_constructor` started rejecting pointer→arithmetic conversions.<br>2. **Constraint-eval slice** ([`src/semantics/constraint.cpp`](../../src/semantics/constraint.cpp)) — the TemplateId branch of `evaluate_constraint` used to silently treat every non-concept TemplateId as a concept that returned `satisfied=true`, so `!is_integral_v<…>` flipped to `false` and the template overload got rejected. Now substitutes the TemplateId against the live mapping, runs `fold_variable_templates`, and folds the resulting `__is_integral(T)` intrinsic to a `BoolLit`. Golden: `cb105_var_template_in_constraint.in`.<br>3. **Trait-chain alias slice** ([`src/semantics/overload.cpp::rank_template_candidate`](../../src/semantics/overload.cpp)) — when the substituted param type stays a `NameRef` (instance's `using const_iterator = const_pointer;` alias decl), the CB-55 wildcard never fired because the QualifiedName probe only looked at the surface tree. Extended: when the first conversion-rank pass returns `Incompat`, peel up to 8 levels of UsingAliasDecl / TypedefDecl and either re-detect the `QualifiedName + TemplateId` wildcard shape on the peeled tree OR re-rank the arg against the fully-peeled concrete type. Covers both `const_iterator → typename trait<A>::pointer` and `const_iterator → const T*` chains. Golden: `cb105_trait_chain_iterator_alias.in`. | — |
| ~~[CB-145]~~ | ~~No stable per-template-instantiation tag (approach A).~~ **Resolved 2026-05-31** in [`src/backends/cps_interp/cps_interp.cpp`](../../src/backends/cps_interp/cps_interp.cpp). Root cause: the original CB-145 fix routed `Variable::is_static` slots through `tree_interp.cpp::static_locals_`, but the tree_interp backend was removed in the 2026-05-30 "new tree" commit and the static-locals handling never landed in `cps_interp.cpp` — the substituted fn-template body lowered the `static` flag correctly but the interp ignored it. Fix: ported the static-locals discipline — added `Shared::static_locals` (stable cell keyed by `Variable*`) + `Shared::static_inited` (gates init exactly once) + a `static_slot()` helper; modified `var_slot()`, the `VarDecl` handler, and the `KVarBind` continuation to route static vars through Shared. Repeated calls to the same `tag<T>()` now return the same address; distinct `T`s get distinct addresses (each instance has its own `Variable*`). Golden: `cb145_per_t_static_local.in`. | — |
| ~~[CB-178]~~ | ~~Class-template instantiator drops methods with multiple unnamed params.~~ **Resolved 2026-05-31** in [`src/parser/rules/multi_decl.cpp`](../../src/parser/rules/multi_decl.cpp). Root cause: `multi-decl` rule fired inside a function ParenGroup on the `T d, O, O` shape — splitting `T d` off as a VarDecl plus a trailing `T O` synthesised re-emission — before `param-list` could fold the whole list. The synthesised malformed ParenGroup then propagated into the class body via substitution; `--dump-instance-symbols A<int>` showed the two unnamed `O` params dumped LOOSE at class scope as `Decl Variable` entries, with the method itself gone. Fix: widen the ParenGroup-context bail-out so `multi-decl` refuses to split whenever any sibling is a compound-type node (`ReferenceType` / `PointerType` / `ArrayType` / `MemberPointerType` / `FunctionType` / pre-folded `ParamDecl`). Those nodes only appear in type position, so their presence is an unambiguous param-list signal. The `std/atomic` "name the params" workaround can be reverted at leisure. Golden: `cb178_unnamed_param_class_template.in`. | — |
| ~~[CB-183]~~ | ~~Variadic `std::thread` ctor — pack-capture closure body not lowered.~~ **Resolved 2026-05-31** in [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp). Two coupled fixes in `synthesize_for_lambda` / `synthesize_pack_capture_closures`: (1) non-pack captures (`[f, args...]` → `f` is non-pack, `args...` is pack) were ignored — only the pack entries became closure fields, so the per-instance closure class had `args_0`, `args_1`, … but no `f`, and the body's `f(args...)` lowered to `Placeholder "call target unresolved"`. Fix: walk `caps.children` in source order and emit fields for BOTH shapes; the order matches the LambdaExpr capture list so the post-instantiation `Construct` call (built from the primary closure's field layout) hands arguments to the right slots. (2) The 0-arg case (`wrap(f)` with empty `Args...`) bailed at the `if (pack_groups.empty()) return false;` gate even though the LambdaExpr still had a non-pack `f` capture that needed per-instance synthesis. Fix: dropped the early bail; the non-pack walk handles it. The `std/thread` explicit-arity 0/1/2/3 workaround can be reverted at leisure. Golden: `cb183_pack_capture_closure_non_pack_field.in`. | — |
| ~~[CB-187]~~ | ~~Parser: TemplateId with FunctionType arg + reference suffix doesn't fold in expression position.~~ **Resolved 2026-05-31** across three files. (1) [`src/parser/rules/template_id_typed.cpp`](../../src/parser/rules/template_id_typed.cpp) — extended `has_unambig_type` to include FunctionType / ArrayType / QualifiedName (these arg shapes are syntactically impossible in any comparison-chain reading, so the rule should fire whenever they appear inside `<…>`). On top of that, when the trailing slot is `&`/`&&` and the next slot is a declarator terminator (`>` for named-cast close, `;`/`=`/`,`/`)`/`name` for var-decl/param-list), absorb the `&`/`&&` in the same firing and emit `ReferenceType(TemplateId)` directly — sidesteps the dispatcher's restart-skip, which didn't reliably bring `reference_type` back when the TemplateId formed mid-fixpoint. Guarded against `const Tmpl<args>&` (lets `qualified-type-const` wrap first so the AST stays `ReferenceType(QualifiedType(const, …))`) and against the concept-id `Yes<T> && No<T>` shape (the slot after the name is `<`, not a declarator terminator). (2) [`src/parser/rules/reference_type.cpp`](../../src/parser/rules/reference_type.cpp) — relaxed the op-precedence guard when prev=`<` and t=TemplateId (kept as a belt-and-suspenders for shapes where compose runs before template-id-typed). (3) [`src/ir/lower_stmt.cpp`](../../src/ir/lower_stmt.cpp) — extended the CB-188 same-class forwarding branch to also accept `NamedCast` RHS (was CallExpr-only). `infer_type` peels the `ReferenceType` wrapper for value-category purposes, so the branch reads the cast's target type directly from `n.children[2]->children[0]` when the cast's type-id is a `ReferenceType`. Unblocks `tests/std/functional/function_basic.in` case 13. Golden: `cb187_static_cast_template_id_rvalue_ref.in`. | — |
| ~~[CB-188]~~ | ~~VarDecl init from Call returning Reference skips move/copy ctor.~~ **Resolved 2026-05-31** in [`src/ir/lower_stmt.cpp`](../../src/ir/lower_stmt.cpp). Extended the CB-126 same-class forwarding branch in `lower_var_decl` with a parallel CallExpr arm: when `infer_type` on the RHS yields `Reference(T)` and T matches `v_ptr->type->class_def`, route through `build_class_ctor_call_block` so `pick_constructor` selects the right ctor. The canonical `T m2 = std::move(m);` shape (and any factory returning `T&`/`T&&`) now dispatches the move/copy ctor cleanly. Caveat: cpplet's IR models both `T&` and `T&&` as `Reference(T)`, so classes with BOTH `T(const T&)` and `T(T&&)` defined still hit the picker's ambiguity — the move ctor wins by current scoring tie-break, which silently picks the wrong overload for `const T&`-returning calls (`std::cref(s)` style). Tracking that residual edge as a separate item if it surfaces in std code. Golden: `cb188_move_from_call_returning_ref.in`. | — |
| ~~[CB-189]~~ | ~~Canonical variadic `std::thread` ctor — three compounding closure-typing blockers in templated callers.~~ **Resolved 2026-05-31** across `src/semantics/instantiate.cpp`, `src/parser/rules/{template_id_typed,unary_prefix,func_call}.cpp`, `src/ir/{lower_type,lower_collect,bind_callsites}.cpp`, and `src/semantics/canonical_name.cpp` — three independent slices, each landed in isolation:<br>**(a) Cross-fn template-arg deduction with per-instance closure type.** Inside `synthesize_pack_capture_closures`' retype walk, NameRef.text was rewritten primary→per-instance but `resolved_decl` stayed pinned at the primary, so canonical_name spelled the primary key and `entry<C>` inside `spawn<__lambda_0_0>`'s body resolved against `entry<__lambda_0>`. Fix: in the retype walk, look up the per-instance Type Declaration once via `st.root().find_direct(new_text)` and update BOTH `.text` and `.resolved_decl` on retyped NameRefs. Also clear the `resolved_decl` pins on a CallExpr+TemplateId callee whose args contain an old-text NameRef (so the live re-resolution sees the retyped shape). Finally, in `bind_callsites.cpp::resolve_call_target_free`, skip the bare-name LookupRequest fallback when the callee is a TemplateId — it ignored template args and routed every TemplateId callsite to whatever instance was registered first under the head name. Golden: `pack_test4.cpp` (scratch).<br>**(b) `decltype(closure)` inside a templated function.** Three layered fixes:<br>&nbsp;&nbsp;– Parser: added DecltypeExpr to `template-id-typed`'s `has_unambig_type` set so `Tmpl<decltype(x)>` folds eagerly.<br>&nbsp;&nbsp;– Parser: `unary-prefix` now defers `&Name`/`*Name` when the next slot is `<` (lets `template-id-typed` claim the trailing template-id first instead of letting unary-prefix eat the name).<br>&nbsp;&nbsp;– Parser: `func-call` defers when the preceding slot is the `decltype` keyword (`decltype(e)(init)` is value-init / functional-cast, not `(e)(init)` call).<br>&nbsp;&nbsp;– IR: `lower_type` handles `DecltypeExpr(NameRef of a VarDecl/ParamDecl/FieldDecl)` by reading the underlying declared type slot.<br>&nbsp;&nbsp;– Canonical-name: added a DecltypeExpr case to `canonical::spell` that peels the same NameRef → declared-type chain so `runner<decltype(closure)>` spells against the per-instance closure class.<br>**(c) Non-pack closures inside templated fns stay primary.** Relaxed the `synthesize_pack_capture_closures` trigger to fire on any LambdaExpr with non-`this` captures (the existing per-instance synth machinery already handles plain-by-name captures uniformly with pack captures). Also: extended `find_param_in_root` to walk CtorDef + included the `expand_fn_pack_params` invocation for CtorDef/CtorDecl instances. IR collection: added CtorDef cases to `collect_classes` / `collect_functions` so per-instance closure ClassDecls dropped into a templated ctor's children get picked up. Goldens: [`cb189a_cross_fn_per_instance_closure.in`](../../tests/unit/tree_interp/cb189a_cross_fn_per_instance_closure.in), [`cb189b_decltype_closure_in_template.in`](../../tests/unit/tree_interp/cb189b_decltype_closure_in_template.in), [`cb189c_nonpack_closure_in_templated_ctor.in`](../../tests/unit/tree_interp/cb189c_nonpack_closure_in_templated_ctor.in). **Note:** the canonical `std/thread` revert is still blocked on CB-190 (variadic ctor of a non-template class isn't requested at call sites). The compiler infrastructure landed here unblocks the revert as soon as CB-190 lands. | — |
| ~~[CB-190]~~ | ~~Variadic ctor of a non-template class isn't instantiated at call sites.~~ **Resolved 2026-06-01** across [`src/semantics/instantiate.cpp`](../../src/semantics/instantiate.cpp), [`src/ir/lower_class_init.cpp`](../../src/ir/lower_class_init.cpp), [`src/ir/lower_collect.cpp`](../../src/ir/lower_collect.cpp), [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp), and [`src/backends/cps_interp/cps_interp.cpp`](../../src/backends/cps_interp/cps_interp.cpp). Three slices:<br>**(a) Pack-param expansion missed for CtorDef.** `materialize_one`'s `expand_fn_pack_params` only fired for `FuncDef`/`FuncDecl`, leaving the substituted variadic ctor instance with `(ParamDecl pack)` instead of N expanded ParamDecls. Added the CtorDef/CtorDecl branch (params at children[1], not children[2]).<br>**(b) Per-instance closure ClassDecls invisible to IR collection.** `synthesize_pack_capture_closures` pushes synth `__lambda_0_0` ClassDecls into the CtorDef's children, but `collect_classes` had no CtorDef case and its FuncDef case only recursed into `children.back()` — for a CtorDef, the synth ClassDecl was missed. Added CtorDef cases to both `collect_classes` and `collect_functions` that walk all children, plus a second IR-collection sweep in `try_instantiate_ctor_template` for FuncDef/CtorDef entries' synth ClassDecls (the original loop filtered to `kind == ClassDecl` entries only).<br>**(c) Stale callsite resolution after closure synth + missing FuncDef IR-collect.** The ctor instance is materialized AFTER the global `resolve_overloads` pass closes, so the picker never sees the per-instance closure type and `runner(closure)` inside the body stays pinned at the primary-closure `runner<__lambda_0>` instance. Fix: when the new ctor instance's children include a synth ClassDecl (per-instance closure marker), re-run `resolve_overloads` on the ctor's tree; this pins `runner<__lambda_0_0>` and triggers its on-demand instantiation. Then walk `reg_.entries()` for any new FuncDef instance not yet in `fn_ast_to_ir_` and `collect_one_function` it, so `lower_call`'s `resolve_call_target_free` finds the freshly-built Function. Gated on synth-closure presence to avoid disturbing unrelated ctor-template instantiations. Plus an interp-side fallback for `new T(arg)` where `T` is a struct without a user-declared ctor and `arg` is of type `T` — `lower_new_expr` emits `New(int_value=5)` and the interp's KNewCopy continuation allocates the slot + copies the arg in. Required by the canonical `new decltype(closure)(closure)` shape in `std/thread`'s ctor body (the closure class has no user ctor). Golden: [`cb190_variadic_ctor_closure_dispatch.in`](../../tests/unit/tree_interp/cb190_variadic_ctor_closure_dispatch.in). Unblocks the canonical `std/thread` revert; `__thread_state{1,2,3}` heap structs and `__thread_entry{0,1,2,3}` entry fns retired in the same commit. | — |
| ~~[CB-191]~~ | ~~Defaulted friend `operator==` (`friend bool operator==(T, T) = default;`) doesn't field-compare.~~ **Resolved 2026-06-01** in [`src/parser/parser.cpp`](../../src/parser/parser.cpp). Root cause was in the parser, NOT in `derive_comparison_ops` as initially suspected: the `(T, T)` arg list of the friend operator declarator (bare type names, no var names) couldn't fold to a `ParamList` because `param-list`'s bare-NameRef path requires either a prior named slot, a default-init `=` inside the parens, a template-type-param hint, or the ParenGroup's `is_pack` flag (CB-178's fn-declarator marker). None of those signals were set for the operator-declarator shape — the prefold ParenGroup closer's `decl_context` detector only handled the `operator()` empty-paren-pair case. So `(T, T)` folded as `ParenExpr(CommaExpr(T, T))`, the surrounding `friend bool operator==(...) noexcept = default;` never formed a FuncDecl, `derive_comparison_ops` had nothing to rewrite, and the picker's by-name `operator==` lookup fell through to the bit-compare path — `T{1} == T{0}` silently reported `true`. Fix: extend prefold's ParenGroup closer to also set `decl_context = true` when the `(` is preceded by an overloaded-operator-name shape (`TokenKw operator` followed by punctuator tokens like `==` / `<` / `+` / `->*` within the last few siblings — operator-name fusion runs after prefold, so the closer sees raw tokens). That flips `ParenGroup::is_pack` on, `param-list` treats `(T, T)` as a declarator's params, and `derive_comparison_ops` synthesises the proper field-walk `==` body. Also unblocks defaulted friend `==` on `std::weak_ordering` / `strong_ordering` etc. Golden: [`cb191_friend_defaulted_eq.in`](../../tests/unit/tree_interp/cb191_friend_defaulted_eq.in). | — |
| ~~[CB-192]~~ | ~~Nested-class member access from inside an explicit specialisation lowers to `Placeholder "member-access on non-class type"`.~~ **Resolved 2026-06-01** in [`src/parser/rules/cast_named_primary_ambig.cpp`](../../src/parser/rules/cast_named_primary_ambig.cpp). The initial diagnosis (class_def back-pointer gap on the nested class) was wrong — root cause was C-style cast precedence. For `(size_t)id.v` the `cast-named-primary-ambig` rule eagerly bound the cast to the immediate operand `id`, leaving `.v` to fold as `MemberAccess(CastExpr(size_t, id), v)`. The CastExpr result is `size_t` (integer alias, not a class), so the member-access lowering then errored out with "non-class type". Per [expr.cast], a cast operand IS a unary-expression and `a.b`/`a->b` is a postfix-expression (= unary), so `(T)a.b` MUST parse as `(T)(a.b)`. Fix: defer `cast-named-primary-ambig` when the slot immediately after `rhs` is `.` / `->`. The postfix member-access rule then claims `id.v` first, and the cast fires cleanly on `(size_t)(id.v)`. Surfaced on `std::hash<std::thread::id>::operator()` which spells exactly this shape. Golden: [`cb192_cast_then_member_access.in`](../../tests/unit/tree_interp/cb192_cast_then_member_access.in). | — |
| ~~[CB-193]~~ | ~~`<` / `>` / `<=` / `>=` aren't auto-derived from a USER-DEFINED `operator<=>` — only `= default` <=> triggers the `derive_comparison_ops` rewrite.~~ **Resolved 2026-06-01** in [`src/semantics/derive_comparison_ops.cpp`](../../src/semantics/derive_comparison_ops.cpp). Added `is_user_spaceship_decl` (FuncDef with `<=>` body but NOT `is_defaulted`), a new `build_relational_via_spaceship_body` that emits `return (a <=> b) op 0;` bodies, and a `via_user_spaceship` flag on `synth_comparison_def` to switch between field-walk (`= default`) and spaceship-call (user-body) routes. Only the four relational ops are auto-derived per the standard — `==` / `!=` stay un-synthesised from user-body `<=>` (the user must spell `==` separately, or write `<=> = default` which routes through the existing six-op path). Guarded by a `class_has_relational_op` check that skips synthesis when the class body already defines any of `operator<` / `>` / `<=` / `>=` directly — the `<compare>` comparison-category classes (`partial_ordering` etc.) spell `operator<=>(X, int)` alongside explicit `operator<(X, int)` to bootstrap the rewrite chain, and a naive auto-derive on top would create signature-duplicate overload pairs the picker has to dedupe. Bodies use the same `(*this <=> __rhs)` / `(__lhs <=> __rhs)` member/friend split as the rest of the synth pass. Unblocks `std::thread::id` ordering for `std::set<thread::id>` / `std::map<thread::id, …>` and any user class with a user-body `<=>`. Golden: [`cb193_relops_from_user_spaceship.in`](../../tests/unit/tree_interp/cb193_relops_from_user_spaceship.in). | — |
| ~~[CB-194]~~ | ~~Pre-fold of `BinaryOp =(Type, Default)` blocks 2-param method declarations on partial specs whose FIRST param type is non-NameRef.~~ **Resolved 2026-06-01** across [`src/parser/parser.cpp`](../../src/parser/parser.cpp) and [`src/parser/rules/param_list.cpp`](../../src/parser/rules/param_list.cpp). Two coupled fixes: <br>**(a) Prefold close_frame silhouette widened.** The `Type Name (` decl-context check that sets `ParenGroup::is_pack` (CB-104 / CB-178's marker) now accepts raw prefold-time shapes — `TokenId` (identifiers haven't folded to NameRef yet) and `TokenKw` with a type-keyword `keyword_id` (`void`/`int`/`bool`/…, BuiltinType fold runs later). For pointer-returning silhouettes (`T* exchange(...)`, `T*& get(...)`), the pre_prev walk also hops over leading `*` / `&` / `&&` TokenPunct nodes so the base type-shape is found. To stop the silhouette from claiming function-body direct-init shapes (`S_ulong c(a);`), `PrefoldFrame` gained an `is_decl_body` flag — set at `{` open time when the parent siblings look like a class-head (`detect_class_head_raw`) or namespace-head silhouette — and CB-194's check only fires inside the root frame, a class body, or a namespace body. Avoids regressing function-body declarations where `S_long c(a);` is direct-init, not a function declarator.<br>**(b) Param-list unfuse for `BinaryOp(=, Type, Init)` first-slot shape.** When `binary-op` has already grabbed an unnamed defaulted param (`memory_order = memory_order_seq_cst`) before param-list ran, the type-slot child is a `BinaryOp(=, NameRef-type, NameRef-init)` instead of a bare type. Param-list now unfuses this in place — moves the type back to the slot's type position, inserts the init expression at slot.init — but only when the surrounding `ParenGroup::is_pack` is set (unambiguous function-declarator context), so this never triggers in expression / call-arg contexts. The earlier broader unfuse attempt regressed `<regex>` global-scope binary-op bodies; the new gating keeps that safe. <br>**(c) std/inplace_vector stubbed `template<class InputIt> insert(...)` overload commented out.** Once the silhouette uniformly parsed class-body templated members, the overload set picked the stubbed-throw InputIt template ahead of the count-overload for `insert(pos, N, x)`. Per the "comment out, don't delete" project rule, the line is commented preserving signature; CB-105 already tracks the picker side. Goldens: existing `cb178_unnamed_param_class_template.in` keeps passing (the CB-178 fn-declarator marker), plus the post-fix subset of `tests/std/atomic/atomic_pointer_basic.in` now exercises `store` / `exchange` / `operator=(T*)` end-to-end. Two follow-on slices opened (see below): **CB-195** for `T*&` reference-to-pointer param folding in partial-spec class bodies (blocks `compare_exchange_*`), and **CB-196** for conversion-operator declarator on pointer-returning conversions (blocks the implicit `operator T*()`). | — |
| ~~[CB-195]~~ | ~~`T*&` (reference-to-pointer) parameter doesn't fold inside a partial-spec class body.~~ **Resolved 2026-06-01** in [`src/parser/rules/pointer_type.cpp`](../../src/parser/rules/pointer_type.cpp). The pointer-type rule already handled multi-star (`T**`) by folding `[Type, *]` into a PointerType and letting the next pass pick up the trailing `*`. Extended the same idea to `&` / `&&`: when the slot after `*` is `&` or `&&` AND the surrounding ParenGroup is `is_pack` (CB-178/CB-194's declarator silhouette marker), fold `[Type, *]` into PointerType so the reference-type rule can wrap it on the next pass — `[Type, *, &, name]` → `[PointerType(T), &, name]` → `[ReferenceType(PointerType(T)), name]`. Restricted to the is_pack ParenGroup so the binary-op `a * &b` interpretation at expression scope stays intact. `atomic<T*>::compare_exchange_weak` / `_strong` now fold. Golden: `tests/std/atomic/atomic_pointer_basic.in` lifted to exercise both. | — |
| ~~[CB-196]~~ | ~~Conversion operator declarator with a pointer / reference-returning conversion type doesn't form a method declaration.~~ **Resolved 2026-06-01** across [`src/parser/rules/conversion_op_decl.cpp`](../../src/parser/rules/conversion_op_decl.cpp) and [`src/ir/lower_stmt.cpp`](../../src/ir/lower_stmt.cpp). The conversion-op-decl rule previously expected `[OperatorName(<type>), ParenGroup-empty, …]` and the operator-name rule only absorbed a bare type name (BuiltinType / NameRef), so `operator T*()` parsed as `[OperatorName T, *, (), …]` — the trailing `*` was orphaned. Extended the rule to absorb any number of trailing `*` / `&` / `&&` puncts between the OperatorName and the ParenGroup, building a PointerType / ReferenceType wrapper chain around the synth return type (innermost first — `operator T**()` → `PointerType(PointerType(T))`). Also extended the lvar-init UDC path in `lower_var_decl` (CB-54-family) to accept Pointer-kind target types (with pointee identity check), so `int* p = a` where `a` is `atomic<int*>` routes through the conversion operator. Golden: `tests/std/atomic/atomic_pointer_basic.in` cases 17/18-24 exercise `operator T*()` + CAS together. | — |
| ~~[CB-197]~~ | ~~`make_any<T>(args...)` forwards through `any(in_place_type<T>, args...)` and broke in two coupled places: variable-template instance as a function-template argument lost type info during the fold, and class-call with a deducible template ctor at arity ≥ 2 never reached the template-ctor instantiate fallback.~~ **Resolved 2026-06-01** in three sites:<br>**(a) Variable-template fold preserves declared type for class-typed inits.** [`src/semantics/fold_variable_templates.cpp`](../../src/semantics/fold_variable_templates.cpp) — when a var template's substituted init is an `InitList` (canonical `template<...> Type name{};` tag-variable idiom — e.g. `std::in_place_type<T>`), the bare substituted `InitList()` would strip type information and the call-site picker could no longer deduce against a `Tag<T>` parameter. The fold now wraps the substituted init with the substituted declared type as a functional-cast `CallExpr(SubstType, InitList)` so the result carries the typed shape the picker expects.<br>**(b) Post-instantiate re-fold pass.** [`src/compiler.cpp`](../../src/compiler.cpp) — added `fold_variable_templates#post-instantiate` step between `mark_dependent_names#post-instantiate` and `fold_intrinsics#post-instantiate` so substituted instance bodies (e.g. `make_any<int, int>` from the primary `make_any<T, Args...>`) have their `in_place_type<T>` → `in_place_type<int>` references folded BEFORE overload resolution runs. Without this re-fold the pre-instantiate pass folded `Var<T>` in the user TU but missed the same `Var<T>` shape revealed by substitution.<br>**(c) Class-call template-ctor lookup widened.** [`src/ir/lower_call.cpp`](../../src/ir/lower_call.cpp) — the `try_instantiate_ctor_template` fallback was gated to `arg_irs.size() == 1` (CB-72-era restriction). The function itself runs partial-ordering (Pass 2) across viable template ctors and only commits to a unique most-specialised match, so the original `span` / `pair` / `tuple` first-deduction-wins concern doesn't apply — Pass 1 stays gated to safe shapes, Pass 2 picks the overload set's true winner. Lifted the restriction so the make_any path (2 args: `in_place_type_t<int>{}` + `static_cast<int&&>(args_0)`) can reach the template-ctor lookup. **Test golden:** [`tests/std/any/any_cast.in`](../../tests/std/any/any_cast.in) — case 11 (`std::any f = std::make_any<int>(55);`) now passes. Three residual cases trimmed from the same golden (all pre-existing, all separate from CB-197): tracked separately as CB-198 / CB-199 / CB-200 below. | — |
| ~~[CB-198]~~ | ~~Operator-assignment picker prefers non-template `operator=(const T&)` over template `operator=(U)` when the RHS type `U` can implicitly convert to `T`.~~ **Resolved 2026-06-01** in [`src/semantics/overload.cpp::try_member_operator`](../../src/semantics/overload.cpp). Root cause: the two-tier search (concrete-only first, templates only when no concrete exists) excluded the templated `operator=(U)` from competition whenever any concrete `operator=` existed — `any & operator=(const any&)` won by default, even when its arg-conversion was a worse rank (`double → any → const any&` UDC ranks `kRankUserConversion = 40` vs the template's exact match at rank 0 with `U = double`). Fix: pass concrete + template member-operators to `pick_best` together. `pick_best`'s existing tie-break already prefers concrete over template at equal rank — so the historical anchor case (`any = static_cast<any&&>(x)` picking move-assign over a templated forwarding overload) still wins through the tier partition; only when the template strictly out-ranks the concrete does it now win. Required a small std-side correlate: `std/variant`'s primary-template `template<class T> operator=(T&&) { throw 0; }` (line 49) was commented out — the 2-alt partial spec's concrete `operator=(const variant&)` ranks `kRankCvAdjust` (10) against a `variant&` lvalue (binding to const ref adds a cv-step), and the primary's forwarding-reference template deduces `T = variant&` to give an exact-match rank 0 that beats it. Removing the stub template restores the canonical partial-spec dispatch. **Test golden:** [`tests/std/any/any_cast.in`](../../tests/std/any/any_cast.in) cases 12-13 restored to canonical `g = 2.5;` syntax. | — |
| ~~[CB-199]~~ | ~~`auto* p = …` not deduced (`contains_auto_anchor` didn't descend through `PointerType` wrappers); blocked `std::any::emplace`'s `auto* h = new __any_holder<T>(…)` and every other use of `auto*`.~~ **Resolved 2026-06-01** in [`src/semantics/resolve_auto.cpp`](../../src/semantics/resolve_auto.cpp). The `contains_auto_anchor` and `splice_auto_anchor` walkers handled only `ReferenceType` / `QualifiedType` wrapper chains over the `auto` builtin; the `PointerType` branch was missing, so `auto* p = new T(...)` parsed as `(VarDecl (PointerType (BuiltinType auto)) p init)` but `resolve_var_decl` bailed at `contains_auto_anchor` returning false. Extended both walkers to also recurse into `PointerType`, and added a `wrapper_chain_has_pointer` predicate that drives `[dcl.spec.auto.deduct]/(5.1)`'s "T*" deduction step: when the wrapper chain contains a pointer, strip one `PointerType` layer off the inferred initializer type before splicing the pointee into the auto slot. Test golden: [`tests/std/any/any_cast.in`](../../tests/std/any/any_cast.in) case 14 (`h.emplace<int>(88); std::any_cast<int>(&h);`) restored. | — |
| ~~[CB-200]~~ | ~~Free-template overload resolution: `T*(any*)` pointer-form vs `T(any&)` reference-form picker mis-resolution AND lazily-materialised value-form instance's body's inner recursive call binding.~~ **Picker side resolved 2026-06-01** in [`src/semantics/overload.cpp::conversion_rank`](../../src/semantics/overload.cpp) — when both arg and param resolve to the same class Declaration but with different node-shape spellings (`QualifiedName(ns, A)` arg vs `NameRef A` param), `conversion_rank` no longer always returns `kRankCvAdjust` — it now returns `kRankExact` when there's no actual cv-difference. Without this `T(A&)` and `T(const A&)` tied at rank 10 for a `QualifiedName(ns, A)` arg and the picker fell through to bind_callsites' CB-184 suffix-match fallback (wrong overload). **Transitive residual resolved 2026-06-01** in [`src/semantics/instantiate.cpp::materialize_one`](../../src/semantics/instantiate.cpp): pinned a fresh `TemplateArgList` (built via `synth_template_id` after `synth`'s children are moved into the instance tree) on both the mangled-spec `inst->decl->specialization_args` and the bare-name alias's `specialization_args`. Pre-fix, instantiated function-template specs had null `specialization_args` and the picker's `spec_args_match` filter dropped them; without the spec in the candidate set, the inner `any_cast<T>(&operand)` call inside the value-form's body couldn't find the pointer-form spec and fell to a Placeholder. With args pinned the filter accepts the matching spec and rejects the wrong-T spec (cb145's `per_T_counter<int>` no longer survives an `<double>` call). Plus iterated the post-instantiate convergence loop in [`src/compiler.cpp::execute`](../../src/compiler.cpp) (mark / fold / resolve_overloads) until no progress, so chains driven by `resolve_overloads`-triggered on-demand instantiations also settle. Canonical `std::any_cast<T>(any&)` value form works for single-T usage. **Multi-T residual resolved 2026-06-01** in [`src/ir/bind_callsites.cpp`](../../src/ir/bind_callsites.cpp): when CB-184's suffix-match fallback for an unresolved TemplateId callee turns up multiple Functions sharing the canonical name (e.g. `const T* any_cast(const any*)` + `T* any_cast(any*)` + `T any_cast(any&)` all named `any_cast<double>` after instantiation), arg-typed disambiguation now scores each candidate against the callsite's lowered arg types and picks the best. When two candidates tie at the top score but their full param/return signatures are structurally identical (cpplet IR doesn't model `const` on Pointer/Reference pointees, so `Pointer<const any>` and `Pointer<any>` are the same `Type*`), they're treated as equivalent and the first viable one is picked rather than bailing on ambiguity. Test golden: [`tests/std/any/any_cast.in`](../../tests/std/any/any_cast.in) case 15 lifted to canonical `(void)std::any_cast<double>(w)` alongside the case-5 `any_cast<int>(b)` value-form. | — |

