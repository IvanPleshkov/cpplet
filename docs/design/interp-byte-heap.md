# Interpreter memory: a byte-addressed heap vs a native backend (#2048)

**Status: PROPOSED (wave 8, 2026-10-01) — the owner's decision.** Written by an Opus design agent (brief run/local/cw/w98-brief.md), verified probes filed as #2064 (a `char*` view steps cells), #2065 (no adjust on a derived-to-second-base pointer), #2066 (`sizeof` of a union sums its members). Numbers marked "estimate" are estimates; the measured ones name their job.


**Recommendation.** The byte-addressed heap, steps 0–3 of §3 (≈ 2–2.5 K LOC,
four backend-private landings, lowering untouched), after w96/w97 and one
measured driver run. It removes the per-cell factor (80 B per scalar → 1 B
per byte; ~20–80× → ~1.1–2×) no constant-factor cut can, it is the
memory-model half of any native backend (nothing thrown away), and milestone
2 stays self-*interpretation*. Native is ≥ 4× the work (§5) and needs §2 too.

## 1. The current storage model (main 01422d57)

`Value` (src/ir/ir.h:189–275) is **80 B**: `TypePtr` 8 · `is_indeterminate`
1(+7) · a 7-way variant 32 (`monostate`, `int64`, `double`, `bool`,
`ValueList` = `std::vector<Value>` (:187), `Value*`, `Function*`) · #452
`prov_base/prov_count` 16 · #645 `obj_root/obj_off` 16. One `Value` per
scalar AND per subobject: a struct is a `Value` whose payload is a heap
`ValueList` of its fields (bases are leading `fields` entries,
lower_type.cpp:75–89), an array likewise. Class layout has ONE owner,
`type_byte_size` / `field_byte_offset` (lower_type.cpp; since #2300 T3 over the module's `TargetInfo`): no padding
(#785), a pointer is 8, a union SUMS its members (probe w98-union-size:
`sizeof(union{int; double;})` = 12, clang 8).

Where cells are minted (src/backends/cps_interp/cps_interp.cpp):

| storage | code | shape |
|---|---|---|
| `new` / `new[]` | `alloc_block` :2570 (callers :3368 :3393 :3468 :4957 :4981) | a `unique_ptr<vector<Value>>` in `Shared::heap` :546 + `heap_index` / `heap_array_count` / `block_extent` hash nodes (:547–583) |
| `delete` | `KDelete` :3473 → `free_block` :2608 | storage NEVER released (nested `ValueList`s included); parked in `heap_free[count]` :556, reused for the same count only |
| literals | `eval_string_const` :2121, `string_const_array` :2145, `typeinfo_cell` :2065 | one Int cell per char, `string_pool` :557 |
| guest argv | :5287–5352 (#843) | char cell blocks + a pointer block |
| globals | `global_slot` :911 | `unique_ptr<Value>` in `Shared::globals` :545, lazily initialised by a nested Machine |
| statics / TLS | `static_slot` :896 (`static_locals` :591), `thread_local_slot` :879 | `unique_ptr<Value>` per variable |
| locals | `Env` :439 = `unordered_map<const Variable*, Value>`, `var_slot` :853 | the hash node's address is the local's identity |
| temporaries | `KMaterialize` :3297 `insert_or_assign`s into the same env map | a temp is a local |
| contents | `default_value_m` :1065 | builds the `ValueList` tree, NSDMIs evaluated |

**Pointer, reference, `this`** are all a `Value*` payload, minted by
`ptr_val` :2641 (provenance on an exact `block_extent` hit). A reference's
slot holds the pointer `Value`, dereffed by the VarRef arms (rvalue :4808,
place :5028); `this` is a method's first, Pointer-typed parameter (ir.h:1066)
via `KDerefPlace` :3312. **By address** (D2', by-value-param-ownership.md):
`Lowerer::pass_arg` (lower_byval.cpp:527) materialises a caller temp and
passes `&temp`; `var_bound_by_address` (:4516) makes both VarRef arms deref.

**Places** (`Place` :79 = `{slot, root, off, view, one_past}`).
`enter_field_place` :4200 → `enter_field_slot` indexes the parent's
`ValueList`; when the static class differs from the cell's dynamic
`Value::type` it remaps via `find_subobject_path` / `field_origin` / vbase
slots — derived→base adjustment is LAZY; the IR carries none (probe
w98-mi-upcast: `B* pb = &d` is a bare `AddrOf`; `pb->b` is right, but
`(char*)pb - (char*)&d` is 0, clang 4). Unions (#685) map a shadow member to
its representative slot, `union_view` :1224 re-types the read. `KSubBase`
:3244 indexes an array's `ValueList`; through a pointer it does `*tgt + idx`
— host CELLS (probe w98-char-view: `((char*)arr)[1]` reads `arr[1]`).
`read_through` :989 traps `is_indeterminate` (POISON: `free_block` :2629
sets it); `check_ptr_bounds` (interp_ops.cpp:63) bounds `p ± k` by `prov_*`;
`carry_anchor` :117 / `ptr_diff` :136 / `KAddrOf` :3193 carry `obj_*`.
Dynamic type = the cell's `Value::type` (dispatch :3659, `KTypeId` :3131,
`KDynCast` :3065, catch slicing).

**Backend boundary.** `Backend::evaluate` / `evaluate_expr` (ir.h:1556 /
:1579) return `Value`; every client outside the backend reads SCALAR
payloads only (constexpr_eval.cpp:19–21, fold_constants.cpp:2111–2115,
compiler.cpp:1796), `evaluate_to_string` (cps :5457) decodes in-backend,
and the `ValueList` hits in lower_collect / lower_call / lower_expr /
lower_class_init are comments. **The storage model is backend-private.**

**Cost and measurements.** Scalar 80 B (char, bool 80×; int 20×; pointer
10×); each struct level +80 B + a malloc; each heap block ~180 B of
bookkeeping. An AST `Node` ≈ 6 KB + ~400 B per child (native 328 + 10 B,
docs/design/memory.md §2). std/ amplifiers: `allocate` is `new T[n]`
(std/memory:82), every capacity slot a live `T`; an empty or moved-from
`std::string` owns a `new CharT[1]` (std/string:286, :343). Native
(`CPPLET_PHASE_TIMING=1`, this Mac): vector-only guest **175 MB** peak
(1.65 s, 212 K nodes), guest_std.cpp 178 MB, hello 4 MB. Interpreted:
hello 3.4 GB (≈ 3 GB is the outer program), the vector guest ≥ 63.7 GB —
**≥ 350×** its native live set. The parallel agents' first synthetic
numbers (run/local/w96-heavy-census-*.log, w96-waste.log, w97-heavy.log, in
progress), on the heap part (peak − ~185 MB baseline): w96 −27…−41 % (555 →
403–462 MB), w97 ≈ −50 % (342 → 255 MB): on those guests the peak is LIVE
cells, retention second.

## 2. The byte-addressed design

**2.1 Blocks and the pointer.** A `ByteHeap` owns a table of `Block {
std::byte* data; u32 size; u8 kind (heap/literal/global/static/frame); bool
live; TypePtr alloc_type; ObjMap* dyn }`. A guest pointer is ONE 64-bit
handle `bit63 = 1 | block index 31 | byte offset 32`; null = 0. A handle,
not a raw `std::byte*`, because: (a) `sizeof(T*) == 8` is what `sizeof`
folds, so a pointer STORED in guest bytes carries everything in 8 bytes —
the block is in the handle, so #452's rule ("attribution from the value,
never from address proximity") survives a store / load round trip (today
only because a cell is 80 B); (b) `delete` really frees the bytes, and a
stale handle meets a dead entry and traps with a location — POISON always
on, for free (freed indices recycle through an ASan-style quarantine FIFO;
never under `CPPLET_HEAP_POISON`, which makes use-after-free exact); (c)
`<`, `==`, `std::hash<T*>` (std/functional:376) and int → pointer round
trips (the gap at lower_call.cpp:2088) are the u64 — deterministic, unlike
host addresses; (d) bounds on every access = one compare `off + n <= size`,
one-past (#921) = `off == size`, formable, not accessible. Cost: one table
index per access. **Function pointers**: bit62 tag + `Module::functions`
index in memory, `Function*` in registers. **Member pointers** stay a field
INDEX (#611), offset computed at access. **Mixed period**: a pointer to a
still-cell object is stored in bytes as the raw host `Value*` (bit63 = 0 on
x86-64 / arm64 user space), losing prov / anchor — today's "no provenance ⇒
no check" gap.

**2.2 Registers.** `Value` stays the register type (`reg_`, `args`,
`Ctrl::held`, `Unwind::value`); step 1 adds a `Ptr` (u64) alternative, the
end state has `Ptr` for `Value*` and `Bytes` (owned image + `TypePtr`, 32-B
small buffer) for `ValueList` — a class prvalue copy is `memcpy`, the #1050
funnel's bitwise "to_rvalue image". Without `prov_*` / `obj_*` (the handle
IS base + offset) `Value` is ~24–32 B and lives in registers only.

**2.3 Typed loads / stores.** Every access has its static type already:
`KLToR` carries `c.type` (#645), `KAssignStore` the destination's (#247),
FieldAccess / Subscript their node type. `load(Ptr, T)`: Int = memcpy
`(bits+7)/8` bytes + sign / zero extension; Float 4/8; Bool 1 byte (∉ {0,1}
traps — a new UB check); Pointer / Reference 8; Struct / Array → `Bytes`.
`store` mirrors via `convert()`'s width rule. Little-endian, no padding —
today's `sizeof` contract; #785 later changes the layout in ONE place.

**2.4 Class objects are bytes, recursively.** `std::string` = `_data` 8 +
`_size` 8 + `_cap` 8 + empty `Allocator` 1 = 25 B plus its char block; a
`Node` ~280 B. `FieldAccess` = `place.off + field_byte_offset(static class,
idx)`; a union shadow member reads its representative's offset, and
`union_view` becomes a typed load of the same bytes. Bases are leading
fields, so under single inheritance every base sits at offset 0 and static
offsets are right with NO remap. Dynamic type is needed only for
polymorphic classes and multiple inheritance: an `ObjMap` per block
(`(start, end, Class*)` intervals, stamped where `Value::type` is stamped
today — Construct / New / `default_value`) serves virtual dispatch,
`typeid`, `dynamic_cast`, catch slicing and the lazy MI remap
(`find_subobject_path` then yields a byte offset, not a cell path) — so
lowering stays untouched. A native backend needs explicit IR upcasts.

**2.5 Diagnostics become structural**: #452 = the handle's block, #645 =
the offset (`ptr_diff` exact), POISON = the dead entry; `is_indeterminate`
= a 1-bit-per-byte shadow on the blocks that need it (`[[indeterminate]]`
locals, every compile-time block — constant evaluation can then reject
uninitialised reads and allocations alive at its end).

**2.6 Frames, temps, globals (last).** `Function::params` + `locals` are
known up front (ir.h:1153): `compile_module` assigns frame offsets, and an
activation gets one frame block, freed at `FActivation` pop. Temps are
locals (`commit_temp`, lower_byval.cpp:100), so `passed_by_address`'s
`&temp` is a handle into the caller's frame and `var_bound_by_address`
keeps its meaning. Relocation (w61 `relocated_by_read`, #1941) moves a
`ValueList` buffer today so interior pointers survive; in bytes the funnel
slot keeps its own block and relocation re-binds it. **Constexpr clients**
need nothing (§1): `evaluate_to_string` decodes `_data` / `_size` in-backend.

## 3. Migration path

**Mixed-mode invariant**: a per-type predicate `byte_repr(T)` decides an
ALLOCATION's representation and only widens. Both pointer kinds coexist in
registers, `Place` gains a byte form `{Ptr, TypePtr}`, and ONE codec
`encode(Value, T, byte*)` / `decode(const byte*, T) → Value` converts at
every boundary. **Gate for every step**: unit + FULL std, STRICT
(everything reaches the storage model); `--dump-tree-ir` byte-identical on
both corpora (lowering is out of scope, so `tools/ladder-judge.py` reads "IR
identical" and the ladder is not re-run); the seven rungs on the server; the
hello `driver` rung's RSS (predicted 3.4 → ~3.0 GB by step 3: its ~0.4 GB
guest part shrinks ~20×) and time; the step-0 census; every golden diff read.

Touch counts (`grep -c`, cps_interp.cpp + interp_ops.cpp): `get / get_if /
holds_alternative<Value*>` 46 + 7; `<ValueList>` 25 + 1; `Value*` 140 + 17;
`.payload` 234; prov / anchor 30 + 9; `.slot` 46; `default_value` 22;
`alloc_block(` 6; `ptr_val(` 14; `->type->class_def` 23; `find_*_path` 9.

| step | content | touches | LOC | saves |
|---|---|---|---|---|
| 0 | census of live cells / blocks / bookkeeping by element kind and storage kind, peak, "bytes it would be" — extend w96's `CPPLET_HEAP_STATS` to env, frames, globals; hello + the vector guest | alloc / free / env / default_value | ~150 | which shapes carry the peak |
| 1 | `ByteHeap`, `Ptr`, the codec (scalar + pointer leaves); heap blocks of scalar / pointer elements; literals, typeinfo names, argv, `read_str` / `write_str` (:1838) | new byte_heap.{h,cpp}; ir.h variant; `Place`; `alloc_block` / `free_block` / `KDelete`; `KSubBase`, `KDerefPlace`, `KDeref`, `KLToR`, `KAssignStore`, `KAddrOf`, `inc_dec`, `convert()`, `apply_bin_op`; ~30 of the 53 `Value*` accessors | 900–1200 | every char buffer (80× → 1×), `T*` and int arrays |
| 2 | flat classes (no base / virtual / union) in heap blocks: byte arm of `enter_field_slot`; ctor / dtor with a `Ptr` `this`; `default_value` + NSDMI into bytes; aggregate `Construct` into a place; struct-image codec; throw / catch copies | ~25 `ValueList` sites | 700–900 | string / vector / unique_ptr / pair / string_view shells, tokens, locations |
| 3 | single non-virtual inheritance, non-polymorphic (`Node : NodePayload`): base at offset 0, the byte arm skips the remap | `enter_field_slot`, `KMemPtr*`, slicing | 150–250 | the AST (212 K nodes ≈ 40 % of the native live set) |
| 4 | polymorphic / MI / virtual bases (`ObjMap`); union OVERLAP (sizeof-visible, with #785, goldens) | :3659, :3131, :3065, `catch_matches`, remap, `union_view` | 800–1200 | few live objects in cpplet (rules, hosts, streams) — optional for #2048 |
| 5 | frames / temps / globals / statics in bytes; drop `Value*`, `ValueList`, `prov_*`, `obj_*`; then std/memory `allocate` → raw `::operator new(n * sizeof(T))` (full std gate) | `Env`, `var_slot`, `KMaterialize`, globals, the 234 `.payload` | 1500–2000 | frames; capacity over-construction (≤ 2× per vector) |

Steps 0–3 ≈ 1.9–2.5 K LOC (what #2048 needs); all six ≈ 4.2–5.7 K LOC.

## 4. Memory for the milestone-2 guest, and risks

Per byte: cells = 80 B per scalar + ~96 B per struct level + ~180 B per
block (+ freed blocks kept); bytes = 1 B per byte + ~32 B per block (table
entry 16 + malloc header 16). Worked example `struct Tok { int kind;
std::string text; int line, col; }`, 5-char text: native 40 B (SSO); cells
≈ 1.4 KB (35×); bytes 37 + 6 + 32 ≈ 75 B (1.9×; cpplet's string has no SSO).
Guest native live set 175–178 MB; the outer program (≈ 3 GB) never changes.

| option | vector / std guest (estimate) | basis |
|---|---|---|
| today | ≥ 63.7 GB, killed — true peak unknown | job 1550 |
| w96 + w97 | ≥ 20–25 GB, still a LOWER bound | 3 GB + 60.7 GB × (0.59–0.73) × ~0.5, the synthetic heap-part cuts above |
| bytes, steps 1–3 | ≈ 3.5–5 GB | guest ≈ 1.3–2 × 175 MB (× ≤ 2 std amplifiers); frames and registers still cells |
| bytes, steps 1–5 | ≈ 3.3–4 GB | + frames, − capacity over-construction |
| native backend | ≈ 0.2 GB, no outer program | no longer self-interpretation (§5) |

Risks (each with what pins it):
1. **`char*` aliasing** — cells step elements (w98-char-view rc 60, clang 42),
   bytes step bytes; 8 tree_interp tests take char views; #645's
   `member_address_arithmetic_in_bytes` should pass by construction.
2. **memcpy / memmove** (std/cstring:10–28, `char` loops) — today
   `memcpy(b, a, sizeof a)` over an `int[2]` local walks 8 cells of a 2-cell
   buffer: host UB, unchecked (a local has no provenance). Bytes fix it; 8 tests.
3. **MI upcasts** (w98-mi-upcast rc 51) and **unions** (25 tests; overlap
   moves `sizeof` from sum to max, w98-union-size rc 60) — step 4 only, with
   #785; until then such classes stay cells.
4. **`reinterpret_cast`** (5 tests: cast_pointer_to_integer,
   named_cast_multiword_type_bitand, std/unordered_set/pointer_key, two
   parser) — ptr → int becomes the handle: deterministic, so an
   `unordered_set<T*>` order may differ from a golden blessed on host addresses.
5. **Dynamic type**: `ObjMap` must be stamped exactly where `Value::type` is
   today or dispatch changes silently (the `execute` / `driver` rungs run
   cpplet's polymorphic rule set). Function pointers need the tag; bool bytes
   gain a validity trap; relocation (#1941, w61) needs own blocks (step 5).
6. **Two code paths while mixed** — one `PlaceRef` accessor + one codec, the
   cell arm deleted in step 5. **Speed**: a decode per load vs today's 80-B
   copies and a malloc per struct copy — expected faster, measured on rungs.

## 5. The native-backend alternative

Exists: nothing (roadmap B7 ❌, #303). docs/build-system.md:486–520 fixes the
contract — Tree IR + the runtime `__cpplet_*` intrinsics, "ALL semantics
expressible in IR", EH structural (`Throw` / `Try` / `Catch` + `cleanup`),
LLVM an optional plugin (prerequisite #288 still OPEN; #290 closed), an
IR → C99 "C-as-asm" transpiler the named first vehicle (:427). It needs:
(i) §2's memory model made STATIC — explicit derived → base adjusts in the
IR (none today), vtable pointers in the layout, a record layout matching the
C compiler (#785), union overlap, a raw-storage allocator; (ii) an emitter
for the 45 `IrKind`s (the interpreter over them is 5.9 K LOC — the emitter is
of that order); (iii) a runtime: unwinding without the CPS `Unwind`
register, `RuntimeHost` in C, threads (the cooperative scheduler exists
because the machine is reified), RTTI tables; (iv) the interpreter kept as
the constexpr engine. ≥ 10–15 K LOC and months; (i) alone ≈ steps 1–4.

**The numbers favour the byte heap.** Cost: ≈ 2–2.5 K LOC to milestone 2's
envelope versus ≥ 10 K. No waste: (i) IS the byte heap, validated against
2.8 K unit + 944 std tests and seven rungs before any emitter exists —
native-first builds it without that oracle. Meaning: under codegen
milestone 2 becomes self-COMPILATION, and the interpreter keeps 80-B cells
for constexpr and B8's concurrency guests (still ≥ 100×). Risk: every step
is backend-private and revertible; lowering and the ladder do not move.
**Sequencing**: land w96 + w97 (cheap, orthogonal), then ONE driver run of
the vector guest with w96's census trajectory. If it completes under 61 GB,
milestone 2 passes on cells and steps 1–3 become the interpreter's next
milestone; if it does not, steps 1–3 are the critical path — and either
way they are the only option that brings the guest from ≥ 20 GB to ~4 GB.
