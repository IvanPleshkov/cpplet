# std/ headers — module map (2026-07-06)

## Layout & conventions
- 158 flat files under `std/` (no extension), one per STL header name, `#pragma once` + a cppreference banner comment. No subdirectories, no enforced layering; `type_traits`/`cstddef` are pulled in by 43/35 files — include graph is flat/ad-hoc, not tiered.
- **throw-0 stub convention**: an unimplementable declaration keeps its real signature with a `{ throw 0; }` body (`std/vector:117-118,789,849-850`), or, if not modeled at all, stays a bare comment (`std/filesystem` has ~117 commented-out decls: 107 throw-0 stub signatures + 82 `error_code&` overloads). **Never delete** a stubbed declaration — house style, not an oversight (CLAUDE.md).
- **Intrinsic hooks**: `extern "C" __cpplet_<subsystem>_<verb>` declared near the top of a header, called directly from the C++ wrapper; `src/backends/cps_interp/` intercepts the symbol name. Density: `std/filesystem` 52 sites (`__cpplet_fs_*`), `std/cmath` 34 (libm passthrough), `std/fstream` 18, `std/coroutine` 11 (`__cpplet_coro_done/resume/destroy`, `__cpplet_current_frame`), `std/iostream` 10, `std/contracts` 9 (`__cpplet_write_stderr/terminate`), `std/thread` 8 (`__cpplet_thread_spawn/join/yield/current_tid`, decl at `std/thread:11-14`), `std/mutex` 6 (`__cpplet_mutex_lock/try_lock/unlock`, `std/mutex:9-13`), `std/generator` 6.
- `std/atomic` (579 lines) has **zero** `__cpplet_*` hooks: plain non-atomic loads/stores, correct only because the cooperative scheduler never preempts mid-expression (rationale in `std/thread:9-11`, `std/mutex:9-11`); `memory_order` args accepted, ignored. `condition_variable`/`future`/`latch`/`barrier`/`semaphore`/`shared_mutex`/`hazard_pointer`/`rcu`/`threads.h` also have zero hooks but are unwired stubs — don't conflate the two zero-hook cases.
- `CB-NNN` comments (`std/thread:16-24` CB-183/189/190, `std/vector:457,641` CB-116 family) record compiler-capability history — a parser/semantics gap that forced a workaround, later resolved — not outstanding std bugs. Maps to issues #1–226 per CLAUDE.md.

## Coverage snapshot
- **Containers**: vector/string/deque/list/forward_list real+tested, each with an aliasing or lifecycle bug (below). map/set real but missing `erase(iterator)`/`emplace`/`equal_range`. unordered_map/unordered_set + multi- variants have **no copy/move ctor** despite owning raw buckets — any copy double-frees. flat_map/flat_set/inplace_vector/mdspan/linalg exist, not sampled this pass.
- **Algorithms/ranges**: classic `std::` algorithms mostly conforming (partition/sort family, bounds, gcd/lcm verified). `ranges::` niebloids systemically return the pre-C++20 shape (bare `Out`/iterator) instead of `*_result` — a signature-class bug, not per-algorithm logic.
- **Numerics**: `cmath` libm-backed but several paths UB or wrong-formula on edge inputs (sqrt, fmod/round via `(long long)` cast, assoc_legendre sign, comp_ellint_3 param order, riemann_zeta). `random` generators (MT19937, subtract_with_carry) verified correct; distributions (uniform_int_distribution, generate_canonical) biased. `chrono` civil-calendar math verified correct; `duration_cast`/`floor`/`ceil`/`round` arithmetic broken.
- **Concurrency**: mutex/thread/atomic real, scheduler-backed, tested (`tests/std/{mutex,thread,atomic}/`). `condition_variable`, `future`, `latch`, `barrier`, `semaphore`, `shared_mutex`, `hazard_pointer`, `rcu`, `threads.h` are headers only (5-46 throw-0 bodies each) — **no `tests/std/` dir, no scheduler wiring** — unverified/aspirational.
- **regex**: ECMAScript-subset VM core (alternation, char classes, backtracking, captures) verified; `{n,m}` repeat, `regex_match` full-string backtracking, non-greedy quantifiers, non-ECMAScript grammars broken/ignored.
- **format**: fixed-arity `const char*` overloads only; `formatter<T>`/`vformat` extension machinery stubbed.
- **filesystem**: largest stub surface (395 `//` lines); path arithmetic mostly real, a few operators inverted or no-op (below).

