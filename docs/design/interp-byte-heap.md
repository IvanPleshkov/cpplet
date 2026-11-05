# Interpreter memory: guest objects as bytes in target layout (#2048, #2300 T7)

**Status: ACCEPTED as T7 of docs/design/target-abi.md (§6 "Memory", §8 T7).
This revision (2026-11-04) re-specifies the 2026-10-01 proposal against
target-abi.md, which supersedes it wherever they conflict.** The decisive
change: the `bit63|block31|off32` handle of the first draft is WITHDRAWN
(target-abi.md decision 4). A guest pointer IS a target address, an
unsigned integer of the target's pointer width, in a virtual address space
the executor owns; provenance is side metadata and never takes address
bits, so an ILP32 pointer carries exactly what an LP64 one does. The first
draft's measurements of the cell model (§1 of that version: 80-B `Value`,
≥ 63.7 GB for the milestone-2 vector guest) are history; the cell model
since T5 is a 40-B `Value` (ir.h).

Owner decisions this document implements (binding, 2026-11-04):

1. **Staged sub-landings T7a…T7e**, each to main after full gates and an
   independent review. The cell path and the byte path coexist while the
   steps are in flight; **deleting the cell path** (`Value*`, `ValueList`,
   `prov_*`, `obj_*`, the cell heap) is the mandatory final step, T7e — not
   "later". No half-measures; the ABI abstraction must not leak (32/64-bit
   included).
