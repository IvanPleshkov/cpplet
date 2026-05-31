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

## Index

| ID | One-line | Severity |
|----|----------|----------|
| [CB-97](#cb-97--using-talias-from-iterator_traits-tt-in-template-body-doesnt-fold) | `using T = typename iterator_traits<It>::value_type; *first = T();` in a fn-template body tripping `T()` value-init through the alias. `*first = T()` lands as `Placeholder "unsupported expression kind"`. Worked around in std with a `__init(T*)` helper that deduces T from the pointee. | medium |
| [CB-105](#cb-105--vectorinsertpos-ptr-ptr-routing-into-pointer-binary-op-gap) | `v.insert(pos, ptr, ptr+n)` no longer mis-picks `(size_type, const T&)` (CB-165 closed that), but the iterator-pair path now hits `cps-interp: unsupported pointer binary op` somewhere downstream. Blocks `vector::insert(InputIt, InputIt)` for raw-pointer iterators. | high |
| [CB-145](#cb-145--no-stable-per-template-instantiation-tag-approach-a) | `template<class T> tag(){ static char x; return &x; }` doesn't give a per-T-unique address — repeated calls return DIFFERENT addresses even for the same T. Approach B (`&h<T>::run`) works. Blocks the type-checked `std::any_cast<T>` path; `any/any_cast.in` fails. | medium |
| [CB-178](#cb-178--class-template-instantiator-drops-methods-with-multiple-unnamed-params) | A class-template method with two adjacent unnamed params (`bool f(T& e, T d, O, O)`) escapes ParamDecls into class scope as loose `Decl Variable` entries and drops the method entirely. **Workaround applied** in `std/atomic`: name the params. | medium |
| [CB-183](#cb-183--variadic-stdthread-ctor--pack-capture-closure-body-not-lowered) | Variadic `std::thread(F, Args...)`: pack-capture lambda `[f, args...](){ f(args...); }` synthesises a closure class but `f(args...)` in its body lands as `Placeholder "call target unresolved"`. **Workaround applied** in `std/thread`: explicit-arity overloads for 0/1/2/3 args. | medium |
| [CB-187](#cb-187--parser-templateid-with-functiontype-arg--reference-suffix-doesnt-fold-in-expression-position) | `static_cast<F<int(int)>&&>(x)` and `F<int(int)>* p;` don't parse — TemplateId with a FunctionType template-arg followed by `&`/`*`/`&&` in expression position doesn't fold. Hits `tests/std/functional/function_basic.in` case 13 (move-construct via `static_cast<std::function<int(int)>&&>(m)`). | medium |
| [CB-188](#cb-188--vardecl-init-from-call-returning-reference-skips-move-ctor) | `T m2 = std::move(m);` lowers as raw memcpy of `m` into `m2`'s storage — no move-ctor call, both objects share `p_`, double-free at dtor. The CB-126 same-class forwarding path handles NameRef RHS only; CallExpr returning `T&` isn't routed through `pick_constructor` for move/copy ctor. | high |

---

## CB-97 — `using T = …` alias from `iterator_traits<It>::value_type` in template body doesn't fold

**Severity: MEDIUM.** **Origin:** filed in CB-1..CB-111 archive;
migrated here verbatim because still open as of 2026-05-31.

**Repro:**
```cpp
template<class T> struct iter_traits { using value_type = T; };
template<class It> void f(It first) {
    using T = typename iter_traits<It>::value_type;
    *first = T();
}
int main() {
    int x = 42;
    f(&x);
    return x;  // → cps-interp: expression kind not yet supported: Placeholder
}
```

Same shape with `using T = int;` (concrete) works. The
`typename trait<It>::value_type` indirection through a using-alias
inside a substituted fn-template body doesn't fold `T()` to a
concrete value-init expression.

**Std surface blocked.** All generic `uninitialized_*` / `destroy_*`
algorithm bodies and any algorithm whose body reads
`iterator_traits<It>::value_type` and value-initialises through the
alias. Currently worked around with an `__init(T*)` helper that
deduces T from the pointee, sidestepping the alias entirely.

**Likely fix area:** substitute-pass treatment of `using-alias-decl`
inside a function-template body when the aliased type is a
TemplateId chain that resolves only after substitution.

---

## CB-105 — `vector::insert(pos, ptr, ptr)` routes into pointer-binary-op gap

**Severity: HIGH.** **Status:** picker fix landed (CB-165 closed the
"prefer non-template `(size_type, const T&)`" misroute) but the
canonical iterator-pair shape still doesn't run.

**Repro:**
```cpp
#include <vector>
int main() {
    int arr[3] = {1, 2, 3};
    std::vector<int> v;
    v.insert(v.begin(), arr, arr + 3);
    return v.size() - 3;
}
// → cps-interp: unsupported pointer binary op
```

`arr + 3` standalone lowers fine (`int* p = arr + 1; *p` works).
The failure surfaces only inside the instantiated
`vector::insert(InputIt, InputIt)` body — likely a
pointer-difference or pointer-comparison op inside the loop that
materialises with one operand still typed as `It` (template
parameter) instead of the deduced `int*`.

**Std surface blocked.** The canonical `vector::insert(it, first,
last)` for raw-pointer ranges, and any `assign(first, last)` /
`vector(first, last)` ctor that walks two pointer iterators.

---

## CB-145 — No stable per-template-instantiation tag (approach A)

**Severity: MEDIUM.** Type-erased containers (`std::any`,
`std::function`'s target-type accessors, type-checked `shared_ptr`
recovery) need a per-T unique runtime identifier so dispatch can
check the type without RTTI. Approach B (fn-ptr identity) works;
approach A doesn't.

```cpp
// Approach A — STILL BROKEN. Each call returns a different address.
template<class T> const void* tag() {
    static char x = 0;
    return &x;
}
tag<int>() == tag<int>();   // ❌ false on cpplet

// Approach B — WORKS as of 2026-05-31.
template<class T> struct h { static void run() {} };
&h<int>::run == &h<int>::run;          // ✅ true
&h<int>::run == &h<double>::run;       // ✅ false (distinct per T)

// Approaches C/D (out-of-class static var def, `&fn<T>`) — orthogonal,
// not retested in this archive cycle.
```

The static local `x` inside `tag()` isn't given stable storage per
T — every call to `tag<int>()` evaluates `static char x = 0;` afresh
in the cps-interp frame and yields a fresh address.

**Std surface blocked.** Type-checked `std::any_cast<T>(any&)`
(which must throw `bad_any_cast` on mismatch). `tests/std/any/any_cast.in`
fails on this. `std::any` currently keeps the engaged-flag stub for
`has_value()` / `reset()` / `swap()` only.

**Workaround.** Switch type-erased containers to approach B (struct
holding a `static void f()` whose address is the tag). Done for
fn-shape erasure; not done for the value-erasure case in `std::any`.

---

## CB-178 — Class-template instantiator drops methods with multiple unnamed params

**Severity: MEDIUM.** **Status:** workaround in place; proper fix
not done.

For a class template whose method has two adjacent unnamed parameters,
the instantiator emits a malformed instance: the parameters escape
into class scope as loose `Decl Variable` entries and the method body
becomes a bare `Scope Block` under the class — the method itself
disappears.

**Repro:**
```cpp
enum class O { x };
template<class T>
struct A {
    T v;
    bool f(T& e, T d, O, O) noexcept { return v == e; }
};
int main() {
    A<int> a; a.v = 7; int e = 7;
    return a.f(e, 100, O::x, O::x);   // → "method not found"
}
```
`--dump-instance-symbols` on `A<int>` shows the two `O` params
dumped loose at class scope; `f` is gone.

**Workaround.** Name the parameters (spec-faithful — the C++ standard
names CES's mem-order params `success` / `failure`). Applied in
`std/atomic` for all `compare_exchange_*` four-arg overloads.

**Proper fix.** The class-template method instantiator needs to walk
ParamDecls of the source method even when name slots are absent and
preserve the method declaration shape.

---

## CB-183 — Variadic `std::thread` ctor — pack-capture closure body not lowered

**Severity: MEDIUM.** **Status:** workaround in place; proper fix
not done.

The canonical libstdc++/libc++ `std::thread(F, Args...)` packages the
callable + args into a pack-capture lambda or a `tuple` + `apply`
machine; both paths leak into compiler gaps:

1. **Pack-capture lambda.** `[f, args...](){ f(args...); }` parses
   into a `LambdaExpr(Capture(f), Capture(PackExpansion(args)), …)`,
   and `synthesize_pack_capture_closures` materialises a per-instance
   closure class. But the synthesised closure's `operator()` body
   retains an unsubstituted `f(args...)` that lands as
   `Placeholder "call target unresolved"` at IR-lower time — the
   call's callee NameRef isn't re-resolved against the per-instance
   class fields, so the spawn runs against a placeholder.

2. **`tuple` + `apply`.** Both `std::tuple` and `std::apply` are
   `throw 0;` skeletons in this tree; lifting them out of skeleton
   form is its own multi-CB project (storage via recursive
   inheritance / index_sequence / fold-expression machinery), so
   the variadic-thread side can't ride that route either.

**Repro:**
```cpp
template<class F, class... Args>
auto wrap(F f, Args... args) {
    return [f, args...]() mutable { f(args...); };
}
void worker(int a, int b) { /*…*/ }
int main() { auto fn = wrap(worker, 1, 2); fn(); }
// → cps-interp: expression kind not yet supported: Placeholder
```

**Workaround (in `std/thread`):** explicit-arity ctor overloads
(0/1/2/3 args). Each is a distinct `template<class F, class A0, …>
thread(F, A0, …)` that copies F + each Arg into a namespace-scope
heap state struct (`__thread_state{1,2,3}`) and spawns a per-arity
entry point that reads the fields and invokes `f(args...)` directly.
Observable behaviour matches the spec's
`INVOKE(decay-copy(f), decay-copy(args)...)` exactly for arities ≤
3 — only the declared signature is split across overloads instead
of being a single pack. Extending past arity-3 is mechanical
(more overloads) and not motivated until variadic is genuinely
needed.

---

## CB-187 — Parser: TemplateId with FunctionType arg + reference suffix doesn't fold in expression position

**Severity: MEDIUM.** Discovered while finishing CB-183.d
(`std::function<R(Args...)>` runtime path). The shape

```cpp
template<class> struct F {};
int main() {
    F<int(int)> a;
    F<int(int)>* p = nullptr;                            // ❌ doesn't parse
    F<int(int)> b = static_cast<F<int(int)>&&>(a);       // ❌ doesn't parse
    return 0;
}
```

leaves the tokens after `F<int(int)>` un-folded — the parser drops
out of declaration / cast parsing and treats the trailing
`* p = …` / `&& > (a)` as bare TokenPunct nodes. AST dump:

```
(TemplateId (NameRef F) (TemplateArgList (FunctionType ...)))
(TokenPunct &&)
(TokenPunct >)
(ParenExpr ...)
```

Same TemplateId+suffix works when the inner template-arg is a
non-function type (`F<int>* p;` parses fine). The combination of
`FunctionType` inside a TemplateId + a reference / pointer
declarator-suffix in expression-position is what breaks.

**Std surface blocked.** `tests/std/functional/function_basic.in`
case 13 (`std::function<int(int)> m2 = static_cast<std::function<int(int)>&&>(m);`),
and any analogous shape that needs to spell a templated callable
type explicitly with `&` / `*` / `&&`.

**Workaround.** Use a `using` alias (`using FN = std::function<int(int)>;
FN m2 = static_cast<FN&&>(m);` — the alias-based form parses
correctly) or `std::move(m)` (parses, but currently runs into
CB-188 separately).

**Likely fix area:** the reference-type rule's precedence guard
(`prev` `<` of TemplateId is treated as comparison) or the named-cast
rule's type-position acceptance set.

---

## CB-188 — VarDecl init from Call returning Reference skips move/copy ctor

**Severity: HIGH.** Discovered while finishing CB-183.d. `T m2 =
std::move(m);` (or any copy-init whose RHS is a Call returning `T&`
/ `T&&`) lowers as a raw memcpy of the referent into `m2`'s storage:

```cpp
#include <utility>
struct T { int* p; ~T() { delete p; } };
int main() {
    T m{new int(7)};
    T m2 = std::move(m);   // ❌ IR: VarDecl m2 (LValueToRValue (Call move ...))
    // No move-ctor called. Both m and m2 carry the same `p`.
    return 0;
    // → dtor runs twice on the same pointer → double-free at runtime
}
```

The IR layer emits a bare `VarDecl(<call-result>)`: m2's slot
receives the call's return value verbatim, with no ctor invocation.
The CB-126 same-class forwarding path in `lower_var_decl` (which
correctly routes `T s = other_T;` through the copy/move ctor) only
fires for `NameRef` RHS, not for `CallExpr`.

**Std surface blocked.** `tests/std/functional/function_basic.in`
case 13 (move-from-std::move); the test's `if (m) return 14;` check
fails because m still has its original pointer. Generally any
`T x = std::move(y);` or `T x = factory();` shape that needs to run
a non-trivial move/copy ctor.

**Fix sketch.** Extend the CB-126 NameRef-RHS branch in
`lower_var_decl` to also accept `CallExpr` whose return type is
`Reference(T)` where T matches `v_ptr->type->class_def`. Lower the
call once, then route through `build_class_ctor_call_block` with
the call-result lvalue as the single ctor arg — `pick_constructor`
will pick `T(T&&)` / `T(const T&)` correctly.