## Invariants & landmines
- `std/memory:1127-1130` — `weak_ptr::_release` deletes `ctrl_` on `weak==0` without checking `strong==0`: last `weak_ptr` after a `make_shared` combined block can free the control block under a still-live object, or skip the object dtor.
- `std/vector:460-468` + insert family `:497-527` — grow/realloc reads/shifts *before* the caller's same-container reference is read: `v.push_back(v[0])` at capacity, or self-insert, is use-after-free.
- `std/string:483-493` (`append`) + `:553-561` (`insert`) — same shape: `_ensure_cap` reallocates before reading `s[i]`, so `s.append(s)`/`s.insert(k, s)` UAFs on realloc.
- `std/map:395-400` (`multimap::erase(const_iterator)`) returns `nullptr` on erasing the last element, but `end()` is `&_data[0]+size` — `it = m.erase(it)` loops compare wrong sentinel. `std/set:148-156` + `:369-376` (multiset) mirror this: last-element erase yields `&_data[0]+0` on an empty vector while `end()` is `nullptr` for an empty set, so the header's own `erase_if` loops forever on the dangling pointer.
- `std/unordered_map` ctor block `~142-155` and `std/unordered_set` `~154-172` (+ multi- variants) — own `_buckets`/nodes via raw pointer + deleting dtor, no copy/move ctor or assignment declared: compiler-synthesized shallow copy double-frees on first copy/pass-by-value.
- `std/forward_list:428-451` — `splice_after(pos, other[, before_it])` doesn't special-case `pos`/`before_it == before_begin()`: spliced nodes go invisible while still linked into `other` → double free on destruction.
- `std/deque:383` — `swap` declares `T** tm = _map` but member is `ChunkPtr*`; invalid conversion, rejected by a conforming compiler.
- `std/chrono:244-246` — `floor<ToDuration>` compares raw `.count()` across differing `Period`s with no ratio conversion: `floor<milliseconds>(seconds(2))` == 1999ms; `ceil`/`round`/`time_point` overloads inherit it via delegation.
- `std/regex:381-392` (`__emit_body_copy`, expands `{n,m}`) rewrites `OP_JMP`/`OP_SPLIT` targets assuming they're always in `0..body.size()-1`; nested-alternation bodies compile to out-of-range jumps. `std/regex:594` — VM's `__run` returns on first `OP_MATCH` reached, so `regex_match` never backtracks into a longer alternative (`regex_match("aa","a|aa")` false).
- `std/utility:270-276` — `index_sequence<size_t...>` is a **standalone struct**, not an alias of `integer_sequence`; `make_index_sequence<N>` resolves through `make_integer_sequence`/`__make_integer_seq` and produces an `integer_sequence`, which never matches a param written `index_sequence<I...>` — canonical pack-expansion idiom fails to deduce.
- `std/format:408-420` (`__fmt_double`) — exponent-normalization `while (tmp >= 10.0) tmp /= 10.0` never terminates for `tmp == inf`; fixed-point path casts `(long long)(v*mult)`, UB for `inf`/`NaN`.
- `std/type_traits:67` — `is_member_function_pointer<T>` tests `__is_function` on the pointer type itself (wrong target), so member-function-pointer types classify as member-object pointers instead; propagates into `is_scalar` (`:94`) and anything branching on the trait.
- `std/optional` — `T storage_` is a direct (non-union) member (rationale comment at `:5-10`), so `optional<T>` requires `T` default-constructible even when empty; `emplace` placement-news over the still-live `storage_` without destroying it first.
- `std/deque:184` and `std/list:111` — `const_iterator` is a plain alias for `iterator` (no separate const type): a `const deque`/`const list` still hands out mutable element references through its "const" iterator. Check other containers for the same alias before assuming const-correctness.

## Test protocol
`tests/std/<header>/*.in` — one C++ source per test, run via `--execute -I std`. Style is an **assert chain**: `if (!cond) return N;` with a numbered comment per check; a failing exit code `N` names which assert tripped — read comment `N` in the `.in` file, don't guess from output. Optional `<name>.expected` (absent ≡ empty stdout/stderr) and `<name>.exit` (absent ≡ 0) are goldens. `tests/run-one.sh <name>` runs one test (`--bless` regenerates goldens, always eyeball the diff; `--cmd` prints the cpplet invocation; `TIMEOUT=N`, default 20s). Full `tests/run-std.sh` is ~40 core-min (re-lexes/re-instantiates std/ every test) — avoid full runs, prefer one test/directory. 95 header dirs under `tests/std/` currently have tests; the untested concurrency headers above have none.

## Hotspots
- `std/memory:862-890` (`shared_ptr::_release`) + `:1127-1130` (`weak_ptr::_release`) — combined control-block refcounting; every `*_pointer_cast`/aliasing ctor routes through here.
- `std/vector:460-527` — push_back/insert/emplace; grow-then-read-arg ordering.
- `std/string:483-561` — append/insert; same grow-then-read-arg ordering as vector.
- `std/map:211,384,395-400` + `std/set:148-156,369-376` — erase family; sentinel mismatch between `end()` and post-erase return, hit by the headers' own `erase_if`.
- `std/unordered_map:~135-155`, `std/unordered_set:~140-172` (+ multi- variants) — missing copy/move; value-semantics use is unsafe.
- `std/forward_list:428-451` — `splice_after` before_begin() edge cases.
- `std/deque:125-132` (`_ensure_map`, uninitialized `ChunkPtr[4]`), `:383` (swap type mismatch).
- `std/chrono:244-246` (`floor`) + `:236` (`duration_cast` no ratio reduction, overflows int64 past ~9.2s nano→nano).
- `std/regex:381-392` (`{n,m}` jump rebasing) + `:594` (`regex_match` no backtrack-to-longer).
- `std/cmath:182` (`sqrt`, 30 fixed Newton iterations from `x=a`, diverges outside ~`[1e-18,1e18]`) + `(long long)`-cast family (`fmod`/`ceil`/`floor`/`trunc`/`round`, UB ≥ 2^63).
- `std/format:408-420` (`__fmt_double` infinite loop on `inf`).
- `std/utility:270-276` (`index_sequence` not an alias of `integer_sequence`) — breaks templates written against the canonical `index_sequence<I...>` pack idiom.