2. **UB detection is Miri-like, without TBAA.** Trap on out-of-bounds
   access, use-after-free (always, not only under `CPPLET_HEAP_POISON`), a
   read of uninitialised bytes (a per-byte init bit), a misaligned access
   (the target's alignment), an invalid `bool`, an invalid or forged
   function pointer, pointer arithmetic leaving its allocation (one past
   the end allowed). Strict aliasing is NOT enforced: reading through
   another type reinterprets the bytes (`-fno-strict-aliasing`). Padding is
   uninitialised. memcpy copies init bits and provenance.
3. **i386 in CI**: once `--execute` is open for i386 (T7e), CI runs the
   whole unit suite under `--target=i386-unknown-linux-gnu` on every push
   as a second step, and std under i386 nightly; the target is carried by
   the HARNESS, not by each test's `.args` (§5).

## 1. The model

### 1.1 `AddressSpace` and `VirtualAddressSpace`

src/backends/address_space.{h,cpp} (T7a). The interface is target-abi.md's:

```cpp
class AddressSpace {
    virtual Address  allocate(uint64_t size, uint64_t align, BlockKind) = 0;
    virtual void     release(Address base) = 0;
    virtual Resolved resolve(Address, ProvId, uint64_t len, uint64_t align, Access) = 0;
};
```

`VirtualAddressSpace(Params)` is the only implementation (a host-mapped
one stays reserved for FFI, target-abi.md §6 "Host boundary"). Every number
it uses is the target's, asked by kind (decision 7) by `GuestMemory`:

- **Regions** — `TargetInfo::address_layout`, the process image a program
  of the target runs in (the OS's, so no predefined macro publishes it):
  a CODE region `[0x400000, 0x10000000)` (the ELF text base) on both
  descriptions, and a DATA region `[2^44, 0x7fff00000000)` on x86_64,
  `[0x10000000, 0xc0000000)` on i386. Null is 0 and nothing below the code
  base is ever allocated. On x86_64 every data address is above 2^32, so a
  pointer squeezed through a 32-bit integer loses bits on the default
  target too — a leak detector, not an accident.
- **Deterministic first fit.** The lowest address of any free range that
  holds the request, aligned to at least `TargetInfo::default_new_align`
  (`__STDCPP_DEFAULT_NEW_ALIGNMENT__`; a function's block to
  `TargetInfo::function_align`), with a 16-byte **guard gap** (executor
  policy, not a target fact) after
  every block: a one-past-the-end address is never the first byte of
  another allocation. Free ranges are bucketed by size class; within a
  class above the request every range fits, so per class only its lowest
  fitting range is a candidate and the answer is the least of them — exact
  first fit without walking every hole (`region_take`). Freed ranges
  coalesce. Determinism holds per run and per host: the addresses depend
  only on the program's own allocation order.
- **The interval map.** `by_base_`: base → block, for `block_containing(a)`
  (the one-past-the-end address included) — what resolves a pointer that
  has no provenance.
- **Identity.** A block's `ProvId` is `(generation << 32) | (slot + 1)`;
  the slot table recycles slots, the generation never repeats, so an id is
  never reused: `block_of(id)` is O(1) and a dead id is detected exactly.
- **Release** frees the block's host bytes at once (the cell heap kept
  every freed cell forever, #451) and keeps a dead record. The freed range
  sits in a **quarantine** (FIFO, 1 MiB or 1024 blocks) before first fit
  may hand it out again, so even a pointer WITHOUT provenance (an integer
  cast back) meets the dead block for a while instead of a new one.
- **Resolve** checks, in order: null; provenance → the live block (a dead
  issued id is a use after free); no provenance → the containing block
  (dead: use after free; none: an address no allocation contains); a data
  access to the code region; bounds (`off + len <= size`); alignment (the
  type's, `type_byte_align`, so i386's 4-aligned `double` is checked as
  4). A message names the position INSIDE the allocation ("offset 4 of an
  8-byte new[] allocation"), never an absolute address, so diagnostics read
  the same on every target.

### 1.2 Bytes in target layout; init bits; provenance

Every block holds `bytes` (its size), `init` (one bit per byte: written
or not) and `prov`, the provenance side map: one `ProvId` per
pointer-aligned offset (the grain is `pointer_rep(Data).align`),
allocated lazily on the first pointer store (a pointer is stored aligned —
a misaligned access traps — so one slot per pointer-aligned offset is
exact). This is the Miri model with a coarser grain: Miri tracks
provenance per byte; T7a tracks it per aligned pointer slot, and a pointer
whose bytes are copied piecewise (a `char` loop) loses its provenance and
becomes an "exposed" address — still dereferenceable (resolved by
address, §1.4 — except a pointer to a host cell, §1.11), only its
use-after-free detection weakens to the quarantine
window (pinned by `t7a_ub_uaf_reused_address_diagnosed`, which needs the
provenance of a pointer LOADED from memory, and
`t7a_ub_uaf_exposed_quarantine_diagnosed`, which needs the quarantine).

The codec (src/backends/cps_interp/guest_memory.{h,cpp}, `GuestMemory`)
converts a register value (`ir::Value`) to and from bytes. Every width,
size, byte order and encoding is the target's — `int_rep` / `float_rep` /
`float_format` / `pointer_rep` / `endian`, and `type_byte_size` /
`type_byte_align` (the C++ ABI's layout) — the executor has none of its own
(target-abi.md decision 2):

| type | bytes | load checks |
|---|---|---|
| integer kind (enum, `char`…`__int128`) | `int_rep(k).size`, two's complement, target byte order | all value bytes initialised |
| `bool` | `int_rep(Bool).size`, 0 or 1 | initialised; a value other than 0 / 1 traps |
| `float` / `double` | binary32 / binary64 bits | initialised |
| x87 `long double` | 10 value bytes (significand with the explicit integer bit, then sign + exponent), padding to `sizeof` (16 / 12) **uninitialised** | the 10 value bytes initialised |
| binary16 / bfloat16 | 2 bytes | initialised |
| binary128, double-double | — | refused loudly (T6, #2294), never bytes |
| data pointer | `pointer_rep(Data).size` bytes of the address + the `prov` slot | initialised |
| function pointer | `pointer_rep(Code).size` bytes of the code address | initialised; a call through an address that is no function's traps |

A store converts the value to the slot's type first (the binding-point
rule of T5), writes the value bytes, marks them initialised, clears any
provenance it overwrites and records the stored pointer's. Reading through
another type reinterprets the bytes; there is no effective type.
`memcpy` / `memmove` / `memset` (std/cstring) reach the intrinsics
`__cpplet_memmove` / `__cpplet_memset`, which copy bytes, init bits and
provenance (memmove's overlap rule through a buffer). An object still held
as host cells (a local, a global, a class: T7a–T7d) takes part through its
BYTE IMAGE: it is flattened into its scalar leaves at their target-layout
offsets (arrays, and classes with no virtual function, virtual base,
union or reference member), encoded into a HOST scratch block of its
`sizeof` (outside the address space: an image moves no guest address),
the bytes move there, and a destination's leaves are decoded back (a leaf
whose bytes are not all initialised becomes indeterminate). Anything else
is refused loudly. The cell model's character loop, which stepped CELLS
and walked off the host buffer (#2298), is no longer reached
(`t7a_memcpy_host_cells`). A string literal's and a typeinfo name's block
is READ-ONLY: a write traps ([lex.string]/9).

### 1.3 Registers and places

`Value` stays the REGISTER type. T7a adds one alternative,
`GuestAddr {addr, prov}` (16 bytes: `sizeof(Value)` stays 40): a pointer
or reference into guest memory. A null pointer is always the existing null
(`Value*` nullptr / `Function*` nullptr), never a `GuestAddr` — so every
`to_bool` and every comparison against null keeps its one answer. A
function pointer stays a `Function*` in a register; its BYTES are its code
address (§1.8).

`Place` (the interpreter's lvalue) gains a byte form `{bytes, at, btype}`:
the address with provenance and the object's static type, the codec's
key. Every consumer of a place or a pointer asks which form it holds;
shared helpers give the one answer each: `place_of_ptr` (a pointer value
→ its place), `load_from` / `store_object` (the codec over scalars and
arrays of them), `addr_of`, `load_elem` / `store_elem` (the intrinsics'
string and out-parameter access), `gptr_bin_op` ([expr.add] / [expr.rel] /
[expr.eq] on addresses: `p ± n` steps whole pointees and is checked
against the allocation, `p - q` must stay in one allocation, comparisons
compare addresses; a byte address never equals a cell pointer, and the
order between the two forms — an unspecified result, [expr.rel]/4 — is
fixed: cells first).

### 1.4 Integers and pointers

Pointer → integer is the target address (deterministic, of the target's
width — closes H1/H2 of target-abi.md for byte objects). Integer → pointer
([expr.reinterpret.cast]/5) is the address it spells with NO provenance —
the permissive "exposed" rule: an access resolves it by address to the
live block containing it, or traps. 0 is the null pointer. A function
pointer from an integer is the function at exactly that address, or a
forged pointer a call traps on. Lowering emits a `Convert` for an
integer → pointer cast (it used to relabel, leaving an integer payload
under a pointer type that neither dereferenced nor stepped in elements).

### 1.5 The host handle table (T7b)

`RuntimeHost` handles (`FILE*`, `DIR*`) cross into the guest today as host
addresses in a `long`. T7b replaces them by indices into a per-run host
handle table (`Shared::host_handles`: index → host object, 0 = null); the
`__cpplet_fs_*` intrinsic signatures use the std typedefs instead of
`long`. The guest never sees a host address, and a 32-bit `long` cannot
truncate one.

### 1.6 Frames, temporaries, globals and statics in bytes (T7b)

`compile_module` lays out every `Function`'s byte-representable locals and
parameters (`Function::params` + `locals` are known up front) into a frame
record of offsets; an activation allocates ONE `Frame` block on entry and
releases it at `FActivation` pop, so a pointer to a local that outlives its
frame is a use after free. A temporary (`Materialize`, lowering's
`commit_temp`) is a local of the frame; `passed_by_address`'s `&temp`
becomes an address into the caller's frame. Globals are one `Static`
block per module laid out in declaration order (zero-initialised bytes
first, [basic.start.static]/2, then the dynamic initialisers in order);
function-local statics and `thread_local`s get their own blocks (per
thread for TLS). `[[indeterminate]]` (P2795) is the init bit: the slot's
bytes start uninitialised and the existing trap becomes the byte model's.
References stay register-held pointers in a slot (a reference is not an
object).

### 1.7 Class objects (T7c, T7d)

- **Layout** is `target::CXXABI::layout(RecordShape)` (T4), the one engine
  `sizeof` and `offsetof` already ask: a field place is `object + field_
  offset`, a bit-field a bit range of its allocation unit (SysV rule).
- **Bases by layout offsets.** A base subobject sits at `base_offsets[i]`
  (virtual: in the complete object, via the vbase offset). Lowering emits
  an explicit derived → base adjustment (a `Convert` carrying the offset,
  0 for a primary base) where it today emits a bare relabel (#2065), and
  base → derived (`static_cast<D*>(pb)`) the inverse; a null pointer stays
  null. The interpreter's lazy remap (`find_subobject_path`, `field_origin`,
  vbase slots) is deleted with the cells.
- **Unions overlap for real.** Every member at offset 0; reading another
  member reinterprets the bytes (#685's `union_view` becomes a typed load);
  `sizeof` is the max (T4 already answers it). #2347's union member and
  `bit_cast` to an aggregate fall out.
- **Member pointers through the ABI.** `CXXABI` gains
  `encode_data_member_pointer(offset)` / `decode…` (Itanium: the offset,
  −1 for null) and the member-function pair `{ptr, adj}` (ptr = code
  address, or 1 + vtable offset for a virtual function; adj = the `this`
  adjustment). The executor's field-index carrier (#611) goes.
- **The array cookie.** `CXXABI::array_cookie(element type)` (Itanium:
  `max(sizeof(size_t), alignof(T))` bytes holding the count, only when the
  element type needs a destructor call or the deallocation function is
  sized-array) is reserved by `new T[n]` before the elements; `delete[]`
  reads the count from it instead of `heap_array_count`.
- **Class prvalues** in registers become byte images (`Bytes`: an owned
  image + init bits + provenance + `TypePtr`, small-buffer for ≤ 32 bytes);
  the #1050 funnel's bitwise "image" is literally `memcpy`.
- **Dynamic type, and why there is no ObjMap.** A polymorphic object
  carries a vptr at `vptr_offset` (T7d) pointing into the vtable of its
  dynamic class — a block in the CODE region laid out by the ABI
  (offset-to-top, the RTTI pointer, the virtual function pointers as code
  addresses). Virtual dispatch, `typeid`, `dynamic_cast` and handler
  matching read the vptr bytes and map the vtable address back to its
  class (one hash map, built as vtables are emitted). Construction and
  destruction store the vptr of the class whose ctor/dtor runs
  ([class.cdtor]/4: during construction the dynamic type IS that class), so
  `Env::this_cls`'s stack scan goes. A non-polymorphic object needs no
  dynamic type at all: its static type is the authority ([expr.delete]/3,
  [expr.typeid]/3), so no per-block interval map of objects is kept. The
  first draft's `ObjMap` is withdrawn for the same reason the handle was:
  it is information the hardware model does not have.

### 1.8 Function pointers in the code space (T7a)

Each function gets a CODE allocation (1 byte, align 16) on first use of
its address — deterministic per run, the order being the program's. Its
address is what a function pointer's bytes hold, what `(uintptr_t)&f`
answers (it read 0 before T7a) and what an integer converts back from. A
call through a `GuestAddr` that is no function's address traps; a data
access to the code region traps. Vtables (T7d) live in the same region.

### 1.9 The undefined-behaviour traps

| UB | where it traps | since |
|---|---|---|
| out-of-bounds access | `resolve`: `off + len > size` | T7a (heap), T7b (frames, globals), T7c (members) |
| use after free | `resolve`: a dead provenance id, or an address in a quarantined block; `delete` of a released block (double delete) | T7a; a dangling pointer to a local in T7b |
| uninitialised read | the load: a value byte whose init bit is clear (x87 padding is never read) | T7a |
| misaligned access | `resolve`: `addr % align(T)` with the TARGET's alignment | T7a |
| invalid `bool` | the load: a byte other than 0 / 1 | T7a |
| forged / invalid function pointer | `KCallTarget`: an address that is no function's | T7a |
| arithmetic leaving the allocation | `p ± n`, `p[n]`, `++p`: below 0 or beyond one past the end; any step on a dangling pointer | T7a |
| `p - q` across allocations, or with a dangling operand | `gptr_bin_op` | T7a |
| a write to a string literal | `resolve`: the block is read-only | T7a |
| `delete` / `delete[]` mismatch, `delete` of an interior or static pointer | `KDelete` | T7a |

No trap for strict aliasing / effective type (decision 2), for comparing
pointers into different allocations with `<` (unspecified, not undefined),
or for reading a pointer's bytes as an integer. Under constant evaluation
the same traps make an expression non-constant ([expr.const]/5).

Known limitation of the model, by design until T7c: [basic.indet]/2
allows copying an indeterminate value through `unsigned char` /
`std::byte`; T7a traps such a copy (the read of an uninitialised byte).
`memcpy` is exact (the intrinsic copies the init bits). T7c adds an
indeterminate register value that a store propagates and every other use
traps on.

Second known limitation until T7c: the uninitialised-read trap covers
SCALAR objects in bytes only. A default-initialised member of ANY class
object (heap `new S`, local `S s;`, `new (buf) S` into a local or a heap
buffer) is a host cell that starts as a zero cell, so reading it yields
0 and does not trap, as on the base (review round 4, e01–e04).
`t7c_ub_class_member_default_init_read_diagnosed` pins the trap T7c owes;
it is skipped on #2300 T7c until then.

### 1.10 `CPPLET_HEAP_POISON`

The knob marks freed CELLS indeterminate so a use after free of a cell
traps. Byte objects never need it: the release is real and every access
is checked. During T7a–T7d it keeps working for the objects that are still
cells (classes). T7e deletes the cell heap, and with it the knob; its
tests (tests/unit/tree_interp/*ownership*, std/string/*ownership*, … — ten
files set it) keep their assertions, which then hold without it.

### 1.11 The T7a mixed period

What stays cells in T7a, and the two bridges that exist only until T7e:

- **Cell proxies.** A pointer to a cell (a local, a class member) stored
  into bytes writes the cell's host address (what `(uintptr_t)p` has always
  answered for a cell) and records a proxy entry as its provenance, which
  restores the whole pointer — cell, #452 provenance, #645 anchor — on the
  next load; memcpy carries it (`t7a_cell_pointer_in_bytes`). Bytes that
  arrive WITHOUT the record — copied through a character loop, through a
  local character array, or an integer converted back — name no
  allocation and trap ("an address no allocation contains"): a host
  address alone cannot say whether its cell is still alive (review round
  2: a by-address registry read recycled cells of dead frames, and grew
  with every conversion). T7b gives locals real addresses and lifts the
  limit. Integer arithmetic on those bytes reads the host address: the
  existing cell-model leak, confined to cells and deleted with them. The
  registry grows by one entry per distinct cell pointer STORED into bytes
  (deduplicated by cell, provenance and anchor), and is deleted in T7e.
- **Overlays.** A CLASS object placed into byte storage (`new (buf) T`,
  `new (buf) T[n]`, or an implicit-lifetime object a cast names,
  [intro.object]/10) is still a host cell: it lives in an overlay map keyed
  by (block, offset), its member functions run on the cell (a `this` at a
  byte address is translated at entry), and the bytes it covers trap when
  accessed as bytes. The new-expression yields the storage's address, so
  `new (buf) T == (T*)buf`. Every OTHER address of the object is still the
  cell's: `this` inside a member function, and `&p->m` for any member,
  the first one included. So the bridge stops at the object's own
  address. `(void*)&p->a == (void*)buf` is false (review round 3, c15:
  51 where g++ says 42). A member function comparing `this` with an
  outside byte pointer sees them differ. Pointer arithmetic from a member
  address back into the buffer (`(unsigned char*)&p->in.i - buf`, c01)
  traps "invalid pointer arithmetic" instead of yielding the offset.
  Both are the cell model's and end in T7c, when the object's members
  are bytes at their offsets. The overlay ends with the object's
  lifetime: when its destructor starts ([basic.life]/1.4) — however
  `this` arrives (the storage's address, or the cell's own pointer:
  `p->~T()`, `std::destroy_at`, a virtual destructor) — its bytes read as
  uninitialised and the next write over them retires it; a placement new
  over it reuses the storage ([basic.life]/1.5) and retires it at once.
  While it LIVES, an access to its bytes sees its object representation.
  For a trivially copyable class ([class.prop]/1; a deleted copy or move
  member is not eligible and does not count against it), the cell is
  encoded into the bytes for the access. A write is decoded back, so
  memcpy into the object, memset and a character store change its
  members (`t7a_overlay_live_bytes`). A member whose VALUE bytes are all
  initialised decodes: for x87 `long double` that is 10 bytes of its 16
  (i386: 12), and its padding is not consulted. Any other member becomes
  indeterminate. An invalid representation (a `bool` byte of 2) traps at
  the write with the codec's own diagnostic
  (`t7a_ub_overlay_invalid_bool_diagnosed`). After the access, only the
  members' value bytes go back to uninitialised: a byte the program wrote
  into the object's padding keeps its value, as memory does
  (`t7a_overlay_long_double_padding`). This does not hold for padding
  INSIDE a member (x87 bytes 10–15 of a `long double`): the next spill
  re-encodes the whole member and wipes such a byte, so it then reads
  as uninitialised (#2377; g++ 42, cpplet traps). The undo also clears
  a pointer member's provenance. The next spill checks that it did,
  which kills mutant M24 (`t7a_overlay_pointer_member_bytes`). A member
  the program never initialised (`new (buf) S`) is a zero cell, not
  uninitialised bytes (§1.9). Any other class traps "not
  observable yet", and so does one with a bit-field, a union or a
  reference member: its byte form waits for T7c
  (`t7a_ub_overlay_nontrivial_*`, `t7a_ub_bitfield_overlay_bytes_diagnosed`).
  Review round 2 decoded a bit-field at full width over its neighbours,
  a silent wrong value. Round 1
  retired a live object on a write, so the next member access read a
  fresh inert cell — the silent wrong value review round 2 found
  (`t7a_placement_storage_reuse`). Releasing the block retires its
  overlays too. A retired overlay's cell is never freed: a stale cell
  pointer stays a guest-level bug.
- **Byte images of host cells.** memcpy / memset over a local or member
  class object (a cell, not bytes) runs through a byte IMAGE of it: the
  same leaf walk as the overlays, the same value-bytes rule on the way
  back (`t7a_memcpy_host_cells`, `t7a_overlay_long_double_padding`). A
  class the walk refuses (polymorphic, a union, a bit-field, a virtual
  base, a reference member) traps "memcpy / memset over an object the
  executor cannot view as bytes yet"
  (`t7a_ub_bitfield_cell_memcpy_diagnosed`).
- **Not bridged: a character VIEW of a host cell.** `((char*)&local)[i]`
  still steps cells (#2064): reading past the first cell of a local walks
  the host buffer exactly as on main (exit 139 on the review's probes
  p03h / q01b / q01c, on main too). memcpy no longer does (above); the view
  itself becomes bytes with the locals in T7b.

## 2. Performance and memory

Per object: a cell is 40 B per scalar (a `char` 40×, an `int` 10×) plus
~180 B of bookkeeping per heap block; a byte object is 1 B per byte, 1 bit
of init per byte, 8 B of provenance per pointer slot of a block that holds
pointers, plus ~250 B per block (the `Block` record with its three vectors,
the `by_base_` node, the slot). So the byte heap wins by 10–40× on arrays
and loses ~1.4× on a single small scalar `new` (rare in practice; frames in
T7b put the scalars that matter in one block per activation).

Time: a byte load is resolve (one O(1) table lookup by provenance, three
compares) + an init-bit test + decode; a cell load is a 40-B copy. Expected
roughly neutral per access; measured below. What must be measured at every
sub-step (back-to-back, nothing else on the CPU):

1. the `execute` rung (cpplet's whole pipeline interpreting a guest, under
   cpplet), wall time and peak RSS, base vs head;
2. the `driver` rung (hello.cpp through cpplet's own `main` under cpplet),
   wall time and peak RSS — the milestone-2 proxy: its inner heap is
   std::string / std::vector buffers, i.e. bytes from T7a on;
3. guest micro-loops: int-heavy locals (unaffected until T7b), a heap
   `int[]` sum, a heap `double[]` sum, a pointer walk over a heap array,
   `strlen`-style `char*` loops;
4. the unit and std suites' wall time;
5. `CPPLET_HEAP_STATS=1` bytes census (`[heap-stat] bytes:` — live blocks
   and bytes, peak, allocations, proxies, overlays).

T7a measurements (this 4-core container, back-to-back, nothing else on
the CPU; base = main 26e8e7a5):

| run | base | T7a | Δ |
|---|---|---|---|
| `execute` rung wall / peak RSS | 1288 s / 4.15 GB | 1301 s / 4.25 GB | +1.0 % / +2.5 % (two more TUs to compile) |
| `driver` rung (hello under cpplet's own main) | 1837 s / 4.63 GB | 1843 s / 4.73 GB | +0.3 % / +2.1 % |
| after review round 1 (1060e80c), execute / driver | 1113 s / 4.15 GB, 1545 s / 4.63 GB | 1110 s / 4.26 GB, 1618 s / 4.74 GB | −0.3 % / +2.7 %, +4.7 % / +2.3 % (a cell pointer converted to an integer now registers its address: every `std::hash<T*>` of a cell pointer in the outer run) |
| after review round 2 (a45c8428), execute / driver | 1149 s / 4.15 GB, 1799 s / 4.63 GB | 1180 s / 4.27 GB, 1934 s / 4.75 GB | +2.7 % / +3.0 %, +7.5 % / +2.7 % — wall time on this container varies ±16 % between pairs (base driver 1545 s and 1799 s); callgrind instructions, base → head: a `vector<int>` + `std::string` guest +2.2 % (37.51 G → 38.33 G: the byte path's resolve / encode / layout lookups, the per-pointer `PtrMeta` interning it replaces −0.25 G), the same guest's compile-dominated small form +0.3 %, an int loop over locals +0.7 % |
| a 2 M `int` + 2 M `char` heap guest, peak RSS / wall | 164.5 MB / 10.6 s | 19.3 MB / 11.6 s | −88 % / +9 % |
| int loop over locals (cells), wall / instructions | 5.6 s / 7.688 G | 5.9 s / 7.743 G | +5 % / +0.7 % |
| heap `int[]` read-modify-write loop | 3.3 s | 3.8 s | +15 % |
| heap `double[]` loop | 3.7 s | 4.0 s | +8 % |
| pointer walk + pointer array + `char*` scan | 2.0 s | 2.1 s | +5 % |
| `vector<int>` growth + `std::string` appends, wall / RSS | 4.4 s / 169 MB | 4.6 s / 162 MB | +5 % / −4.5 % |

The driver rung's peak is the OUTER compile (class-typed AST cells), which
T7a does not move; its guest heap (hello) is small. The byte path costs a
provenance lookup, a bounds / alignment / init check and a decode per
access, ~10 % on a loop that does nothing else; the memory win on data is
an order of magnitude. Medians of 7 interleaved runs (run/local/2300-t7/
bench/).

## 3. Sub-steps

Every sub-step lands only with every gate green: unit plain and
`CPPLET_UNTYPED_STRICT=1` through `cpplet-test`, `tests/run-unit.sh`, std
STRICT, `tools/target-oracle.sh`, the self-interp sweep, the untyped
ratchet, all eight rungs at rc 42, the ownership census (parameter kinds
bad = 0), `tools/ladder-judge.py` against the base ladder (the #2348
TU-renumbering false positive ignored only after checking the site is
identical), and the key-stat line. Each one's red → green tests are new
`tests/unit/tree_interp/` files returning 42 (50+ per failed check),
cross-checked with g++ and clang at -m64 and -m32, mutation-checked live.

### T7a — the address space, the codec, provenance and init bits; heap scalars (THIS LANDING)

- **Content.** §1.1–1.4, 1.8, 1.9, 1.11. Moved to bytes: every
  new-expression whose allocated type is a scalar (arithmetic, enum,
  `bool`, data or function pointer) or an array of them; string literals
  (as pointers and as array objects); typeinfo names; the guest argv (the
  strings and the pointer array). memcpy / memmove / memset intrinsics.
  Code-space addresses for every function pointer. Integer ↔ pointer
  conversions. Lowering: the `Convert` for integer → pointer casts and the
  "value-initialise" stamp on an array new with an initializer
  (`IrNode::bool_value`, so `new int[3]` is indeterminate and `new
  int[3]()` zero).
- **Stays cells.** Locals, parameters, temporaries, globals, statics,
  thread-locals; class objects anywhere (heap included); pointers to
  members; exception objects; coroutine frames.
- **Files.** new src/backends/address_space.{h,cpp},
  src/backends/cps_interp/guest_memory.{h,cpp}; src/ir/ir.h (`GuestAddr`),
  src/backends/cps_interp/cps_interp.cpp, src/backends/interp_ops.cpp,
  src/ir/lower_expr.cpp, src/ir/lower_call.cpp, std/cstring,
  tools/self-interp-rung.sh; four unit tests adapted (§4).
- **LOC.** As landed: +2.3 K in src/, comments included (1.3 K the two new modules, +0.9 K cps_interp.cpp).
- **Red → green.** `target_t7a_byte_views`, `target_t7a_long_double_bytes`,
  `target_t7a_memcpy_provenance`, `target_t7a_addresses`, and the ten
  `t7a_ub_*_diagnosed` traps (§4).

### T7b — every scalar object in bytes; the host handle table

- **Content.** §1.5, §1.6: frame blocks (laid out once per `Function`),
  temporaries, parameters (a by-value scalar parameter is a frame slot; a
  reference stays a register pointer), globals (one static block,
  zero-then-dynamic init), function statics and TLS blocks; P2795 on init
  bits; a dangling pointer to a local is a use after free. The host handle
  table. The cell-proxy bridge then serves only pointers to class members.
- **Files.** cps_interp.cpp (`Env`, `var_slot`, `KVarBind`,
  `enter_function`, `KMaterialize`, `global_slot`, `static_slot`,
  `thread_local_slot`, `init_globals_eagerly`, `lends_` / the placement
  lend), guest_memory, ir.h (a frame layout on `Function`), the runtime
  host and std/filesystem / std/cstdio handle typedefs.
- **LOC.** 1.2–1.6 K.
- **Red → green.** the #2064 probe (`((char*)arr)[1]` over a LOCAL
  `int[2]`), #2298's memcpy + `unsigned char*` view of locals, a local's
  address kept past its frame (trap), an uninitialised local read (trap;
  the [[indeterminate]] tests keep their message), `(uintptr_t)&global`
  determinism and alignment, a FILE* round trip as an index under i386
  (dump-mode only until T7e).

### T7c — class objects in bytes (non-polymorphic), unions, member pointers, the cookie

- **Content.** §1.7 except the vptr: every class object (heap, frame,
  global, temporary, placement) in ABI layout; field and base places by
  offset; the explicit derived ↔ base `Convert` in lowering (#2065);
  unions overlapping (#2347); bit-fields; member pointers via the new
  `CXXABI` encoders; the array cookie; class prvalue images; the
  indeterminate register value of [basic.indet]/2. The overlay bridge is
  deleted; a `this` is a byte address everywhere.
- **Files.** cps_interp.cpp (`enter_field_*`, `subobject_slot`,
  `default_value*` / `build_struct_fields*` become byte initialisation,
  `Construct`, `assemble_construct`, `assign_in_place`,
  `construct_in_place`, the placement park, `KMemPtr*`, `KDelete`),
  src/target/cxx_abi.h + itanium_cxx_abi.cpp (encoders, cookie),
  src/ir/lower_type.cpp / lower_expr.cpp / lower_call.cpp (the adjustments),
  interp_ops.cpp.
- **LOC.** 2.5–3.5 K (the largest step). Lowering changes: the ladder and
  ladder-judge are re-run.
- **Red → green.** #2065's probe (4, not 0), `offsetof` agreement with a
  `char*` walk, union punning with real overlap, a member pointer's bytes
  (the offset; −1 null), `new S[2]` with a destructor: the cookie's count
  read by `delete[]`, #2347's repro,
  `t7c_ub_class_member_default_init_read_diagnosed` (a default-initialised
  member of `new S` traps instead of reading 0: delete its `.skip`,
  bless the golden; the local and placement forms of review round 4's
  e02–e04 follow with it), #2377's repro (padding inside a member kept).

### T7d — polymorphic classes; exceptions, coroutines and intrinsics in bytes

- **Content.** vptrs and vtables (code region, `CXXABI` vtable layout),
  dynamic type from the vptr for dispatch / `typeid` / `dynamic_cast` /
  catch; virtual bases through vbase offsets; construction vtables
  ([class.cdtor]); exception objects in bytes; coroutine frames; the
  intrinsics that read std/ classes by field NAME (`_data` / `_size`, the
  mutex `__state_`, the typeinfo `__n`, coroutine `promise`) replaced by
  intrinsics with explicit operands (target-abi.md §6, V8).
- **LOC.** 1.5–2 K.
- **Red → green.** a `char*` view of a polymorphic object shows the vptr
  at `vptr_offset`, `dynamic_cast` across a virtual base, virtual dispatch
  during construction, an exception object's address stability.

### T7e — delete the cell path; i386 execution; CI

- **Content.** Delete `Value*` from `ValuePayload`, `ValueList` /
  `ValueListBox`, `PtrMeta` / `prov_*` / `obj_*`, the cell heap
  (`alloc_block`, `free_block`, `heap_*`, `block_extent`,
  `heap_array_count`, the string pools), the proxies and overlays,
  `CPPLET_HEAP_POISON`. std/memory's `allocate` becomes
  `::operator new(n * sizeof(T))` raw storage (no over-construction);
  std/cstring loses its character-loop fallbacks. `compilation_supports`
  accepts `--execute` for i386. Harness: `--target=<triple>` on
  `cpplet-test` and `TARGET=<triple>` on run-unit.sh / run-std.sh /
  run-one.sh prepend the flag to every cpplet invocation (not to the
  `driver/` and `build/` kinds, whose `.args` are whole invocations); a
  behavioural test whose expectation differs per target branches on
  `__i386__` / `__x86_64__` inside the test; a DUMP golden that
  legitimately differs gets a `<name>.<triple>.expected` override, which
  the harness prefers under that target and counts in its summary (a
  stale override — identical to the default golden — is a FAIL). CI: a
  second unit step under i386 on every push, std under i386 nightly.
- **LOC.** −3 to −4 K net (deletion), +0.3 K harness.
- **Red → green.** the whole unit corpus under i386; `sizeof(Value)` ≤ 24.

## 4. T7a as landed

See the T7a commit message for the gate table. Moved / kept: §3 T7a.
Tests (each fails on the base, passes on the head, returns 42 under g++
and clang at -m64 and -m32; each `_diagnosed` file is undefined behaviour
the sanitizers flag where they can):

| test | pins |
|---|---|
| `target_t7a_byte_views` | int / `unsigned long long` / double / float / bool / short bytes LE, element strides = sizeof, writes through a char view, pointer elements, value- vs default-initialisation of `new T[n]` |
| `target_t7a_long_double_bytes` | x87 bytes of a heap `long double`, padding never read, a value built from bytes, sizeof stride 16 / 12 |
| `target_t7a_memcpy_provenance` | memcpy / memmove (overlap both ways) / memset on bytes, pointers copied keep their target (heap and non-heap), a pointer's bytes = its address (base: host crash, #2298) |
| `target_t7a_addresses` | int ↔ pointer round trips, address arithmetic in bytes, new's alignment, function addresses non-null and distinct, fn pointer round trip, fn pointers stored in bytes |
| `t7a_ub_uninit_read_diagnosed` | default-initialised `new int[2]` element read |
| `t7a_ub_use_after_free_diagnosed` | read after `delete` (ASan: heap-use-after-free) |
| `t7a_ub_dangling_arith_diagnosed` | `t + 4` after `delete[] t` |
| `t7a_ub_oob_char_view_diagnosed` | one past the end read through `char*` (ASan: heap-buffer-overflow) |
| `t7a_ub_misaligned_diagnosed` | `*(int*)(buf + 1)` (UBSan: misaligned load) |
| `t7a_ub_invalid_bool_diagnosed` | a `bool` with byte 2 (UBSan: invalid bool load) |
| `t7a_ub_forged_fn_ptr_diagnosed` | a call through `&f + 1` |
| `t7a_ub_delete_mismatch_diagnosed` | `delete` of `new[]` (ASan: alloc-dealloc-mismatch) |
| `t7a_ub_double_delete_diagnosed` | (ASan: double-free) |
| `t7a_ub_ptr_diff_alloc_diagnosed` | `b - a` across allocations |

Added by the review rounds (same contract):

| test | pins |
|---|---|
| `t7a_cell_pointer_in_bytes`, `t7a_memcpy_host_cells` | the cell-proxy bridge, memcpy of host-cell objects (§1.11) |
| `t7a_heap_first_fit_quarantine`, `t7a_ub_uaf_reused_address_diagnosed`, `t7a_ub_uaf_exposed_quarantine_diagnosed` | first fit, and the quarantine that keeps a freed address from being reused at once |
| `t7a_std_value_init` | `make_unique<T[]>` and the std value-initialising paths |
| `t7a_ub_write_string_literal_diagnosed`, `t7a_ub_read_code_as_data_diagnosed`, `t7a_ub_memcpy_keeps_uninit_diagnosed`, `t7a_ub_long_double_padding_diagnosed` | read-only literals, the code space, uninitialised bytes carried by memcpy, x87 padding never read |
| `t7a_placement_storage_reuse`, `t7a_overlay_live_bytes`, `t7a_ub_overlay_*_diagnosed` | the overlay lifetime: a live trivially copyable object's bytes are its members, a destructor ends it on every path, placement retires it, a non-trivially-copyable one traps |
| `t7a_overlay_long_double_padding` (round 3) | memcpy into a `long double` member of a placed object, of a local struct, of a local scalar (value bytes, not `sizeof`); a write into a live object's padding kept; a deleted copy constructor beside a defaulted move is trivially copyable |
| `t7a_ub_bitfield_overlay_bytes_diagnosed`, `t7a_ub_bitfield_cell_memcpy_diagnosed` (round 3) | a bit-field class has no byte form before T7c, on both byte-image paths (round 2: 90 / 70 where g++ says 95 / 79) |
| `t7a_ub_overlay_invalid_bool_diagnosed` (round 3) | an invalid `bool` written into a live object reports itself, not "indeterminate" |
| `t7a_ub_overlay_member_bytes_after_dtor_diagnosed` (round 3) | after `p->~P()` the member bytes an access spilled read as uninitialised (mutant M17) |
| `t7a_overlay_pointer_member_bytes` (round 4) | a live object's pointer member read as bytes twice: its address both times, and no stale provenance after an access (mutant M24) |
| `t7c_ub_class_member_default_init_read_diagnosed` (round 4, skipped on #2300 T7c) | T7c's red → green: a default-initialised class member's read traps |

`__is_trivially_copyable` itself misclassifies three shapes the byte path
gets right (a deleted copy constructor, a member's user destructor, a user
copy assignment): #2376, with #913.

Found on the way and fixed here: std/vector redeclared the `std::hash`
primary with two parameters, which under `--program` captured
`hash<string_view>` for every later TU once a TU including `<vector>`
sorted first — T7a's address_space.cpp did, and the `driver` rung trapped
in the inner preprocessor's macro table (`tests/unit/program/
hash_string_view_after_vector_tu`; the compiler accepting the
redeclaration is #2363). A member function named like a namespace hiding
it in `ns::X` (#2352) made the interpreter's accessor `gmem()`, not `mem()`.

Adapted: `heap_delete_recycles_block` and `heap_free_size_class_reuse` pin
the CELL heap's reuse policy, which now holds class objects only, so they
allocate a one-field class; `heap_pointer_bounds_legal_shapes` loses its
dangling-arithmetic probe (not a legal shape; now a trap, above);
`peelnone_pair_swap_via_container_alias` held a `std::set` iterator across a
second insert, undefined behaviour under cpplet's sorted-vector set
(#2351), and now uses two sets.
