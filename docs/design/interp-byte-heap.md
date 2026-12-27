# Interpreter memory: guest objects as bytes in target layout (#2048, #2300 T7)

**Status: ACCEPTED as T7 of docs/design/target-abi.md (§6 "Memory", §8 T7). T7c-1 (trivially copyable class objects in bytes) landed 2026-11-06: §1.7, §1.11, §3 T7c, §4.2. T7c-2a (member pointers) 2026-11-07, §4.3. T7c-2b + 2c + 2d (the indeterminate register value; every non-polymorphic class in bytes; the array cookie) as one step 2026-11-08: §1.7, §1.9, §1.11, §3, §4.4; its review round 1 (2026-11-09: no relocation — every result object is built in place, the exception object and the coroutine frame in bytes) §3, §4.4. T7d planned 2026-11-15 (four sub-landings, §3 T7d; T7d-2 split into 2a / 2b 2026-11-16); T7d-1 (the C++ ABI's vtable layout, the Virtual member-pointer form, the P2741 message and the coroutine frame read without member names) 2026-11-15, §3 "T7d-1 as landed". T7d-4 (every host-cell bridge deleted: no object is a host cell; what is left is the register model T7e removes) 2026-11-19, §1.11, §3 "T7d-4 stage 2 / T7d-4 as landed".
This revision (2026-11-04) re-specifies the 2026-10-01 proposal against
target-abi.md, which supersedes it wherever they conflict.** Progress:
T7a landed (5e885fcc); T7b — every scalar object in bytes, the host
handle table — is described in §1.5, §1.6, §1.11 and §3 "T7b as landed"
(2026-11-05). The decisive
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

`RuntimeHost` handles (an open file, a directory walk) crossed into the
guest as host addresses in a `long`. Since T7b each is an entry of a
per-run host handle table (`Shared::host_handles`: handle address →
`{host object, kind, open}`). The guest holds the handle's ADDRESS as the
value of a pointer to an opaque type — `std::FILE*` (std/cstdio's `FILE`
is now an object type, glibc's `struct _IO_FILE`, instead of `void`) for a
file, `__cpplet_DIR*` for a directory walk. The address is a block of its
own in the target's code region (`BlockKind::HostHandle`,
`GuestMemory::host_handle_address`), never released and never data: a
dereference traps ("through a host handle"), an ILP32 pointer holds it
whole, and a value the program makes up (`(FILE*)(uintptr_t)1`, a
handle plus one) names no entry and traps — the first T7b draft's dense
indices made `(FILE*)1` the first open file (review round 1) — and so
does pointer arithmetic that leaves a handle's one-byte block
(`check_arith` checks code and host-handle blocks like any other
allocation since review round 2: `(FILE*)((char*)a + (ub - ua))` wrote
through `b` before). A real
handle round-trips through an integer or a character copy as any exposed
address does. The `__cpplet_fs_*` intrinsics are declared once, in the
internal header std/__cpplet_host (included by <filesystem> and
<fstream>), with the std typedefs: `size_t` lengths, `ptrdiff_t` counts,
`int64_t` file positions, `FILE*` / `__cpplet_DIR*` handles — never
`long`. Handles are never reissued: one used after its close traps "use
of a closed file handle" (POSIX would hand the next open the same
descriptor), one of the other kind or never issued traps too
(`host_handle_entry`). `FILE*` itself (fopen & co.) stays a stub in
std/cstdio.

### 1.6 Frames, temporaries, globals and statics in bytes (T7b)

`compile_module` lays out every `Function`'s byte-representable locals and
parameters (`Function::params` + `locals` are known up front) into a frame
record (`layout_frames`: `Function::frame` — size and alignment — and
`Variable::frame_offset` / `frame_owner`, parameters first, each at its
type's target alignment); an activation allocates ONE `Frame` block on
entry (none for an empty record) and releases it at `FActivation` pop
(`pop_activation`), so a pointer to a local that outlives its frame is a
use after free. A temporary (`Materialize`, lowering's `commit_temp`) is
a local of the frame. A by-value scalar parameter is a frame slot, stored
at entry through the binding point's conversion. `this` is a prvalue and a
reference is not an object: both stay `Env::vars` registers, as does
every class object until T7c — `passed_by_address`'s `&temp` (a class
temporary) therefore stays a cell pointer until T7c. (Since T7e stage 1
every one has a frame slot: `this` as the pointer parameter it is, a
reference and a by-address parameter as the address they bound, encoded
by `Variable::frame_type` — the reference type, `T&` for the parameter;
`Env::vars` is gone.)

A variable reached from an activation that is not its own — a default
argument's temporaries (lowered in the callee, evaluated at the call
site), an initialiser a sub-Machine evaluates (a `constexpr` local's, a
`static_assert` inside a body, evaluated before the run) — lives in an
auxiliary frame block of that record owned by the reaching activation
(`Env::aux_frames`, `aux_frame`), released with it. A namespace-scope
initialiser's temporaries (`Module::init_temps`) form one more record
(`Module::init_temps_frame`, owner null), a block per evaluation. So no
byte-representable automatic object is ever a cell (the probe that
checked it over the unit and std corpora found only `this`).

Frame blocks are a hardware stack's: a released frame is not quarantined;
its range waits in a per-length cache and the next frame of that length
takes it (`VirtualAddressSpace::frame_cache_`, records pooled), so
recursion costs no first-fit search. The id dies at once (the slot's
generation moves on): a pointer with provenance to a dead local traps
whatever now occupies the address; one without (an integer cast back) may
name a later frame, as on hardware.

Globals are one `Static` block per module laid out in declaration order
(`layout_globals`: zero-initialised as a whole first, [basic.start.static]/
2, then the dynamic initialisers in order, `global_place` keeping
`global_slot`'s first-use and deferred-dynamic rules); function-local
statics get a `Static` block each, `thread_local`s a `ThreadLocal` block
per variable per thread (released when a spawned thread finishes). A
static's once-guard is a byte `bool` too (`guard_is_set`).

Initialisation: a declaration without an initializer leaves its object's
bytes uninitialised — at every entry, so a loop's next pass starts a new
indeterminate object ([dcl.init]/7.3, [basic.indet]/1) — and a read before
a store traps, naming the variable ("read of uninitialised variable 'a'
(its value is erroneous, [basic.indet]/1)": P2795's erroneous behaviour,
which an implementation may diagnose and terminate on; the cell model
zero-filled every such local). `[[indeterminate]]` is the same init bit
and keeps its own message. An empty initializer (`int n{};`, a null
initializer child) value-initialises to zero, and an array's brace list
zeroes the storage before its element stores (`IrNode::bool_value` on the
VarDecl, set by `lower_var_decl` — the elements the list does not reach
are value-initialised, [dcl.init.aggr]/5). Brace elision
([dcl.init.aggr]/16) is the lowering's: a clause that is neither a braced
list nor, for a character array, a string literal starts the element list
of an element that is itself an array, to any depth and mixed with braced
sub-lists (`Lowerer::emit_array_elements` for a local or static,
`build_array_value` for a namespace-scope array). Review round 1 found the
first draft zeroing the storage and then storing each elided scalar over
a whole ROW, which the codec dropped: `int n[3][2] = {1, 2, 3};` read all
zeros where the cell model had trapped. `store_object` now refuses a
non-array value for an array object loudly, so a clause that reaches the
wrong element can never be silent again. Every element no clause
reaches is value-initialised at every depth: the unreached tail of a
partly ELIDED row of class elements runs its default constructor too
(`emit_array_elements` keeps the recursion's reach; review round 2 found
`E a[2][2] = {E(1), E(2), E(3)}` leaving `a[1][1]` unconstructed), and
the namespace-scope value names a default-constructing `Construct` for
each missing class element (`build_array_value`; a default-initialised
`E g[2];` at namespace scope, which never ran its constructors on main
either, goes through the same builder). Too many clauses is accepted
silently (#2384, also on main). Brace elision into CLASS aggregates
(`S a[2] = {1, 2, 3, 4}`, an array member) was #2383 — loud — until
`normalize_brace_elision` restored the elided braces in the tree.
### 1.7 Class objects (T7c, T7d)

(Since T7d-3 every class with a valid layout is bytes; a member of a
virtual base is reached by the vbase offset its object's vtable holds, §3
"T7d-3 as landed". The paragraphs below record each step as it landed.)

**As landed in T7c-1 (2026-11-06).** An object of a *byte class* —
`GuestMemory::class_repr`: complete, valid layout, no vptr or virtual base,
trivially copyable ([class.prop]/1, `class_trivially_copyable`), every base
and member byte-representable and none a reference or a pointer to member,
not the coroutine frame — is bytes wherever it lives, through the widened
`byte_repr` (cached per class, `Class::byte_repr_verdict`): frame slots,
the static block, static / thread-local blocks, the heap (`new T`, `new
T(...)`, `new T[n]`, placement), temporaries. Every other class is still a
host cell (§1.11). What landed of the list below:

- field / base / union-member places are `object + field_byte_offset`
  (`enter_field_bytes`, `field_place_bytes`); a bit-field place carries its
  bit range (`Place::bit_shift`, `bit_width`; the engine's
  `field_bit_offsets`, exported as `field_bit_shift`) and is read / written
  by `GuestMemory::load_bits` / `store_bits` (little-endian bit order: a
  big-endian target is refused loudly until it has an executor). A bit-field
  is never addressed as its unit: compound assignment (`bf.a += 1`)
  captures the OBJECT's address and re-forms the member place, a
  structured binding to a bit-field names the member (no reference
  variable: `bitfield_binding_map_`), and `&` of a bit-field place is a
  loud internal error. Init state is per BIT where a byte is partly
  initialised (`mem::Block::partial`, carried by images and copies): a
  bit-field store initialises its own bits only (review r1);
- the explicit adjustment (#2065): a pass at the end of lowering,
  `make_base_adjustments_explicit` (src/ir/base_adjust.cpp), turns every
  derived ↔ base relabel whose address changes into a `Convert` with
  `int_value` 2 (+ `field_index` bytes) or 3 (−), on the edges where a
  value's class pointer type changes (a relabelling `AddrOf` /
  `LValueToRValue` / `Call` / `Deref`, an existing `Convert`, a variable's
  initializer, an assignment, a `return`, a call argument and `this`, a
  conditional's arms, a pointer comparison or difference, a member of a base
  named on a derived glvalue — and since review r1 a default member
  initializer, a call through a function pointer, a `Materialize`d
  temporary (`B* const& r = getC()`), `new B*(e)` and a `new`'s
  constructor arguments, every `Construct`'s constructor arguments and
  aggregate elements); a pointer cast with a class on either side is a
  `Convert` of its operand, never a relabel of it (`int_value` 0 for a
  static / C-style cast, which the pass stamps; 5 for `reinterpret_cast`
  / `const_cast`, the same address); a handler `catch (B*)` receiving a
  thrown `C*` is adjusted by the executor at the match ([except.handle]/3,
  a run-time conversion; `catch (B* const&)` binds a converted temporary
  the exception object owns and retires (never frees) with it,
  `catch (void*)` matches, a reference to a non-const pointer — `B*&`, or
  the same type through an alias, decided on the resolved type — takes no
  conversion: review r2/r3). A pointer comparison or difference reads a
  glvalue operand (`B*& == C*&`, `const T&` template operands) before
  converting (review r3). A GLVALUE source (`Reference(Pointer C)`:
  a forwarded `U&&`, `std::forward`) is READ before it is converted
  (`detail::referent_value`, [conv.lval]), and a reference to `B*` bound
  to a `C*` glvalue binds a temporary `B*` (`bind_converted_temporary`,
  [dcl.init.ref]/5.4.2); a zero offset stays a relabel (same address,
  `Convert +N` is printed by the dump only for N ≠ 0). One predicate,
  `base_subobject_offset`, answers the offset for the pass and the
  executor, whose `check_relabel` traps a byte pointer relabelled across a
  non-zero offset without it — the safety net under the pass, at a
  variable's binding, an assignment's store, a materialised temporary, a
  `return` and `new T(init)`;
- value-initialisation by a default constructor that is not user-provided
  ([dcl.init.general]/9) is a `ZeroFill` of the object (the bytes no
  initialiser wrote become zero, padding included) followed by ONE run of
  the constructor: `T v{}`, `: B()` / `: B{}`, a delegating `: D()`,
  `: m()` / `: m{}` for a class (or array-of-class) member; `T()` of an
  aggregate is an image with every byte initialised. An aggregate's brace
  list zeroes the MEMBERS before its element stores (`zero_members`) and
  leaves the padding uninitialised — only zero-initialisation zeroes
  padding (review r1);
- class prvalues are images when read from bytes (`ImageBox` /
  `ObjectImage` in `ValuePayload`: `sizeof` bytes, init bits, the
  provenance of each pointer, and the host-cell pointers it holds — no small
  buffer yet, §2); an aggregate `Construct` still yields its `ValueList`,
  which is exact for a freshly built value and is encoded by the store
  that takes it. A store writes the class's data size
  (`class_data_size`, Itanium `dsize`: a base's tail padding may hold a
  derived member) and slices a derived value to its base (`store_class`);
- the array cookie and the dynamic type are T7c-2d / T7d.

**As landed in T7c-2a (2026-11-07): member pointers.** A pointer to
member is the C++ ABI's bytes in memory (`CXXABI::encode_member_pointer`
/ `decode_member_pointer`, the codec's `encode_member_ptr` /
`decode_member_ptr`) and the decoded, ABI-neutral `MemberPtr` in a
register (`{delta, word}`: a data member's byte offset, or a member
function's code address and `this` adjustment; word 0 is null). It is a
scalar of the byte model wherever it lives, so a trivially copyable class
holding one is a byte class. `&C::m` is the member's offset in its
DECLARING class; [conv.mem]/2 and its `static_cast` inverse are
base_adjust `Convert`s that move the offset / adjustment by the base's
offset. `o.*pm` is `object + offset` (a cell object: the member the
layout puts at that offset with the pointer's member type), `(o.*pf)()`
calls the function with `this + adj`. Zero-initialisation writes the
ABI's null (Itanium −1 for a data member pointer) wherever an object is
zeroed (`GuestMemory::null_member_ptrs`). A virtual member function is
still the address of the function the pointer names and dispatches on the
dynamic type at the call; its Itanium form (1 + the vtable offset) is
designed in `target::MemberPointer::Virtual` and refused until T7d.

**As landed in T7c-2c / 2d (2026-11-08): every non-polymorphic class.**
`class_repr` no longer asks for trivial copyability: an object of every
complete class with no vptr and no virtual base whose members are bytes is
bytes — a class with a user-provided destructor or copy / move operations,
std::string, std::vector, std::map's nodes, cpplet's own AST and IR
classes under self-interpretation. A REFERENCE member is a data pointer to
its referent in the object representation (`GuestMemory::codec_scalar`;
the store that binds it writes the pointer, every other use names the
referent, a read of one never bound traps). A prvalue initialises its
result object in place: a constructing store into bytes lends its address
to the initializer's producers (§3 "T7c-2b + 2c + 2d as landed"), and
where none is reached the relocation of an object of a class non-trivial
for the purposes of calls rebases its pointers into itself and ends the
source. `delete` / `delete[]` run the destructors; `new T[n]` of an element
type with a non-trivial destructor stores the count in the C++ ABI's
array cookie (`CXXABI::array_cookie`) in front of the elements, and
`delete[]` reads it. Polymorphic classes, the classes holding one, the
coroutine frame and the exception object stay cells until T7d (§1.11).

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
| out-of-bounds access | `resolve`: `off + len > size` of the ALLOCATION. A heap object, a global and a static are their own allocations; a function's automatic objects share ONE frame allocation, so an access that leaves one local but stays in the frame (`&p.y + 1` reading the next local) is NOT caught — per-object bounds within a frame are #2390 | T7a (heap), T7b (frames, globals) |
| use after free | `resolve`: a dead provenance id, or an address in a quarantined block; `delete` of a released block (double delete) | T7a; a pointer to a local of a returned activation, or to a finished thread's `thread_local`, in T7b |
| uninitialised read | the load: a value byte whose init bit is clear (x87 padding is never read) | T7a; a default-initialised scalar local (P2795 erroneous value, named in the message) in T7b |
| use of a closed or forged host handle; a dereference of one | `host_handle_entry`; `resolve` (a `HostHandle` block is no data) | T7b |
| `delete` of a local, a global or a static | `KDelete` ("automatic" / "static storage") | T7b |
| misaligned access | `resolve`: `addr % align(T)` with the TARGET's alignment | T7a |
| invalid `bool` | the load: a byte other than 0 / 1 | T7a |
| forged / invalid function pointer | `KCallTarget`: an address that is no function's | T7a |
| arithmetic leaving the allocation | `p ± n`, `p[n]`, `++p`: below 0 or beyond one past the end; any step on a dangling pointer | T7a |
| `p - q` across allocations, or with a dangling operand | `gptr_bin_op` | T7a |
| a write to a string literal | `resolve`: the block is read-only | T7a |
| `delete` / `delete[]` mismatch, `delete` of an interior or static pointer | `KDelete` | T7a |
| a default-initialised member of a class object read (local, heap, placement); a member copied indeterminate | the load (the object's bytes start uninitialised but for its default member initialisers; a copy is an image and carries the init bits) | T7c-1 (byte classes) |
| a pointer to a member of a dead class local; a class object read after its destructor completed | `resolve` (the frame is released); `KEndLifetime` marks the object's data bytes uninitialised | T7c-1 (#2382: a host crash before) |
| a `char*` view of a class object still held as cells | `refuse_char_view_of_cell` (interp_ops.cpp: a character pointer stepping or reading a class cell) | T7c-1 (#2064's class half: a host crash before) |
| an unadjusted derived ↔ base relabel of a byte pointer (an internal error) | `check_relabel`, `enter_field_bytes` | T7c-1 |
| an unwritten bit-field read, also when a neighbour in the same byte was written | `decode_bits` / `decode_cells`: the field's own bits (per-bit init, `Block::partial`) | T7c-1 review r1 |
| the padding of an aggregate-initialised object read (`P{1, 2}`); a member of `D d;` read with `D() = default` | the load (only zero-initialisation writes padding; `D d;` is default-initialisation) | T7c-1 review r1 |
| a pointer to data member applied with a forged offset: outside the object's allocation, misaligned, or — on an object held as cells — no member of its type at that offset | `KMemPtrBase`: the step's `check_arith`, the load's alignment check; `enter_member_at_offset` | T7c-2a |
| a call through a null pointer to member function, through bytes naming no function, or through the Virtual form before vtables exist | `KCallTarget` | T7c-2a |
| a USE of an indeterminate value ([basic.indet]/2): arithmetic, comparison, a conversion to any type but an unsigned ordinary character type / `std::byte`, a truth value, a subscript, a `switch`, an intrinsic's argument, a store into another type, a return of another type; a copy of an indeterminate `signed char` / `char` (signed on both x86 targets) | interp_ops' readings and operators, `narrow_arith`, `KRet`, the codec's `encode`; the load for the signed types; every arm of the executor's `convert` (its entry: the integer hot path, integer → pointer, bit cast — review r1 F1) | T7c-2b |
| a bit cast whose result holds an indeterminate bit in a subobject of a type other than an unsigned ordinary character type / `std::byte` ([bit.cast]/2; a union is tolerant when one member is) | `bit_cast_object` (`GuestMemory::bit_cast_intolerant_leaf`) | T7c-2b review r1 |
| a pointer to a callee's local published by its constructor, read after the return (a returned local that is not elided is copied / moved, #2420) | `resolve` (the source frame is released) | T7c-2c |
| `delete` / `delete[]` whose static type is not the dynamic type ([expr.delete]/3: a base of a byte class has no virtual destructor); `delete` of the exception object | `KDelete` | T7c-2d review r1 |
| a pointer into the storage of a new-expression whose initializer threw (the storage is deallocated, [expr.new]/26) | `resolve` (the block is released) | T7c-2c review r2; array new since review r3 |
| a reference member read through an object whose bytes never bound it; one bound to a dead object | `enter_field_bytes`; `resolve` | T7c-2c |
| `delete[]` of a pointer that is not the first element after an array cookie, `delete` of a `new[]` with a cookie, a cookie whose count does not match its allocation | `KDelete` | T7c-2d |
| a read in front of a `new T[n]` whose element type has no cookie | `check_arith` (outside the allocation) | T7c-2d |

Not trapped yet: the end of a block-scope automatic object's lifetime —
its bytes stay readable until the frame is released (#2389); the
intra-frame bounds above (#2390).

No trap for strict aliasing / effective type (decision 2), for comparing
pointers into different allocations with `<` (unspecified, not undefined),
or for reading a pointer's bytes as an integer. Under constant evaluation
the same traps make an expression non-constant ([expr.const]/5).

[basic.indet]/2 allows copying an indeterminate value through `unsigned
char` / `std::byte`; T7a trapped such a copy (the read of an uninitialised
byte). Since T7c-2b the read yields an indeterminate register that a copy
propagates (the destination's bytes become uninitialised again) and every
other use traps on (`target_t7c2b_indeterminate_char_copies`, the
`t7c2b_ub_indeterminate_*_diagnosed` tests). The IR erases enumeration
identity, so an enumeration whose underlying type is `unsigned char` is
copied like `std::byte` (its uses still trap). `memcpy` is exact (the
intrinsic copies the init bits).

Second known limitation, narrowed by T7c-1: the uninitialised-read trap
covers scalar objects and objects of BYTE classes (§1.7). A default-
initialised member of a byte class object (heap `new S`, local `S s;`,
`new (buf) S`) now traps (`t7c_ub_class_member_default_init_{read,local,
placement}_diagnosed`, review round 4's e01–e04). Since T7c-2c that holds
for every non-polymorphic class; a member of a class still held as cells
(polymorphic, until T7d) still starts as a zero cell.

### 1.10 `CPPLET_HEAP_POISON`

The knob marks freed CELLS indeterminate so a use after free of a cell
traps. Byte objects never need it: the release is real and every access
is checked. During T7a–T7d it keeps working for the objects that are still
cells (classes). T7e deletes the cell heap, and with it the knob; its
tests (tests/unit/tree_interp/*ownership*, std/string/*ownership*, … — ten
files set it) keep their assertions, which then hold without it.
**Deleted in T7e stage 3**: a use after free is a trap by default (the
block is released; its provenance answers no access).

### 1.11 What is left of the cell model: registers (until T7e)

(**Since T7e stage 3 nothing is left**: a register value is a type word and
a 16-byte payload — a scalar, a `GuestAddr` (the null data pointer is the
null address), a `Function*`, a `MemberPtr` or an `ObjectImage` — and
every object is bytes. The text below is the state before T7e, kept as
the record of what T7e removed; §3 "T7e stage 1/2/3 as landed".)

**Since T7d-4 (stage 2, 2026-11-19) no object is a host cell.** Every
scalar object is bytes since T7b, every class object with a valid layout
since T7d-3, and an object of a class with NO valid layout (an array
member with no or a zero bound, a floating format with no implementation,
a template instance cpplet did not form) is refused where it would be
created (Q9 a: `refuse_no_layout`, `refuse_if_no_layout`,
`refuse_unless_bytes`). The mixed-period bridges this section used to
describe — overlays (a class object placed into byte storage held as a
host cell), cell proxies (a pointer to a cell stored into bytes, its
provenance tag `kCellProxyTag`), byte images of host cells for memcpy
(`flatten`), the character view of a cell, the cell dynamic type
(`dynamic_class_of`, `whole_object_this`, the #645 anchor's class proof,
`resolve_subobject`), `cell_target` / `cellify_this`, typeinfo cells, and
the cell arms of the coroutine frame and the exception object — are
deleted (§3 "T7d-4 stage 2 as landed"; their history is in this
document's git history and in §3's T7a–T7d records). What remains is the
REGISTER model, which T7e removes:

- **Register values.** `ir::Value` stays the executor's register: a scalar
  (`Wide`, `SoftFloat`, `MemberPtr`, a `Function*`, a `GuestAddr` or the
  null pointer — a null `Value*` payload), a class value read from bytes
  (an `ObjectImage`), or a LIST: an aggregate `Construct`'s member values
  before they are stored, a value-initialisation's image, the reflection
  dispatcher's by-value class argument. Lists cross into bytes through
  the REGISTER codec — `GuestMemory::encode_cells` (a list into a block,
  unions by their representative slot, bit-fields into their bits) and
  `decode_cells` (the one decoding, `register_list_of`) — and a class
  image is never decoded into a register slot (`cells_of`, now the guard
  of a value stored into one: an internal error for an image).
- **Register slots.** (Since T7e stage 1 no VARIABLE is one: a reference,
  `this` and a by-address class parameter have a frame slot holding the
  address they bound — `Variable::frame_type` — a static / thread_local /
  namespace-scope reference a slot in its block, and `Env::vars` is gone;
  a variable with no byte form is refused, `refuse_variable`.) The cell
  heap (`alloc_block`, `heap_*`, `block_extent`) still backs a `new` of a
  type that is not byte-representable and the string pools — neither
  reached by the unit or std corpus (T7e census). A pointer INTO such a
  slot is a `Value*` — never stored into bytes (the codec's internal
  error), never a class object (`refuse_host_cell` wherever an object is
  served: a member function's `this`, a virtual call, a dynamic_cast, a
  derived <-> base conversion, memcpy, a coroutine frame, a default member
  initializer).
- **What T7e deletes.** `Value*` from `ValuePayload` (the null pointer
  becomes a null `GuestAddr`), `ValueList` / `ValueListBox` (an aggregate
  is assembled in its destination's bytes, as the `this`-naming ones are
  since T7d-4 review r1), `PtrMeta` / `prov_*` / `obj_*` (the #452 / #645
  bounds of a `Value*`), the cell heap and string pools,
  `encode_cells` / `decode_cells` / `cells_of` / `register_list_of`,
  `refuse_host_cell`, `CPPLET_HEAP_POISON` (§3 "T7e stage plan"; the
  variables' cells went in stage 1).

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

T7b measurements (same container, base = 5e885fcc; each rung pair run side
by side, two processes, so both legs see the same contention; peak RSS
sampled from /proc every second, run/local/2300-t7b/rung.sh):

| run | base | T7b | Δ |
|---|---|---|---|
| `execute` rung wall / peak RSS | 1019 s / 3595 MB | 1027 s / 3626 MB | +0.8 % / +0.9 % |
| `driver` rung (hello under cpplet's own main) | 1422 s / 3995 MB | 1428 s / 4030 MB | +0.4 % / +0.9 % |
| int loop over locals (300 k iterations), callgrind instructions | 12.44 G | 13.51 G | +8.6 % |
| scalar recursion (`fib(22)`: a frame block per call) | 1.076 G | 1.139 G | +5.8 % |
| `vector<int>` growth + iteration, `std::string` appends | 21.29 G | 21.52 G | +1.0 % |

The rungs' memory is the outer compile's class-typed cells, which T7b
does not move; the slot-owned proxy entries and the frame blocks of the
outer interpreter's activations cost < 1 %. A local's access went from a
hash lookup and a 40-byte copy to a provenance lookup, an init-bit test
and a decode; before the hot path (the codec's per-type cache, the inline
resolve, word-wide init masks, the integer / bool / data-pointer fast
loads and stores) the int loop was +32 % (16.41 G). Frames themselves are
cheap: a released frame's range is cached by length and its record
pooled, so `fib` pays one cached allocation and release per call.

T7c-1 measurements (same container, base = e5cc83ce; rung pairs side by
side, run/local/2300-t7c/rung.sh; callgrind instruction totals,
run/local/2300-t7c/bench/cg.sh):

| run | base | T7c-1 | Δ |
|---|---|---|---|
| `execute` rung wall / peak RSS | 1077 s / 3625 MB | 1099 s / 3651 MB | +2.0 % / +0.7 % |
| `driver` rung (hello under cpplet's own main) | 1537 s / 4030 MB | 1564 s / 4055 MB | +1.8 % / +0.6 % |
| int loop over locals, instructions | 13.52 G | 13.66 G | +1.0 % |
| scalar recursion (`fib(22)`) | 1.139 G | 1.144 G | +0.5 % |
| `vector<int>` + `std::string` | 21.51 G | 21.57 G | +0.3 % |
| small trivially copyable structs passed, returned, stored, read member-wise (20 000 iterations) | 1.383 G | 1.472 G | +6.5 % |

The class-heavy guest pays for the image's three heap allocations per
class load (the box, its bytes, its init bits; no small buffer yet) and
for encoding an aggregate `Construct`'s `ValueList` at its store; before
two fixes (a member access spelling its diagnostic location eagerly, a
store going through a scratch block) it was +15.5 %. The rungs' memory is
still the outer compile's cells (the AST and IR classes are not trivially
copyable), which T7c-2 moves.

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


**T7b as landed.** §1.5, §1.6 and the §1.11 narrowing above; everything the
plan listed except `passed_by_address`'s `&temp`, which is a CLASS
temporary and so stays a cell pointer until T7c (no scalar is passed by
address). Beyond the plan, found on the way and landed with it:
- the cell-proxy table became slot-OWNED (§1.11) — with every class-pointer
  local in a frame, the deduplicated registry would have grown without
  bound;
- a variable reached from another activation (a default argument's
  temporaries, a sub-Machine's initialiser, `Module::init_temps`) gets an
  auxiliary frame block (§1.6) — without it those stayed cells, and the
  probe that checked the whole unit and std corpora for a scalar automatic
  object still held as a cell found them (`static_assert`s inside a body,
  constexpr locals, global initialisers); it now finds only `this`;
- lowering stamps `IrNode::bool_value` on the VarDecl of an array brace
  list (value-initialise the storage first): the cell model's zero-filled
  slot hid that the elements the list does not reach were never written;
  and it implements brace elision into array elements (§1.6, review
  round 1);
- `delete` of a class object a class-scope `operator new` put in byte
  storage (an arena — a global `char[]` now) hands it to the class's
  `operator delete` without releasing it (#689 / #709 kept working);
- `place_of_ptr` peels a reference glvalue type (`*&r` over a reference to
  a scalar in bytes read an overlay cell — latent since T7a);
- the `__cpplet_mutex_*` arms refuse a mutex word in byte storage (they
  silently did not lock one);
- the codec's hot path: a per-type size / alignment / shape cache, an inline
  resolve for the valid access, word-wide init-bit masks, and integer /
  `bool` / data-pointer loads and stores that skip the overlay machinery when
  a block holds no placed class object.

Adapted: `uninit_local_zero_init` pinned the cell model's zero read of a
default-initialised local; it is `t7b_ub_uninit_local_read_diagnosed` now.
tests/std/type_traits/invoke_result is skipped on #2381: its alias folds to
a function-pointer type and the test passed only because the temporary
was a cell that kept any payload. Issues filed: #2379 (a C-style cast to a
qualified type before unary `&` / `*`), #2380 (an incomplete class gets an
implicit destructor body), #2381.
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

**Plan (2026-11-06): two sub-landings, split by a predicate.** The code
decides the split. Every class-object operation of the executor (storage,
construction, field places, loads, stores, `this`, the overlays) treats every
class the same way, as a `ValueList` cell. So the machinery T7c needs, the
byte form of a class object, is ONE piece of work whatever subset of classes
first uses it. What differs between classes is the FALLOUT: a class with a
user-provided copy / move / destructor is passed by address (`passed_by_
address`, the `&temp` of D2), relies on the cell model's adoption of a
source's cells (w61, #1941, the placement lends), and holds the std
containers whose buffers the field-name intrinsics read. A trivially copyable
class has none of that: its copy IS its bytes ([basic.types.general]/3), it
is passed by value, and its destructor is trivial. So the split is the byte
predicate `GuestMemory::byte_repr`, which was designed to widen per sub-step:

- **T7c-1 (this landing): every object of a trivially copyable,
  non-polymorphic class type is bytes**, wherever it lives (frame, global,
  static, TLS, heap, temporary, placement), and so is an array of them.
  Precisely: a complete class with a valid layout, no vptr, no virtual base,
  trivially copyable ([class.prop]/1: no user-provided copy / move
  constructor, copy / move assignment or destructor, and not every one of
  them deleted), whose every base and member is itself byte-representable
  (a scalar, an array of them, or such a class). A reference member or a
  pointer-to-member member keeps the class a cell (the first is a binding
  mechanism of its own, the second's encoding is T7c-2), and so does the
  coroutine frame class (its intrinsics read it by field name, T7d). The
  predicate is closed under subobjects. Content:
  - storage: `frame_var` / globals / statics / TLS / `new` follow the
    predicate. Default-initialisation leaves the bytes uninitialised except
    the default member initialisers (the #787 / #704 modes of
    `build_struct_fields`, applied as stores at field offsets);
    value-initialisation zeroes first;
  - field and base places by offset (`field_byte_offset`), union members at
    their own offsets (real overlap, #2347), bit-fields as a bit range of
    their allocation unit (`Place::bit_*`; the layout engine's
    `field_bit_offsets`, exported by a new `field_bit_offset`);
  - class prvalues in registers as an IMAGE (`ValuePayload` gains
    `ImageBox`: the object representation — bytes, init bits, provenance,
    and the cell pointers it holds — of `dsize` bytes); a load copies, a
    store copies (a base subobject or a `[[no_unique_address]]` member
    writes only its data size, never the tail padding a derived member may
    occupy);
  - lowering: a derived → base / base → derived conversion whose address
    changes (a non-zero base offset) is an explicit `Convert` stamped with
    the offset (one pass over the lowered IR, `make_base_adjustments_
    explicit`); a zero-offset one stays a relabel (same address). The
    executor adds the offset to a byte address; a null pointer stays null;
    a cell pointer is relabelled as before (the lazy remap serves cells
    until T7c-2 / T7d);
  - the mixed period: an object of a byte class that is a SUBOBJECT of a
    cell object (a member of a non-trivially-copyable class, the exception
    object, a coroutine frame) is a cell, so a byte class's member functions
    run on either `this`. A value crossing between the forms is converted at
    the store: an image stored into a cell is decoded into its leaves, a
    cell value stored into bytes is encoded (the T7a leaf walk, extended to
    unions and bit-fields). A union image decoded into a cell whose bytes no
    single member covers traps loudly;
  - the overlay bridge narrows to the non-trivially-copyable classes (a
    trivially copyable class placed into byte storage is real bytes, so its
    `t7a_*overlay*` tests move to plain bytes) and the cell proxies to
    pointers to cell objects; a class pointer to a byte object is an
    address;
  - red → green: #2065's probe, `offsetof` vs a `char*` walk, union punning
    with real overlap, #2347, `t7c_ub_class_member_default_init_read_
    diagnosed` with its local and placement forms, #2377, #2382, #2064's
    class half, the flat walk `(&a[0][0][0])[i]` over a nested class array.
- **T7c-2: every remaining non-polymorphic class; member pointers; the
  cookie; the indeterminate register value.** The predicate widens to every
  non-polymorphic class without a virtual base; `passed_by_address`'s
  `&temp` becomes a frame address, the adoption / lend machinery becomes
  byte copies, the field-name intrinsics read bytes; member pointers through
  the new `CXXABI` encoders (data: the offset, −1 null; functions: `{ptr,
  adj}` with the virtual form designed for T7d); `CXXABI::array_cookie` and
  `delete[]` reading it (the cookie exists only for a class with a
  non-trivial destructor, i.e. only for classes T7c-2 moves); [basic.indet]/2;
  the overlay bridge and the class-pointer proxies deleted.

Polymorphic classes (and classes containing one) stay cells until T7d in
both, by the predicate; that boundary is loud where it can be crossed: a
byte address reaching a cell-only consumer traps (`place_of_ptr`'s overlay
arm serves only the non-trivially-copyable classes, and a polymorphic class
in byte storage remains an overlay, never a silent reinterpretation).

**T7c-1 as landed (2026-11-06).** §1.7's "as landed", §1.9's T7c-1 rows,
§1.11's T7c-1 narrowing. Beyond the plan, found on the way and landed with
it — each a place where the cell model's zero cells or lazy remap had been
answering for a missing step:

- lowering writes the VALUE-initialisation it used to leave to zero cells:
  `T v{}` through an implicit or defaulted default constructor
  (`build_class_ctor_call_block`: a `ZeroFill` before the call since
  review r1 — only for a WRITTEN `{}`, `T v;` reaching it with a
  synthesised empty list is default-initialisation), an aggregate brace
  list (`build_class_brace_init_block`: `bool_value` on the VarDecl, the
  members zeroed and the padding not), `new T()` / `new (p) T()`
  (`bool_value` on the New; the paren-less `new (p) T` is
  default-initialisation), a prvalue `T()` of such a class (an aggregate's
  `Construct` carries `bool_value`: every byte initialised), `: B()` /
  `: B{}` and a delegating `: D()`, `: m()` / `: m{}` (a `ZeroFill` of the
  subobject ahead of ONE constructor run since review r1), an aggregate
  member's brace or paren mem-initializer (`emit_value_init_store`), a
  scalar array member's mem-initializer tail, an empty
  `initializer_list`'s `begin_`, an empty default member initializer
  `T w{};`;
- `const T&` bound to a reference-returning call of another arithmetic
  type gets its converted temporary ([dcl.init.ref]/5.4): `const long&`
  bound to a `const int&` conversion function read 8 bytes of a 4-byte
  object;
- a member pointer to a member of a base applied to a derived object in
  bytes reaches the base subobject (`KMemPtrBase`; the field-index carrier
  stays until T7c-2);
- the trivially-copyable verdict counts the implicit copy constructor as
  eligible when the class declares none (a closure with deleted
  assignments is trivially copyable);
- `CPPLET_DUMP_IR_TYPES=1` prints each node's type in an IR dump.

Pre-existing bugs the byte model made loud, filed and skipped: #2387 (a
member call on an `A<char>` inside `D : A<int>` resolves to `A<int>::get`),
#1470 (two class-template instances' nested classes share one CRTP base
instance; the checks of the two skipped tests that do not need two
instances run on in `crtp_base_nested_class_single_instance` and
`crtp_base_in_template_primary_single_instance`); and #2386 (`alignas` on
a variable is not honoured by the frame / static-block layout — T7b's,
found when a placement buffer moved).

**Review round 1 (2026-11-06).** Bit-field places for every consumer
(compound assignment, structured bindings) and init per bit; a default
member initializer runs once under value-initialisation (`ZeroFill`); the
base-adjust funnel's missing edges and the run-time handler conversion
(§1.7); a pointer at a class parameter goes through its converting
constructor — `coroutine_handle(void*)` for the coroutine lowering's frame
pointer — and the executor's "class with one pointer member" guess is
gone; aggregate padding stays indeterminate and zero-initialisation zeroes
it; `D d;` with `D() = default` is default-initialisation again (it was
zeroed); a pointer cast keeps its operand's type (`reinterpret_cast<char*>
(static_cast<B*>(&c))` lost the adjustment, `reinterpret_cast<B*>(&c)`
gained one; both pre-existing). Filed: #2388 (multi-declarator bit-fields),
#2389 (block-scope lifetime end), #2390 (intra-frame bounds), #2391 (a
conditional of bit-field lvalues), #2392 (`K k = &c;` through `K(B*)`),
#2393 (`DA d{{}, 4}` runs B's initializers twice), #2394 (std/map has no
range `erase`), #2395 (raw pointers reach class parameters in cpplet's own
src/ — what blocks refusing a raw pointer at lowering; the executor traps
it); #2329 gained the multiple-inheritance shape of `int C::* mp =
&B::b`.

**T7c-2 plan (2026-11-07): four sub-landings.** T7c-2 as listed above is
four independent pieces of work with four different blast radii, and only
one of them widens the byte predicate:

| sub-step | content | widens `class_repr`? | depends on |
|---|---|---|---|
| **T7c-2a** (this landing) | member pointers through `CXXABI` | only to trivially copyable classes holding a member pointer | — |
| T7c-2b | [basic.indet]/2: the indeterminate register value | no | — |
| T7c-2c | every non-polymorphic class without a virtual base: storage, `passed_by_address`'s `&temp` a frame address, adoption / lends as byte copies, the field-name intrinsics read bytes | yes (the step itself) | 2a (a member pointer member must be bytes first) |
| T7c-2d | `CXXABI::array_cookie`, `delete[]` reading it | no | 2c (a cookie exists only for a class with a non-trivial destructor, i.e. only for classes 2c moves) |

The split is by the predicate, as T7c-1's was: 2a and 2b change how a value
is represented whatever its storage, so they are reviewable on today's
corpus; 2c is the one landing whose fallout (std containers, the #1050
ownership funnel, w61 / #1941 adoption, the self-interp rungs) is the
whole program, and it must not be mixed with an encoding change. 2d is
small but has nothing to read before 2c.

*Coordinator decision needed (raised with 2a):* "delete the overlay bridge
and the class-pointer proxies" cannot be done inside T7c-2 while
polymorphic classes are cells (§3 T7c's last paragraph: a polymorphic
class placed into byte storage IS an overlay, and a pointer to a
polymorphic cell stored into bytes needs its proxy). 2c narrows both to
the polymorphic classes (and the classes containing one); they are
deleted with the cells in T7d / T7e.

**Decisions (the user's, 2026-11-08, after T7c-2a was approved).**
1. **T7c-2b, 2c and 2d land as ONE step**, not three: the indeterminate
   register value, the predicate widening to every non-polymorphic class
   without a virtual base (with `&temp` as a frame address, adoption and
   lends as byte copies, the field-name intrinsics reading bytes) and the
   array cookie. The step is still planned, implemented and reviewed
   internally in the stages of the table above, in that order, but it
   lands once, with one full gate.
2. **In that step the overlay bridge and the class-pointer proxies are
   NARROWED to the polymorphic classes** (and the classes containing one),
   not deleted; they are deleted with the cells in T7d / T7e. This settles
   the question raised above.

**T7c-2a — member pointers through the ABI.** The executor's carriers
(#611: a data member pointer is a +1-biased index into the class's field
vector, a member function pointer the plain function pointer) are
replaced by the ABI's representation, end to end:

- *ABI* (src/target/cxx_abi.h): the decoded, ABI-neutral value
  `target::MemberPointer` — `{Null | Data offset | Function code address
  + this adjustment | Virtual vtable offset + this adjustment}` — and
  `encode_member_pointer(kind, value, out)` /
  `decode_member_pointer(kind, in)` writing / reading
  `member_pointer_rep(kind).size` bytes in the target's byte order.
  Itanium: a data member pointer is the offset, −1 for null; a member
  function pointer `{ptr, adj}` with ptr = the code address (0: null),
  adj = the `this` adjustment in bytes. The Virtual form (Itanium x86:
  ptr = 1 + the slot's vtable offset; 32-bit ARM puts the flag in
  `adj`'s low bit and doubles adj — the variant is a parameter of
  `ItaniumCXXABI`, never a subclass) is DESIGNED here and refused loudly
  by encode until T7d emits vtables; decoding an odd ptr answers Virtual,
  so a forged member function pointer is never read as a code address.
  `member_pointer_null_is_zero(kind)` says whether zero-initialisation
  can write zero bytes (Itanium: no for data, yes for functions).
- *Register value*: `ValuePayload` gains `MemberPtr` (16 bytes:
  the offset / adjustment and the member function, a tag for the data
  form and null), the decoded value; memory holds the ABI's bytes. A
  member pointer value is a `MemberPtr` wherever its static type is a
  pointer to member: `&C::m` (an `IntConst` typed `T C::*` whose
  `int_value` is the byte offset), `&C::f` (a `FuncAddr` typed as the
  member function pointer), `nullptr` converted to one, a load, a
  conversion. `scalar_repr` accepts member pointers, so a member pointer
  object (local, global, heap, member) is bytes, and `class_repr` stops
  refusing a class with a member pointer member.
- *Lowering*: `&C::m` names the member's DECLARING class
  ([expr.unary.op]/3: `&D::x` for an inherited `x` is an `int B::*`; it
  lowered to a Placeholder) and its value is the member's byte offset in
  that class (the engine's, `field_byte_offset`). The conversions
  [conv.mem]/2 (`T B::*` → `T D::*`) and its `static_cast` inverse
  ([expr.static.cast]/12) are explicit `Convert`s stamped by
  `make_base_adjustments_explicit` on the same edges as the class pointer
  conversions (2 adds `field_index` bytes, 3 subtracts; the member
  pointer's direction is the class pointer's reversed: B::* → D::* ADDS
  B's offset in D), to the offset of a data member pointer or the
  adjustment of a member function pointer; null stays null. A comparison
  of `T B::*` with `T D::*` converts to the derived one's type (the
  composite type, [expr.eq]/3). `null_to_zero_index` (the IntConst 0 a
  null compared as) goes.
- *Executor*: `MemberPtrAccess` adds the offset to the object's byte
  address (a cell object: the offset is mapped back to the member it
  names by the layout — the base subobject containing it, the field at
  that offset whose type is the member type, never a different member at
  the same offset; no member there traps); `(o.*pf)(…)` adds `adj` to
  the object address (a cell object: `adj` must name a base subobject
  path, the same mapping); a virtual member function still dispatches on
  the dynamic type (the T7c-1 rule: the callee's `is_virtual`, until T7d
  encodes the Virtual form); `==` / `!=` / `!` / the conversion to `bool`
  read the decoded value; zero-initialisation (the static block, a
  `ZeroFill`, an aggregate's members) writes the ABI's null where it is
  not zero bytes.
- *Red → green* (probes run/local/2300-t7c2/probes, g++ / clang
  -m64 / -m32 = 42): p01 #2329 (`int D::* pdd = pd` from `&B::x`: 51), p02
  #2329's MI shape (`int C::* mp = &B::b`: 50), p03 a member pointer's
  bytes (offset, −1 null: memcpy of a local traps), p05 `int (C::*)() =
  &B::fb` at a non-zero base and back by `static_cast` (internal error
  #2065), p06 `&D::x` of an inherited member (a Placeholder).
- *Tests*: `target_t7c2_member_pointer_bytes` (the bytes of data and
  function member pointers, null, zero-initialisation of a static, a
  member, an array, `T{}` / `new T()` — the offsets per target),
  `target_t7c2_member_pointer_conversions` (#2329 both shapes, every
  edge base_adjust covers, `static_cast` back, composite comparison, the
  member function adjustment, a virtual member function through a
  converted pointer), `t7c2_member_pointer_class_members` (a class
  holding member pointers is bytes: copy, memcpy, a union of them), and
  `_diagnosed` traps: a forged data member pointer (an offset the object
  does not contain), a forged member function pointer (bytes that are no
  function's address), a member function pointer whose bytes carry the
  Virtual form.
- *Risks*: the std invokers (`__fn_invoker<R, M C::*>`, std::function's
  holder) carry member pointers through templates — every edge now goes
  through the codec; NTTP member pointers (`template<int M::* P>`) fold
  through the same `IntConst`; constant evaluation (`constexpr` member
  pointers) runs the same executor. Ladder-judge: the lowering change
  (`&C::m` of an inherited member) turns Placeholders into values, never
  the reverse.

**T7c-2a as landed (2026-11-07).** As planned (§1.7's T7c-2a paragraph,
§1.9's two T7c-2a rows), with these additions found on the way:

- `is_arith_type` (arith_conv.h) answered "arithmetic" for a pointer to
  data member (its carrier kind is `Int`), so a conditional of two of them
  took the usual arithmetic conversions' `long`; and a conditional of a
  member pointer and `nullptr` took the `nullptr` arm's `void*`. Both take
  the composite type now ([expr.cond]/7.3).
- `f(args...)` with `f` a pointer to member (std::invoke's body for one,
  #780) now traps naming it ("a pointer to member called as a function")
  instead of "an indirect call through a null function pointer".
- a null pointer constant that is the integer literal `0` (or `NULL`)
  reaches a member pointer as the integer constant it spells; the #611
  carrier read it as null by accident. base_adjust turns it into the null
  member pointer at every edge (`null_member_pointer_constant`), a
  comparison's included.
- a cast TO a pointer to member is a `Convert` of its operand (a
  `static_cast` stamped by base_adjust, `reinterpret_cast` / `const_cast`
  a relabel), never a restamp of it, except `&C::f` for a member function
  pointer, whose overload set the cast's type resolves ([over.over]):
  base_adjust converts that `FuncAddr` from the class whose `this` the
  function takes. `static_cast<int C::*>(0)` is null (a restamped literal
  read as the member at offset 0).
- a reference to a member pointer of one class bound to an lvalue of
  another's (`int C::* const& r = pb;`) binds a converted temporary
  ([dcl.init.ref]/5.4.2), as a reference to a class pointer does.
- `U{}` of a union whose first member is a pointer to data member is null
  by [dcl.init.aggr]/5.5 (clang: −1); g++ 13 zeroes the bytes, so the
  target corpus checks `U()` only.

Gates at fbc52b39 (base b522a462): unit 3951 passed / 0 failed / 11
skipped through `cpplet-test`, plain and STRICT, and through `run-unit.sh`
STRICT; std STRICT 1031 / 0 / 6; `target-oracle.sh` ok (79 corpus files:
380 oracle compilations, 803 cpplet runs); the self-interp sweep 211 / 211
clean, no timeout; the untyped ratchet 0 non-exempt; the ladder rc 0,
`placeholders=6 concrete=1` on both, ladder-judge rc 0 with no gain and no
new site; the ownership census unchanged in every `bad` count (parameter
kinds 0, MaterializeInit 7 on both; `checked` grows with the landing's
own code); `[key-stat]` instances = keys on every T7c-2a test and every std
test using member pointers; every rung p1–p7, parser, tparser, scopes,
resolve, instantiate, lower, execute, driver at 42 (execute 936 s / 3.69 GB
vs base 922 s / 3.68 GB; driver 1237 s / 4.09 GB vs 1247 s / 4.08 GB, each
pair run side by side). Callgrind (`--execute`, compile included): a
member-pointer loop 1.85 G Ir vs 2.09 G, a general workload (vector of
structs, sort, recursion) 152.0 G vs 173.3 G — the variant's destructor
and `Ctrl`'s move became cheaper in the head's code generation (the
`MemberPtr` alternative is trivial), not anything this landing does on
purpose. Mutants: 24 of 24 killed (run/local/2300-t7c2/muts.py; M21 — the
conditional's composite type — is equivalent, observable only through
`typeid`, #2406). Filed: #2405 (a pointer-to-member NTTP defaulted to
`nullptr`), #2406 (`typeid` of a member-pointer expression).

**T7c-2a review round 1 (2026-11-07).** F1 (blocking): four zero
emitters (`zero_init_const`, the functional `T()` of an alias and of a
written type, the assignment zero) typed an `IntConst 0` as the member
pointer type, and the executor read every member-typed constant as a data
member's offset — `PM()` was `&C::first` (silent), a member function
pointer's zero the Virtual form (a false trap). `&C::m` is
`MemberOffsetConst` now, the emitters give `NullPtrConst`, and a
member-typed `IntConst` is a loud internal error; `ir_constant_truth`
read `&C::first` as false. F2: `c ? 0 : pm` takes the member pointer's
type. F3: a member pointer cast down to a base's type, applied to the
base subobject of a CELL object, is resolved in the complete object
([expr.mptr.oper]/4). F4: a conversion to a member pointer reads a
glvalue operand first (`std::exchange(pm, nullptr)`). O1: `&C::bitfield`
is a diagnostic. O2: the Itanium codec refuses a value its word cannot
hold instead of truncating it (a data offset of exactly −1 still encodes
as null: the ABI's own collision). Filed: #2408 (static zero-init lost for
a byte class with a user constructor), #2409 (`new T(forward<U>(u))` with
a pointer glvalue), #2410 (`int B::** h` declares nothing), #2411
(`__builtin_bit_cast` to a member pointer type); #780 gained the STRICT
form. Rebased onto a5682aa3, whose array-initialisation validator
rejects an element converted from a base's member pointer (#2412): the
two array checks of `target_t7c2_member_pointer_conversions` (62, 80) are
`t7c2_member_pointer_array_init`, skipped on #2412.

Gates after review round 1, rebased (code at ec3bb479, base a5682aa3):
unit 4031 / 0 / 9 through `cpplet-test` plain and STRICT and through
`run-unit.sh` STRICT; std STRICT 1035 / 0 / 5; `target-oracle.sh` ok (380
oracle compilations, 803 cpplet runs of 79 corpus files); the sweep 211 /
211 clean (`named_character_table_data.cpp` takes 70 s alone on head and
base alike, over the sweep's 45 s, clean by `self-interp-tu.sh`); the
ratchet 0; the ladder rc 0 `placeholders=6 concrete=1` on both, judge rc
0, no gain, no new site; the census `bad` counts identical (parameter
kinds 0, MaterializeInit 7); every rung at 42 (execute 928 s / 3.73 GB vs
923 s / 3.72 GB, driver 1296 s / 4.14 GB vs 1285 s / 4.13 GB, side by
side); callgrind 1.76 G vs 1.98 G Ir (member pointers; the bench avoids
arrays, #2412) and 152.3 G vs 173.6 G (general); mutants 32 of 32.

**T7c-2a review round 2 (2026-11-08).** R2-1 (blocking): the static_assert
evaluator kept its own copy of the [conv.bool] rule with only arithmetic
payloads, so `static_assert(&C::a)` failed once a member pointer was a
`MemberPtr` (and `static_assert(&g)` / `(&C::f)` had always failed): one
rule now, `ir::value_truth`, which the executor's `to_bool` calls too.
#2414 (pre-existing, host crash): `r = {}` through a reference left the
Assign's right child null; the empty-brace arm peels the reference and
is loud otherwise. #2408 (pre-existing since T7c-1, widened by this
landing to classes holding a member pointer): a namespace-scope object of
static or thread storage keeps its zero-initialisation under a
default-initialising constructor: it is built in a temporary and stored,
and the bytes the constructor left unwritten become its zero again
(`keep_static_zero`; a function-local static's declaration never lost
them). Not fixed, a known limit:
#2415, a member pointer cast down to a REPEATED base applied to that base
subobject of a CELL object (a loud trap: the cell pointer does not
record which subobject it is; T7d makes it address arithmetic),
`t7c2_member_pointer_diamond_cell` skipped on it. Tests:
`t7c2_static_assert_truth`, `t7c2_empty_brace_assign_through_reference`,
`t7c2_static_zero_before_constructor` (each red on a5682aa3). Comments:
#2412 (a literal `0` element), #1357 (`id<nullptr>()`, `idv<PM{}>()`),
#2405 (`isnull<>()`).

**T7c-2b + 2c + 2d — the plan (2026-11-08): one landing, three internal
stages.** Per the user's decisions above, the indeterminate register
value, the widening of the predicate and the array cookie land together,
with one full gate at the end; internally they are built and checked in
the order of the table, each stage a commit of its own on the branch.

*The measured starting point.* Widening `class_repr` alone (dropping its
trivially-copyable clause, nothing else) fails 202 of 4037 unit tests at
3388898c. They fall into seven families, and every family is a mechanism
of the cell model that answered for something the byte model must do
explicitly:

1. cleanup liveness: a scope-exit destructor runs only if its variable is
   bound in `Env::vars` (`cleanup_live`), and a byte local never is
   (`raii_*`, `temp_*`, `goto_cross_scope_cleanup`, …: no destructor ran);
2. `passed_by_address` parameters: the parameter variable becomes a frame
   object, but its slot must hold the caller's `&temp` (`byval_param_*`,
   `by_value_*`, `assign_byvalue_operator_*`: traps);
3. relocation: the w61 relocating read, the #1941 return relocation and
   the #2097 / #2264 placement lends keep the CELLS of a prvalue's object
   when it becomes the consumer's object; an image copy instead moves it
   to a new address (`aggregate_element_keeps_self_pointer`,
   `return_aggregate_slot_is_return_object`, `placement_new_*_in_place`,
   the `*_ownership` live counts);
4. `delete` / `delete[]` of a byte class runs no destructor (the byte arm
   of `KDelete` was written for trivially destructible classes:
   `heap_dtor`, `delete_array_destruction_order`);
5. the tests that pin the bridges on a non-trivially-copyable class
   (`t7a_ub_overlay_nontrivial_*`, `t7b_cell_proxy_release`,
   `t7c_ub_char_view_cell_class_diagnosed`, `heap_*_reuse`): they must
   move to a polymorphic class, the only kind the bridges still serve;
6. the executor's readers of std/ classes by field (`std::thread` /
   `jthread` / `mutex` / `exception_ptr` / the host handles, the
   `_data` / `_size` reader of `evaluate_to_string`) expect cells;
7. the rest, one by one (conditionals of class prvalues, `il_*`, the
   std containers through `program/`).

A probe red on the base under the CELL model too: `S a = make(1);` with
`S(int) : self(this)` gives `a.self != &a` (q01: the relocation keeps the
members' cells, not the object's own; g++ / clang -m64 / -m32: 42).

*Stage 2b — [basic.indet]/2, the indeterminate register value.*
- Produced ONLY by an lvalue-to-rvalue conversion whose glvalue has an
  unsigned ordinary character type or `std::byte` ([basic.indet]/2: the
  narrow exceptions) and whose bytes are not all initialised. Which types
  qualify is a SOURCE fact (`std::byte` is an enumeration whose IR type
  is its underlying `unsigned char`, and another enumeration with that
  underlying type is NOT an exception): lowering stamps the
  `LValueToRValue` node, the executor reads the stamp; plain `char`
  qualifies when the TARGET's `char` is unsigned
  (`TargetInfo::int_rep(Char)`), never by a host assumption. Every other
  load of uninitialised bytes keeps trapping as today.
- The register carries `Value::is_indeterminate()` (the bit the
  `[[indeterminate]]` cell slots already use) with a zero payload that
  nothing may read. It may flow where /2.1–/2.4 allow: stored into an
  object of such a type (a local, an array element, a member, a
  parameter, a return value — the bytes become UNinitialised again:
  that is the propagation), an arm of `?:`, the right operand of `,`,
  the operand of a conversion to such a type (the result is
  indeterminate), a discarded value. Every other use traps, centrally:
  the executor's conversion to any other type (the integral promotion
  every arithmetic or comparison starts with), the binary / unary /
  increment operators, the truth value ([conv.bool]), a subscript or
  pointer offset, a `switch`, an intrinsic's argument, and the codec's
  encode into an object of any other type — "use of an indeterminate
  value ([basic.indet]/2)", naming the operation.
- The T7a known limitation (§1.9: a `char` loop copying a struct traps)
  goes; memcpy stays exact (bytes and init bits, never registers).

*Stage 2c — every non-polymorphic class without a virtual base in bytes.*
- **Predicate.** `class_repr`: complete, valid layout, no vptr, no
  virtual base, every base and member byte-representable, not the
  coroutine frame — trivially copyable or not. A REFERENCE member is
  bytes too: a data pointer of `pointer_rep(Data)` (the layout engine
  already gives it that shape), holding its referent's address and
  provenance; binding it (a mem-initializer, an aggregate element)
  stores the address, naming it designates the referent. A class
  holding a polymorphic member or base stays a cell (closure under
  subobjects, as before).
- **Liveness of byte objects.** A per-activation set of the byte
  variables whose declaration was reached (temps unbound by
  `KUnbindTemps` as today) answers `cleanup_live` for a byte variable;
  the presence test serves the cell variables that remain.
- **By-address parameters.** A parameter of a `passed_by_address` class
  is not a frame object: its register holds the caller's `&temp`, which
  is now a FRAME address of the caller (D2'); `VarRef` designates the
  object through it, as for a reference. The ownership funnel and the
  lowering are unchanged, so the census must not move.
- **Destruction.** `delete p` of a byte class runs the destructor at the
  byte address (the dynamic class is the static one: no vptr), then the
  class's `operator delete` or the release; `delete[] p` destroys the
  elements in reverse order (stage 2d supplies the count).
- **Result objects ([class.copy.elision]/1, [dcl.init.general]/16.6.1:
  a prvalue initialises its result object directly).** The cell model's
  relocation answered this by moving cells; the byte model answers it
  by ADDRESS: the #2097 placement lend is generalised to every
  constructing store into byte storage — a `VarDecl`'s initializer, a
  constructing `Assign` (aggregate element, mem-initializer, array
  element, placement), `new T(init)`, and the callee's return object
  (the caller lends its result address to the slot every `return` of
  the callee builds in: `elided_return`, Itanium's `sret`). The
  `Construct` that builds the lent slot builds it AT the destination,
  and the relocating read of that slot then reads the object where it
  already is: the store becomes the identity. Where no lend reaches (an
  initializer shape the analysis does not recognise — two different
  return slots, an aggregate prvalue assembled from values), the
  relocation of a byte object is a byte copy that rebases the pointers
  the object holds into its OWN storage (provenance of the source's
  block and an address inside the source object — the rule
  `relocate_into_place` applies to cells) and ends the source object
  (its bytes become uninitialised, so a stale pointer reading it
  traps). For a class with trivial copy / move constructors and
  destructor that copy is exactly the temporary [class.temporary]/3
  permits; for any other class it is the cell model's adoption made
  byte-exact.
- **The field readers** (family 6) read bytes through the class layout
  (`field_byte_offset`) instead of a `ValueList`: `evaluate_to_string`,
  the thread / mutex / exception-pointer / host-handle members. The
  coroutine frame and `std::type_info` (polymorphic) stay cells until
  T7d.
- **The bridges, narrowed.** Overlays and cell proxies stay exactly as
  they are for the classes still held as cells — the polymorphic ones,
  the classes containing one, the coroutine frame — and nothing else:
  `overlay_install` and `cell_proxy` refuse a byte class with an
  internal error, so a byte class can never silently come back through
  them. The tests of family 5 move to a polymorphic class (what they pin
  is the bridge, not the class).
- **The loud boundary.** Unchanged in kind, narrowed in scope: a cell
  class placed into byte storage is an overlay (never reinterpreted
  bytes); a byte address reaching a cell-only consumer traps
  (`cell_target`'s "host-cell view of a … object in byte storage"); a
  byte class that is a subobject of a cell object is a cell (§1.11
  T7c-1's mixed rule) and crosses at the store through
  `encode_cells` / `decode_cells`; a character view of a cell traps
  (`refuse_char_view_of_cell`). A cell class can never contain a byte
  class by address, so no pointer arithmetic crosses the two forms.

*Stage 2d — the array cookie.* `CXXABI::array_cookie(elem)` — declared
now, with its first consumer — answers `{size, count_offset}` for an
element type the CALLER describes by the facts the ABI reads (its size,
its alignment, whether it needs a destructor call, whether the usual
deallocation function is the sized-array form): Itanium gives no cookie
unless a destructor or a sized `operator delete[]` needs the count, and
otherwise `max(sizeof(size_t), alignof(T))` bytes with the count in the
LAST `sizeof(size_t)` of them (the ARM variant's two words are a
parameter, designed, not declared). Every number is the target's
(`int_rep(size_t's kind)`, the element's `type_byte_align`), so i386
gets 4-byte cookies (16 for an over-aligned element). `new T[n]`
allocates `cookie + n * sizeof(T)` in one `HeapArray` block, writes the
count in the target's `size_t` encoding (initialised bytes) and yields
the address after the cookie; `delete[] p` requires `p - cookie` to be
the block's base, reads the count from the bytes and checks it against
the block's size (an overwritten cookie traps "corrupted array cookie"
instead of destroying a wrong number of elements), destroys the elements
in reverse order and releases the block. `heap_array_count` keeps
serving the cell arrays until T7d.

*Red → green probes* (run/local/2300-t7c2bd/probes; g++ / clang -m64 /
-m32): q01 / p01 (a self-pointer through a prvalue return, an NRVO
local, an aggregate element, `new T(make())`, a copy), p02 (the cookie's
count before a `new D[3]`, `delete[]` destroying three), p03 (copies of
indeterminate `unsigned char` / `std::byte` values), p04 (a comparison of
one traps; g++ / clang read garbage).

*Tests.* `target_t7c2b_indeterminate_char_copies` (every /2 flow, per
target `char` signedness), `t7c2b_ub_indeterminate_{arith,compare,
promote,bool,subscript,store_int}_diagnosed`;
`target_t7c2c_nontrivial_class_bytes` (a `char*` view, `offsetof`, a
reference member's bytes, a class with a destructor in a frame / heap /
global / array), `t7c2c_result_object_in_place` (self-pointers through
every lend shape, and the relocation fallback's rebase),
`t7c2c_reference_members`, `t7c2c_delete_runs_destructor`,
`t7c2c_ub_dangling_relocated_source_diagnosed`,
`t7c2c_ub_reference_member_dangling_diagnosed`;
`target_t7c2d_array_cookie` (the count before the elements, its size per
target, none for a trivially destructible element, over-alignment),
`t7c2d_ub_array_cookie_corrupted_diagnosed`,
`t7c2d_ub_delete_array_interior_diagnosed`. Every family-5 test
re-pinned on a polymorphic class.

*Risks.* (i) The whole program: std containers, `std::variant` /
`optional` (self-pointers), `std::function`, and the self-interp rungs
run cpplet's own AST and IR classes in bytes — the rungs, not the unit
suite, are where a missed lend shows; their wall time and memory change
for the first time since T7a (the outer compile's class objects move
from 40-byte cells per scalar to bytes). (ii) The relocation fallback is
a known, documented approximation for a pointer from OUTSIDE the object
into a relocated non-trivially-copyable object (a registry that holds
`this`): its reads trap, a write through it lands in the ended source.
Its frequency is counted (`CPPLET_HEAP_STATS`) on the corpora and the
rungs. (iii) Constant evaluation runs the same executor: a `constexpr`
class object built by a sub-Machine is now bytes too. (iv) The census
and the ladder must not move: no lowering change but the 2b stamp.

*Gates* (head vs a base built at 3388898c): the full list of the
landing brief — unit plain and STRICT through both runners, std STRICT,
the target oracle, the sweep, the ratchet, the ownership census, the
ladder with `ladder-judge.py`, every rung, callgrind and the execute /
driver rungs' wall time and RSS side by side.

**T7c-2b + 2c + 2d as landed (2026-11-08).** As planned, with these
refinements found on the way:

- *2b.* No lowering stamp: the IR erases enumeration identity (an
  enumeration IS its underlying kind), so the exception is decided on the
  IR type — `unsigned char`, and `char` where the target's is unsigned
  (`indeterminate_copyable`). `std::byte` is covered; so, permissively, is
  any other enumeration whose underlying type is `unsigned char` (a COPY of
  its indeterminate value is accepted; every use still traps). The
  register is produced by `load_from` (the one lvalue-to-rvalue read of a
  byte place, so a glvalue initializer and a reference read share it),
  never under constant evaluation and never through a block holding a
  placed cell object (its overlay's rules apply). The traps: interp_ops'
  `to_bool` / `to_int` / `to_wide`, `convert_scalar`, `apply_bin_op`,
  `apply_unary_op`; the executor's binding point `narrow_arith`, the
  return (`KRet`, so the diagnostic names the `return`), an intrinsic's
  argument; the codec's `encode` into any other type. A constant now
  replaces the whole register (`BoolConst` and four other constants kept
  the previous value's metadata — the indeterminate bit, a provenance).
- *2c, result objects.* The lend is decided per store (`collect_lends`):
  producers are a by-value `Call` / `VirtualCall` of exactly the
  destination's type, a relocating read of a funnel slot, a `Construct`
  into the Return's own stamped slot, through `LValueToRValue`,
  `ExprBlock` tails and both arms of a conditional; a `Construct` into a
  registered temp is NOT a producer (the full-expression destroys that
  temp after copying it — lending it destroyed the array element `new
  W[2]{W(1), W(2)}` built there). A constructing `Assign` whose
  initializer has a producer evaluates its (side-effect-free,
  `pure_place`) destination first (`KAssignLend`); an assignment keeps
  C++17's right-to-left order. A callee lent a destination places its
  `return_slot` (every `return` naming the same slot, of exactly the return
  type) there at entry and forwards the lend through `return f(...)`.
  The return object is re-read after the unwind's cleanups
  (`reread_return_object`, the byte form of #1941). Unconsumed lends are
  dropped at their store (`Ctrl::lend_mark`).
- *2c, relocations* (DELETED by review round 1, below). Where no lend reaches — the measured shapes: a
  function returning one of two locals, an aggregate prvalue assembled
  from values, a destination still held as cells — a relocation of an
  object of a `passed_by_address` class rebases its self-pointers and ends
  the source (`store_class`, `relocate_members`, and into a cell
  `cells_of` → `rebase_cells`, which aims them at the new cells: the
  coroutine frame's `S s = mk(5)`). `CPPLET_HEAP_STATS` prints the count
  (`relocations=`). A pointer from OUTSIDE into a relocated object is the
  approximation the plan names: it now points at an ended object (a read
  traps; a write is not caught). The one measured shape is a function
  returning one of two locals, where C++ runs the copy / move constructor
  and cpplet's lowering elides: #2420.
- *2c, the cell model's zeros made explicit.* Three places where a zero
  cell had answered for a step nothing performed, each loud in bytes:
  (1) a class-typed member whose class has no materialised default
  constructor never got its default member initialisers under a
  constructor (`member_nsdmi_mode`: such a member is built eagerly — red
  on the base: `target_t7c2c_member_default_init_runs` 50, the std::variant
  slot q06); (2) #1144, std/memory's over-constructing `allocate`: `new
  T[n]` of a class with no default constructor gets zero-initialised
  storage, the empty object the cell model handed out, cited at the site
  until T7e makes `allocate` raw storage; (3) two tests destroyed a local
  twice ([class.dtor]/19: undefined), which the byte model traps on — the
  tests rebuild the object first, and std/inplace_vector's `swap` read
  slots past the shorter size; (4) #2421, found by the driver rung: a
  constructor argument reaching a by-value class parameter only through
  its own class's conversion function (`make_unique<StringLiteral
  Concatenator>(…, path, …)` with a `string_view` parameter) matched no
  constructor, and the new-expression allocated an object it never
  constructed — cpplet's own concatenator, whose never-constructed
  `std::deque` member traps when destroyed in bytes. The scorer's
  user-defined tier takes the conversion function now
  (`callable_select::class_converts_to_class`), and once that constructor
  is picked the existing argument funnel's user-conversion route runs the
  function — a second arm in the funnel was written, survived its mutant
  and was deleted (`ctor_arg_class_conversion_function`, 50 on the base); a
  `const P&` / `P&&` parameter reached that way is still open (#2421).
- *2c, the mixed period.* A by-value parameter of a `passed_by_address`
  class is a register holding `&temp` (a frame address of the caller);
  the std::mutex intrinsics take the word in bytes through the codec
  (`&__state_` is an explicit operand already: the T7b refusal goes);
  `evaluate_to_string` reads `_data` / `_size` through the layout
  (`object_field`). The coroutine frame, the exception object and
  `std::type_info` are still cells (T7d) — the first two are bytes since
  review round 1 when their class is.
- *2d.* `CXXABI::array_cookie(ArrayCookieFacts)` as designed;
  `GuestMemory::class_trivially_destructible` states the
  "needs a destructor call" fact ([class.dtor]/8). No sized `operator
  delete[]` is ever the usual deallocation function here (an array
  new-expression never calls a class's `operator new[]` in cpplet, and a
  replaced global `operator new[]` is not called either — #2419, so the
  cookie is observable only through its bytes).

Gates at 1b50dfd7 (base 3388898c, built side by side): unit 4058 passed /
0 failed / 10 skipped through `cpplet-test` plain and STRICT and through
`run-unit.sh` plain and STRICT (base `cpplet-test` plain 4037 / 0 / 10);
std STRICT 1049 / 0 / 5 on both; `run-harness-selftest.sh` ok;
`target-oracle.sh` ok (416 oracle compilations of 84 corpus files, 858
cpplet runs); the sweep 211 / 211 clean (`named_character_table_data.cpp`
over the 45 s wall, 58 s and clean alone by `self-interp-tu.sh`); the
untyped ratchet 0 non-exempt; the ownership census's `bad` counts
identical (parameter kinds 0, MaterializeInit 7 on both; `checked` grows
with the landing's own code); the ladder rc 0, `placeholders=6
concrete=1` on both, `ladder-judge.py` rc 0 with no gain and no new site;
every rung at 42 — p1–p7, parser 347 s, tparser 353 s, scopes 710 s,
resolve 709 s, instantiate 688 s, lower 1003 s / 3.31 GB, execute 1196 s /
3.78 GB, driver 1645 s / 4.19 GB. Side by side with the base (the code
before the #2421 fix, which touches only constructor picks): execute 1154 s
/ 3782 MB vs 1155 s / 3761 MB; driver 1645 s / 4191 MB (final head) vs
1631 s / 4170 MB. The rungs' memory is the outer compile's host objects;
the guest objects this landing moves are a small share of it. Callgrind
(`--execute`, compile included, run/local/2300-t7c2bd/bench): a member-
heavy loop over a class with a user copy constructor and destructor
(passed by address, returned through the result-object lend, 40 000
iterations) 10.83 G Ir vs 10.20 G (+6.2 %: the image a load makes of a
class object and the lend bookkeeping); a container-heavy guest (a vector
and a map of a class holding a string and a vector) 21.47 G vs 21.43 G
(+0.2 %). Mutation testing (`run/local/2300-t7c2bd/muts.py`, every mutant
built in a separate worktree, each against the tests named for it): 29
non-equivalent mutants over the indeterminate rule, `class_repr`'s
widening, the lends, the relocation rebase, reference members, the cookie
(Itanium size, alignment, count offset, `delete[]`'s count and validation)
and #2421's scorer arm — all KILLED. M26 (`delete[]` ignores the cookie's
count) survived a first run only because its test list lacked
`target_t7c2d_array_cookie`; with it, killed. A mutant of a second #2421
arm in the argument funnel survived, so that arm was deleted as redundant.
Two documented equivalents: E1, `overlay_install`'s byte-class refusal (no
caller reaches it with a byte class: it is an internal-invariant guard),
and E2, `convert_scalar`'s copyable branch (an indeterminate register is
only an `unsigned char`, or a `char` on a target whose char is unsigned —
neither x86 description — and a same-type cast lowers to no Convert, as
`t7c2b_ub_indeterminate_cast_copy_diagnosed` shows; reachable once such a
target exists). Filed: #2418 (a reference to const class bound
to a scalar through a converting constructor template), #2419 (a replaced
global `operator new` / `new[]` is never called), #2420 (a return of one
of two locals elides where C++ copy-constructs), #2421 (fixed here for a
by-value parameter, open for a `const P&` / `P&&` one); #1144 commented
(the zero-initialised over-construction).

**T7c-2b + 2c + 2d review round 1 (2026-11-09).** Three blocking findings
and two should-fix ones, all fixed; the relocation fallback is DELETED.

- *F1 — a conversion of an indeterminate value read 0.* The executor's
  `convert` handled the integer hot path, integer → pointer and the bit
  cast arms before `convert_scalar` (where 2b's rule lived), so `(int)a`,
  `(signed char)a`, `(char*)a`, `static_cast<int>(e)` of an enumeration
  and `std::to_integer` of an indeterminate value were zero. The rule is
  now at `convert`'s entry: a copyable destination keeps the register
  indeterminate, `void` discards it, any other conversion traps. E2 (the
  round-0 equivalent mutant of `convert_scalar`'s branch) was wrong for
  exactly this reason: it was reasoned from same-type casts only. And
  [bit.cast]/2 now holds for a class result too
  (`bit_cast_intolerant_leaf`: every non-character leaf with an
  uninitialised value byte traps; a union is tolerant when one member is;
  a scalar `unsigned char` result is the indeterminate register).
- *F2 — relocation broke std::map / std::set / std::list.* A relocation
  rebased the pointers INSIDE the object, but a node on the heap that
  points back at the in-object header kept naming the ended source. Every
  measured trigger is now an in-place build or the copy / move C++ runs:
  (1) an aggregate's element producer is lent its element's address
  (`collect_aggregate_lends`, through nested aggregates and arrays,
  `has_producer` too), a member left to its default member initializer
  included (`aggregate_lend_of` → `eval_standalone`'s `result_at`; the
  surviving mutant N8 showed `has_producer` must count that initializer, or
  `new W{2}` allocated after it — and that a byte aggregate's assembled
  member must not go through `cells_of`);
  (2) `new T(init)` / `new T{…}` allocates first ([expr.new]/19 sequences
  the allocation before the initializer) and lends the object
  (`prealloc_new_result`); (3) a namespace-scope, `thread_local` or
  block-scope static's initializer and a member's default initializer are
  lent the object (`eval_standalone(…, result_at)`; the initializer's own
  constructor call too — #2416: `this` in a global's constructor was a
  temporary's); (4) #2420: the lowering elides a returned local (NRVO)
  only when EVERY return of the body names the same declaration
  (`Lowerer::nrvo_scan`), otherwise each return move/copy-constructs into
  a fresh slot that the Return lends its caller's destination (the
  `owned` arm of `collect_lends`, also for the converting-constructor
  route's `ExprBlock{ VarDecl slot; …; slot }`); (5) the exception object
  of a byte class is an `Exception` block allocated at the throw and lent
  to the operand's producer, an `ExcObject::at`; a handler binds it by
  address (a base handler at the base's offset), a by-value handler's
  object is copy-constructed from it in place and destroyed when the
  handler exits ([except.handle]/15 — the lowering registered no cleanup
  for it), the last holder destroys and releases it; (6) the coroutine
  frame is no longer excluded from bytes: the intrinsics read either form
  (`Machine::CoroFrame`: a cell, or bytes filed by address at the ramp's
  `__cpplet_coro_init`). A scan of every unit and std test and
  every probe of both rounds with a relocation counter read 0 after these
  six, so there is no legitimate trigger left: `rebase_relocated`,
  `relocate_members`, `rebase_cells`, `cell_at_offset` and the
  `relocations=` statistic are deleted. What remains is the check
  (`check_in_place`, and `cells_of` for a cell): an image read from the
  object a producer built (`ObjectImage::built_at`, renamed from
  `reloc_addr`) of a class that must stay in place may only become THAT
  object; reaching any other one is an internal error, never a move.
- *F3 — a result-object lend outlived its store.* A store lends its
  destination before its initializer runs and dropped the lend at its own
  handler only, so an initializer that exited by an exception (its call's
  argument threw) left the lend for the next evaluation of the same call
  at the same depth. `unwind_one` now drops a popped `Ctrl`'s lends
  (`lend_mark`) on every non-local exit — a throw, a `return` / `break` /
  `goto` out of a statement expression (#2429: the parser does not accept
  one in an initializer yet); a coroutine resume runs in a machine of its
  own, whose lends die with it.
- *Should-fix.* `delete[]` / `delete` whose static type differs from the
  allocation's ([expr.delete]/3; a byte class is never polymorphic, so a
  base pointer is always undefined) names the mismatch instead of a
  "corrupted cookie"; `delete` of the exception object names it.
- *Found on the way.* A destructor destroyed VARIANT members (#1771: a
  union's, an anonymous union's — `~U() {}` ran `~S` on an inactive
  member, and a second time on one the program destroyed itself; loud in
  bytes, the reviewer's c05) — [class.dtor]/13 and [except.ctor]/3 name the
  non-variant members only. Three coroutine tests read a promise member
  nothing initialised (undefined; the cell frame read 0) and initialise it
  now. `return_elision_dtor` pinned the elision #2420 removes; it pins the
  copy (g++ and clang agree).

Gates of round 1, after a rebase onto origin/main 0c0cf983 (the base,
built side by side): unit 4106 passed / 0 failed / 10 skipped through
`cpplet-test` plain and STRICT and `run-unit.sh` plain and STRICT (base
`cpplet-test` plain 4061 / 0 / 9); std STRICT 1052 / 0 / 5 on both;
`run-harness-selftest.sh` ok; `target-oracle.sh` ok (444 compilations of
90 corpus files, 924 runs); the sweep 211 / 211 (`named_character_table_
data.cpp` over the 45 s wall again, 59 s and clean alone); the untyped
ratchet 0; the ownership census's `bad` counts identical (MaterializeInit
7, every other kind 0; `checked` grows with the round's code); the ladder
rc 0, `placeholders=6 concrete=1` on both, `ladder-judge.py` rc 0 with no
gain and no new site; every rung at 42 — p1–p7, parser 339 s, tparser
354 s, scopes 661 s, resolve 653 s, instantiate 665 s / 2.68 GB, lower
1007 s / 3.32 GB, execute 1152 s / 3.79 GB, driver 1618 s / 4.20 GB; paired
with the base: execute 1152 s / 3763 MB, driver 1610 s / 4173 MB.
Callgrind (the round-0 benches): the member-heavy loop 10.81 G Ir vs
10.20 G (+6.0 %, as round 0 — the decision of round 1 accepts it), the
container-heavy guest 21.48 G vs 21.45 G (+0.1 %). Mutation testing
(`muts.py`, in a separate worktree of the rebased head): 51 non-equivalent
mutants all KILLED — the 26 of round 0 that still apply (M14–M16 mutated
the deleted relocation; the check that replaced it is E3 / E4) and N1–N25
over the round's code; N2 and N8 survived a first run and drove
`t7c2b_ub_indeterminate_bit_cast_copy_diagnosed` and the default-member
fix above. Five documented equivalents: E1 (`overlay_install`'s guard), E2
(re-examined: `convert_scalar`'s own branch is reached only by callers
holding a determinate value since N1's entry check), E3 / E4 (the
in-place checks: nothing reaches them while every producer is lent), E5
(a leaked block nothing can observe). The reviewer's probes: F1's b18,
b21_*, b25, b31, b32 trap at the use (round 0: 50); F2's c28, c20, c23,
j02_0, c10, c02, c09, c13, c26, c27_0, j01 return 42 (round 0: use after
free); F3's e07, e08, e09 return 42 (round 0: 51 / use after free); d12
names [expr.delete]/3; b10 traps; c05 / c05b / c07 return 42. Filed: #2426
(`new D[2][3]`), #2427 (an aggregate base's braced mem-initializer is
dropped), #2428 (a class prvalue default member initializer is a bitwise
copy), #2429 (the statement-expression declaration the F3 test needs),
#2430 (the `std::byte`-exact copy rule, decision 4), #2431 (`A a{1};`
runs a default member initializer twice or never), #2432 (`this` in an
aggregate prvalue's default member initializer). Commented: #1144 (the
phantom destructors the workaround keeps, decision 2), #2074, #1514
(`forward_as_tuple`), #2197 (`printf`: the reviewer's e05), #767 (a tagged
placement `operator new`), #1005 (now loud). Closable with this landing:
#2420, #2416, #1963, #1771.

**T7c-2b + 2c + 2d review round 2 (2026-11-09).** Every round-1 finding
confirmed fixed; the reviewer judged the pulled-forward scope (the
exception object and the coroutine frame in bytes) acceptable. Two
blocking regressions and a should-fix, all fixed:

- *R2-1 — `throw Plain{5, "q"}` trapped.* The element `"q"` → `std::string`
  is the converting-constructor route's prvalue, `ExprBlock{ VarDecl slot;
  slot.T(args); slot }`, read as a glvalue: no lend recognised it, so
  EVERY position took a bitwise image of a slot nobody owns. The
  non-throw positions only looked right — they encoded that image into
  their bytes, silently wrong for a class that stores `this` (red on the
  base too); the throw had no producer, took the cell exception object,
  and `cells_of` decoded only the top-level image, leaving the member an
  image inside a cell. The root fix is in the funnel
  (`OwnedValue::as_value`): a `ConsumerOwns` element of that shape gets
  the one relocating read of its slot, as the funnel's own slots do, so
  it is lent its element's address everywhere. And the thrown object of
  ANY byte class is now an `Exception` block (a derived operand still
  takes the static type's copy constructor through the cell path).
- *R2-2 — a throwing constructor skipped a variant member.* Round 1's
  [except.ctor]/3 hunk is reverted: a constructor that exits by an
  exception destroys every subobject whose initialization COMPLETED — a
  variant member its mem-initializer built (`: s(1)`) included. A variant
  member it never named is not initialized at all (another member is the
  active one), so it is left alone; only [class.dtor]/13's skip on
  destruction stays.
- *R2-3 — [expr.new]/26.* The new-expression's own allocation is released
  when its initializer exits by an exception: `prealloc_new_result`'s
  block, and the byte class constructor route (`start_new_ctor`'s
  `owns_alloc`, allocated before its arguments since T7c-2c) — 200 caught
  `new T(f(true))` left 200 blocks live.
- *Pinned.* `coroutine_param_self_pointer` (red, `.skip` under #2095: a
  coroutine's by-value parameter is a bitwise copy). Filed: #2433 (a throw
  out of a destructor during unwinding is caught), #2434 (a recursive
  block-scope static initialization), #2435 (a co_await argument of a
  class local's initializer), #2436 (a braced co_yield / co_return
  operand); commented #2095 (parameters too) and #1168 (one element
  suffices).

Gates of round 2, after a rebase onto origin/main 908994d2 (the base,
built side by side): unit 4179 passed / 0 failed / 11 skipped through
`cpplet-test` plain and STRICT and `run-unit.sh` plain and STRICT (base
`cpplet-test` plain 4130 / 0 / 9); std STRICT 1052 / 0 / 5 on both;
`run-harness-selftest.sh` ok; `target-oracle.sh` ok (448 compilations of
91 corpus files, 935 runs); the sweep 211 / 211 (`named_character_table_
data.cpp` over the 45 s wall, 57 s and clean alone); the untyped ratchet
0; the ownership census's `bad` counts identical (MaterializeInit 7, every
other kind 0); the ladder rc 0, `placeholders=6 concrete=1` on both,
`ladder-judge.py` rc 0 with no gain and no new site; every rung at 42 —
p1–p7, parser 335 s, tparser 350 s, scopes 627 s, resolve 649 s,
instantiate 640 s / 2.69 GB, lower 964 s / 3.32 GB, execute 1091 s /
3.80 GB, driver 1596 s / 4.21 GB; paired with the base: execute 1106 s /
3771 MB, driver 1590 s / 4181 MB. Callgrind: the member-heavy loop 10.82 G
Ir vs 10.20 G (+6.2 %, accepted), the container-heavy guest 21.51 G vs
21.48 G (+0.1 %). Mutants (`muts.py`, a separate worktree of the rebased
head): 56 non-equivalent, all KILLED — round 1's, with N14 retargeted at
the widened throw condition and N23 replaced by N29 / N30, plus N26–N32 of
this round (N28 survived its first run: the cell fallback it mutated was
unreachable and became an internal error, documented equivalent E6); six
documented equivalents E1–E6.

**T7c-2b + 2c + 2d review round 3 (2026-11-13).** One blocking
regression, one should-fix, both fixed:

- *B1 — std elements without a usable default constructor.*
  `std::list<M>`, `std::deque<In>`, `std::vector<In>`, `std::queue<In>`
  (`struct M { std::string s; M(const char*); }`, `struct In { int v; M m;
  }`) trapped in `~basic_string`. std/ builds element slots no
  constructor ran on and destroys them later (#1144): `allocator::
  allocate` is `new T[n]`, and the list sentinel is a `new
  __list_node<T>` holding a T. The cell model's slots were zero cells.
  The CORRECT fix — `allocate` as raw storage, a sentinel without a T —
  is blocked by two compiler gaps: a call of the global allocation
  function, `::operator new(n)` or `operator new(n)`, does not parse
  (#767), and the raw-storage alternative, an aligned byte cell
  `unsigned char b[sizeof(T)]` in a class template, folds `sizeof(T)` of
  a polymorphic T without its vptr (#2437, filed: storage too small for
  every polymorphic element). So round 2's interpreter bridge is widened,
  as a TEMPORARY bridge to revert with #1144: `Machine::
  class_lacks_default_ctor` answers "no USABLE default constructor" —
  none declared because another one is, a deleted one, or an implicit /
  defaulted one that a subobject deletes (a member or base without one, a
  reference member without an initializer; an aggregate's never-
  materialized one included) — and the storage of `new T[n]` and of a
  default-constructor `new T` of such a class is zero-initialized. A
  program cannot default-initialize such a class (ill-formed), so only
  std/'s two departures reach it. (Round 3's first cut also bridged the
  constructor-less `new T` arm; its mutant survived, and a probe showed
  only an ill-formed `new X` of `struct X { M m; }` reaches it — std/'s
  sentinels all name an explicitly defaulted constructor — so the arm
  was dropped.)
- *S1 — [expr.new]/26 for array new.* An element initialization that
  exits by an exception destroys the elements already constructed, in
  reverse order, and frees the storage, array cookie included: the
  default-constructor loop (`KNewArrayCtor`: #2074's `new Thr[5]`, the
  reviewer's d03) and a braced `new T[n]{…}` — the lowering marks its
  sequence (`IrNode::new_array_init_block`) and the interpreter guards
  it with a count of the stores done (`KNewInitGuard` /
  `KNewInitProgress`), destroying the covered elements stored and the
  default-constructed tail. An aggregate new's element (`new Agg{T(1),
  f(true)}`) is #1174's family, commented, not fixed here.
- *Filed / commented.* #2437 (the dependent `sizeof`), #2438 (`const
  std::string& r = "abc";`); #1174 (the aggregate new shape), #1144 (the
  widened bridge; `vector<M>` push_back of a converting argument runs a
  phantom destructor, the reviewer's v11_08), #767 (the call forms).

Gates of round 3 (code at 3c2a28e4, base origin/main 908994d2, unmoved;
the base's numbers are round 2's; a clean rebuild after a container
restart): unit 4183 passed / 0 failed / 11 skipped through `cpplet-test`
plain and STRICT and `run-unit.sh` plain and STRICT; std STRICT 1052 / 0 /
5; `run-harness-selftest.sh` ok; `target-oracle.sh` ok (452 compilations
of 92 corpus files, 946 runs); the sweep 211 / 211
(`named_character_table_data.cpp` over the 45 s wall, 69 s and clean
alone); the untyped ratchet 0; the ownership census's `bad` counts
identical to the base (MaterializeInit 7, every other kind 0); the ladder
rc 0, `placeholders=6 concrete=1`, `ladder-judge.py` rc 0 with no gain and
no new site; every rung at 42 — p1–p7, parser 372 s, tparser 386 s, scopes
683 s, resolve 691 s, instantiate 696 s / 2.69 GB, lower 963 s / 3.32 GB,
execute 1097 s / 3.80 GB, driver 1588 s / 4.21 GB (base 1106 s / 3771 MB,
1590 s / 4181 MB). Callgrind: the member-heavy loop 10.82 G Ir vs 10.20 G
(+6.1 %, round 2's figure), the container-heavy guest 21.51 G vs 21.48 G
(+0.1 %). A first cut kept `KNewArrayCtor`'s first element in a new `Ctrl`
field and cost the member-heavy loop 1 % more (10.94 G: every
continuation's constructor and move); the unwind derives it from the node
instead. Mutants: 67 non-equivalent, all KILLED — round 2's plus N33, N34,
N36–N44 of this round (N35 survived the first run on 0b8569ac and its arm
was dropped, above; N44 pins the derived first element); six documented
equivalents E1–E6.

**T7c-2b + 2c + 2d review round 4 (2026-11-14).** Verdict landable, one
should-fix, fixed:

- *S-1 — the #1144 bridge mistook a default constructor with default
  arguments for none.* `class_lacks_default_ctor` counted only a
  zero-parameter constructor, so `struct DefArg { int a, b; DefArg(int x =
  1); }` read as having no default constructor and `new DefArg[2]`
  zero-filled its storage: the read of `b`, indeterminate, returned a
  silent 0 where the base trapped. [class.default.ctor]/1: a default
  constructor is one callable with no argument. The predicate now asks
  `callable_select::ctor_accepts_arity(ctor, 0)` (defaults on either
  declaration, a C ellipsis), and a constructor TEMPLATE whose parameters
  are all defaulted or a trailing pack counts too, read from the class AST
  (`ctor_template_callable_without_args`: it has no Function until
  instantiated). The doubtful direction is the loud one: no bridge, an
  indeterminate read traps.
- *Filed / commented.* #2439 (`new T[n]{a, b}` builds the default tail
  before the braced elements: construction and destruction order wrong),
  #2440 (`std::list<int> l(first, last)`: no range constructor, and the
  call is accepted as parenthesized aggregate init of a non-aggregate);
  #2246 (a default constructor with default arguments never runs under
  `new` / `new[]`, the array form added), #2426 (`new T[2][3]` with a
  class element), #1144 (the reviewer's route-1 note: `allocate` as `new
  unsigned char[n * sizeof(T)]` sidesteps #767 and #2437; left are an
  over-aligned T, `construct` without the destroy, the list sentinel).

Gates of round 4 (head 55a9b3c3, base 908994d2), scoped because S-1
changes one interpreter predicate: `make` clean;
`run-harness-selftest.sh` ok; unit 4187 passed / 0 failed / 11 skipped
through `cpplet-test` plain and STRICT and `run-unit.sh` plain and STRICT;
std STRICT 1052 / 0 / 5; the `execute` rung 42 (1141 s / 3.80 GB);
mutants N45–N47 of the changed predicate all KILLED (N47 — every
constructor template counted as callable without arguments — survived
its first run and gained the `G` cases of
`t7c2c_std_no_default_ctor_elements`). The sweep, the ladder and its
judge, the untyped ratchet and the ownership census are NOT re-run: they
compile src/ to Tree IR and never reach an interpreter predicate, so
round 3's numbers stand for them.

### T7d — polymorphic classes; exceptions, coroutines and intrinsics in bytes

- **Content** (the 2026-11-04 plan). vptrs and vtables (code region, `CXXABI` vtable layout),
  dynamic type from the vptr for dispatch / `typeid` / `dynamic_cast` /
  catch; virtual bases through vbase offsets; construction vtables
  ([class.cdtor]); exception objects in bytes; coroutine frames; the
  intrinsics that read std/ classes by field NAME (`_data` / `_size`, the
  mutex `__state_`, the typeinfo `__n`, coroutine `promise`) replaced by
  intrinsics with explicit operands (target-abi.md §6, V8).
- **LOC.** 1.5–2 K (the 2026-11-04 estimate; re-derived below: +4.2–5.9 K,
  −1.5–2.5 K).
- **Red → green.** a `char*` view of a polymorphic object shows the vptr
  at `vptr_offset`, `dynamic_cast` across a virtual base, virtual dispatch
  during construction, an exception object's address stability.

**T7d plan (2026-11-15, at ea63361f): what is left, measured; four
sub-landings.** PROPOSED — the open questions at the end are the user's.

*What T7c-2 already took.* Review round 1 of T7c-2b/2c/2d pulled two
items forward: the exception object of a BYTE class is an `Exception`
block built in place (`ExcObject::at`), and a coroutine frame of byte
locals is bytes (`Machine::CoroFrame`'s byte arm). The mutex word is an
explicit operand (`&__state_`) since T7c-2c. So for exceptions and
coroutines T7d has no mechanism of its own left: a polymorphic exception
object or a frame holding a polymorphic local follows the predicate once
the predicate admits it. What is really left is the dynamic type, and
everything that reads it.

*The survey* (file:line at ea63361f; cps_interp.cpp unless named):

- **The predicate.** `GuestMemory::class_repr` (guest_memory.cpp:1004)
  refuses `!vtable.empty()`, `virtual_subobjects`, a virtual base, an
  `is_virtual` method (:1010–1014); `flatten` (:1030) refuses the same
  for the byte images of cells. Everything else T7d does is fallout of
  dropping those four lines.
- **The dynamic type of a cell** — four mechanisms, all cell-only:
  `Value::type` of the whole-object cell; `Env::this_obj` / `this_cls`
  (:700–713, stamped in `enter_function` :4545–4560) and
  `dynamic_class_of` (:4418), the stack scan that answers [class.cdtor]/4;
  `whole_object_this` (:4369), which runs a base-subobject ctor / dtor on
  the CALLER's whole-object cell (#2101); and the lazy subobject remap
  (`find_subobject_path` :321, `subobject_slot` :346, `field_origin` /
  `is_vbase_slot` :310–319, `enter_field_slot`'s runtime path :9705–9800,
  `find_field_path` :628). A pointer to a base subobject of a cell is the
  WHOLE object's pointer with the static class on the access, so
  `(void*)pb == (void*)&d` for a base at a non-zero offset (probes p03,
  p07: 51 / 50 where g++ / clang say 42) — the cell model's leak, which
  only bytes fix.
- **Dispatch.** `KVCallThis` (:8523–8565): `cellify_this`, then
  `dynamic_class_of(recv)`, then `Class::vtable[slot]` with
  `overrides_target` / `dynamic_method_lookup` (:600–630) as the fallback.
  `Class::vtable` (ir.h:1771, built by `build_vtables`,
  lower_collect.cpp:1142) is a FLAT merged list deduplicated by
  `Function*` — not the ABI's vtable group: the IR's `vtable_slot`
  (ir.h:2080) and `VirtualCall::field_index` index it, and with multiple
  inheritance its slots are not the ABI's. A call through a member
  function pointer re-resolves on the dynamic class (:9891–9910). No
  `this` adjustment and no covariant return adjustment exist anywhere:
  the whole-object cell made both unnecessary (p08 is 42 only because of
  that).
- **`dynamic_cast`** `KDynCast` (:7128–7192): `dynamic_class_of` +
  `is_public_base_of`, "no address adjustment" by design; a failed
  reference cast throws a `default_value` cell of `std::bad_cast` (no
  constructor runs — in bytes it would have no vptr). Lowering:
  lower_expr.cpp:459, :483.
- **`typeid`** `KTypeId` (:7193–7212) and the static form (:10588):
  `typeinfo_cell` (:4175–4235) builds a CELL `std::type_info` and fills
  its fields BY NAME (`__n`, `__id`; std/typeinfo declares both, and a
  vptr through its virtual destructor). `typeid(*p)` with `p` null traps
  "null pointer deref" where [expr.typeid]/3 throws `std::bad_typeid`
  (p09: 1, native 42). Lowering: lower_expr.cpp:4249, :4298.
- **Handler matching** `catch_matches` (:657) reads the exception object's
  type, which [except.throw]/3 makes the operand's STATIC type (p18: 42) —
  no dynamic type is involved; the base handler of a byte exception
  object binds at the base's offset already (T7c-2c r1). What T7d adds:
  a handler of a pointer type converted through a VIRTUAL base (a run-time
  offset), and the conversions' shared routine (below).
- **Virtual bases.** `base_adjust` refuses a path through a virtual base
  (base_adjust.cpp:24, `collect_base` :42, the `via_virtual` refusal :86):
  the cell remap answers it. In bytes a member of a virtual base named on
  `A&` (p11) is `A`'s complete-object offset only when the referent IS a
  complete `A`. The ctor prologue's Phase 1 (`if (__most_derived)`,
  lower_bodies.cpp:1018) and `__most_derived` (lower_collect.cpp:2430) say
  "not most-derived" but not WHICH complete class — what a construction
  vtable needs.
- **Delete.** `KDelete`'s byte arm (:7965–8040) relies on "a byte class is
  not polymorphic, so its static type IS its dynamic type"; a virtual
  destructor through a base at a non-zero offset (p12) needs offset-to-top
  to find the allocation's base.
- **The Virtual member-pointer form.** Decoded and refused:
  `ItaniumCXXABI::encode_member_pointer` (itanium_cxx_abi.cpp:930 returns
  false), the executor's packing (guest_memory.cpp:130–170, ir.h:384),
  `KCallTarget`'s trap (:8610–8625). `&C::vf` is the function's code
  address today (p05: 50 — g++ / clang give `1 + vtable offset`).
- **Field-name readers left** (target-abi.md §6, V8) — three, not five:
  `typeinfo_cell`'s `__n` / `__id` (:4188, :4219–4222; std/typeinfo);
  `evaluate_to_string`'s `_data` / `_size` (:11412–11413), which serves
  P2741 static_assert messages for std::string only — a user type with
  `data()` / `size()` loses its message (p17: "static_assert failed"
  where clang prints it); and `coro_field(f, "promise")` (:1761, :3478,
  :3561), which reads cpplet's OWN synthesised frame class
  (lower_coroutines.cpp:2172: field 0 `state`, field 1 `promise` by
  construction), not a std/ class. The mutex `__state_` is gone (T7c-2c).
- **The bridges' users.** Overlays (`overlay_install` / `overlay_find`
  guest_memory.cpp:1340–1400, their users :5761, :7709, :7909), cell
  proxies (`cell_proxy` guest_memory.cpp:1232, :724, :923, :1424), the
  mixed-period codecs `encode_cells` / `decode_cells` / `cells_of`
  (:6080), `cell_target` (:5800), `cellify_this` (:5816),
  `refuse_char_view_of_cell` (interp_ops.cpp:464), the cell arms of
  `CoroFrame` / `ExcObject` (:755) and `heap_array_count`. Since T7c-2c
  every one of them serves polymorphic classes and the classes holding
  one, and nothing else.

*Measured blast radius.* Widening `class_repr` alone (a probe build,
never landed; run/local/2300-t7d/widen_*.log): admitting polymorphic
classes WITHOUT a virtual base fails 84 unit tests, admitting every
class 101 (of 4187 run, 11 skipped; T7c-2c's measure was 202). 77 / 91
are loud — "virtual-call: null receiver", "a host-cell view of a B object
in byte storage" —
the cell machinery meeting a byte object; 7 / 10 return a wrong value
silently, and every one of those pins a bridge or a dynamic-type fact
(`heap_delete_recycles_block`, `heap_free_size_class_reuse`,
`t7b_cell_proxy_release`, `t7a_ub_overlay_nontrivial_write_diagnosed`,
`class_operator_delete_dynamic`, `member_pointer_values`,
`target_t7c2_member_pointer_conversions`; with virtual bases
`heap_vbase_delete`, `vbase_copied_by_implicit_copy_ctor`,
`virtual_base_shared_subobject`). The unit suite under-states the
fallout: std::function (`__fn_base`), std::any, shared_ptr's control
block, every std exception, `error_category` and the iostreams (`virtual
public basic_ios`) are polymorphic, and so is cpplet's own src/ in 114
files (every parser rule overrides `Rule`, src/parser/rule.h; the
pipeline's `Phase`, `CXXABI`, the runtime host) — the self-interp rungs, not the unit suite, are where T7d's
mistakes will show, as T7c-2c's did.

*Probes* (run/local/2300-t7d/probes, `run.sh <cpplet>`; every one 42
under g++ and clang at -m64 and -m32; cpplet at ea63361f): p01 a `char*`
view of a polymorphic object (trap: cell), p02 virtual dispatch during
construction and destruction (42 — cells), p03 `dynamic_cast` across a
virtual base (51: the cross-cast pointer equals the complete object's),
p04 the exception object's address (50: the object the constructor built
is not the one caught), p05 a virtual member function pointer's bytes
(50), p06 a slicing copy's dispatch (42 — must stay), p07 a secondary
base's address and a `this`-adjusting override (50), p08 a covariant
return through a non-zero base (42 — cells; needs a return adjustment in
bytes), p09 `typeid(*nullptr)` (trap instead of `std::bad_typeid`), p10 a
polymorphic object placed into a buffer and read as bytes (overlay trap),
p11 a member of a virtual base through `A&` of two complete classes (42 —
cells), p12 `delete` through a secondary base with a virtual destructor
(42 — cells), p13 a virtual call after the destructor (42: undefined
behaviour served silently by the overlay's cell — must trap), p14
[class.cdtor] in a virtual-base hierarchy (42 — cells), p15 the vptr
bytes of two objects compared (trap), p16 std::function / any /
shared_ptr / an exception / an ostringstream (42 — must stay), p17 a
P2741 message of a user type, p18 [except.throw]/3's static type (42).

*The split.* Two mechanisms are new — the vtable (its layout, the vptr
stores, everything that reads a vptr) and the run-time virtual-base offset
(a conversion whose amount is read from the object) — and one is pure
deletion. The ABI half of the first is reviewable on today's corpus
through its one observable consumer, the Virtual member-pointer form. So:

| sub-step | content | widens `class_repr`? | src LOC | depends on |
|---|---|---|---|---|
| **T7d-1** | `CXXABI::vtable_layout` (Itanium: the function entries of the primary and secondary vtables, offset-to-top and RTTI positions, two entries per virtual destructor, a new slot for a covariant override needing adjustment); the IR's `VirtualSet` description; the Virtual member-pointer form end to end (encode lifted, `&C::vf` = `1 + vtable offset`, a call through it resolved on the object's dynamic class, cells included); the two non-RTTI field-name readers (P2741 through `data()` / `size()`, the coroutine promise by its lowering-stamped index) | no | +0.8–1.1 K | — |
| T7d-2a | the implicit special members of every DYNAMIC class synthesized as real Functions (default, copy, move constructors; copy, move assignment; the destructor already was), copy / move MEMBERWISE, so every construction of such an object is a constructor call and every assignment an `operator=` call; #2454 (a base mem-initializer through a trivial implicit copy constructor was dropped); classes still cells | no | +0.4–0.6 K | 1 |
| T7d-2b | every polymorphic class WITHOUT a virtual base (and a class holding one) in bytes: vtables in the code region, `InitVPtrs`, dispatch / `typeid` / `dynamic_cast` / virtual `delete` from the vptr, `this` and covariant-return thunks, RTTI objects in bytes (std/typeinfo), `bad_cast` / `bad_typeid` thrown as constructed objects; the bridges narrowed to virtual-base classes | yes | +2.0–2.8 K | 2a |
| T7d-3 | virtual bases in bytes: vbase / vcall offsets and construction vtables in `CXXABI`; `base_adjust`'s dynamic virtual-base step on every edge (a member of a virtual base, `this`, a conversion, a handler); the executor's one run-time upcast routine; the construction context of a base-subobject ctor / dtor | yes (the rest) | +1.4–2.0 K | 2 |
| T7d-4 | the bridges deleted: overlays, cell proxies, `encode_cells` / `decode_cells` / `cells_of`, the cell dynamic type (`this_cls`, `whole_object_this`, `find_subobject_path`, the `field_origin` remap), typeinfo cells, the cell arms of `CoroFrame` / `ExcObject`, the byte images of cells (`flatten`); the bridge-pinning tests retired — precondition: a census of class objects created as cells reads 0 on unit, std and every rung | no | −1.5–2.5 K | 3 |

T7e then deletes the cell REPRESENTATION (`Value*` in `ValuePayload`,
`ValueList`, the cell heap, `PtrMeta`, `CPPLET_HEAP_POISON`), which
T7d-4 leaves: after T7d-4 no class object is ever a cell, but aggregate
`Construct`s still yield a `ValueList` register value and the cell heap
still serves the register model.

**T7d-1 — the vtable layout and the Virtual member-pointer form.**

- *ABI* (src/target/cxx_abi.h, itanium_cxx_abi.cpp). `vtable_layout(
  const RecordShape&, const VirtualSet&)` → `VTableLayout`: the vtable
  GROUP of the class (Itanium 2.5: the primary vtable, then one secondary
  vtable per non-primary dynamic base subobject in the ABI's order), each
  with its address point and its components in units of the target's
  pointer size (`TargetInfo`, never 8): offset-to-top, the RTTI pointer,
  and the function entries, each `{function index, this adjustment,
  return adjustment}`. `VirtualSet` is the neutral description the IR
  builds once per class (as it builds `RecordShape`): the class's own
  virtual functions in declaration order, which base function each
  overrides, whether a covariant override's return needs adjusting, and
  which is the destructor. The algorithm is the ABI's 2.5.2 (the primary
  base's entries first; a new entry for every virtual function that
  overrides nothing in the primary base, an override of a secondary
  base's function and a covariant override needing adjustment included;
  the complete and the deleting destructor as two entries). The vbase /
  vcall offset components and construction vtables are DESIGNED here and
  declared with their consumer, T7d-3 (target-abi.md §4's rule: no
  virtual ahead of its first caller).
- *The Virtual form.* `encode_member_pointer` accepts `Virtual`
  (Itanium x86: `ptr = 1 + vtable offset`, `adj` the adjustment; the ARM
  variant stays a designed parameter). Lowering stamps `&C::f` of a virtual
  `f` with the slot's vtable offset in `f`'s declaring class (from the
  ABI's layout); base_adjust's [conv.mem]/2 conversion moves `adj` as for
  any member function pointer. `KCallTarget` resolves an odd word on the
  receiver: before T7d-2 every polymorphic object is a cell, so "the entry
  at that offset of the dynamic class's vtable for the subobject of the
  pointer's class" is computed from the same `VTableLayout`, and a
  forged offset (no entry there) traps.
  `t7c2_ub_member_function_pointer_virtual_form_diagnosed` (the Virtual
  form refused at memcpy) is rewritten as that forged-offset trap.
- *The two field-name readers.* P2741: the static_assert message is
  evaluated as `msg.size()` and `msg.data()` (the lowering builds the two
  member calls, constant-evaluated; the host reads the range through
  `guest_chars`), so any type with those members works and std::string
  is no longer read by name. The coroutine frame: lowering stamps the
  promise field's index on the frame class (`Class::coro_promise_field`),
  and `__cpplet_coro_promise` reads it, not the name.
- *IR.* `Class::vtable` stays the OVERRIDER table (cpplet's override
  matching, `matches_override`); the ABI slot of a virtual function in a
  class is asked of the ABI's layout, cached on the class.
- *Red → green.* `target_t7d1_virtual_member_pointer_bytes` (p05 and its
  family: a slot after a virtual destructor — two entries — a function of
  a secondary base through `D::*` with its `adj`, a covariant override's
  new slot, null; per target: `1 + 8k` / `1 + 4k`, the expectations
  written in `sizeof(void*)` and run under g++ / clang at -m64 and -m32 —
  the corpus oracle only COMPILES the file for both triples, and cpplet
  runs it on x86_64 until T7e opens i386 `--execute`),
  `t7d1_virtual_member_pointer_calls` (a call through
  one on a derived object, through a converted pointer, on a base
  subobject, during construction), `t7d1_ub_virtual_member_pointer_
  forged_offset_diagnosed`, `t7d1_static_assert_user_message` (p17, a
  dump golden with the message).
- *Risks.* The ABI's slot order for the corner cases (covariance through
  a virtual base, a destructor declared after other virtuals, a class
  template's members instantiated lazily — `VirtualSet` must list what
  the class DECLARES, not what was instantiated); the oracle catches the
  first two. The P2741 change is a lowering change: ladder-judge.

**T7d-2a — every construction of a dynamic class is a constructor call
(2026-11-16, split off T7d-2 before building it).** T7d-2's plan put
`InitVPtrs` "in every constructor of a dynamic class … synthesised and
user ctors / dtors alike", and Q8 (a) makes any other whole-object image
store of a dynamic class an internal error. The scoping survey at
2f0c5e91 found that premise false: the lowering synthesized an implicit
special member only when some subobject needed a real call, so a
polymorphic class whose members are trivial had NO constructor Function
at all. `B b;` was a bare `VarDecl` filled by the storage build, `B c =
b;` an image copy (`VarDecl c (LValueToRValue b)`), `new B` a ctor-less
`New`, a user ctor's implicit base a `ZeroFill`, and `D(const D& o) :
B(o) {}` lowered to NOTHING for the base (#2454, every class). The
coordinator's decision (option A of the report, as a landing of its own):
the lowering, not the executor, makes [class.cdtor] and Q8 true by
construction; T7d-2b (the byte move as planned below) builds on it.

- *Synthesis* (`synthesize_implicit_constructors`, lower_collect.cpp). For
  a class `class_declares_dynamic` answers for (a virtual function, own or
  inherited — asked before `build_vtables`, so through the declaring base
  — or a virtual base) every implicitly-declared special member is kept as
  a Function even when trivial: the default constructor, the copy and move
  constructors, the copy and move assignment operators (the destructor
  already was, for every class). The language's declaration rules are
  unchanged (a user destructor still suppresses the implicit moves, a user
  move deletes the implicit copy …). Copy and move constructors of a
  dynamic class are MEMBERWISE: the blanket whole-object `Assign` seed the
  synthesis uses for other classes is not emitted, and every slot that gets
  no constructor call gets its own store instead (a base or member with no
  constructor — a non-dynamic class, whose image IS its copy — a scalar, an
  array, a reference rebound through `bind_ref`). The assignment bodies were
  memberwise already; a dynamic base's slot now calls its `operator=`.
- *Only dynamic classes.* A non-dynamic class keeps today's rules: it has
  no vptr, so its construction writes nothing a constructor must own; a
  trivially copyable one is copied by its image, which is its copy
  ([class.copy.ctor]/14, the byte model's `store_class`), and a
  non-trivial one already gets real Functions (a subobject needing a call
  makes the synthesis keep them). Synthesizing for every class would add
  a call per trivially-copyable copy across std/ and cpplet's own src/
  for no semantic gain.
- *Consequences.* `class_has_nontrivial_copy_or_move` answers true for a
  dynamic class ([class.copy.ctor]/11), so a by-value dynamic parameter is
  passed by address (D2) and constructed through the copy / move
  constructor. Every construction site that already called a synthesized
  constructor now calls these (VarDecl default / copy / move init, `new`,
  array elements, `Materialize`, by-value parameters through `pass_arg`,
  returns, base and member prologues, exception objects). One site needed
  care: placement `::new (p) T(make())` picked the now-existing implicit
  move constructor for a same-class PRVALUE; [dcl.init]/17.6.1 elides it,
  so an implicitly-declared constructor never takes a same-class prvalue
  there (the implicit-copy route's funnel lends the storage, as before).
- *#2454.* `: B(o)` whose base has no constructor to call (its copy /
  move is trivial) now initialises the base subobject with the image of
  `o`'s B subobject (`emit_trivial_base_copy`, lower_bodies.cpp; a
  derived argument binds through `bind_ref`'s base conversion, an
  unrelated class through its conversion function `operator B()` —
  dropped the same way before); a virtual base under the same guard.
- *A default constructor with defaulted parameters* (#2246 item 1 and
  part of item 2). Whole-program census on cpplet's own src/ found
  `make_unique<SizeofRule>()` building a dynamic object with NO
  constructor. `explicit SizeofRule(bool unary = false)` is a default
  constructor ([class.default.ctor]/1), but `default_ctor_or_template`
  asked only the arity pick (zero-parameter constructors). Fixed: the
  typed pick weighs default arguments, and the defaults are passed (a
  zero-argument `new`, a synthesized subobject call, a base, an omitted
  member, a member array's elements). Before, such constructors ran
  without their defaults or did not run at all, silently: `new S` read
  the storage's zero. `new S[n]` with such a constructor stays #2246
  (the per-element call in the executor takes no arguments).
- *Evidence.* `CPPLET_DBG_DYNIMAGE=1` (lower_byval.cpp
  `verify_dynamic_constructions`) walks the finished IR and counts every
  node that stores a whole dynamic-class object as an image — an `Assign`
  (a placement construction from a same-class prvalue excepted: that is
  the elided construction), a `VarDecl` / `Materialize` / `Return` from an
  lvalue image or a ctor-less `Construct` (an NRVO `return local;`, whose
  local IS the result object, excepted), a ctor-less `New`, a ctor-less
  `Construct`, a `VarDecl` not followed by its constructor call (or by
  `ZeroFill` and then it, value-initialisation). With the synthesis
  switched off, the probe files read non-zero: d1 reads 3 and the dispatch
  test reads 5. After this step it reads 0 on the unit corpus (3423 files),
  on the std corpus (1057) and on cpplet's own src/, the whole-program
  `--program` dump. The own-src census found the defaulted-parameter
  default constructor below. A census of 0 is the precondition T7d-2b's
  Q8 rule needs: from T7d-2b on, a whole-object image store of a dynamic
  class outside `InitVPtrs` / memcpy / memmove is an internal error.
- *Tests.* `t7d2a_implicit_ctor_cdtor_dispatch` (default member
  initializers calling a virtual function and `typeid` while their class
  is under construction, through ctor-less classes; implicit copy, move,
  copy assignment; a user ctor and a user copy ctor over implicit bases;
  a member; by value; `new`; an array), `t7d2a_base_meminit_implicit_copy`
  (#2454: lvalue, move, member, from a derived argument, through a virtual
  base, a dynamic base), `t7d2a_memberwise_copy` (each kind of slot, a
  reference rebound, slicing), `t7d2a_default_ctor_default_args`, and the
  dump golden `tree_ir/t7d2a_dynamic_special_members`. Two dump goldens gained the synthesized members
  (`tree_ir/virtual_destructor`, `tree_ir/nobody_called_dropped_body`).
- *Gates* (head vs base 2f0c5e91; a lowering change, so the full list):
  - unit 4216 / 0 / 11 through `cpplet-test` and `run-unit.sh`, plain
    and STRICT;
  - std STRICT 1052 / 0 / 5;
  - `target-oracle.sh` ok;
  - the ladder: `placeholders=6 concrete=1` on both sides,
    `ladder-judge.py` with 0 functions gaining a Placeholder and 0 new
    sites. Functions grew 98 936 → 100 158, the synthesized members. 13
    more uncalled body-less ones are the implicitly deleted members of
    dynamic classes;
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0); `Call` checked 2999 → 3003;
  - the ratchet 0;
  - the sweep: 212 / 213 clean, and `named_character_table_data.cpp`,
    over the 45 s wall, clean alone (51 s);
  - every rung at 42: p1–p7; parser 294 s; tparser 309 s; scopes 617 s; resolve 589 s; instantiate 601 s; lower 900 s / 3.36 GB; execute 1040 s / 3841 MB (base 1104 s / 3828 MB); driver 1481 s / 4289 MB (base 1546 s / 4274 MB);
  - callgrind against the base: member-heavy 10.944 G Ir vs 10.944 G,
    container-heavy 21.545 G vs 21.546 G, the virtual-call bench 2.509 G
    vs 2.500 G (+0.35 %: the copies of its polymorphic objects are calls
    now).

  Mutants: 20, of which 19 are KILLED. The survivor is the documented
  equivalent A3 (the predicate without its virtual-base arm): a class
  with a virtual base anywhere reaches it through the base whose own
  `base_is_virtual` the recursion reads.

**T7d-2a review round 1 (2026-11-16).** Not landable: one blocker and one
should-fix. Both are fixed here, and the rest of the round's findings are
filed.

- *Brace initialisation built a dynamic element in a temporary and
  relocated it* (t2a_agg, t2a_census: an aggregate member, an array
  element, `Box<Dy[2]>{{…}}`, an `initializer_list` backing array, a
  structured binding's source aggregate, a template aggregate. In each,
  `born != &a.d`, and the head and the base give 50).
  - The census read 0 because its `Assign` exemption looked only at a
    placement store. That rule was unsound, and the review was right.
  - *Fix at the root.* The lowering already hands each element its
    PRODUCER: `Assign(slot, ExprBlock(Construct tmp(…); read tmp))` with a
    funnel slot that is `relocated_by_read`, or a by-value `Call`. The
    executor builds such a producer's result object AT the slot: the
    T7c-2c lends (`KAssignLend`, `KPlaceInit`, `lend_result_of`,
    `prealloc_new_result`, the return slot) give the slot's address to the
    producer, so the element's constructor runs with `this` == the slot.
  - The executor lends a slot only in BYTES. A dynamic class is a host
    cell until T7d-2b, so it is relocated today, as it is on the base.
  - *Demonstrated.* The same shapes with a NON-dynamic class (a byte class
    with a `this`-recording copy constructor) all run in place now:
    `t7d2a_inplace_element_construction`, 42; on the base it is 59.
  - Their dynamic twin, `t7d2b_inplace_element_construction`, is skipped
    on #2300 T7d-2b. Moving dynamic classes into bytes is the whole
    remaining step for it: the IR is already the one the byte twin runs.
  - The static half of the lend is now ONE predicate: `has_producer`,
    `pure_place`, `is_assignment_store` / `is_placement_store`, and the
    new `assign_builds_in_place`, all in `src/ir/result_lend.{h,cpp}`,
    moved verbatim out of cps_interp.cpp, which now calls them.
  - The census asks that predicate. A store it exempts is exactly one the
    executor builds in place. Each exemption was re-audited against its
    lend site:
    - a constructing `Assign`: `KAssignLend` / `KPlaceInit`;
    - a `VarDecl` or `Materialize` initializer: `lend_result_of`;
    - a `Return`: NRVO's adopted local, or the return slot's lend;
    - a mode-5 `New`: `prealloc_new_result`.
  - The census also widened from dynamic classes to every class whose
    image CARRIES a vptr (`class_holds_vptr`: a dynamic class, or one
    holding one in a member or an array). An aggregate holding a
    dynamic member is checked element by element
    (`Construct-element-image`), and a class holding one is now copied
    and moved MEMBERWISE too, never by a whole-object seed that a
    member's constructor then overwrites. T7d-2b's Q8 rule then has no
    image store of a vptr-carrying object left to meet.
  - `tree_ir/t7d2a_inplace_shapes` pins the producer shape of each case,
    and the dyncensus gate reads 0 over it.
- *The placement-elision exemption was unsound* (t2a_elide2: `::new
  (gbuf) T(make(9))` ran no move, but the object was built elsewhere and
  copied in).
  - The exemption is gone. `assign_builds_in_place` stands in its place,
    and it is the executor's own condition.
  - The lend is real for a byte class: the byte twin prints `x91`, so
    `this == p`.
  - For a dynamic class in 2a it cannot be, and here is why. The placed
    object is an overlay host CELL. The lends hand a producer a byte
    address for its result object, and a cell has none. Lending a cell is
    the #2097 `PlaceLend`, which covers a cell destination, not an
    overlay installed in byte storage.
  - T7d-2b removes the overlay for these classes: the placement builds
    the object in the buffer's bytes, and the same IR lends it.
- *Mandatory elision on two more paths.*
  - `new T(make())` ran the move constructor for ANY class (check 57; the
    byte class too). It now takes the implicit-copy route, whose funnel
    lends the allocation (`same_class_prvalue`, lower_internal.h), and
    the placement form the same.
  - `: t(make())` ran the move constructor (#1165, check 53). It is now
    the constructing store the executor lends the member to, except for a
    `[[no_unique_address]]` member, which may overlap. A base subobject
    is potentially overlapping, so elision into it is not mandatory and
    is left out.
  - A by-value argument from a prvalue (check 54) and placement into
    bytes (56) were already in place for byte classes. For dynamic ones
    they wait on T7d-2b, pinned by the skipped twin (checks 61 and 62).
- *#2454's reference-member base, and an aggregate base by braces* (4a).
  - In t2a_refbase, `WithRef(int& x) : Rf{x}` (list-initialisation of an
    AGGREGATE base) was DROPPED. The base's reference stayed unbound, and
    the copy `: Rf(o)` then read it. The base now takes the member route's
    two legs: a constructor the list selects, else the positional stores.
  - The trivial base copy, and the memberwise copy's per-slot stores, are
    now CONSTRUCTING stores (`trivial_bitwise` 0), no longer assignments
    (`own_assign_trivial` stamped them 1). A reference member is
    therefore bound, never assigned through.
- Filed or commented (all pre-existing on base):
  - (b) an implicitly deleted copy assignment is accepted for a
    reference or const member: commented on #1082;
  - (c) a local `alignas` array after another local is misaligned:
    commented on #2386;
  - (d) std/variant copy-assigns the alternative instead of
    copy-constructing it: #2455;
  - (e) catching a polymorphic class by value copies once instead of
    twice: #2456;
  - (f) std/vector growth moves where `move_if_noexcept` requires a
    copy: #2457.
  - #1165 commented with the fix above.

- *Tests.* `t7d2a_inplace_element_construction` (42 / 50+: each brace
  shape, `new T(make())`, `: t(make())`, a by-value argument and
  placement into bytes record `this` and compare it with the slot;
  check 63 pins that a glvalue `new T(*this)` is still COPIED),
  its skipped dynamic twin `t7d2b_inplace_element_construction`, the
  dump golden `tree_ir/t7d2a_inplace_shapes` (the producer shape of each
  brace case), and `t7d2a_base_meminit_implicit_copy` checks 56–58
  (a base reached through a conversion function, the reference-member
  base, an aggregate base by braces).
- *Gates* (head vs base 2f0c5e91; a lowering change, so the full list,
  run on the final binary except where noted):
  - unit 4218 / 0 / 12 through `cpplet-test` and `run-unit.sh`, plain
    and STRICT (the one new skip is the T7d-2b twin);
  - std STRICT 1052 / 0 / 5;
  - the DYNIMAGE census 0 on the unit corpus, the std corpus (1057)
    and the own-src `--program` dump;
  - the ladder: `placeholders=6 concrete=1` on both sides,
    `ladder-judge.py` with 0 functions gaining a Placeholder and 0 new
    sites (functions 100 158 → 100 306: the memberwise members of the
    classes that hold a dynamic one);
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0);
  - on the round's previous binary, which differs from the final one
    only by inlining the trivial `result_lend` helpers: the ratchet 0;
    `target-oracle.sh` ok; the sweep 212 / 213 clean, and
    `named_character_table_data.cpp`, over the 45 s wall, clean alone
    (50 s); every rung at 42 — p1–p7, parser 284 s, tparser 295 s,
    scopes 573 s, resolve 580 s, instantiate 595 s, lower 859 s /
    3.37 GB, driver 1374 s / 4300 MB;
  - the execute rung on the final binary: 42, 975 s / 3860 MB (base 1104 s / 3828 MB);
  - callgrind against the base: member-heavy 10.9437 G Ir vs 10.9438 G,
    container-heavy 21.545 G vs 21.546 G, the virtual-call bench
    2.509 G vs 2.500 G (unchanged from T7d-2a: its polymorphic copies
    are calls).

  Mutants: 25, of which 22 are KILLED. The three survivors are
  equivalent:
  - A3 (the predicate without its virtual-base arm), as before;
  - A2 (the predicate without its inherited-virtual arm): a class whose
    only dynamism is inherited still has a dynamic base, whose
    synthesized constructors and assignments make its own implicit
    members non-trivial calls through the same synthesis, and
    `class_holds_vptr` reaches the base subobject;
  - A26 (`same_class_prvalue` by the old negative test, so a `*p`
    glvalue counts as a prvalue): the implicit-copy route then hands
    the operand to the funnel, which classifies it again and copies a
    glvalue through the copy constructor, so check 63 still reads the
    copy. The positive `has_producer` test is kept because it is the
    executor's own condition, not because a test separates the two.

**T7d-2a review round 2 (2026-11-17).** Not landable, with one
blocker, fixed here: round 1's aggregate-base route broke
[dcl.init.list]/3.2.

- *The blocker.* An aggregate initialised from a braced list whose ONE
  element is of the class itself, or of a class derived from it, is
  copy- or move-initialised from that element; the element is never
  member 0's value.
  - Round 1's member route for `: P{o}` (4a) went straight to the
    positional stores: `Assign(FieldAccess P.a, o)`, a whole `Br`
    stored into a `long`.
  - The byte `long` trapped on the size. A reference member bound
    itself to `o`, and the program ran on (t2a2_mr_b: a loud trap on
    209a3c71, a silent 51 on round 1).
  - The same shape was already wrong on the base for a member
    (`m{p}`), for `: P{o}` reached through other routes, and for every
    DERIVED-class form: a variable `P v{d}`, `P v = {d}`, an argument
    `f({d})`, `return {d};`, a nested element `{{d}, 6}` and a prvalue
    `P{d}` (51 or "an image larger than its object").
- *Fix at the root: ONE classification.*
  `list_init_whole_object(list, cls, out)` (lower_class_init.cpp)
  answers /3.2 for every site that classifies a braced list: exactly one
  element, not braced and not designated, of `cls` or a class derived
  from it. It lowers the element once, under a Speculative frame that is
  committed only on a match.
  - `emit_class_aggregate_assigns`, the statement route behind every
    base, member, variable and nested element, asks it FIRST. On a match
    it emits ONE constructing store of the element funnel's copy
    (`own_converted_aggregate_element`: a prvalue elided, a glvalue
    copy- or move-constructed, a derived one sliced). Every slot is
    written, so no default member initializer is re-evaluated after it.
  - `lower_class_construct`, the prvalue route (`T{x}`, `return {x}`),
    asks it in place of its old exact-class test.
  - The argument site (`f({d})`) reaches `lower_class_construct` and
    needs nothing of its own. An aggregate has no initializer_list
    constructor for its exact-class shortcut there to skip (mutant B6
    of the draft was equivalent), so the shortcut is left as it was.
  - The parenthesised forms that reach the same aggregate builders,
    P0960 (`P q(d)`, `new P(d)`, `P(d)`), are the copy constructor
    ([dcl.init.general]/16.6.2.1), never a one-element aggregate. The
    classification accepts their argument holder (`ArgList`,
    `ParenExpr`). `P q(d)` stored `d` into `P::a` on the base. A
    separate derived-class test in `paren_aggregate` (lower_stmt.cpp)
    would have been a second copy of the rule (draft mutant B5,
    equivalent), so it was dropped.
- *A one-sided loud check, always on.*
  `verify_class_into_scalar_stores` (lower_byval.cpp) reports every
  `Assign` that stores a CLASS object into a scalar or pointer slot
  (references peeled on both sides) as an internal error. The driver
  turns it into a diagnostic before anything runs.
  - No C++ initialisation or assignment has that shape, so the check
    fires only on a lowering bug.
  - It exempts a value class with ANY conversion function (own,
    inherited, or a template). Such a program can be valid, and the
    conversion missing at an aggregate element is the known gap that
    `tree_ir/aggregate_base_slot_conversion_fn_kept` pins (#1245's
    one-sided rule).
  - It exempts uninstantiated primaries, as the untyped census does.
  - The driver reports a site only if its body survives
    `drop_unreferenced_instance_bodies` ([temp.inst]/3). The first
    ladder found one site in cpplet's own source, in
    `allocator_traits<allocator<const Node*>>::construct<const Node*,
    Node&>`. That body is reached only from an orphan
    constructor-template instance, `vector<const Node*>::vector<Node*>
    (Node*, Node*)`, which nothing in the resolved tree names. Its
    `construct(p, *first)` stores a `Node` into a `const Node*`: the
    body is ill-formed, and a conforming compiler never instantiates
    it. The final module drops it, so the check now judges the module
    that runs.
  - Each site names its function and carries its TU, so `--diag-paths`
    prints the file.
  - On its first unit run the check found `Counted k(cb)`: P0960 for a
    derived argument, fixed above.
  - It cannot fire on a healthy compiler (mutant B9 survives, like the
    harness's dead-run fixture). Under mutant B1 (the statement route
    without /3.2) it turns t2a2_mr_b, t2a_brbase and t2a2_mr_e into
    internal errors.
- *Tests.* `t7d2a_list_init_whole_object` (42 / 50+) covers:
  - the base, member, variable, argument, return, nested-element and
    prvalue forms, each from the same class and from a derived one;
  - an aggregate with a reference member (bound to the same `int`);
  - an xvalue element (moves);
  - the dynamic class, braced from itself and sliced from a derived
    one (`typeid` reads the base);
  - the parenthesised forms.

  It returns 42; on the base it returns 50. The probes `t2a_brbase`,
  `t2a_brbase2`, `t2a_baseinit2` and `t2a2_mr_a` … `g` all read 42.

  `tree_ir/return_aggregate_statement_route` was re-blessed. The
  old exact-class probe in `lower_class_construct` lowered the element
  with no frame of its own, and that left a `Cleanup ~M(&__tmp_0)` on a
  temporary no statement constructs. The probe's frame is dropped now,
  so the cleanup is gone. Execution is unchanged: 42 on head, base and
  g++.
- *Out of scope; filed or commented (all pre-existing on the base):*
  - `T(T(x))` prvalue chains run an extra move (`new T(T(x))`,
    `T t = T(T(x))`, `: m(T(x))`; probes t2a2_new6, t2a2_new6b,
    t2a2_new7): #2458;
  - a copied subobject still runs its default member initializers
    (the storage build applies them before the copying constructor):
    #2459. The same build also runs the NSDMI of a member the braced
    list supplies (`S s{5}` with `int a = bump();`, commented there),
    and a whole-object copy into an aggregate variable inherits it;
  - elements already built when a later aggregate or array initializer
    throws are not destroyed (t2a2_inplace checks 56 and 57): #966
    is the ctor-unwind ladder for array members, a different
    mechanism. #1174 already covers the declaration form, so the two
    probes are commented there.

- *Gates* (head vs base 2f0c5e91, all on the final binary):
  - harness self-test ok;
  - unit 4219 / 0 / 12 through `cpplet-test` and `run-unit.sh`, plain
    and STRICT;
  - std STRICT 1052 / 0 / 5;
  - the DYNIMAGE census 0 on the unit corpus and on std (1057);
  - the ladder: `placeholders=6 concrete=1` on both sides, `errbytes=0`
    (the always-on check is silent on cpplet's own source), and
    `ladder-judge.py` with 0 functions gaining a Placeholder, 0 new
    sites, and body-less called functions 2 → 2;
  - the own-src census (DYNIMAGE and ownership): DYNIMAGE 0, every ownership `bad` count identical to the base (MaterializeInit 7, every other kind 0), `Call` checked 3003 → 3007;
  - the execute rung: 42, 992 s / 3846 MB (base 1104 s / 3828 MB).

  Mutants (`muts2a_r2.py`): 8, of which 5 are KILLED:
  - B1, the statement route without /3.2;
  - B2, the prvalue builder without it;
  - B3, the exact class only;
  - B4, no parenthesised holder;
  - B10, the check firing despite a conversion function.

  The three survivors are explained:
  - B7 (the whole-object copy not marking the siblings covered) is
    equivalent on every reachable shape: automatic, `static` and
    `thread_local` aggregate variables all read 42 under it, because
    the sibling re-emit is skipped by the early return either way.
  - B8 (a braced element accepted) is equivalent: a braced element
    lowers to no class type, so it never matches.
  - B9 (the check never firing) cannot be killed by a healthy compiler;
    under B1 the check fires, as shown above.

**T7d-2a review round 3 (2026-11-17).** Not landable, with one blocker,
fixed here: the always-on class-into-scalar check rejected a valid
program.

- *The blocker.* `fp = [](int x) { return x + 2; };` on a branch that
  never runs (t2a3_lam_untaken) was a compile-time internal error on
  round 2. g++, clang, the base and round 1 all give 42.
  - The store itself was already wrong on the base: an assignment, an
    aggregate member, a member assignment or a mem-initializer from a
    captureless lambda put the closure OBJECT into the pointer slot,
    and the call trapped "indirect call through null fn-ptr"
    (t2a3_lam_b, d, e, f, h; t2a3_probe2x check 50).
  - The check rejected it because cpplet does not declare the
    closure-to-function-pointer conversion as a member, so
    `converts_somehow` answered false.
- *Fix at the root: one funnel.* `apply_user_conversion` is the entry
  every one of those store sites shares, and it now routes a
  pointer-typed destination through `closure_to_fn_ptr_arg`. Its `bool`
  destination already did that, and copy-initialisation and call
  arguments already called that converter. All six probes read 42.
- *The array-element form* (`Fn arr[2] = {[](int x) { … }, sq};`) was
  refused earlier, by the semantics side's list validator ("array
  element cannot be initialized from its initializer list", the base
  too), because `conversion_rank` has no closure arm. Its `element`
  check now gives no verdict for a closure element at a non-class
  parameter (one-sided: unknown, never a rejection), and the lowering
  converts it.
- *The check re-audited.* In valid C++ a class value reaches a scalar or
  pointer slot only through a conversion function. That includes a
  template one, an inherited one, and a closure's implicit conversion
  ([expr.prim.lambda.closure]/8 and /9), which the lowered class does
  not declare.
  - The exemption now also covers every closure, the same reading as
    the semantics side's `class_has_no_conversion_function`. A store
    site that still misses the conversion therefore stays silent
    instead of rejecting a program g++ accepts.
  - Nothing else reaches the slot: an overloaded operator yields its
    own return type before the store, and an enumeration is not a
    class.
- *Tests.* `t7d2a_closure_to_fn_ptr_stores` (42 / 50+; exit 1 on the
  base) covers:
  - the untaken branch;
  - an assignment;
  - an aggregate member;
  - a member assignment;
  - a mem-initializer, plain and braced;
  - copy, direct and braced variable initialisation;
  - a return, plain and braced;
  - array elements;
  - a two-element aggregate;
  - a `bool (*)(int)` assignment;
  - closure → pointer → `bool`.
- *Filed.* #2460: a reference declaration with a braced initializer
  (`int& r{x};`, `const P& cr{d};`, probe t2a3_crefbrace) folds as a
  type plus the expression `&r{x}`, so the reference is never declared
  (pre-existing; a parser issue).

- *Gates* (head vs base 2f0c5e91, on the final binary, each heavy job
  alone under `prlimit --as=10000000000`):
  - harness self-test ok;
  - unit 4220 / 0 / 12 through `cpplet-test` and `run-unit.sh`, STRICT;
  - std STRICT 1052 / 0 / 5;
  - the DYNIMAGE census 0 on unit and std;
  - the ladder: `placeholders=6 concrete=1` on both sides, `errbytes=0`;
  - `ladder-judge.py`: 0 functions gaining a Placeholder, 0 new sites,
    body-less called functions 2 → 2.

  The execute rung was not re-run: the change touches only the check
  and the closure conversion, which the brief exempts.

  Mutants (`muts2a_r3.py`), 3:
  - C1 (the store funnel without the closure arm) is KILLED;
  - C2 (the validator ranking a closure element incompatible) is KILLED;
  - C3 (no closure exemption in the check) survives by design: with the
    funnel converting, no closure reaches a scalar slot.

  C1 and C3 together reproduce round 2's blocker. The untaken and the
  taken assignment both become compile-time internal errors, while C1
  alone gives the base's 42 and runtime trap. So the exemption is what
  keeps a site the funnel misses silent.

**T7d-2a review round 4 (2026-11-17).** Not landable: one blocker, of
round 3's class, and a should-fix. Both are fixed here.

- *The blocker: a generic closure.* `fp = [](auto x) { return x + 1; };`
  on a branch never taken (t2a4_generic_untaken) compiled on g++, clang,
  the base and round 1. Round 3's store route rejected it with "lambda
  conversion has incompatible function pointer type".
  - A generic closure converts through a conversion function TEMPLATE
    ([expr.prim.lambda.closure]/9), whose `operator()` template arguments
    are deduced from the pointer's parameter types.
  - cpplet's lowering has only the `operator()<…>` specialisations the
    program calls. Deducing one from a function-pointer type would need
    an instantiation at lowering time (#2124's shape), which is large.
  - So `closure_to_fn_ptr_arg` DECLINES a closure with no non-template
    `operator()`, and never errors on it. The program compiles, and an
    executed call through the pointer traps "indirect call through null
    fn-ptr", loudly.
  - The decline covers every route, so copy-initialisation and call
    arguments no longer reject a valid generic lambda either (they did
    on the base).
  - The arity-mismatch and wrong-return-type rejections for NON-generic
    closures stay (t2a4_q, t2a4_r).
  - The conversion itself is #1419's, which is commented. The executed
    forms are pinned by `t7d2a_generic_closure_to_fn_ptr`: assignment,
    aggregate member, array element, a deduced `double` return and
    copy-init (42 / 50+; skipped on #1419).
- *A pointer to member function* is not a destination of the closure's
  conversion. Round 3 matched it by the member pointer's function type
  (its first parameter is the object pointer), and `(s.*pm)(1)` then ran
  nothing (t2a4_pmf, t2a4_p). It is declined and reported (below).
- *The closure exemptions narrowed* (the should-fix).
  - The list validator leaves only a POINTER-TO-FUNCTION parameter
    unjudged. A closure in an `int` or `bool` array is diagnosed again
    ("array element cannot be initialized…"), as on the base.
    `t2a4_closure_int` ran silently with 0 on round 3.
  - `verify_class_into_scalar_stores` exempts a closure only at a
    pointer to (non-member) function, or at `bool`. Those are the two
    destinations its conversion reaches.
  - Any other scalar store of a closure is ill-formed, so it is
    reported as the PROGRAM's error: "no viable conversion from a lambda
    to '…' (a closure converts only to a pointer to function, or to
    bool)". It is never an internal error, and it can never fire on a
    valid program.
  - That covers `x = lambda` into `long`, `A a{lambda}` into a `long`
    member, and `pm = lambda`. The base stored 0 or ran nothing,
    silently.
- *Tests:*
  - `t7d2a_generic_closure_untaken` (42): assignment, member assignment,
    aggregate member, array element and copy-init, all on untaken
    branches;
  - `t7d2a_generic_closure_to_fn_ptr` (skipped on #1419);
  - `t7d2a_closure_into_int_diagnosed`, `t7d2a_closure_into_long_diagnosed`
    and `t7d2a_closure_into_member_pointer_diagnosed` (exit 1 with the
    diagnostic; g++ rejects each).

- *Gates* (head vs base 2f0c5e91, on the final binary, each heavy job
  alone under `prlimit --as=10000000000`):
  - harness self-test ok;
  - unit 4224 / 0 / 13 through `cpplet-test` and `run-unit.sh`, STRICT
    (the new skip is the #1419 pin);
  - std STRICT 1052 / 0 / 5;
  - the DYNIMAGE census 0 on unit, std and own-src;
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0);
  - the ladder: `placeholders=6 concrete=1` on both sides, `errbytes=0`;
  - `ladder-judge.py`: 0 functions gaining a Placeholder, 0 new sites,
    body-less called functions 2 → 2;
  - rung p4 at 42 (the change stays within the closure route, the check
    and the list validator's closure arm).

  Mutants (`muts2a_r4.py`): 6, of which 5 are KILLED:
  - D1, a member pointer taken as a destination;
  - D2, a generic closure judged instead of declined;
  - D3, the validator exempting any non-class parameter;
  - D4, the check exempting every closure;
  - D5, a member pointer admitted as a closure destination.

  The survivor, D6 (`bool` dropped from the check's closure
  destinations), is equivalent: `apply_user_conversion`'s `bool` arm
  converts the closure before any store, so the check never sees a
  closure at a `bool` slot.

**T7d-2a review round 5 (2026-11-17).** Not landable, with one blocker,
fixed here: round 4's decline of a generic closure produced a silent
null.

- *The blocker.* A declined generic conversion left a NULL pointer:
  `Fn f = [](auto x) { … }; f == nullptr` (t2a5_generic_silent check 50),
  a call argument tested against null (51), `!arr[0]` (52), and the
  single shapes t2a5_g2, g5, g6. Calling the pointer trapped, but
  comparing or testing it read silently wrong. The base had rejected
  them at compile time.
- *Fix, as decided: the conversion's own TRAP.* The declined conversion
  is lowered as a call to an intrinsic,
  `__cpplet_unsupported_generic_closure_conversion`.
  - There is one bodyless stub per destination pointer type, so the call
    is typed as the pointer and no null value is ever emitted.
  - The interpreter ends the program where the conversion EXECUTES:
    "unsupported: conversion of a generic lambda to a function pointer
    (#1419)". An untaken branch still compiles and runs (42).
  - It covers every site the converter serves: copy-init, assignment,
    call argument, array element, aggregate member (t2a5_g7, null on the
    base too), return, and the casts.
  - `bool b = [](auto x) { … };` (t2a5_g1) is ILL-FORMED: no pointer
    can be deduced from `bool`. It falls out of the same arm as a
    compile-time diagnostic, "no viable conversion from a generic
    lambda to bool".
- *The casts.* `Fn(l)`, `(Fn)l` and `static_cast<Fn>(l)` of a closure
  yielded null on the base (t2a5_u8). Both cast arms now ask the same
  converter as the stores:
  - the static and C-style cast arm routed only a closure WITHOUT the
    conversion to it;
  - the alias functional-cast arm (lower_call.cpp) routed no closure at
    all.
- *The check, made one-sided again.* The first gate run found that
  round 4's closure diagnostic rejected a VALID program:
  - In `v = *it` over a `std::ranges::transform_view<…, lambda>`, the
    iterator's `operator*` is lowered returning the CLOSURE type: its
    `invoke_result_t` is mis-deduced (#2462). The value it yields is the
    right `int`.
  - So did a draft `VarDecl` leg of the check, aimed at `void* p =
    lambda;` (t2a5_v2), on `tests/std/ranges/transform_{direct,pipe}_iterate`
    (`for (int value : view)`).
  - The check now judges only a value whose type its own node fixes: a
    `Construct`, or a read (`LValueToRValue`, or an `ExprBlock`'s result)
    of a `VarRef`, `GlobalRef`, `FieldAccess` or `Subscript`. A call
    result's type is its callee's declared return type, so it is never
    judged.
  - Every shape the check was written for is such a node: round 2's
    `Assign(P.a, VarRef o)`, `x = [](int){…}` (a `Construct`) and
    `A a{lambda}`.
  - The `VarDecl` leg is dropped. `void* p = lambda;` and the mistyped
    `operator*` are filed together as #2462.
  - Pinned by `t7d2a_class_into_scalar_check_skips_call_results` (42;
    g++ 42, round 4 rejected it).
- *Tests:*
  - `t7d2a_generic_closure_conversion_trap_diagnosed`: an executed
    copy-init followed by a comparison, expecting the trap (g++ 42; it
    returns 42 once #1419 lands);
  - `t7d2a_generic_closure_to_bool_diagnosed`;
  - the three casts as check 63 of `t7d2a_closure_to_fn_ptr_stores`;
  - `t7d2a_generic_closure_untaken` stays at 42, and the #1419 skip text
    names the trap.
- *Filed or commented:*
  - #2461, `optional<function<int(int)>> o = lambda` traps "a __lambda_0
    value stored into an object of type std::optional<…>"
    (pre-existing; the two-step form works);
  - #1419 commented with the trap and the `bool` diagnostic.
  - #2462, (a) `void* p = lambda;` and the mistyped
    `transform_view::iterator::operator*` (#1969's family);
  - (b), the functional cast, is fixed above, not filed.

- *Gates* (head vs base 2f0c5e91, on the final binary, each heavy job
  alone under `prlimit --as=10000000000`):
  - harness self-test ok;
  - unit 4227 / 0 / 13 through `cpplet-test` and `run-unit.sh`, STRICT;
  - std STRICT 1052 / 0 / 5. The first run, with the `VarDecl` leg, read
    1050 / 2; that is what found the false positive above;
  - the DYNIMAGE census 0 on unit, std and own-src;
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0);
  - the ladder: `placeholders=6 concrete=1` on both sides, `errbytes=0`;
  - `ladder-judge.py`: 0 functions gaining a Placeholder, 0 new sites,
    body-less called functions 2 → 2;
  - rung p4 at 42.

  Mutants (`muts2a_r5.py`): 7, all KILLED:
  - E1, the declined conversion yielding null (round 4);
  - E2, the intrinsic not trapping;
  - E3, a generic closure to `bool` accepted;
  - E4, the static / C-style cast taking only a refused closure;
  - E5, the alias functional cast restamping;
  - E7, the check judging a call's declared type;
  - E8, the check judging nothing.

**T7d-2b — polymorphic classes without virtual bases in bytes** (planned as T7d-2; it builds on T7d-2a above).

- *Predicate.* `class_repr` admits a dynamic class with no virtual base
  anywhere (and a class holding one by value). A class with a virtual base,
  and every class holding one (the iostreams, a class with an
  `std::ostringstream` member), stays a cell until T7d-3.
- *Vtables.* One allocation per vtable GROUP in the code region, of the
  group's ABI size, created on first need and recorded host-side: address
  point → `{most-derived class, subobject class, offset-to-top, RTTI
  object, entries}`; an entry is a code address — the function's own, or
  a THUNK's: a code allocation of its own whose record says `{function,
  this adjustment, return adjustment}`, so `function_at` keeps answering
  "which function is this address" and a call through a thunk adjusts
  `this` before the call and a covariant pointer / reference after it.
  The group's bytes are not data: a read through a vptr traps like any
  data access to the code region (Q1).
- *The vptr stores* ([class.cdtor]/4). A lowering pass (after the
  prologue and epilogue builders, so synthesised and user ctors / dtors
  alike) inserts `InitVPtrs(this, C)` — a new IR kind — in every
  constructor of a dynamic class after the base-class initialisation and
  before the first member initialiser (the `ctor_inits_slot` boundary of
  the last base), and at the entry of every destructor, before its body.
  The executor writes, at every vptr offset of C's subobjects, the
  address point of C's vtable group for that subobject. Nothing else
  writes a vptr: a class store from an IMAGE (`store_class`,
  `write_image`) of a dynamic class never writes the destination's vptr
  bytes (Q8: a slicing copy `B b = d;` keeps B's vptr, p06); memcpy /
  memmove copy them as bytes. `KEndLifetime` already makes a destroyed
  object's bytes uninitialised, so a virtual call after the destructor
  reads an uninitialised vptr and traps (p13).
- *Reading the dynamic type.* One routine, `dynamic_of(address, static
  class)`: read the pointer at the static class's `vptr_offset`, require it
  to be an address point of a recorded group (else trap "an object whose
  vptr names no vtable": raw storage, a forged or stale object), answer the
  record. `dynamic_class_of` (the #1052 predicate) gets this byte arm next
  to its cell arm, which serves the virtual-base classes until T7d-3 (Q3).
  Consumers: `KVCallThis` (the entry at the callee's ABI slot, through the
  static class's subobject vtable; `this` = the receiver adjusted by the
  thunk), the member-pointer call, `KTypeId` (the record's RTTI object;
  `typeid(*p)` of a null `p` THROWS `std::bad_typeid`, [expr.typeid]/3,
  p09), `KDynCast` (offset-to-top → the most-derived object; then the ABI's
  search: the unique public target subobject reachable from the source
  subobject, else the unique public one in the complete object, both by
  layout offsets — p07; a failed reference cast throws a CONSTRUCTED
  `std::bad_cast`, its constructor run, so its vptr is set), `KDelete`
  (the deleting destructor of the dynamic class at the most-derived
  address = the allocation's base, [expr.delete]/3; the class-scope
  `operator delete` looked up in the dynamic class, [class.free]/4).
- *RTTI objects* (Q5). One sealed static block per type on first
  `typeid`, laid out by `CXXABI::type_info_model()` (Itanium: the vptr,
  then the name pointer; `sizeof` from the ABI, i386 included), its vptr
  std::type_info's own vtable. std/typeinfo declares exactly that member
  (`const char* __name`); the executor checks the class's SHAPE against
  the model once (one data member, a `const char*`, at the model's
  offset, of the model's size) and refuses a mismatch loudly, never
  reading a member by name. `before` / `hash_code` derive from the name
  (`__id` deleted); `operator==` stays address identity (one object per
  type). `typeinfo_cell` goes.
- *Exceptions.* A polymorphic exception object is an `Exception` block by
  the predicate (T7c-2c r1's mechanism); `throw r` with `r` a `B&` to a `D`
  copy-constructs a `B` (the static type, p18) whose vptr is B's. p04's
  address stability falls out of the in-place build.
- *The bridges, narrowed again.* Overlays and proxies serve only the
  virtual-base classes (and the classes holding one); the bridge-pinning
  tests (the T7c-2c family-5 list) move to a class with a virtual base.
- *Red → green.* `target_t7d2_vptr_bytes` (p01 / p15: the vptr at
  `vptr_offset` — non-null, equal for two objects of one class, different
  for a derived class, the members after it at the ABI's offsets; a
  secondary base's own vptr under MI), `t7d2_construction_dispatch`
  (p02 made observable: the vptr bytes read inside B's ctor as a base of
  D equal a complete B's and differ from D's, and the virtual calls),
  `t7d2_exception_object_in_place` (p04, a `throw` of every polymorphic
  shape: prvalue, lvalue of the derived type, through a base reference),
  `t7d2_multiple_inheritance_thunks` (p07, p12: a secondary base's
  address, a `this`-adjusting override, `delete` through it),
  `t7d2_covariant_return_adjusted` (p08 at a non-zero base),
  `t7d2_slicing_keeps_vptr` (p06 and the assignment form),
  `t7d2_typeid_dynamic` (p09 incl. `std::bad_typeid`), `t7d2_dynamic_
  cast_bytes` (down, cross under MI, `void*`, failure, `bad_cast` by
  reference); `_diagnosed`: a virtual call after the destructor (p13), on
  raw storage, through bytes that name no vtable, a read through the vptr
  (`((void**)vptr)[0]`), `delete` through a base without a virtual
  destructor at a different dynamic type.
- *Risks.* (i) The whole program again: std::function, std::any,
  shared_ptr, every exception, `error_category`, cpplet's own
  `CXXABI` / backend classes under self-interpretation — the rungs. (ii)
  Every image store of a dynamic class must keep the destination's vptr:
  a missed path is a silent wrong dispatch, so `store_class` of a dynamic
  class outside an in-place construction is an internal error, not a
  copy. (iii) The mixed period: a byte-class `this` and a cell `this` run
  the same member functions, and `InitVPtrs` on a cell subobject (a
  polymorphic base of a virtual-base cell class) must be a no-op, not a
  trap. (iv) Constant evaluation runs the same executor: a `constexpr`
  polymorphic object (C++20 virtual calls, `dynamic_cast` and `typeid` in
  constant expressions) builds its vtables in that machine's memory, and a
  vptr must never cross from a sub-Machine into another's memory (the
  vtable records are per `GuestMemory`). (v) Performance: a virtual call
  now decodes a pointer and looks up a record (callgrind on a
  dispatch-heavy loop, base vs head).

**T7d-2b plan refresh (2026-11-17, at 3314e3c5, before any code).** The
T7d-2b paragraph above stands; this records what T7d-1 and T7d-2a left
for it, the measured fallout, the stages, and the defaults taken where the
decisions above leave a detail open. No question here is a fork for the
user: Q1 (a), Q2 (a), Q3 (a), Q5 (a) and Q8 (a) decide the design.

- *What is already there.*
  - `Class::abi_vtables` (the `CXXABI::vtable_layout` group, built at
    the end of lowering) and `virtual_member_callee`, which resolves a
    Virtual member pointer through the dynamic class's group (T7d-1).
  - Every construction of a dynamic class is a constructor call, and
    every holder of one is copied memberwise. The DYNIMAGE census reads
    0 on unit, std and own-src (T7d-2a). So the lowering already gives
    `InitVPtrs` one place to sit in every constructor, and Q8 nothing
    to break.
  - `VTableEntry` has no adjustments yet: T7d-1 declared them "with
    their consumer, the dispatch of T7d-2".
- *Measured fallout.* A probe build that widens only `class_repr`
  (admitting a dynamic class with no virtual base anywhere;
  run/local/2300-t7d2b/probe-unit.log) fails 105 of 4240 unit tests
  (84 at ea63361f):
  - 54 are "virtual-call: null receiver" (dispatch has no byte arm);
  - 10 are the Virtual member-pointer call's "internal: … on an object
    in bytes" refusal;
  - 6 are delete through a base;
  - the rest are goldens that pin a bridge or a T7d-1 refusal;
  - 5 return a wrong value silently: `class_operator_delete_dynamic`,
    `heap_delete_recycles_block`, `heap_free_size_class_reuse`,
    `t7a_ub_overlay_nontrivial_write_diagnosed` and
    `t7b_cell_proxy_release`. Each pins a bridge, and they move to a
    virtual-base class, as planned.
- *Stages* (local commits, each green on unit plain and STRICT before it
  is committed):
  1. **ABI and IR, no behaviour change.**
     - `VTableEntry` gains `this_adjustment` (the non-virtual offset
       from the entry's subobject to the overrider's class subobject)
       and `return_adjustment` (the covariant base offset, non-virtual
       only; a virtual one is T7d-3 and refused).
     - `CXXABI::type_info_model()` gives the vptr and name-pointer
       offsets, size and alignment, from the target.
     - The IR kind `InitVPtrs(this, C)` is inserted by one lowering
       pass in every constructor of a dynamic class at the base / member
       boundary (`ctor_inits_slot`), and at destructor entry. The
       executor treats it as a no-op on a cell.
     - A dump golden for the pass; the target oracle for the
       adjustments (a corpus file that prints `(char*)static_cast<B*>(d)
       - (char*)d` and a covariant return's offset, under g++ and clang
       at -m64 and -m32).
  2. **The byte path.** These cannot be split, because the predicate
     only widens once every reader of the dynamic type has a byte arm:
     - `class_repr` admits a dynamic class with no virtual base;
     - vtable-group records and thunks in the code region;
     - `InitVPtrs` stores;
     - `dynamic_of`;
     - dispatch, the member-pointer call, `typeid` (RTTI objects,
       std/typeinfo's `__name`), `dynamic_cast` and virtual `delete`;
     - `bad_cast` / `bad_typeid` constructed;
     - the Q8 executor check;
     - the #2453 check;
     - the bridges narrowed, with their tests moved;
     - `t7d2b_inplace_element_construction` un-skipped.
  3. **Red → green tests and docs**, the list in the T7d-2b paragraph
     above, plus t2a_elide2's dynamic shapes (placement into bytes,
     `new T(make())`: `this` stable).
- *Defaults taken* (none changes a decision above):
  - **The one predicate.** `GuestMemory::class_repr` stays the single
    bytes-or-cells decider. Every byte-only entry (the `InitVPtrs` byte
    arm, `dynamic_of`, the thunk call) traps "internal: a class with a
    virtual base on the byte path (T7d-3)" if a class with virtual
    subobjects reaches it, so the T7d-3 boundary is loud.
  - **#2453.** `dynamic_of(address, static class)` requires the vptr's
    record to be a vtable of a group whose subobject class is the static
    class, or has it on its PRIMARY chain (the primary vtable serves its
    whole primary chain). Anything else traps "a `T` access to storage
    holding a `U`". A never-constructed object's vptr bytes are
    uninitialised, so it traps by the init bits. A destroyed object's
    bytes are made uninitialised by `KEndLifetime`, so it traps the same
    way.
  - **Destruction.** `InitVPtrs` at destructor entry stores the
    destructor class's vtables, so [class.cdtor]/4 dispatch during
    destruction is the base's, as the standard requires.
  - **Q8 in the executor.** `store_class` / `write_image` of a dynamic
    class's WHOLE object outside a constructing lend is an internal
    error. A base-subobject or member image (slicing, `B b = d`)
    never writes the destination's vptr bytes. memcpy and memmove copy
    them as bytes.
  - **RTTI.** One sealed static block per type, created on first
    `typeid`, laid out by `type_info_model()`, its vptr std::type_info's
    group; the name is a sealed string block. std/typeinfo declares
    `const char* __name` only. `before` and `hash_code` are computed in
    the guest from the name (a `strcmp` and an FNV hash), with no
    intrinsic and no field read by name. The executor shape-checks the
    class once against the model.
  - **Performance.** A virtual call decodes the vptr and looks up one
    record (a flat hash map keyed by address point, per `GuestMemory`).
    Callgrind on the virtual-call bench against the base is a gate, and
    a regression over 5 % gets a per-record entry cache before landing.
- *Risks* as in the T7d-2b paragraph above. The rungs are where they
  show; every stage runs p1–p7 before its commit, and stage 2 the full
  rung set.

**T7d-2b as landed (2026-11-17).** As planned in the refresh above, in
three local stages. Stage 1 added the ABI pieces and the IR node, with
no change in behaviour. Stage 2 is the byte path. Stage 3 is the tests
and these notes. Details and deviations:

- *Stage 1.*
  - `VTableEntry` gains the thunk's `this_adjustment` and
    `return_adjustment`, each with a `*_virtual` flag for a path through
    a virtual base. The `this` adjustment is the overrider's class
    subobject minus the vtable's, from the builder's subobject graph.
  - The covariant return offset is the IR's: `return_needs_adjustment`
    reports the offset it already computed, carried on
    `VirtualFunctionShape::Overridden`.
  - `CXXABI::type_info_model()` (Itanium 2.9.4) takes its sizes from the
    target's data pointer.
  - `IrKind::InitVPtrs(this)` of class C is inserted by
    `Lowerer::insert_vptr_stores` in every constructor of a dynamic
    class, after the last base-subobject statement (read off the
    `ctor_inits_slot` stamps), and at every destructor's entry. A
    delegating constructor gets none. It runs before the unwind ladder,
    which regroups the stamped statements.
- *The predicate.* `class_repr` admits a dynamic class with no virtual
  base and a valid vtable group. A virtual-base class, and every class
  holding one, stays a cell.
- *Vtables and thunks* (`GuestMemory::vtable_group`, `vtable_at`,
  `thunk_at`). There is one code allocation per group, of the ABI's size.
  Each address point has a record: complete class, subobject class,
  offset, entries. An entry is the overrider's own code address when it
  needs no adjustment, else a thunk: its own code allocation whose record
  holds the function, the entry kind and the two adjustments.
- *The vptr.*
  - Its bytes are a pointer-width unsigned integer, the address point,
    with no provenance. The record is the authority, memcpy copies the
    bytes, and a read through it reaches the code region and traps
    ("read of a function's code").
  - `InitVPtrs`'s byte arm writes one per vtable of the group.
  - Q8 is enforced twice:
    - `store_class` of an object that carries a vptr (its own or a
      member's) is an internal error unless the image is the object built
      in place onto itself;
    - a lent `Construct` stamps `ObjectImage::built_at` for such classes.
- *The dynamic type* (`Machine::dynamic_of`). It reads the static class's
  vptr and traps on each of these:
  - uninitialised bytes (never constructed; destroyed — `KEndLifetime`);
  - a value naming no vtable;
  - a record whose subobject class neither is the static class nor has it
    on its primary chain: storage holding another type, #2453.

  Its consumers:
  - `KVCallThis`'s byte arm: the entry at `virtual_member_offset` of the
    callee, the thunk's `this` adjustment, and a `KRetAdjust`
    continuation for a covariant return;
  - the Virtual member-pointer call: the entry kind comes from the ABI
    table, because a destructor's plain entry has no thunk record;
  - `typeid`;
  - `dynamic_cast` ([expr.dynamic.cast]/8 over the layout: offset-to-top,
    then the downcast that contains the source publicly, else the cross
    cast to the unique public target);
  - `delete` through a base with a virtual destructor (the most-derived
    address and class, then the existing flow, whose class-scope
    `operator delete` lookup is the dynamic class's).
- *RTTI.* There is one sealed `Literal` block per type spelling, laid
  out by the model, its vptr std::type_info's group and its name a
  sealed string. std/typeinfo declares only `const char* __name`. The
  executor checks the class's shape (vptr offset, size, one own data
  member, a pointer to `char` at the model's name offset) and never reads
  a member by name. `before` (lexicographic) and `hash_code` (FNV-1a) are
  computed in the guest from the name. `typeinfo_cell` has no caller
  left; it goes with T7d-4's cell code.
- *The lowering.*
  - A failed reference `dynamic_cast` and `typeid(*p)` of a null `p`
    throw a CONSTRUCTED std::bad_cast / std::bad_typeid
    (`throw_default_constructed`, a `Throw` around the class's default
    construction). The executor evaluates it, cells and bytes alike.
  - `typeid(*p)` hands TypeId the pointer, so a null one reaches it.
  - The reference `dynamic_cast` operand is bound as the SOURCE class:
    it was bound as the target, which hid the static class the vptr is
    read through.
- *The T7d-3 boundary*, loud.
  - Every byte-only entry refuses a class with virtual subobjects
    ("internal: … whose class has a virtual base … #2300 T7d-3's").
  - A thunk whose adjustment crosses a virtual base is refused
    ("internal: … a covariant return adjustment crosses a virtual base
    … #2300 T7d-3"). That arises for valid code: a covariant return to
    a base reached through a virtual base, pinned by
    `t7d2b_covariant_virtual_base_return_t7d3_diagnosed`, which returns
    42 once T7d-3 lands.
  - A byte-class pointer INTO a host cell placed in byte storage (the
    base of a placed virtual-base object) takes the cell path
    (`byte_object`, `cellify_this`, `cell_of_receiver`) for a virtual
    call, `typeid` and `dynamic_cast`. Such a `dynamic_cast` answers a
    byte address: the placed object's start plus the target's offset.
    The mutants found that this path had no test until
    `t7d2b_placed_vbase_object_through_byte_base`.
- *Deviation: two placed-object UB shapes are not caught in bytes.*
  `t7d1_ub_placed_object_reinterpret_base_diagnosed` turns a pointer to
  B2-in-DD into a `B1*`, converts it to `A*` (zero offset, no node) and
  calls through `&A::f`. In bytes the object reached IS an `A` (B2's
  base), so nothing at the call is wrong. Native compilers return 1, and
  the earlier undefined cast leaves no trace in the pointer. That test
  and its sibling now pin the cell path with a virtual-base `B1` / `DD`.
  Their byte twin, `t7d2b_ub_wrong_base_virtual_call_diagnosed`, uses
  the shape bytes do catch: a virtual call through the wrong `B1*`,
  which #2453's primary-chain check refuses.
- *The bridge pins* (four of the five silent tests of the probe, and
  the cell messages) now use a class with an empty virtual base, so each
  still pins the cell path that serves T7d-3's classes. Each has a byte
  twin among the new tests. The fifth, `class_operator_delete_dynamic`,
  was not moved: it passes unchanged in bytes (corrected in review r1).
- *Tests.*
  - `target_t7d2b_vptr_bytes`;
  - `t7d2b_construction_dispatch`;
  - `t7d2b_multiple_inheritance_thunks`;
  - `t7d2b_covariant_return_adjusted`, also through a member pointer;
  - `t7d2b_slicing_keeps_vptr`;
  - `t7d2b_typeid_dynamic`, with `bad_typeid` and [class.cdtor]/5;
  - `t7d2b_dynamic_cast_bytes`: down, cross, `void*`, failure, private,
    diamond, `bad_cast`;
  - `t7d2b_exception_object_in_place`;
  - `t7d2b_polymorphic_heap_bytes`, the byte twin of the heap and proxy
    pins;
  - `t7d2b_virtual_member_pointer_repeated_base` and its `_convert`
    twin: valid programs the cell model refused;
  - eight `_diagnosed` tests: a call after the destructor, on raw
    storage, through overwritten bytes, through reused storage, a read
    through the vptr, the wrong base, delete without a virtual
    destructor, and the T7d-3 refusal;
  - `t7d2b_inplace_element_construction`, un-skipped (42).
  - Probes: p01, p04, p07, p09, p10 and p15 read 42 (base: a trap or
    50); p13 (a call after the destructor) traps; p03 (a cross cast
    through a virtual base) stays T7d-3's.
- *Filed.* #2463: `*p != typeid(B)` is true for equal objects (a
  rewritten `!=` against a typeid operand, pre-existing).

- *Gates* (the final binary of 62c4e7c6 vs base 3314e3c5; each heavy job
  alone under `prlimit --as=10000000000`):
  - harness self-test ok;
  - unit 4249 / 0 / 12 in all four modes (`cpplet-test` and
    `run-unit.sh`, plain and STRICT);
  - std STRICT 1052 / 0 / 5 (std/typeinfo changed: the full suite);
  - the DYNIMAGE census 0 on unit, std and own-src;
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0);
  - the ladder: `placeholders=6 concrete=1` on both sides, `errbytes=0`;
    `ladder-judge.py`: 0 functions gaining a Placeholder, 0 new sites,
    body-less called functions 2 → 2;
  - `target-oracle.sh` ok;
  - the sweep 213 / 214 clean, and `named_character_table_data.cpp`,
    over the 45 s wall, clean alone (49 s);
  - the ratchet 0;
  - every rung at 42: p1–p7; parser 371 s; tparser 383 s; scopes 640 s;
    resolve 649 s; instantiate 580 s; lower 848 s; execute 956 s;
    driver 1433 s.
  - Callgrind against the base: the virtual-call bench 2.606 G Ir vs
    2.509 G (+3.85 %, inside the 5 % budget: a virtual call decodes the
    vptr and looks up its record); member-heavy 11.071 G vs 10.925 G
    (+1.33 %); container-heavy 21.573 G vs 21.551 G (+0.10 %). On
    24d7f065, before stage 3's change to two cell branches, the same
    benches read +3.1 %, +0.49 % and +0.01 %.

  Mutants (`muts2b.py`): 18, of which 16 are KILLED:
  - M1, no vptr stores;
  - M2, no #2453 check;
  - M3, no uninitialised-vptr check;
  - M4, the thunk's `this` ignored;
  - M5, no covariant adjustment;
  - M6, delete ignoring the dynamic type;
  - M7, no cross cast;
  - M8, base access ignored;
  - M9, `typeid` static;
  - M10, the ABI's `this` adjustment zero;
  - M11, InitVPtrs before the bases;
  - M12, none at a destructor;
  - M13, a virtual-base class in bytes;
  - M14, a virtual thunk run unadjusted;
  - M15, no constructed `bad_cast`;
  - M17, a placed cell's byte base not cellified: it survived the first
    run, found the untested mixed-period path, and stage 3 fixed and
    pinned it.

  Two survive, and neither can be killed by a healthy build:
  - M16 (the RTTI shape check accepting anything) guards a std/typeinfo
    declaration that disagrees with the ABI's model;
  - M18 (Q8's store check removed) is the net under the lowering's
    construction discipline, whose census reads 0.

**T7d-2b review round 1 (2026-11-17).** The round found three blockers
on bc0abad8. Each is fixed at its root.

- *B1: a holder of a polymorphic object, as a prvalue.* Q8 (a class store
  of a vptr carrier must be a construction) refused aggregates, closures
  and arrays that HOLD a polymorphic object by value: `S1 s = mk();`,
  `take(S1())`, `b = S1{}`, a lambda capturing an `E` by copy, `Report
  r{e, 3}` in a handler, `std::variant<D, E>` assignment. The assembled
  value is a `ValueList`, not an image, and the check asked only for an
  image's `built_at`.
  - `vptr_parts_in_place` (cps_interp.cpp) states what makes such a store
    a construction: every part that carries a vptr was built at its own
    slot (an image whose `built_at` is that slot), recursively through
    fields and array elements. `store_class` asks it.
  - Two producers were not lent their slot.
    - The value-initialised `T()` tail of `assemble_construct` re-imaged
      a lent aggregate without `built_at`; it now stamps it when the
      parts are in place.
    - `has_producer` (result_lend.cpp) did not count a default member
      initializer that is a constructor call (`E e{};`), so `b[0] =
      S1{}` was not lent its destination.
  - The DYNIMAGE census counts the same thing statically
    (`part_not_in_place`, lower_byval.cpp): a store of a holder is
    counted under `Aggregate-part` unless every vptr-holding part is a
    producer's result. That covers listed elements, default member
    initializers and trailing array elements. The holder shapes it used
    to report as `Return-image` (NSDMI-built, so in place) are no longer
    counted.
  - Tests: `t7d2b_polymorphic_holder_prvalues` (every shape the round
    named, plus nested NSDMIs, a non-aggregate holder, structured
    bindings and thrown holders) and its `_std` twin (an exception
    object copied into an aggregate and a closure, `variant`,
    `optional`).
- *B2: `std::vector<T>` of a polymorphic T without a default
  constructor.* std::allocator was `new T[n]`, which default-constructs
  every element. The #1144 bridge zero-filled the storage of a class
  without a default constructor, and every container destroyed slots it
  never constructed. In bytes the destructor's vptr read named no vtable.
  - `::operator new(n)` is callable now (#767). The operator-name rule
    gives an explicitly called `operator new` / `operator delete`, and a
    `::`-qualified free operator, #655's NameRef spelling. That works in
    every expression position: an initializer, an argument, a statement
    head, after `if (…)` / `else`. The prefold's pin agrees. The array
    forms are filed as `operator new[]` / `operator delete[]`; they
    shared the scalar forms' symbol.
  - The executor serves a call of the bodiless global functions std/new
    declares (`global_allocation_function`) with a block of a new kind,
    `OperatorNew` / `OperatorNewArray`. The block is raw storage: no
    object, no type. Release checks five things, each a loud trap:
    - the form;
    - the base address;
    - the size of a sized delete ([new.delete.single]/11);
    - the alignment;
    - that a delete-expression is not used on it.
  - std/memory: `allocate` is `::operator new(n * sizeof(T))`. It uses
    the aligned form for an over-aligned T and throws
    `bad_array_new_length` on overflow. `deallocate` is the matching
    sized `::operator delete`. `allocator_traits::construct` is a plain
    placement; it no longer destroys first.
  - std/vector and std/deque destroy exactly their live elements, and
    `_reset_cell` is gone. An insertion constructs the slots past the
    old end and move-assigns only live ones (`_open_gap` / `_put`).
    Deque's chunks come from `allocator_traits::allocate`, which retires
    CB-118's departure. `unordered_set`'s `erase_if` no longer builds a
    `new Key[n]` buffer.
  - `new T[n]` of a class with no usable default constructor is a
    compile-time error ([expr.new]/24, [class.default.ctor]).
    - It is one-sided through `class_lacks_default_ctor`, now shared from
      callable_select and also asked by the executor.
    - It is skipped for placement forms and for a braced list that covers
      a constant count.
    - It is reported only for a body the program uses (a new
      `Module::deferred_error_sites`, reported after
      `drop_unreferenced_instance_bodies` like the class-into-scalar
      check).
    - The executor's zero-fill bridge for arrays is a loud internal trap
      now. The single-object arm stays for std/list's sentinel (#1144).
  - `tests/std/vector/converting_elem_ownership` is un-skipped (#1144).
  - Tests:
    - `t7d2b_vector_raw_storage` and `t7d2b_deque_raw_storage`: every
      mutator, lifetimes balanced, an over-aligned element;
    - `t7d2b_global_operator_new_delete`;
    - three `_diagnosed` traps: a wrong sized delete, a form mismatch, a
      delete-expression on raw storage;
    - `t7d2b_new_array_no_default_ctor_diagnosed`.
- *B3: `shared_ptr<B> s = shared_ptr<M>` with `B` a non-primary base.*
  std/memory had no converting members, so the lowering copied the
  `shared_ptr<M>` bits into the `shared_ptr<B>`.
  - shared_ptr gained its converting copy and move constructors and
    assignments, and the converting `explicit shared_ptr(const
    weak_ptr<Y>&)`. weak_ptr gained its converting constructors (from
    `shared_ptr<Y>`, and from `weak_ptr<Y>` through `lock()`) and
    assignments. All of them are constrained on `is_convertible_v<Y*,
    T*>`. The stored pointer is converted (adjusted); the control block
    is shared.
  - The ill-formed program is now diagnosed. Initialising or assigning a
    class object from an object of an UNRELATED class lowered to a copy
    of its bits. The always-on one-sided walk of lower_byval.cpp reports
    it as "no viable conversion". It is one-sided:
    - both types are certain;
    - neither class derives from the other;
    - the source has no conversion function;
    - the destination has no constructor template.
  - Tests: `t7d2b_shared_ptr_converting` and
    `t7d2b_unrelated_class_init_diagnosed`.
- *Should-fix.* The "bridge pins" paragraph above said five tests
  moved. Four did; the fifth, `class_operator_delete_dynamic`, passes
  unchanged in bytes.
- *Filed.*
  - #2464: `S1 a[2] = {};` leaves the elements unconstructed;
  - #2465: a defined pure virtual, called virtually during construction,
    runs its body;
  - #2466: storage reuse without `std::launder` is not caught;
  - #2467: `std::variant` `in_place_type` self-recursion in `tget`;
  - #2468: no limit on guest call depth (an unbounded recursion exhausts
    host memory);
  - #2469: the global allocation functions are not implicitly declared
    without `<new>`.
  - Comments on #2463 (`*p == typeid(B)` is false), #2246 (`new D[n]`
    drops a defaulted constructor's arguments), #1865 (the
    injected-class-name statement form met in shared_ptr), #767, #1144
    and #1378.

- *Gates* (the final binary of the round vs base 3314e3c5; each heavy job
  alone under `prlimit --as=10000000000`):
  - harness self-test ok;
  - unit 4260 / 0 / 12 in all four modes;
  - std STRICT 1053 / 0 / 4 (the #1144 skip lifted);
  - the DYNIMAGE census on own-src 0. On std it reads 0. On unit, three
    files are non-zero:
    - `t7d2b_new_array_no_default_ctor_diagnosed`, a rejected program;
    - the vector and deque raw-storage tests. Their sites sit in
      [temp.inst]/3-dead bodies: `construct<N>()`, `deque(n)` and
      `resize(n)` for an `N` without a default constructor, which the
      program never calls and the driver drops.
    - One census imprecision was found: a FULLY covered braced array new
      of such a class (`new N[2]{N(1), N(2)}`, valid, runs 42) counts as
      `New-no-ctor`. Its `New` carries no element constructor because
      the element stores construct.
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0);
  - the ladder plus judge: concrete Placeholders 1 / 1, no function
    gaining; view 1n 2 / 2. The replaceable allocation functions the
    executor serves are not dropped bodies
    (`is_executor_served_allocation_fn`).
  - the target oracle ok;
  - the sweep 213 clean plus `named_character_table_data`, which timed
    out in the sweep and is clean alone (55 s, 0 Placeholders);
  - the untyped ratchet 0;
  - every rung, p1–p7 through `execute` and `driver`, 42;
  - callgrind vs the base: members +1.36 %, classes +1.20 %, vcalls
    +3.88 %;
  - mutants: 17 of 17 killed (`run/local/2300-t7d/muts_r1.py`), the new
    routes of B1, B2 and B3 each with its killing test.

**T7d-2b review round 2 (2026-11-18).** One blocker and a set of
should-fixes, all fixed at the root.

- *R2-B1: `new X[n]` rejected a valid program.* `class_lacks_default_ctor`
  counted a default constructor as user-provided only when it was defined
  in the class with a body. So `struct Y { M m; Y(); }; Y::Y() : m(6) {}`
  read as lacking one, and `new Y[2]` was an error. Now a default
  constructor that is user-declared and not defaulted on its first
  declaration is user-provided wherever its definition lives
  ([dcl.fct.def.default]/5). That includes an out-of-line `= default`.
  Only an implicit constructor, or one defaulted on its first
  declaration, gets the subobject scan. All three callers ask this one
  predicate: the lowering's `new T[n]` error, the executor's array trap,
  and the single-object bridge.
  - Tests: `t7d2b_new_array_user_provided_default_ctor` (defined out of
    line, `= default` out of line, defaulted in class; with a member that
    has no default constructor, a reference member, and plain) and
    `t7d2b_new_array_defaulted_deleted_diagnosed` (the deleted
    in-class-defaulted cases are still errors).
  - A reference member's default member initializer stores the
    referent's value instead of binding it, on every route (#2470,
    pre-existing).
- *Allocation-function pairing.* A new-expression obtains storage from
  the allocation function it selects. The matching delete-expression
  calls the matching deallocation function ([expr.new]/9,
  [expr.delete]/10); when the class declares none, both are the global
  ones. Three cases followed from that and were false traps:
  - storage a class `operator new` got from `::operator new`, deleted
    with no class `operator delete`, is released by the global one;
  - a class `operator delete` that forwards to `::operator delete`
    releases a plain new-expression's block;
  - an object placed into `::operator new` storage may be ended by
    `delete`, including a class still held as cells.
  Round 1's `t7d2b_ub_delete_expression_on_raw_storage_diagnosed` had
  asserted UB on that last, valid shape. It is replaced by
  `t7d2b_allocation_function_pairing` and a real mismatch,
  `t7d2b_ub_delete_expression_form_mismatch_diagnosed`: `operator
  new[]` storage released by a scalar delete.
- *An array captured by copy* now initializes its closure field element
  by element ([expr.prim.lambda.capture]/15). Each element goes through
  the ownership funnel: a class element is copy-constructed in its slot,
  a scalar is read. The field used to receive the decayed outer array.
  For a polymorphic element that was a Q8 image store; for a scalar
  array the executor refused it (pre-existing).
  - Test: `t7d2b_lambda_array_capture`.
- *The containers of round 1.*
  - std/vector: a relocation that throws destroys what it built
    (including an element `emplace_back` already placed in the new
    storage), frees the new storage and rethrows; the vector is
    unchanged.
  - std/vector: `emplace` / `emplace_back` build the element before the
    shift or the reallocation, so an argument that names an element is
    still valid (#332's aliasing hole, which the old code documented as
    a known gap).
  - std/deque: a throwing `emplace_front` / `push_front` undoes its
    front step ([deque.modifiers]/2).
  - std/deque: the range constructor exists. Without it, `deque(first,
    last)` fell to a parenthesized aggregate initialization of the
    private members (#882), and the next `push_front` read garbage.
  - shared_ptr adopts a `unique_ptr<Y, D>&&` ([util.smartptr.shared.const]
    /32). Only the default deleter is supported; any other deleter is a
    `throw 0` stub (#1752). Without the constructor, the unique_ptr's
    bits were stored in the shared_ptr. The "no viable conversion" check
    does not judge call results, which is why it stayed silent there
    (#2462).
  - Tests: `t7d2b_container_exception_safety` and
    `t7d2b_shared_ptr_from_unique`.
- *The DYNIMAGE census.* The driver now reports it after
  `drop_unreferenced_instance_bodies` (`report_dynamic_constructions`),
  so a body [temp.inst]/3 never instantiates is no longer counted (for
  example `construct<N>()` for an `N` without a default constructor). A
  braced array new that covers a constant count is not `New-no-ctor`.
  Unit reads 0 except in rejected programs; std and own-src read 0.
- *Filed and commented.*
  - Filed: #2470 (the reference default member initializer), #2471
    (`new (std::nothrow)` yields null), #2472 (qualified and address-taken
    operator-function names), #2473 (`a.operator<(b)` beside a defaulted
    `<=>` reported ambiguous), #2474 (conversion functions at an array
    element, to a derived reference, and `reference_wrapper` to `T&`),
    #2475 (the `*_pointer_cast` stubs).
  - Commented: #2419 (a replaced global `operator new` is ignored by
    new-expressions while explicit calls now use it), #767 (class-template
    `operator new`, class `operator new[]`), #1434, #2011 (`optional<int>`
    to `optional<long>`), #882 (the deque shape).

- *Gates* (the final binary of round 2 vs base 3314e3c5; each heavy job
  alone under `prlimit --as=10000000000`):
  - harness self-test ok;
  - unit 4266 / 0 / 12 in all four modes;
  - std STRICT 1053 / 0 / 4;
  - the DYNIMAGE census: own-src 0, std 0; unit 0 except in a rejected
    program, `t7d2b_new_array_no_default_ctor_diagnosed`;
  - the ownership census: every `bad` count identical to the base
    (MaterializeInit 7, every other kind 0);
  - the ladder plus judge: concrete Placeholders 1 / 1, no function
    gaining; view 1n 2 / 2;
  - the target oracle ok;
  - the sweep: 213 TUs clean, plus `named_character_table_data`, which
    timed out in the sweep and is clean alone (61 s);
  - the untyped ratchet 0;
  - every rung, p1–p7 through `execute` and `driver`, 42;
  - callgrind vs the base: members +1.51 %, classes +1.47 %, vcalls
    +4.00 %;
  - mutants: 25 of 25 killed (`run/local/2300-t7d/muts_r2.py`: round 1's
    routes, with R5 and R7 retargeted, plus S1–S8 for round 2's).

**T7d-3 — virtual bases in bytes.**

- *ABI.* `VTableLayout` gains the vbase-offset and vcall-offset
  components (2.5.2) and the construction vtable groups of a class's
  proper base subobjects that have virtual bases (2.6: the components a
  base-in-derived vtable needs while that base's ctor / dtor runs).
- *Lowering.* `base_adjust` stops refusing a path through a virtual base:
  such a path is a `Convert` with a new mode (the static offset to the
  subobject holding the virtual base, then the vbase offset READ from
  that subobject's vtable, then the static remainder), on every edge it
  already covers — and, new, a `FieldAccess` of a member that lives in a
  virtual base (p11: `a.v` on an `A&` becomes the member of the converted
  `V` glvalue) and a member call's `this`. A complete object of known
  class still takes the static offset (the layout's `vbases`), as an
  optimisation the executor's check confirms. Ladder and census move:
  ladder-judge.
- *The executor.* One run-time conversion, `upcast(address, from, to)`:
  the static steps by layout, a virtual step by the vbase offset of the
  object's current vtable — the routine the new `Convert`, a handler
  `catch (V*)` of a thrown `D*`, `dynamic_cast` through a virtual base and
  a covariant return through one share. The construction context (Q4): a
  `ctor_subobject_call` passes the caller's complete class and object
  address to the callee's activation, and that ctor's / dtor's
  `InitVPtrs` stores the construction vtable of (this base, in that
  complete class) — no stack scan, no `this_cls`.
- *Predicate.* `class_repr` admits every class with a valid layout. The
  iostreams, std::fstream, cpplet's diagnostic streams move to bytes.
- *Red → green.* `t7d3_dynamic_cast_virtual_base` (p03: cross cast, down
  cast, `void*`, a repeated non-virtual base beside a virtual one —
  ambiguity is a null), `target_t7d3_construction_vtable` (p14 made
  observable: inside `A()` as a base of `D` the vptr bytes differ from a
  complete `A`'s and the vbase member read through it is D's, as g++ and
  clang lay it out), `t7d3_virtual_base_member_access` (p11 through
  pointers, references, `this`, a member function of the virtual base),
  `t7d3_virtual_base_handler` (`catch (V*)` / `catch (V&)` of a `D`),
  `t7d3_iostream_bytes` (an `ostringstream` as a member, a `char*` view of
  `std::cout`'s object); #2415's `t7c2_member_pointer_diamond_cell` loses
  its `.skip`.
- *Risks.* The edge set of the virtual step is base_adjust's whole edge
  set plus member access; a missed edge is the static offset of the wrong
  complete class — silent — so the executor's `check_relabel` net gains
  the virtual case (a byte pointer whose class has a virtual base,
  converted without the dynamic step, traps). The iostream move is the
  self-interp rungs' second large change.

**T7d-3 plan refresh (2026-11-18, at 5b78fff4, before any code).** The
T7d-3 paragraph above stands; this records what T7d-2b left for it, the
measured fallout, the stages, and the defaults taken where the decisions
leave a detail open. No question here is a fork for the user: Q2 (a), Q4
(a) and Q8 (a) decide the design, and every default below follows one of
them or the UB model.

- *What is already there.*
  - The byte path of every polymorphic class without a virtual base:
    vtable-group records (`GuestMemory::vtable_group`), thunks,
    `InitVPtrs`, `dynamic_of` with #2453's check, dispatch, the
    member-pointer call, `typeid`, `dynamic_cast`, virtual `delete`.
  - `Convert` 6 (`virtual_base_conversion`, base_adjust.cpp) already marks
    every derived -> base conversion that crosses a virtual base, on every
    edge base_adjust covers; its executor arm moves a host cell's anchor
    and refuses a byte address ("internal: … #2300 T7d-3").
  - A member of a virtual base is reached through the virtual base's
    SLOT: `FieldAccess X.V` (the first `virtual_subobjects.size()` fields
    of X), whose `field_byte_offset` is V's offset in a COMPLETE X. That
    node is the virtual edge of member access, `this` of a member call of
    V included (`&x.V`).
  - The thunk adjustments are computed (`this_adjustment_virtual`,
    `return_adjustment_virtual`) and refused at their consumer.
- *Measured fallout.* A probe build that only drops the virtual-base
  refusal of `class_repr` (run/local/2300-t7d3/probe-unit.log) fails 75
  of 4278 unit tests, every one at the first byte-only entry (`InitVPtrs`'
  T7d-3 refusal): 37 virtual-base tests (diamonds, RAII, member
  access, delete, inheriting constructors, lookup through a virtual base),
  15 stream tests (std::cout is a `basic_ostream`, a `virtual public
  basic_ios`), and 23 tests of the #2300 series — the bridge pins T7d-2b
  moved onto a virtual-base class and the T7d-1 member-pointer tests
  through a virtual base. 48 std tests include a stream header directly and
  `std/` has 25 headers that name the streams (bitset, chrono, complex,
  filesystem, random, regex …); 37 files of cpplet's own src/ use
  `std::ostringstream`, so every self-interp rung moves its diagnostic
  streams to bytes. src/ declares no virtual base of its own.
- *Stages* (local commits, each green on unit plain and STRICT):
  1. **ABI, no behaviour change.** In `CXXABI::vtable_layout` (Itanium
     2.5.2, clang's `VCallAndVBaseOffsetBuilder` where the text leaves a
     choice):
     - every vtable gets its vcall- and vbase-offset components in front
       of offset-to-top (the primary base's nearest the address point,
       vcall offsets only in a virtual base's vtable, one per function
       signature — `VirtualFunctionShape::signature`, an id the IR
       assigns: equal for functions with the same name, parameter list
       and qualifiers, one for every destructor); the address points and
       the group size become the ABI's;
     - `VTableLayout::vbase_offsets`: per virtual base of the class, the
       position of its vbase offset (from the address point) — the same
       in every vtable that serves the class, so a conversion reads it
       knowing only the static class;
     - a `this` thunk crossing a virtual base becomes Itanium's
       `{non-virtual, vcall offset position}` (the vcall offset of the
       overridden function in the vtable of the LAST virtual base on the
       overrider -> subobject path); a return adjustment crossing one stays
       `{virtual, classes}` and is run by the executor's `upcast`;
     - `CXXABI::construction_vtable_layout(shape, layout, virtuals, base
       subobject)` (2.6): the group of B-in-C — B's overriders, offsets
       to top relative to B, vbase and vcall offsets of C's layout.
     - Red -> green, native-checked: `target_t7d3_vtable_group_bytes`
       prints the differences between the vptrs of one object's
       subobjects (address-point deltas inside one group — comparable
       with g++ / clang at -m64 / -m32, the corpus oracle compiles it for
       both triples).
  2. **The byte path** (cannot be split: the predicate widens only once
     every reader of a virtual-base offset has a byte arm):
     - `class_repr` admits every class with a valid layout;
     - records carry the vcall / vbase components, the classes they serve
       (the primary chain, a virtual primary base placed at the
       subobject's offset included), and — for a construction group —
       the TRUE complete class and the subobject's offset in it;
     - the construction context (Q4 a): an activation of a ctor / dtor of
       a byte class records `(complete class, complete address)` — its
       own class and `this` when entered most-derived, the CALLER's
       context at a `ctor_subobject_call`, and the class the lowering
       stamps on a virtual base's destructor call at a complete-
       destruction site (the address then the static vbase offset back).
       A base destructor call is a subobject call now (it was not
       stamped); `InitVPtrs(this, B)` stores B's own group when B has no
       virtual base or is the complete object, else B-in-C's;
     - `upcast(address, from, to)`: the static steps by layout; a path
       through a virtual base reads the vbase offset of the LAST virtual
       base on it from `from`'s vptr (`dynamic_of`'s checks, then the
       record's component at `from`'s position), then the static
       remainder. Callers: `Convert` 6's byte arm, a vbase-slot
       `FieldAccess` (the member-access edge), a covariant return thunk,
       `dynamic_cast`'s subobject search, a pointer handler;
     - a vbase-slot `FieldAccess` whose object is provably COMPLETE takes
       the static offset — the lowering stamps it (`bool_value`) in the
       Phase-1 virtual-base block of a most-derived constructor, the
       virtual-base destructor calls of a complete-destruction site and
       their `__most_derived` cleanup, where the vptr is not (or no
       longer) the object's; everywhere else the read is dynamic;
     - dispatch: a virtual `this` thunk adds its non-virtual part, then
       the vcall offset read from the vptr at that address; a covariant
       return through a virtual base runs `upcast` on the result;
     - `dynamic_cast`, `delete`, `typeid`: the most-derived object's
       virtual bases are placed by the record's vbase offsets (during
       construction the most-derived object is the class under
       construction, [class.cdtor]/6);
     - `check_relabel` gains the virtual arm: a byte pointer whose class
       reaches the other through a virtual base, relabelled with no
       `Convert` 6, traps;
     - a destructor's end of lifetime covers the class's NON-VIRTUAL part
       (`nvsize`): cpplet destroys virtual bases by separate calls at the
       complete-destruction site, which end their own;
     - the bridge pins T7d-2b moved onto a virtual-base class: each now
       runs its byte twin's path; its golden is re-blessed to the byte
       behaviour, or the test is retired to T7d-4 where its byte twin
       already pins the same property (listed when landed);
     - `t7c2_member_pointer_diamond_cell` un-skipped (#2415).
  3. **Red -> green tests and docs**: the T7d-3 paragraph's list, plus
     `t7d3_construction_vtable_dispatch` (virtual calls, `typeid`,
     `dynamic_cast` from a base constructor / destructor of a virtual-base
     hierarchy), `t7d3_virtual_thunks` (a vcall-offset thunk through a
     member pointer and a direct call; a covariant return through a
     virtual base, which turns `t7d2b_covariant_virtual_base_return_t7d3_
     diagnosed` green), `t7d3_vbase_lifetime` (destruction order, the
     nvsize end of lifetime), `_diagnosed`: a conversion through an
     unrelabelled vbase path, a vbase member read after destruction,
     storage holding another type.
- *Defaults taken.*
  - **The member-access edge is the executor's, at the vbase slot.** The
    plan's "FieldAccess of a member in a virtual base becomes the member
    of the converted V glvalue" is already the IR's shape: the access
    goes through `FieldAccess X.V`. Rewriting it as `Convert` 6 would
    change every dump for the same read; the slot access reads the vbase
    offset instead, and the lowering only stamps the provably complete
    accesses static.
  - **The window before a constructor's vptr stores.** [class.cdtor]/3
    makes a conversion of `this` to a virtual base valid once the
    construction of the class has started, before its `InitVPtrs`
    (`E() : X(this)`, the standard's own example). The vptr does not yet
    serve the class then. `upcast` then asks the INNERMOST activation's
    construction context (never a scan): when it is a constructor or
    destructor whose complete object holds a `from` subobject at that
    address, the virtual base's offset is the complete layout's. Any
    other conversion through an object whose vptr does not serve its
    class traps (storage holding another type, #2453). Native compilers
    disagree on this window (run/local/2300-t7d3/probes/w1.cpp: g++ -m64
    crashes, g++ -m32 returns a wrong value, clang 42); cpplet answers
    clang's 42 for every activation that IS the construction, and traps
    loudly in a helper function called from it.
  - **The UB net.** A vbase offset is read only through `dynamic_of`, so
    a never-constructed or destroyed object (uninitialised vptr), a forged
    vptr and storage of another type trap at the read.
  - **Performance.** A vbase-member access now reads the vptr and looks up
    a record (the dispatch path's cost). The iostreams take it on every
    `basic_ios` access. Callgrind against the base on the three T7c-2 /
    T7d-2b benches plus a virtual-base member loop and a stream loop; a
    regression over 5 % gets a per-record cache before landing.
- *Risks.* Every whole-object walk of a class with virtual bases
  (`store_class`, `initialised`, zero-fill, the image codecs) assumes a
  COMPLETE object: on a base subobject it reaches the complete layout's
  vbase slots, which lie in other subobjects. The landing audits each and
  restricts a base subobject to its non-virtual part. The rungs move their
  diagnostic streams to bytes.

**T7d-3 as landed (2026-11-18).** As planned in the refresh above, in
three local stages: stage 1 the ABI, stage 2 the byte path with its
tests, stage 3 these notes. Details and deviations:

- *Stage 1, the ABI* (src/target/itanium_vtable.cpp, cxx_abi.h).
  - Every vtable gets its vcall- and vbase-offset components
    (`VTable::offsets`), in clang's `VCallAndVBaseOffsetBuilder` order:
    the primary base's first (nearest the address point), vbase offsets
    for every virtual base of the vtable's class, vcall offsets only in a
    virtual base's own vtable (or one that shares it), one per function
    SIGNATURE. The signature is an id the IR assigns
    (`VirtualFunctionShape::signature`, `same_virtual_signature`: the
    name, parameter types and qualifiers, one id for every destructor).
    The address points and the group size are now the ABI's.
  - A non-dynamic virtual base gets a node of the subobject graph (for
    its vbase offset).
  - `VTableLayout::vbase_offsets` gives each virtual base's position for
    the class; a base's positions are the same in every vtable that
    serves it, so a conversion reads them knowing only the static class.
  - A `this` thunk crossing a virtual base is Itanium's virtual thunk:
    the non-virtual part to the last virtual base on the path from the
    overrider to the slot's subobject, then that base's vcall offset
    (`this_vbase`, `this_vcall_offset`; clang's
    `ComputeThisAdjustmentBaseOffset`).
  - `construction_vtable_layout(shape, layout, virtuals, base, offset)`
    builds B-in-C (2.6.2): the same builder with the base's node as the
    most-derived one over C's graph.
  - Native check: `target_t7d3_vtable_group_bytes` reads the vptrs of the
    subobjects of five hierarchies and compares the address-point deltas
    (in pointers of the target) with g++ and clang at -m64 and -m32.
- *Deviation, found by that test: an INDIRECT virtual primary base.*
  Itanium 2.4 makes the first nearly empty virtual base the primary base
  "or just the first one if they are all indirect primaries" — so a
  class's virtual primary base need not be a direct base (`K : virtual
  H`, `H : G`, `G : virtual NE` makes NE K's primary). The builder's
  primary lookup and the executor's served-class chain looked among the
  direct bases only; K's group was invalid and K stayed a cell. Both
  find it among the virtual bases now.
- *Stage 2, the byte path.*
  - *The predicate.* `class_repr` admits every class with a valid layout
    (and, for a dynamic one, a valid vtable group).
  - *Records.* A vtable record carries its components, the classes it
    serves (the primary chain, a virtual primary base included where the
    complete object places it at the same address) and — for a
    construction group — the true complete class and the subobject's
    offset in it. Construction groups are made on first need per
    (complete class, base, offset).
  - *The construction context* (Q4 a). A ctor / dtor activation on a byte
    object records `(complete class, complete address)` (`Env::cctx_*`):
    its own when entered most-derived, the caller's at a
    `ctor_subobject_call`. Two call kinds became subobject calls: a base
    destructor's call (it was not stamped), and a virtual base's
    destructor at a complete-destruction site, which states its complete
    class (`Call ~V in D` in a dump) because its caller is no ctor / dtor
    of that object. `InitVPtrs(this, B)` stores B's own group unless B
    has a virtual base and is not the complete object; then B-in-C's.
  - *`upcast(address, from, to)`*, the one run-time derived -> base
    conversion: the static path, or the vbase offset of the last virtual
    base on it read from `from`'s vtable (through `dynamic_of`'s checks:
    uninitialised, forged, another type — #2453), then the static rest.
    Its callers: `Convert` 6, the vbase-slot `FieldAccess`, a member
    pointer applied to a derived object, a handler (`catch (V&)`,
    `catch (V*)`, `catch (V* const&)`), a covariant return through a
    virtual base. `dynamic_cast` places the most-derived object's virtual
    bases by the vbase offsets of its own vtable (a construction group's
    during construction, [class.cdtor]/6).
  - *The member edge.* The plan had a `FieldAccess` of a member of a
    virtual base rewritten as the member of a `Convert` 6 glvalue. The
    IR already reaches such a member through the virtual base's SLOT
    (`FieldAccess X.V`), so that node is the edge: the executor reads the
    offset there, and the lowering stamps the provably complete accesses
    (`FieldAccess D.V complete`): the Phase-1 block and its cleanup in a
    most-derived constructor, and complete-destruction sites, where the
    vptr is not (or no longer) the object's. A stamped access is checked
    against the vtable whenever that serves the complete class. No other
    IR changes, so the ladder does not move.
  - *Dispatch.* A virtual thunk adds its non-virtual part, then the vcall
    offset read from the vptr of the virtual base it reached.
  - *The construction window* (the refresh's default). Before a
    constructor's `InitVPtrs`, [class.cdtor]/3 allows converting `this`
    to a virtual base; the vptr does not serve the class yet, and
    `upcast` answers from the innermost activation's context (no scan).
    `t7d3_vbase_conversion_during_construction` pins both forms; g++
    returns 50 at -m64 and crashes at -m32, clang 42 at both. The one
    shape left: the same conversion inside a function that the
    constructor calls and that is no constructor or destructor of that
    object (the innermost activation then has no context) traps loudly
    ("… whose vptr is uninitialised") — valid code, a refusal and never a
    wrong offset; g++ misreads it too.
  - *`check_relabel`'s virtual arm*: a byte pointer whose class reaches
    the other through a virtual base, relabelled without `Convert` 6,
    traps. base_adjust's gates ask `moves` (a static non-zero offset, or
    a virtual step) where they asked only the static `delta`: a
    comparison's composite pointer type, a reference to a pointer, `*p`
    typed as a base, a member named on a derived glvalue.
  - *Lifetimes and zeroing.* A destructor ends the lifetime of its
    class's non-virtual part (`nvsize`): cpplet destroys a complete
    object's virtual bases by separate calls, and a base subobject's
    complete-object layout reaches into other subobjects.
    `destroy_bytes` (delete, arrays, exception objects) destroys the
    virtual bases after the class. A base subobject's zero step zeroes
    its non-virtual part ([dcl.init]/6.2; `ZeroFill base`), a delegating
    constructor's `*this` likewise unless the activation is most-derived
    (`ZeroFill delegating-this`), and `null_member_ptrs` walks a base
    without its virtual-base slots.
  - *Whole-class walks.* A base subobject's virtual-base slots sit at its
    class's complete-object offsets, which inside a more derived object
    are other subobjects' bytes. The storage build's default member
    initialisers walked a base slot as a complete object and wrote a
    base's virtual base's initialiser over the derived object's own
    bytes (`D : virtual W, A` with `A : virtual V` read `d.w` as 7: a
    silent wrong value on the stage-2 binary, found while building the
    test for a surviving mutant; `t7d3_vbase_nsdmi_layout`). Every byte
    walk that recurses into base slots — the default member initialisers,
    `zero_members`, `null_member_ptrs` — now walks one as a base and
    skips its virtual-base slots. The remaining walks over `fields` are
    the cell codecs (T7d-4's), the Q8 checks (which stop at a vptr
    carrier) and the bit_cast leaf walk (a class with a virtual base is
    never trivially copyable).
  - *Found and fixed on the way* (each silent before, in cells too):
    `: V()` on a VIRTUAL base was dropped (no zero step); a delegating
    constructor entered for a base subobject initialised the virtual
    bases again (#2268 item 3) — its target now inherits the delegating
    activation's most-derivedness and context (`Call D delegating`).
  - *The bridge pins.* No class takes the cell path any more, so the
    tests T7d-2b moved onto a virtual-base class to pin it are retired:
    `heap_delete_recycles_block`, `heap_free_size_class_reuse` (the cell
    heap's reuse policy; twin `t7a_heap_first_fit_quarantine`),
    `t7a_ub_overlay_nontrivial_{read,write}_diagnosed`,
    `t7a_ub_overlay_scalar_placement_read_diagnosed`,
    `t7b_cell_proxy_release`, `t7c_ub_char_view_cell_class_diagnosed`
    (twins among `target_t7d2b_vptr_bytes` and
    `t7d2b_polymorphic_heap_bytes`; in bytes the views read what g++
    and clang read), `t7c2_ub_member_pointer_no_member_in_cell_diagnosed`
    (twin `t7c2_ub_member_pointer_misaligned_offset_diagnosed`),
    `t7d1_ub_placed_object_{reinterpret,wrong}_base_diagnosed` (T7d-2b
    recorded that bytes cannot see them; twin
    `t7d2b_ub_wrong_base_virtual_call_diagnosed`). Three turned green and
    became positive tests: `t7d1_virtual_member_pointer_unproven{,_convert}
    _diagnosed` -> `t7d3_member_pointer_after_pointer_arithmetic`,
    `t7d2b_covariant_virtual_base_return_t7d3_diagnosed` ->
    `t7d3_covariant_virtual_base_return`. #2415's
    `t7c2_member_pointer_diamond_cell` runs (42) and gains a hierarchy with
    a virtual base, which still trapped on the base ("no member of type
    `int` at offset 8 of A").
- *Tests* (every behavioural one 42 under g++ and clang at -m64 / -m32
  unless noted): `target_t7d3_vtable_group_bytes`,
  `target_t7d3_construction_vtable` (p14 made observable),
  `t7d3_dynamic_cast_virtual_base` (p03), `t7d3_virtual_base_member_access`
  (p11), `t7d3_virtual_base_handler`, `t7d3_construction_vtable_dispatch`,
  `t7d3_nested_virtual_base_cdtor`, `t7d3_virtual_thunks`,
  `t7d3_covariant_virtual_base_return`,
  `t7d3_member_pointer_after_pointer_arithmetic`, `t7d3_vbase_lifetime`,
  `t7d3_vbase_value_init`, `t7d3_delegating_ctor_virtual_base` (#2268),
  `t7d3_vbase_containers`, `t7d3_iostream_bytes`,
  `t7d3_vbase_conversion_during_construction` (clang only, above),
  `t7d3_vbase_nsdmi_layout`, `t7d3_virtual_primary_base`,
  `t7d3_ub_base_value_init_partial_diagnosed`,
  `t7d3_ub_vbase_member_after_destructor_diagnosed`,
  `t7d3_ub_vbase_member_wrong_type_diagnosed`, and the dump golden
  `tree_ir/t7d3_vbase_stamps`. Probes: p03 reads 42 (base 51); p11, p14
  42 as before, now in bytes.

- *Deferred.* To T7d-4: the cell bridges themselves (overlays, cell
  proxies, `encode_cells` / `decode_cells` / `flatten`, `cellify_this`,
  the cell dynamic type `this_cls` / `whole_object_this` /
  `find_subobject_path`, `typeinfo_cell`, the cell arms of `CoroFrame` /
  `ExcObject`), which now serve only a class with no valid byte layout,
  and the census that makes such a class a loud refusal (Q9). To T7e:
  i386 `--execute` (the two `target_t7d3_*` tests run on x86_64; the
  oracle compiles them for both triples).
- *Mutants* (`run/local/2300-t7d3/muts.py`, the final code, 29 mutants
  over the t7d3 tests and the older virtual-base ones): 28 KILLED, one
  survives by construction.
  - The vbase-offset read: V1 the complete layout's static offset
    (killed by 11), V2 the component at the wrong position (23).
  - The construction-vtable selection: C1 a base's own group always (6),
    C2 a base destructor not a subobject call (3), C3 a virtual base's
    destructor taking its caller's context (3; loud: "no construction
    context").
  - The virtual step in `upcast`: U1 dropped (14), U2 the construction
    window dropped (12).
  - `check_relabel`'s virtual arm: R1 base_adjust stops stamping
    `Convert` 6 — killed by 13, each by the arm's own trap ("relabelled
    as a pointer to V without its virtual-base step"); R2 the arm removed
    alone SURVIVES: it is the net under base_adjust, which a healthy
    build never lets through (as T7d-2b's M18).
  - The vcall-offset thunks: T1 the vcall offset not added, T2 every
    signature reading the first vcall position, T3 vcall values zero
    (each killed by 2), T4 a covariant return through a virtual base
    unadjusted (1).
  - Lifetimes and zeroing: L1 a full-size end of lifetime (5), L2
    `destroy_bytes` without the virtual bases (2), Z1 the `ZeroFill` mode
    ignored (1), Z2 Phase 1's `V()` dropped (1), N1 the default member
    initialisers walking a base's virtual-base slots (2), N2 the same for
    `null_member_ptrs` (1).
  - The rest: S1 the `complete` stamp ignored (20), S2 a virtual primary
    base not served by its sharer's vtable (1), S3 an indirect virtual
    primary not found (2), D1 dynamic_cast placing virtual bases by the
    static layout (1), H1 a handler's static offset (1), P1 a member
    pointer's static base offset (2), B1 a comparison's composite pointer
    without the virtual step (1), A1 the components reversed (6), A2 no
    components laid out (1).
  - Three survived the first run (Z1, S2, D1). Z1 and S2 had no test;
    `t7d3_ub_base_value_init_partial_diagnosed` and
    `t7d3_virtual_primary_base` kill them, and writing the first one found
    the default-member-initialiser walk above. D1 was half equivalent:
    dynamic_cast's downcast loop had its own copy of the placement, now
    one helper.

- *Gates* (the final binary of da3844f6, md5 0e1ebbb3…, vs the base
  5b78fff4 — the T7d-2b r2 gate run, whose binary has the same md5 as a
  fresh build of the base; each heavy job under `prlimit
  --as=10000000000`, at most two at once):

  | gate | T7d-3 | base |
  |---|---|---|
  | harness self-test | ok | ok |
  | unit, `cpplet-test` plain / STRICT | 4276 / 0 / 11, both | 4266 / 0 / 12 |
  | unit, `run-unit.sh` plain / STRICT | 4276 / 0 / 11, both | 4266 / 0 / 12 |
  | std STRICT (full) | 1053 / 0 / 4 | 1053 / 0 / 4 |
  | DYNIMAGE census | own-src 0, std 0, unit 0 but the rejected `t7d2b_new_array_no_default_ctor_diagnosed` | the same |
  | ownership census | every `bad` count as the base: MaterializeInit 7, the rest 0 (the `checked` counts grow with src/) | MaterializeInit 7 |
  | ladder | `placeholders=6 concrete=1`, `errbytes=0` | 6 / 1 |
  | ladder-judge | 0 functions gaining, 0 new sites, called without a body 2 -> 2 | — |
  | target-oracle | ok (97 corpus files, the two `target_t7d3_*` included) | ok |
  | sweep | 213 clean; `named_character_table_data.cpp` over the 45 s wall, clean alone (59 s, 0 Placeholders) | the same TU, 61 s |
  | untyped ratchet | 0 | 0 |
  | rungs p1–p7 | 42 each | 42 |
  | parser / tparser | 42, 334 s / 347 s | 42, 323 s / 337 s |
  | scopes / resolve / instantiate | 42, 628 s / 604 s / 603 s | 42, 671 s / 671 s / 633 s |
  | lower | 42, 877 s / 3463 MB | 42, 855 s |
  | execute | 42, 1034 s / 4032 MB | 42, 992 s / 3970 MB |
  | driver | 42, 1374 s / 4509 MB | 42, 1388 s / 4429 MB |

  The rungs ran two at a time (scopes beside resolve, lower beside
  instantiate); execute and driver ran alone. Their base runs
  (`run/local/2300-t7d3/basegates.sh`, which recorded the base's peak
  RSS, absent from the r2 run) ran beside other jobs, so the wall times
  are indicative: +4.2 % and −1.0 %; the peak RSS +1.6 % and +1.8 %. Callgrind (instructions, deterministic):
  the virtual-call bench 2.610 G -> 2.629 G (+0.74 %), member-heavy
  11.091 G -> 10.965 G (−1.13 %), container-heavy 21.861 G -> 21.842 G
  (−0.09 %), a virtual-base member loop (reads and writes through
  references of intermediate classes, calls through the virtual base, a
  conversion per iteration) 3.168 G -> 2.935 G (−7.36 %: the cell model's
  subobject remap cost more than the vbase-offset read), and an
  `ostringstream` loop 28.063 G -> 27.322 G (−2.64 %). Nothing needed a
  record cache.

**T7d-3 review round 1 (2026-11-18).** Landable, with three findings
the UB rule does not allow (no silent wrong answer, no false trap on
valid code), all fixed in this landing.

- *B0: a false trap in the construction window.* `struct A2 : X, virtual
  V { A2() : X(get(this)) {} };` with a helper `get` that converts the
  `A2*` to `V*` while X is initialised — valid by [class.cdtor]/3 — trapped
  "vptr is uninitialised" (base 42, clang 42, g++ crashes). As landed, the
  window was answered from the INNERMOST activation's context, which the
  helper's activation does not have. Now the window is keyed by the
  OBJECT: a complete object with virtual bases registers its address
  range and class while its most-derived constructor runs
  (`Shared::under_construction`; registered at that activation's entry,
  removed when it ends, normally or by an exception — `pop_activation`).
  `vbase_address` looks the address up there — a lookup by address, not
  a stack scan, so Q4 (a) holds — and the complete class's layout places
  the virtual base. Outside every object under construction an
  uninitialised vptr still traps, now worded "no object under
  construction … never constructed, or its lifetime has ended".
  Test: `t7d3_vbase_conversion_in_helper_during_construction` (a helper
  from the class's own constructor, from a larger object's, and one that
  throws, then a new object at the same address).
- *F1: an explicit destructor call never destroyed the virtual bases.*
  cpplet destroyed a complete object's virtual bases by separate calls
  at the complete-destruction sites (scope exit, `delete`,
  `destroy_bytes`), not inside the destructor; so `p->~A()`, a virtual
  destructor through the base (`vr->~V()`) and every library
  `p->~T()` / `allocator_traits::destroy` (vector's `pop_back`, `erase`,
  `clear`, smart pointers) left V undestroyed (pre-existing, 51 / 50 on
  the base). As landed T7d-3 made the consequences silent: the end of
  lifetime covered only the non-virtual part, so a virtual call after
  `p->~A()` dispatched to A::f and a V member still read 5 (the base had
  refused both). Fixed by the Itanium split:
  - a destructor entered for a COMPLETE object — every call that is not
    a base-subobject call (`ctor_subobject_call`, which every base
    destructor call is since T7d-3) — destroys the virtual bases after
    the non-virtual part, in reverse order, under the constructors'
    runtime guard (`if (__most_derived)` at the end of the destructor,
    `append_member_destruction_to_dtors`), and its end of lifetime covers
    the whole object; entered for a base subobject it does neither;
  - the complete-destruction sites (`build_complete_destruction`),
    `destroy_bytes` and the cell path's `run_complete_destruction` call
    the destructor only: one place, not two (`Call ~V in D` is gone);
  - a destructor of a class with virtual bases called for a complete
    object on a `C` that the vtable shows is a base subobject of
    something larger (`cp->~C()` on the C of a D) would destroy that
    object's bytes at a complete C's virtual-base offsets: refused before
    it runs (g++ / clang run ~V on D's members).
  Tests: `t7d3_vbase_explicit_destructor` (explicit, through the virtual
  base, scope, `unique_ptr<V>`, an array, `delete` through V, storage
  reused by a placement new; base 50), `t7d3_vbase_destroy_in_containers`
  (vector `pop_back` / `erase` / `clear`, `make_shared`, `unique_ptr<A>`
  `reset`, `unique_ptr<V>`; base 50), and `_diagnosed`: a virtual call
  and a V member read after `p->~A()`, the complete destructor on a base
  subobject. Not covered, for reasons outside virtual bases:
  `std::optional::reset` (std/optional keeps a disengaged T alive, filed
  as #2482), a re-assigned `std::variant` (#2455), and the qualified
  explicit call `q->A::~A()` (not lowered at all, filed as #2480).
- *S1: the `complete` mark's check was vacuous.* It compared the static
  offset with the vtable's only when the vtable said the object IS a
  complete X. Inverted: whenever the vptr names a vtable serving X, the
  object must be a complete X (`true_complete == X`, offset 0), else an
  internal trap. Mutant S4 (every virtual-base access marked complete)
  is killed by that trap.
- *Filed.* #2479 (the streams' move constructors, move assignments and
  `swap` are `throw 0` stubs: moving a class with an `ostringstream`
  member terminates), #2480 (a qualified explicit destructor call is not
  lowered), #2481 (a pointer-to-member conversion through a virtual base
  is accepted, ill-formed by [conv.mem]/2), #2482 (std/optional's
  disengaged storage). `any_cast<T&>` is #2441.
- *Mutants* (`run/local/2300-t7d3/muts.py`, the round's code, 32 run
  over the t7d3 tests and the older virtual-base ones): 29 KILLED, three
  survive, none a missing test.
  - New for the round: L2 the destructor's end of lifetime always the
    whole object (killed by 1), F1 no virtual-base tail in the destructor
    (7), F2 the complete destructor on a base subobject not refused (1),
    B0a the under-construction lookup off (17), B0b an entry never removed
    (1), S4 every virtual-base access marked complete — killed by 10,
    each by the S1 check's own trap ("reached at the static offset of a
    COMPLETE `A` in a `A` that is a base subobject of a `E`").
  - The earlier ones still apply and are killed (V1, V2, C1, C2, U1, R1,
    T1–T4, Z1, Z2, S1–S3, D1, H1, P1, B1, N1, N2, A1, A2); U2 and C3
    named code this round replaced (B0a, the destructor split).
  - Survivors: R2 (`check_relabel`'s virtual arm removed) and S5 (the S1
    check removed) are the nets under the lowering, which a healthy build
    never reaches — R1 and S4 show each net firing. L1 (the complete
    destructor's end of lifetime only `nvsize`) is equivalent: every
    class has a destructor Function, so each virtual base's own
    destructor ends its bytes inside the complete one;
    `t7d3_ub_trivial_vbase_after_explicit_destructor_diagnosed` pins the
    observable part (5 on the pre-round binary).
- *Gates* (the round's binary, 4cd7deed, md5 0a5a3e59…; the base as in
  "T7d-3 as landed"): self-test ok; unit 4282 / 0 / 11 through
  `cpplet-test` plain and STRICT and `run-unit.sh` plain, 4283 / 0 / 11
  through `run-unit.sh` STRICT (it ran after the trivial-vbase test was
  added; that test passes in the other three modes alone); std STRICT
  1053 / 0 / 4; the DYNIMAGE census 0 on own-src and std, unit 0 but the
  rejected `t7d2b_new_array_no_default_ctor_diagnosed`; the ownership
  census's `bad` counts as the base's; the ladder 6 / 1, `ladder-judge`
  nothing gaining, no new sites; target-oracle ok; the sweep 213 clean
  and `named_character_table_data.cpp` clean alone (62 s); the ratchet 0;
  every rung 42 — p1–p7, parser 335 s, tparser 347 s, scopes 603 s,
  resolve 589 s, instantiate 613 s, lower 866 s / 3462 MB, execute
  965 s / 4036 MB (base 992 s / 3970 MB), driver 1330 s / 4513 MB (base 1388 s /
  4429 MB). Callgrind against the base: the virtual-call bench +0.75 %,
  member-heavy −1.26 %, container-heavy −0.11 %, the virtual-base loop
  −7.58 %, the `ostringstream` loop −2.71 %.
- *The review's probes* (run/local/2300-t7d3-review/p, head / base /
  native g++ -m64): c06 42 / 42 / 139 (clang 42); k01 1 (refused) / 51 /
  51; l13 1 / 1 / 7 (clang 40); l14 1 / 1 / 5; l15 1 (#2480, the
  qualified call; without it 42) / 51 / 42; l16 52 (#2482) / 50 / 42;
  pm01 50 (#2481) / 50 / CE; every other probe as the reviewer recorded
  for head, or now right (`run/local/2300-t7d3/r1-probetable.txt`).

**T7d-4 — the bridges deleted.** After T7d-3 no class object should be
created as a cell; a census (a probe build counting `default_value` /
`build_struct_fields` of a class type, as T7b's census counted scalar
cells) must read 0 over unit, std and every rung before this step
starts — a class with no valid layout (an unknown-bound array member, a
float format with no carrier) found there becomes a LOUD refusal at its
creation, never a cell (Q9). Then: overlays (`overlay_*`,
`OverlayAccess`, the placement park's cell arm), cell proxies
(`cell_proxy`, `proxy_values_`, the provenance record kind), `cells_of` /
`encode_cells` / `decode_cells` / `flatten`, `cell_target`,
`cellify_this`, `refuse_char_view_of_cell`, the cell dynamic type
(`Env::this_obj` / `this_cls`, `whole_object_this`, `find_subobject_path`,
`subobject_slot`, `enter_field_slot`'s remap, `is_vbase_slot`), the cell
arms of `CoroFrame` / `ExcObject` / `object_field`, `__cpplet_debug_cell_
proxies`. The bridge-pinning tests (`t7a_*overlay*`, `t7b_cell_proxy_
release`, `t7c_ub_char_view_cell_class_diagnosed`, `heap_*_reuse` …) are
deleted or rewritten as byte tests of the same property; §1.11 shrinks to
the register model T7e removes. *Red → green:* none new (deletion); the
census is the evidence. *Risk:* a cell producer the census missed is now a
host crash path — every removed entry point becomes an internal error
first, and the gate runs with those errors armed.

**T7d-4 plan refresh (2026-11-18, at 0eba08f7 = main 7874a3fd + the T7d-3
review-r2 follow-up, before any deletion).** The T7d-4 paragraph above
stands; this records the census it asks for, which does NOT read 0 yet,
and the work that makes it 0 before the bridges go.

- *The census* (a probe build never landed: `run/local/2300-t7d4/
  census_patch.py`; `CPPLET_DBG_CELLCLASS=1` counts every
  `default_value` of a class type that is not byte-representable — a
  would-be cell OBJECT — every `overlay_install` and every `cell_proxy`,
  and separately the `default_value`s of byte classes, which are register
  values for T7e). Run with `--execute` over every unit behavioural test
  and every std test (`run/local/2300-t7d4/census-{unit,std}.txt`):
  - unit: 12 of 3469 tests (4 with cell objects, 11 with proxies), std:
    8 of 1057 (8 and 4) — no overlay anywhere. (One census process was
    killed for memory while the T7d-3 r2 gates ran beside it; stage 0
    re-runs the census alone.)
  - cell objects, five producers:
    1. `std::array<T, 0>` (std/array declares `T elems[N]`: a zero-length
       array has no valid layout, so the class is a cell) — std/array
       basic, comparisons;
    2. the inline constexpr customisation-point objects of std/ranges
       (`views::all`, `keys`, `values`, `reverse`, `common`, `as_const`,
       `as_rvalue`: `inline constexpr __values_fn values{};`) — namespace-
       scope objects initialised while lowering still runs, when
       `class_repr` answers "no" for a class whose layout is not final
       yet (it does not cache that answer); every TU that includes
       <ranges> (std variant / vector tests, unit
       `coop_interleave`, `instance_lambda_params`, …);
    3. `std::__fn_holder<R, closure, …>` (std::function's holder of a
       lambda) in std/functional function_basic, function_alias_param_
       types, return_closure_in_function, and unit
       `il_ctor_elem_vector_of_function` — not reproduced by a plain
       `std::function<int(int)> f = [](int x){…}`, so a shape-specific
       producer (to be minimised first);
    4. `std::__ordered_node<…>` (std/map's node) in three unit tests and
       `std::aligned_storage::type` in `t7d1_virtual_member_pointer_
       placed_objects`;
    5. `std::basic_ostringstream` / `basic_stringbuf` in std/string
       `conditional_string_and_cstr_arm`.
  - cell proxies — pointers to the cells above and, in the
    contract-handler and exception tests (`contract_handler_dispatch`,
    `t7c_ub_catch_cref_temporary_after_handler_diagnosed`, …), to cells
    the probe does not name (its proxy key carries no type; stage 0 adds
    it).
  - The rungs are not measured yet: they need the probe binary under
    the rung scripts (~2 h); the first stage runs them.
- *What that means for the plan.* None of the five is a class with no
  valid layout in the sense of Q9 except (1), and (1) is a valid program
  (std::array<T, 0> is required, [array.zero]): refusing any of them
  would be a false refusal of valid code. So T7d-4 gets a stage 0 that
  removes the producers, and only then the deletion:
  0. **Census to 0** (each with a red -> green test that would trap
     loudly once the bridges are gone):
     - std/array: a partial specialisation `array<T, 0>` with no element
       storage ([array.zero]: `begin() == end()`, unique value);
     - `class_repr` asked before the layout is final: lay out every class
       before the first constant evaluation that can create an object
       (or let the predicate compute the layout on demand), so the
       namespace-scope objects of (2) are bytes from the start;
     - (3), (4), (5): minimise each, find why its class reaches
       `default_value` as a non-byte class, fix at the producer;
     - re-run the census over unit, std and every rung: 0 cell objects,
       0 overlays, 0 proxies.
  1. **Every bridge entry point an internal error** (the T7d-4
     paragraph's risk): `overlay_install`, `cell_proxy`,
     `encode_cells` / `decode_cells` / `flatten`, `cell_target`,
     `cellify_this`'s cell arm, `refuse_char_view_of_cell`, the cell arms
     of the dynamic type (`dynamic_class_of`'s cell arm, `this_obj` /
     `this_cls`, `whole_object_this`, `resolve_subobject`,
     `anchored_offset`, `virtual_step_anchor`, `find_subobject_path`,
     `subobject_slot`, `enter_field_slot`'s remap, `is_vbase_slot`),
     `typeinfo_cell`, the cell arms of `CoroFrame` / `ExcObject` /
     `object_field` — and a class with no valid layout refused where its
     object would be created (Q9). Full gates with them armed.
  2. **The deletion** of everything stage 1 armed, with
     `__cpplet_debug_cell_proxies` and the remaining bridge-pinning tests
     (`t7a_*overlay*` that still pin a cell, `t7d1_*` cell-anchor tests);
     §1.11 shrinks to the register model T7e removes.
  3. Docs, gates, mutants (each armed entry: removed -> a test fails).
- *Defaults.* No user decision is needed: Q9 (a) settles a class with
  no valid layout, and the census shows that the classes reaching the
  cell path are valid ones the producers must stop sending there.
- *Size.* Stage 0 is new work the 2026-11-15 estimate did not include
  (five producers, one std/ header); stages 1–2 are the −1.5–2.5 K
  deletion as planned.

**T7d-4 stage 0 as landed (2026-11-18, commits 6f9ac3f3 and 95cbf471 on
81d44c3d).** The census was re-run alone and widened twice: v1's proxy
key now names what the proxied cell IS (its type kind / class), and v2
counts every bridge entry point that serves a cell — `overlay_cell`,
`cellify_this`'s cell arm, `dynamic_class_of` on a cell, `typeinfo_cell`,
a cell `CoroFrame`, a cell `ExcObject`, the character view of a cell, and
`cells_of` (`run/local/2300-t7d4/census_patch.py`, never landed: stage 1
turns the same points into internal errors, which is the permanent
check). It found MORE producers than the refresh's five, and fewer roots:

- *One root behind four of the five* (#2485). `resolve_class_bases` runs
  again for every late batch of class trees (a converting-constructor
  template instantiated at lowering time, #2124's route) over EVERY class,
  and `resolve_one_base` appends: `struct D : B` had `bases == {B, B}`
  with one base slot — no layout, a cell. The <ranges> CPOs,
  `std::__fn_holder`, `std::__ordered_node` and `basic_ostringstream` /
  `basic_stringbuf` were all classes with a base in a TU with such an
  instance; `class_repr` was never asked "too early". Fixed: each class
  is linked once (`Lowerer::bases_resolved_`).
- *`std::array<T, 0>`*: a partial specialisation ([array.zero]), an empty
  aggregate as libstdc++'s (sizeof 1; `begin() == end() == data() ==
  nullptr`; `front()` / `back()` / `[]` dereference that null pointer and
  trap; `T` need not be default-constructible).
- *`std::aligned_storage<…>::type`* (#2452's parser half): `size_t Len,
  size_t Align = alignof(max_align_t)` sat flat until the header folded
  and `multi-decl` split it as `size_t Len, size_t;`; the template
  vanished and every use named the PRIMARY's nested class (`data[Len]`,
  no bound). A post-comma name followed by a name is no multi-declarator.
  Still open (#2452): `sizeof` / `alignof` OF A CLASS as a template
  argument or default files no instance (the resolve-time folder cannot
  size a class); such a use names the uninstantiated nested class, which
  stage 1 refuses (Q9 a) — loud, as the plan's "unknown-bound array
  member" example says.
- *Cell proxies to things that are not class objects* (the refresh's
  "cells the probe does not name"): a string literal cast to another
  pointer type (`(void*)"A"` restamped the literal, which then had no
  character type — now a `Convert`); a reference to FUNCTION bound to a
  materialised temporary of function type (now it binds the function: its
  bytes are the code address, `is_fn_pointer` covers `F&`, and a function
  lvalue's place is the code address — `function_place`, a load is the
  decay, `&` the address, any data access traps); the contract handler's
  `comment` / `file` (untyped cells — now typed static character blocks);
  an aggregate's default member initializer naming `this` (bound to the
  register list — now the aggregate is built in bytes, at its lent
  destination or in a temporary heap object, its members stored as they
  are initialised); and the exception object of a SCALAR type and the
  converted pointer a `catch (B* const&)` binds (cells — now `Exception`
  blocks; the temporary is released with the object, so
  `t7c_ub_catch_cref_temporary_after_handler_diagnosed` traps as a use
  after free).
- *One the rungs alone found* (stage 0c, 4f28b136): `this` bound to a
  reference. `std::make_unique<Machine>(module_, &shared_, this)` in
  `Scheduler::spawn` bound the `Scheduler*&&` forwarding parameter to the
  hidden `this` PARAMETER (`bind_ref` took its `VarRef` for an lvalue) —
  a pointer cell dereferenced through a reference, and a write through
  such a reference changed `this` (`bump(this)`, silently). `this` is a
  prvalue: the reference binds a materialised temporary.
- *Census after stage 0* (`run/local/2300-t7d4/census3-*.txt`): unit 4 of
  4296 tests, std 0 of 1058 — 0 cell objects, 0 overlays, 0 proxies, 0
  cell exception objects / frames / dynamic types / character views. The
  four unit hits are `cells_of` decoding a by-value `std::meta::info` /
  class argument for the reflection dispatcher (`try_dispatch_meta`), a
  REGISTER value with no address, which T7e's register model removes.
  The execute and driver rungs (`run/local/2300-t7d4/rungcensus3-*`,
  after stage 0c): `total-non-register 0` on both (stage 0b left ONE
  hit on each, the `this` reference of stage 0c). The other rungs
  (p1–p7, parser … lower) were not run under the probe: each is a
  prefix of the execute rung's pipeline on a subset of its TUs.
- Filed while minimising: #2485 (the root above), #2486 (function
  lvalues: a call through a reference-to-function data member, `(**p)(1)`
  traps "null pointer deref", `F&` through an alias). Seen and already
  filed: #2431 (a declared aggregate runs a scalar member's default
  initializer twice), #1366 (`auto* q = ::new (buf) S` untyped).

**T7d-4 stage 1 as landed (4def388f).** Every entry point that serves a
class object held as host cells is an internal error naming the bridge
(`overlay_install`, `cell_proxy`, `flatten`, `cell_target`'s byte-address
arm, `cellify_this`'s cell arm, the character view of a cell,
`dynamic_class_of` on a cell, `whole_object_this`'s rewrite,
`resolve_subobject`, `virtual_step_anchor` on a cell pointer,
`typeinfo_cell`, a cell `CoroFrame`, a cell `ExcObject`), and Q9 (a)'s
refusal sits where an object of a class with no valid layout would be
created (`build_struct_fields_m`, a thrown object):
`t7d4_class_without_layout_refused_diagnosed`. Deviation from the
refresh's list: `encode_cells` / `decode_cells` / `cells_of` are NOT
armed — besides cells they encode and decode REGISTER values (an
aggregate `Construct`'s `ValueList`, the reflection dispatcher's
by-value class argument), which T7e's register model removes; their
cell uses sit behind the armed entries. The unit suite passes with every
arm in place. Full gates on 87b72f7e (stage 0a–0d + 1;
`run/local/2300-t7d4/gates-s1c/summary.txt`): self-test green; unit
4293 / 0 / 11 in all four modes; std STRICT 1054 / 0 / 4; execute rung 42
(1233 s, 4.0 GB); driver rung 42 (1754 s, 4.5 GB). The first run on
4def388f (`gates-s1`) failed std STRICT on two tests, fixed by stage 0d.

*Stage 0d (87b72f7e), found by the stage-1 std gate.* Two regressions of
stage 0a's reference-to-function binding: a `const P&` (P a pointer to
function) bound to a function lvalue took the function for the pointer
object (`std::make_tuple(f)`), and `*&f` of a reference-to-function
dereferenced a `Function*` value as data (`vector<thread>::emplace_back(
work, n)`). The function-to-pointer conversion binds a materialised
temporary; a dereferenced function pointer is the function lvalue (its
code-address place), read as a value it decays back — which also fixes
`(**p)(1)` (#2486 item 2).

*Mutants* (`run/local/2300-t7d4/mutants.py`, each reverting one new check
in a copy of the tree): M1 bases linked once — t7d4_late_class_batch_
keeps_bases; M2 the multi-decl two-names guard — t7d4_alias_typed_nttp_
default_call; M3 the string-literal Convert — t7d4_string_literal_cast_
is_bytes; M4 `F&` binds the function, M5 `is_fn_pointer` covers `F&`, M6
the `F&`-return place — t7d4_function_reference_binds_function; M7 NSDMI
`this` in bytes, M8 the `this`-NSDMI lend — t7d4_aggregate_nsdmi_this_in_
bytes (M8 survived its first run: every NSDMI of the test was a call, a
producer already; the `Plain` case was added); M9 typed contract strings —
t7d4_contract_handler_strings_in_bytes; M10 scalar exception objects in
bytes, M11 the handler's pointer conversion — t7d4_scalar_exception_
object_in_bytes; M12 the catch temporary released — t7c_ub_catch_cref_
temporary_after_handler_diagnosed; M13 `array<T, 0>` — std/array/zero_
size; M14 `this` a prvalue — t7d4_this_binds_a_temporary; M15 Q9's
refusal — t7d4_class_without_layout_refused_diagnosed. All killed.

**T7d-4 review round 1 (2026-11-19).** The review
(`run/local/2300-t7d4-review/notes.md`) found the stage-0 census blind to
three cell producers and one half-measure; all are fixed at their root:

- *B1 — a `this` NSDMI of a member left to its default.* `Out{6}`, whose
  member `In in` has `const In* self = this`, built `in` through
  `build_struct_fields_m` with `this` bound to its register list — the
  host cell stage 0d removed only for the aggregate's OWN initializers.
  `result_lend::default_init_names_this` (transitive over members without
  an initializer and bases) now sends such a member, base or array element
  to the aggregate's bytes: `assemble_construct` default-initialises it
  there (`default_in_bytes`, the array arm likewise), and `has_producer`
  counts it, so `new Out{6}` / `new Out(6)` / an array list are lent their
  destination. `build_struct_fields_m` never binds `this` any more; a class
  that needs it reaching there is an internal error, unreachable by
  construction (`t7d4r1_nsdmi_this_member_left_to_default`).
- *B2 — Q9 at every creation.* An aggregate, a value-initialisation and a
  closure's captures of a class with no layout (`int a[0]`, a `__float128`
  member) were assembled as host cells by `assemble_construct`; it now
  refuses them first (`refuse_if_no_layout`; four `t7d4r1_q9_*_refused_
  diagnosed` tests). With every creation site refusing, no class object can
  be a host cell, so `cells_of` is ARMED for class images (an internal
  error) and its non-byte callers in `assemble_construct` are gone; the
  one decoding left is a register value's, `register_list_of` (the
  reflection dispatcher's by-value argument, T7e's). `decode_cells` is
  reached only from those two; `encode_cells` encodes REGISTER lists into
  bytes (an aggregate's `ValueList`, the value-initialisation image) and
  stays until T7e. The untyped-value producer the class census did not see
  — `std::aligned_storage<16>::type` — was #2452's remaining half, a valid
  program, so it is fixed rather than refused: `sizeof` / `alignof` of a
  class as a template argument or a parameter's default folds through the
  AST layout authority (`ast_sizeof_query`, the one record engine;
  `fold_template_arg_constants(Node&, SymbolTable&)`; a non-dependent
  default only that authority folds is folded where it is declared):
  `t7d4r1_sizeof_class_template_argument`.
- *B3 — `this` a prvalue in all forms.* Stage 0c matched the parameter's
  name in `bind_ref`; a lambda's `this` (`this->__this`) still bound the
  captured member. `this` is now a prvalue where it is produced: a READ of
  the hidden parameter (`lower_expr`; methods, NSDMIs, coroutines) and
  `+this->__this` in a lambda (`[expr.unary.op]/7`, typed by `infer_type`):
  `t7d4r1_this_is_a_prvalue_everywhere`.
- *Should-fix.* S1: the stage-0d `KDeref` `Function*` arm is reached by no
  shape (`t7d4r1_deref_function_pointer_shapes` pins the candidates) — an
  internal error now. S2: a `catch (B* const& e)` temporary dies with the
  handler, not the exception object (`KPopException`;
  `t7d4r1_ub_catch_cref_temporary_outlives_handler_diagnosed`). S3: a
  program's `__cpp_contracts_invoke` of another shape, an untyped thrown
  operand and a thrown scalar with no byte form are refusals, not
  "internal" (`t7d4r1_contract_handler_wrong_shape_diagnosed`; the untyped
  throw has no single golden across plain and STRICT, which rejects it
  earlier). S4: the handler's strings are cached per text
  (`t7d4r1_contract_violation_texts_reused`).
- *Census* (`census_patch.py` v3, built from 455709e7: v2 plus two counters
  of UNTYPED values held as host cells — a declaration with no type
  default-initialised (`untyped-slot`) or bound (`untyped-bind`); anchors
  stage 1 turned into internal errors are skipped, the error being the
  check): unit, std (a 5 GB cap per test: two std runs uncapped were killed
  by the kernel at 13 GB), and the execute and driver rungs (`total-non-
  register 0`, no untyped value, both rc 42). 0 cell objects, overlays,
  proxies, cells_of hits. Unit: the one `cell-object` count is
  `t7d4_class_without_layout_refused_diagnosed`'s refused object (counted
  before the refusal); the untyped values are three programs no cell of
  which is ever addressed — two rejected programs pinned by their tests
  (`program/alias_conflicting_types_two_tu`, #1194;
  `c4_ownerless_member_template_alias_diagnosed`, C-4 rule a, typed since d24), and the
  parser test `reflection_expr_basic` run under `--execute` by the census
  only (`auto r = ^^x;` with no `<meta>`: untyped, never used). They are
  STRICT's to reject (C6), not refused at run time: an unused untyped
  local of a valid program is no layout question.
- *Mutants* (`run/local/2300-t7d4/r1/mutants_r1.py`, results
  `r1/mutants.txt`, every test run STRICT): R1 `default_in_bytes`, R2
  `has_producer`'s default member, R3 the array arm —
  t7d4r1_nsdmi_this_member_left_to_default; R4 Q9 in `assemble_construct`
  — the four t7d4r1_q9_* tests; R6 ThisExpr a read, R7 the lambda's `+`,
  R8 `infer_type` of `+ptr` — t7d4r1_this_is_a_prvalue_everywhere; R9 the
  layout query, R10 the default folded where declared —
  t7d4r1_sizeof_class_template_argument; R11 the handler temporary
  released — t7d4r1_ub_catch_cref_temporary_outlives_handler_diagnosed and
  t7c_ub_catch_cref_temporary_after_handler_diagnosed; R12 the handler
  shape refusal — t7d4r1_contract_handler_wrong_shape_diagnosed; R13b the
  text cache — t7d4r1_contract_violation_texts_reused. All killed (R13, a
  first spelling that left the cache's `emplace` in place, was no mutant).
  No mutant for the two internal errors (`cells_of` on a class image, the
  `KDeref` `Function*` arm): unreachable by construction.
- *Not run:* the ladder and `ladder-judge.py` (#2452 and B3 move keys and
  the shape of every `this`), the sweep, the ratchet and the rungs other
  than execute and driver.
- *Gates* on fb6a14ad (the code of 455709e7;
  `run/local/2300-t7d4/gates-r1/summary.txt`): self-test green; unit
  4304 / 0 / 11 in all four modes; std STRICT 1054 / 0 / 4; execute rung
  42 (1205 s, 4.0 GB); driver rung 42 (1756 s, 4.5 GB).
- Filed: #2487 (`(***f)(1)` is not parsed); commented
  on #2393 (`D d{{}, 3}` with a `this` NSDMI in the base).

**T7d-4 review round 2 (2026-11-19).** One blocker, in B3: the lambda's
`+this->__this` (and `[*this]`'s `&this->__this`) were synthesized
OPERATOR expressions, and the resolver handed them to a user `operator+` /
`operator&` template — the capture's type is the `auto` member's, not yet
seen to be a pointer when the operator is picked, so [over.match.oper]/1's
built-in-only rule did not apply (`template<class T> T operator+(T)`: the
next object, 7 for 42, silently). A lambda's `this` is now a `ThisExpr`
whose one child is the capture it reads (`int_value` 1 for `[*this]`):
a prvalue to every predicate, and lowering emits the read or the built-in
address itself — no lookup sees it; `this->m` reaches the capture
directly. Its readers take the child (infer_type, the decltype scope,
expr_object_cv, the lowering's const probes), and resolve_auto's decltype
category rule no longer calls `this` an lvalue (`decltype(this)` was
`S*&`): `t7d4r2_lambda_this_no_operator_lookup`. `this = nullptr` (and
`++` / `--` / built-in `&` of `this`) is a lowering-time diagnostic in a
member function and a lambda (`t7d4r2_this_is_not_an_lvalue_diagnosed`;
it reached the executor as "lvalue kind not yet supported"). Mutants R14
(the child), R15 (the read), R16 (the diagnostic), R17 (the decltype
category): all killed (`run/local/2300-t7d4/r1/mutants.txt`). Filed #2488
(a union member's `m()` mem-initializer runs no NSDMI — pre-existing, the
review's nd/c17). Gates on ee9e0f1a (`run/local/2300-t7d4/gates-r2/
summary.txt`): self-test green; unit 4306 / 0 / 11 in all four modes; std
STRICT 1054 / 0 / 4; execute rung 42 (1253 s, 4.0 GB); driver rung 42
(1783 s, 4.5 GB). The ladder was not re-run: round 2's own ladder of
01dd9776 judged clean against the base, and this change moves no key.

**T7d-4 stage 2 / T7d-4 as landed (2026-11-19, commits 046d531,
fe118f2, 26a7c74, f3ff435 on 771b14e; the `[*this]` fix cdcc7da rides
along).** Everything stage 1 armed is deleted, and nothing that served a
host-cell object is left: no object is a host cell (§1.11 now describes
only the register model T7e removes). The deletion, by commit:

- *2a* — the overlays (`OverlayAccess`, `overlay_install` / `_find` /
  `_containing`, `end_overlay*`, `retire_overlays*`, `Block::overlays`,
  `overlay_cell`); the cell proxies (`cell_proxy` / `cell_proxy_value`,
  `kCellProxyTag`, the proxy table, `ObjectImage::cells`,
  `__cpplet_debug_cell_proxies`); `flatten` / `CellLeaf` and the #2298
  memcpy images (`cell_image`, `cell_writeback`, `cell_memmove`);
  `cell_target`, `cellify_this`, `byte_object` (now `is_gptr`),
  `cell_of_receiver`, `address_class`, the cell arms of `dynamic_cast`,
  `typeid`, a virtual call and a call through a virtual member function
  pointer, and the `dynamic_method_lookup` family only they used.
- *2b* — the cell dynamic type (`dynamic_class_of`, `whole_object_this`
  and `Env::this_ptr` / `this_obj` / `this_cls`, `resolve_subobject`,
  `virtual_step_anchor`, `anchored_offset`, `collect_subobjects`,
  `zero_chain`) with the #645 anchor's class proof that served only it
  (`PtrMeta::obj_cls`, `Place::cls`, `named_object_class`,
  `prove_complete` / `prove_deref_place` / `prove_pointer`,
  `located_class`, `locate_in` / `locate_cell`, `root_member_object`);
  `enter_field_slot`'s runtime remap and `find_field_path`;
  `typeinfo_cell` and its pools; `CoroFrame::cell` and every cell arm of
  the coroutine intrinsics; `ExcObject::value` / `converted`,
  `dead_catch_temps_`, the cell handler bindings and the cell
  `exc_release`; `refuse_char_view_of_cell`.
- *2c* — the cell `this` of an `NsdmiInit`, `KThrow`'s host-cell
  copy-initialisation of a class exception object; `cells_of` narrowed
  and documented at the site as the guard of a value stored into a
  REGISTER slot (an image there is an internal error), `encode_cells` /
  `decode_cells` documented in guest_memory.h as the register codec
  (`register_list_of` the one decoding) — all three until T7e.
- *Size*: src −2239 / +242 lines, **−1997 net** (2a −1071, 2b −817, 2c
  −109), inside the −1.5–2.5 K estimate.
- *What replaced the arms.* A non-null `Value*` where an object is served
  (a member function's `this`, a virtual call, `dynamic_cast`, a
  derived <-> base or virtual-base conversion, memcpy / memset, a
  coroutine frame, a default member initializer) is `refuse_host_cell`'s
  internal error; a `Value*` stored into bytes is the codec's. A
  placement new of a type with no byte layout is `refuse_unless_bytes`
  (Q9 a; `t7d4s2_q9_placement_new_refused_diagnosed`, a pin: before stage
  2 the overlay path's `default_value` refused it with the same message),
  a `delete` of such a class `refuse_no_layout`.
- *Tests.* Eleven tests named for a bridge pin plain C++ behaviour and
  are renamed with a note of the old name (`t7a_overlay_*` ->
  `t7a_placed_*`, `t7a_ub_overlay_*` -> `t7a_ub_placed_*`,
  `t7a_cell_pointer_in_bytes` -> `t7a_local_pointer_in_bytes`,
  `t7a_memcpy_host_cells` -> `t7a_memcpy_locals_and_members`,
  `t7c2_member_pointer_diamond_cell` -> `t7c2_member_pointer_diamond`,
  `target_t7c_union_into_cell_class` -> `target_t7c_union_member_of_class`,
  `placement_new_alternating_types_reuse_cells` -> `…_reuse_storage`);
  the three diagnosed goldens moved by the note's three lines only.
  `t7d2b_polymorphic_heap_bytes` read the proxy census; it now checks the
  memcpy'd pointer is the object's address (g++ 42). None tested the
  bridge itself, so none was deleted. (Comments of other tests that
  narrate the bridges' history are left as history.)
- *The `[*this]` fix (cdcc7da, a separate commit, pre-existing).* In a
  non-mutable `[*this]` lambda `this` is `const W*`
  ([expr.prim.lambda.closure]/12); cpplet typed it `W*` — `pick(this)`
  chose `pick(W*)` silently, `decltype(this)` was `W*`, and `this->v = 1`
  / `bump()` on the copy were accepted (g++ / clang reject). The closure's
  own `this` that bind_capture_types synthesizes to reach a capture is
  stamped (`int_value` 2) and answered with the call operator's cv
  (`closure_object_is_const`); infer_type's `[*this]` arm makes the
  pointee const there. `t7d4_star_this_const_in_nonmutable_lambda`
  (static_assert failure -> 42), `t7d4_star_this_const_write_diagnosed`
  (ran, 41 -> rejected), `t7d4_star_this_const_call_diagnosed` (ran, 8 ->
  rejected).
- *Issues.* The four pre-existing traps this round was asked to file were
  already filed by review round 3: #2489 (`[this]` lambda in a member
  coroutine, "null pointer deref"), #2490 (a coroutine's `const&` local
  bound to a temporary, "before it is bound"), #2491 (a generic lambda
  returning a lambda capturing its `auto` parameter, the misleading Q9
  message — commented with a smaller shape: an init-capture
  `[y = x]` of the parameter is what it needs), #2492 (`[*this]` with an
  inner `[this]`, "read of uninitialised memory"). Each re-checked on
  g++ 13 (42) and on this head (unchanged).
- *Performance* (callgrind Ir of the whole process, base 771b14e vs this
  head; `run/local/2300-t7d4/perf/`): a virtual-dispatch loop (200 k
  calls through a base pointer) 7.689 G -> 7.522 G (−2.2 %); a
  member-heavy loop (100 k copies / assignments of a nested class) 11.349 G
  -> 10.676 G (−5.9 %); `placement_new_alternating_types_reuse_storage`
  −1.3 %, `array_member_copy_over_unroll_limit` −1.8 %,
  `t7d2b_polymorphic_heap_bytes` −0.4 %, `t7d2b_deque_raw_storage`
  (compile-dominated) −0.01 %. The saving is the byte paths' overlay
  checks (`b->overlays`, `OverlayAccess` around every byte access) and the
  proxy tag tests. Wall times were taken while the gates ran beside them
  and are noise (best of three: vloop 0.66 / 0.72 s, mloop 0.85 / 0.95 s).
- *Mutants* (`run/local/2300-t7d4/mutants_s2.py`, results
  `mutants_s2.txt`; each reverts one new check in a copy of the tree, the
  named tests run STRICT): S1 the closure `this` stamp (`int_value` 2),
  S2 `expr_object_cv`'s closure-this arm — killed by
  t7d4_star_this_const_{write,call}_diagnosed; S3 infer_type's const
  pointee — t7d4_star_this_const_in_nonmutable_lambda; S5
  `closure_object_is_const`'s `operator()` arm — all three; S6
  `refuse_unless_bytes` in a placement new —
  t7d4s2_q9_placement_new_refused_diagnosed (without it the object is
  default-initialised in bytes it has no layout for). Survived: S4, the
  predicate's `LambdaExpr` arm (a scope inside a lambda body before it is
  hoisted): every shape tried asks after hoisting — a trailing return
  type or `noexcept` names the ENCLOSING `this` (g++ agrees). It was
  first kept "for the pre-hoist scope", but there is no such scope: the
  nodes the predicate is asked about are synthesized by bind_capture_types
  in the hoisted `operator()` only, so the follow-up below made the arm an
  internal error; S7 `refuse_host_cell`'s check: unreachable by
  construction (no producer of a host-cell object is left), as the
  internal errors of review r1. A first run of the mutants was void (it
  ran the main tree's binary: `tests/run-one.sh` takes the repository
  root of the copy, which is inside the worktree; `CPPLET=` fixes it).
- *Gates* on the final head (code of cdcc7da; f3ff435 adds one test and
  the docs commit none; `run/local/2300-t7d4/gates-s2/summary.txt`, rc /
  seconds / peak RSS): self-test green; unit 4310 / 0 / 11 in all four
  modes (`cpplet-test` plain re-run on the final head after the test was
  added; STRICT 345 s, bash 251 s / STRICT 215 s, ≈ 0.3 GB); std STRICT
  1054 / 0 / 4 (682 s, 0.5 GB); `untyped-ratchet.sh -j 3` NON-EXEMPT 0,
  OK (664 s, 1.0 GB); execute rung 42 (1172 s, 3.98 GB — base 1253 s,
  4.0 GB); driver rung 42 (1648 s, 4.45 GB — base 1783 s, 4.5 GB). Not
  run: the ladder (no key or lookup moves; the `[*this]` fix stamps an
  `int_value` on a synthesized node and answers a cv), the sweep, the
  other rungs.
- *Not pushed.* The backup push to `wip/t7d4` the coordinator asked for
  was refused by this session's permission classifier; the commits are
  local only.
- *Left for T7e*: §1.11 and §3 T7e (refreshed).
- *Follow-up (review s2 should-fix).* A `[*this]` copy taken in a CONST
  member function is a `const W` ([expr.prim.lambda.capture]/10: the
  member has the type of `*this`), mutable lambda or not; cpplet typed the
  member `W`, so in `[*this]() mutable` of a const member `pick(this)`
  chose `pick(W*)` (silent, g++ 2), and the per-instance closure of a
  class template's member was wrong the same way (also non-mutable).
  `star_this_capture_type` (deduce_members.cpp) now types the field `const W`
  there, called by both field builders (bind_capture_types for the
  primary closure, instantiate_closures.cpp for a per-instance one), and every
  reader takes the cv from the field: infer_type's `[*this]` arm (the
  `already_const` path), `expr_object_cv` through `this->__this`, and the
  lowering's `ast_pointer_deref_const` `[*this]` arm, which read only the
  call operator's cv and now reads the field access
  (`ast_receiver_is_const`). The deduced-mutation pass walks a lambda's
  original body AND its hoisted `operator()`, so a write to the copy was
  reported twice (pre-existing for a non-mutable `[*this]` in a const
  member; the const field would have doubled the mutable case too): it
  now reports once per position (`has_error_at`).
  `closure_object_is_const`'s `LambdaExpr` arm is an internal error (see
  S4 above). Not done: p/bad/b7 (`S* p = this` in a `[*this]` lambda) —
  cpplet accepts every const-dropping pointer conversion, filed as #2498.
  Mutants (`run/local/2300-t7d4-fu/mutants.py`, `mutants.txt`; each in
  its own copy of the tree): M1 `star_this_capture_type` never adds const,
  M2 its primary-closure call, M3 its per-instance call (the class-template
  half of the first test), M4 the duplicate guard — all killed. M5 the
  internal error back to the old answer, and M6 the lowering arm back to
  the call operator's cv, survive the whole tree_interp kind (3399 / 0 /
  10): M5 by construction (no valid program reaches it); M6 because every
  shape tried (`this->f()`, `(*this)[0]`, `(*this)(0)`, `this->m.g()`,
  `self.f()` through `auto&`, generic and class-template lambdas) is
  already pinned by the semantic pick, which reads the field — the arm is
  kept agreeing with it, not as a tested decision.
  Gates (`run/local/2300-t7d4-fu/gates/summary.txt`): self-test green;
  unit 4313 / 0 / 11 in all four modes; std STRICT 1054 / 0 / 4 (708 s,
  0.5 GB); execute rung 42 (1038 s, 4.1 GB, alone).
  Tests: `t7d4_star_this_copy_const_in_const_member` (static_assert
  failure -> 42), `t7d4_star_this_copy_const_call_diagnosed` (ran, 8 ->
  rejected), `t7d4_star_this_copy_write_once_diagnosed` (4 lines -> 3).
  Filed while writing them: #2495 (a class with a user destructor: its
  name in a member lambda is rewritten as a member), #2496 (`[*this]` runs
  no copy constructor), #2497 (an implicit move ctor moves a `const`
  member). Review s2 items filed: #2493 (`unhandled_exception` runs with
  no active exception), #2494 (init-capture over an `auto` local from a
  function template); the rest were duplicates and got comments: #2095
  (coroutine local polymorphic / `explicit`), #1005 (coroutine
  polymorphic by-value parameter), #2386 (`alignas` local; the placement
  array-new trap), #1566 (`is_same_v<remove_reference_t<decltype(x)>, …>`
  in a template is false — the `std::visit` wrong arm; raised to high),
  #2490 (a coroutine reference local bound to a local).

*Gates*, every sub-step: the full list at the head of §3, plus callgrind
(a virtual-dispatch loop, the T7c-2 member-heavy and container-heavy
guests) and the execute / driver rungs' wall time and RSS side by side
with the base; mutation testing of the new predicates (the vptr store's
placement, the thunk adjustments, the slot computation, the virtual
step).

*Recommendation: the four landings above.* T7c-2 showed what one landing
of the whole program's fallout costs (four review rounds, three of them
on shapes the rungs found); T7d's fallout is of the same kind, so it is
cut where the mechanism changes. The intermediate cost is small because
the bridges T7d-2 keeps already exist: the cell dynamic type stays for
virtual-base classes one landing longer (no new code), about ten
bridge-pinning tests are re-pinned on a virtual-base class in T7d-2 and
deleted in T7d-4, and `InitVPtrs` needs a no-op arm for a cell `this`. The
ABI step (T7d-1) is reviewable alone because member-pointer bytes make it
observable against g++ and clang. **Alternative: three landings** — T7d-1
as above, T7d-2 + T7d-3 as ONE landing with two internal stages (as
T7c-2b/2c/2d), then T7d-4. It saves one full gate (≈ 3 h of rungs on this
machine) and the double re-pin, and never has a period where virtual-base
classes are cells while their polymorphic bases are bytes; it costs a
+3.4–4.8 K landing whose review covers both new mechanisms and the
iostreams at once.

*Open questions for the user* (each with the recommended option first):

- **Q1 — where the vtable lives.** (a) A host record behind an address
  point in a CODE allocation of the group's ABI size: the numbers are the
  ABI's (slot offsets, offset-to-top, vbase offsets), the bytes are not
  data, so `((void**)vptr)[-1]` traps — Miri's model (a vtable is not
  readable memory) and §1.8's rule for the code region. (b) Real bytes in
  a read-only DATA block (function entries as code addresses, the RTTI
  pointer, offset-to-top): g++-style vtable peeking works, at the cost of a
  second encoding of what the record already holds and of making
  undefined reads succeed. (c) No group layout: the vptr is a per-class
  token — rejected, it cannot give the Virtual member pointer its bytes.
- **Q2 — what dispatch reads.** (a) The faithful path: vptr → record →
  the entry at the callee's ABI slot → a function or a thunk; [class.cdtor]
  and the Virtual member pointer then need nothing of their own. (b)
  vptr → most-derived class + offset-to-top → today's overrider search
  (`dynamic_method_lookup`) + a layout-computed `this` adjustment: less
  code, but two notions of "slot" and a search per call.
- **Q3 — the dynamic type while virtual-base classes are still cells**
  (only with the recommended split). (a) `dynamic_class_of` answers it
  with two arms, a byte object's vptr and a cell's `Value::type` /
  `this_cls` — one predicate, the cell arm deleted in T7d-4. (b) Avoid the
  question by the three-landing alternative.
- **Q4 — the construction vtable of a base-subobject ctor / dtor.** (a)
  The executor passes a construction context (complete class, complete
  object address) from a `ctor_subobject_call` to the callee's activation;
  the ABI computes the construction group (2.6); no lowering change. (b)
  Itanium's VTT as a hidden parameter replacing `__most_derived`: the ABI's
  own mechanism, but a lowering change at every ctor / dtor call of a
  class with virtual bases, for a pointer only a separately compiling
  backend needs. (c) Keep `this_cls`'s stack scan — rejected (§1.7 deletes
  it).
- **Q5 — the RTTI object.** (a) A `std::type_info` object in the ABI's
  layout (`CXXABI::type_info_model`: vptr + name pointer), which
  std/typeinfo declares as its one data member, shape-checked by the
  executor; `before` / `hash_code` from the name — the executor plays the
  compiler that emits RTTI, std/ the runtime library that declares it, as
  libstdc++ does. (b) An opaque `std::type_info` (no data member the
  executor knows) whose `name()` / `before()` / `hash_code()` call
  explicit-operand intrinsics on `this`, the executor keeping an address →
  type map. (c) Keep `__n` / `__id` by name — rejected (V8). Sub-question:
  `name()` keeps cpplet's spelling (implementation-defined, [type.info]/9)
  rather than the Itanium mangled name, which would need the mangler
  target-abi.md §4 defers to "when `type_info::name()` needs it" —
  recommended: keep.
- **Q6 — the field-name readers as a sub-step of their own?** (a) No:
  the two that do not depend on the dynamic type (P2741's message, the
  coroutine promise) ride in T7d-1, std::type_info's in T7d-2 where RTTI
  objects become bytes. (b) A small T7d-0 for all of V8 first, with an
  intrinsic-based type_info (Q5 b) that T7d-2 then re-does — an extra full
  gate for ~200 lines.
- **Q7 — the split.** (a) Four landings, (b) three (above), (c) one
  landing with four internal stages — rejected after T7c-2b/2c/2d.
- **Q8 — a vptr in a copied image.** (a) Only `InitVPtrs` and
  memcpy / memmove write vptr bytes; a class image stored into an object of
  a dynamic class never writes the destination's vptr (slicing is correct
  by construction) and a whole-object image store of a dynamic class
  outside its in-place construction is an internal error. (b) Images copy
  the vptr like any bytes and every slicing path re-stamps it — a missed
  path dispatches to the derived class silently.
- **Q9 — a class with no valid layout found by T7d-4's census.** (a) A
  loud refusal where such an object would be created (no class object is
  ever a cell after T7d), with an issue per shape. (b) Keep the bridges
  for it until T7e.

**Decisions (2026-11-15, the plan approved).** The user's: **Q7 (a)**,
four landings T7d-1 … T7d-4; **Q1 (a)**, a vtable is a host record behind
an address point in a code-region allocation of the group's ABI size, its
bytes unreadable; **Q2 (a)**, dispatch reads the entry at the callee's ABI
slot, a function or a thunk; **Q5 (a)**, `std::type_info` in
`CXXABI::type_info_model`'s layout, declared by std/typeinfo and
shape-checked by the executor, `name()` keeping cpplet's spelling. The
coordinator's, on the recommended options: **Q3 (a)**, one
`dynamic_class_of` with a byte arm and a cell arm until T7d-4; **Q4 (a)**,
an executor construction context passed at a `ctor_subobject_call`, no
VTT parameter; **Q6 (a)**, no T7d-0 — P2741's message and the coroutine
promise ride in T7d-1, std::type_info in T7d-2; **Q8 (a)**, only
`InitVPtrs` and memcpy / memmove write vptr bytes, any other whole-object
image store of a dynamic class is an internal error; **Q9 (a)**, a class
with no valid layout is refused loudly where its object would be created.

**T7d-1 as landed (2026-11-15).** As planned, with these deviations:

- *The ABI.* `CXXABI::vtable_layout(shape, layout, virtuals)` (src/target/
  itanium_vtable.cpp; target-abi.md §4 "As landed (T7d-1)") takes the
  record's layout with its shape, so the vtable builder never lays a record
  out. It builds the class's subobject graph (one node per dynamic base
  subobject, a virtual base shared), then the primary slots per class, the
  final overrider of each entry for its subobject — among the classes on a
  path from the complete object down to the subobject that DECLARES the
  slot's function, the undominated one — and the group (primary, the
  non-virtual secondaries in preorder, the virtual bases'). A `VTableEntry`
  is `{kind, slot, overrider}`: the thunk adjustments (`this`, the vcall
  offset, the covariant return) were computed in a first cut and DELETED
  before landing — nothing consumes them before T7d-2's dispatch, and the
  ABI layer declares nothing ahead of its consumer. The vcall- and
  vbase-offset components are not laid out either (T7d-3): the address
  points and the group size of a class with virtual bases are therefore not
  yet the ABI's, while every function entry's offset FROM an address point
  is. The IR's `VirtualSet` (`Lowerer::build_abi_vtables`, at the end of
  lowering, bases first) lists every base function each declared virtual
  function overrides (`matches_override`, at every depth) and whether its
  covariant return moves the pointer (`return_needs_adjustment`, through
  `base_subobject_offset`).
- *The Virtual form needs no lowering stamp.* `&C::f` stays a `FuncAddr`;
  the executor makes the value (`GuestMemory::member_function_ptr`, from
  `virtual_member_offset` over the class's group), so the IR, the ladder
  and the census do not move. A call resolves the callee once the object
  is known (`kont_call_arg`'s first argument, `virtual_member_callee`): the
  vtable of the dynamic class's group at the static class's subobject
  offset plus `adj`, the entry at the pointer's offset — a forged offset
  (outside the vtable, inside a slot, a destructor's slot, above the
  target's `ptrdiff_t`) or a class with no vtable traps. Which slot `&C::f`
  NAMES is the ABI's answer (`VTableLayout::method_offsets`, review r1 B2),
  never an IR search. #611's name search on the dynamic class
  (`dynamic_method_lookup`) is deleted from the member-pointer call: it
  picked the first match when a class has two subobjects of the same base
  (`t7d1_virtual_member_pointer_calls` check 63, red on the base). Until
  T7d-2 every polymorphic object is a cell, whose pointer is the whole
  object, so the subobject of the pointer's class is found in the dynamic
  class's layout (`resolve_subobject`, review r1 B1 / S2): every subobject
  of that class, through virtual bases too; a unique one is the answer;
  of several (a repeated base) the pointer's #645 anchor — the byte
  position the explicit base conversions moved it to, which a host-cell
  `Convert` now updates — picks the one AT it, else the one reached
  through the subobject at it (a virtual step moves no anchor); anything
  else traps, never a guess.
- *P2741.* A pre-scope desugar (`desugar_static_assert_messages`) rewrites
  a non-literal message `M` to `__cpplet_static_assert_message(M.data(),
  M.size())`, a compiler builtin whose two operands are explicit: the
  characters are copied inside the full-expression, while `M`'s
  temporaries live; `evaluate_to_string` returns them. An empty message
  adds no separator. `M` is evaluated twice (once per member call): both
  are constant evaluations, so nothing can observe it but the time; one
  evaluation would need a desugar to a generic lambda ahead of
  `lower_lambdas`, a heavier mechanism for no observable difference
  (review r1 N2). Since review r1 the lowering checks the two operands'
  types ([dcl.pre]/12: `data()` convertible to `const char*`, `size()` to
  `std::size_t` — on every static_assert, its condition true or not, S3;
  the IR erases enumeration identity, so a scoped-enumeration `size()` is
  not caught), and a message whose evaluation fails is reported as "must
  be produced by a constant expression" instead of dropped (N1).
- *The coroutine frame.* Its state, promise and `__this` are read by
  POSITION, a contract header (src/ir/coroutine_frame_layout.h)
  shared with the frame builder, which `static_assert`s it — not a stamp on
  the class: the frame class is cpplet's own, and its order is fixed by
  construction.

Tests (each red on the base, green on the head; the behavioural ones 42
under g++ and clang at -m64 and -m32): `target_t7d1_virtual_member_
pointer_bytes` (50), `target_t7d1_virtual_member_pointer_vbases` (50; its
check 56, the final overrider on the second path to a shared virtual base,
was added for the surviving mutant V8), `t7d1_virtual_member_pointer_calls`
(63), `t7d1_static_assert_user_message` (the messages dropped),
`t7d1_ub_virtual_member_pointer_{forged_offset,misaligned_offset,
destructor_slot}_diagnosed` (the base's "no vtable exists (T7d)" trap; the
misaligned one added for the surviving mutant V26),
`t7d1_ub_virtual_member_pointer_pure_in_ctor_diagnosed` (green on both:
pins the pure-virtual check that moved); `t7c2_ub_member_function_pointer_
virtual_form_diagnosed` re-blessed (`S` has no vtable). Filed on the way:
#2441 (std/any's `any_cast<T&>`).

Gates (code at f003495f, base ea63361f built side by side): `make`
clean; `run-harness-selftest.sh` ok; unit 4194 passed / 0 failed / 11
skipped through `cpplet-test` plain and STRICT and `run-unit.sh` plain and
STRICT (base `cpplet-test` plain 4187 / 0 / 11; 4195 with the two test
edits of the mutation round, re-run plain, tree_interp STRICT 3285 / 0 /
10); std STRICT 1052 / 0 / 5 (base 1052 / 0 / 5); `target-oracle.sh` ok
(468 compilations of 94 corpus files, 968 runs); the sweep 212 / 213 clean
at -j 2, `named_character_table_data.cpp` over the 45 s wall and clean
alone (49 s); the untyped ratchet 0 non-exempt; the ownership census's
`bad` counts identical (MaterializeInit 7, every other kind 0; `checked`
grows with the landing's own code); the ladder rc 0, `placeholders=6
concrete=1` on both, `ladder-judge.py` rc 0 — no function gains a
Placeholder, no new site; every rung at 42 — p1–p7, parser 299 s, tparser
307 s, scopes 607 s, resolve 602 s, instantiate 601 s, lower 824 s /
3.34 GB; side by side with the base: execute 957 s / 3815 MB vs 949 s /
3804 MB, driver 1353 s / 4255 MB vs 1394 s / 4199 MB. Callgrind
(`--execute`, compile included, run/local/2300-t7d/bench): the T7c-2
member-heavy loop 10.77 G Ir vs 10.82 G, the container-heavy guest 21.506 G
vs 21.507 G, a virtual-call loop with calls through virtual member
pointers 2.43 G vs 2.46 G. Mutants (run/local/2300-t7d/muts.py, a separate
worktree): 34 non-equivalent, all KILLED — V8 (no domination among the
final overrider's candidates) and V26 (a misaligned offset rounded to a
slot) survived the first run and drove the tests above; one documented
equivalent, E1 (the slot-reuse scan widened to the class's own new slots:
no function of a class overrides another of the same class).

**T7d-1 review round 1 (2026-11-16).** Not landable; every finding fixed:

- *B1 (blocking, a regression).* A pointer to a virtual function of a class
  NOT itself a virtual base but inside one (`D : virtual V`, `V : U`; U a
  secondary base of V; one level deeper, `E : D2`) trapped "a host-cell
  pointer cannot name (#2415)" where the base and the oracles gave the
  final overrider: the subobject was located only through
  `base_subobject_offset` or a `vbases` entry of the pointer's class
  itself. `resolve_subobject` enumerates every subobject of the class
  (above); the message cites no issue.
- *B2 (blocking).* In a covariant chain whose first override needs a
  return adjustment (a new slot) and whose second reuses it, `&CC::get`
  named slot 0 (the IR's fallback took the first slot whose overrider was
  the function). "Which slot does `&C::f` name" is the ABI's policy now
  (`VTableLayout::method_offsets`: the slot of the function it overrides in
  the NEAREST class of the primary chain that declares one, when no return
  adjustment is needed — clang's `FindNearestOverriddenMethod` /
  `getMethodVTableIndex`); the slot layout follows the same rule, and the
  IR's search loops are deleted.
- *S1.* Forged bytes `ptr = 0x8000000000000001` called slot 0: the decoded
  offset 2^63 lost its top bit in the executor's `(offset << 1) | 1`. The
  Itanium decode refuses a vtable offset above the target's largest
  `ptrdiff_t` (`2^(8w-1) - 1`, w the target's `ptrdiff_t` bytes), and so
  does the encode.
- *S2.* With A both a non-virtual and a virtual base, a pointer to the
  non-virtual A dispatched through the virtual one (52). The anchor rule
  above resolves both; a direct virtual call on the virtual A (p/b3, also
  wrong on the base) is the name-search dispatch T7d-2 replaces: filed.
- *S3 / N1 / N2.* Above. *N3.* The i386 claim was "cross-checked by the
  target oracle"; the oracle is `-fsyntax-only`, so the wording now says
  what is checked (the -m32 runs of g++ / clang). An i386 golden of
  `vtable_layout` is not feasible before T7e: a non-default target is
  accepted only with `--dump-target` / `--dump-predefined-macros`, and no
  dump shows a member pointer's bytes.

Tests: `t7d1_virtual_member_pointer_subobjects` (b1, p4 and the repeated
bases; the first cut trapped, the base returned 58), checks 73–76 of
`target_t7d1_virtual_member_pointer_bytes` (the covariant chains; the first
cut 73), `t7d1_ub_virtual_member_pointer_negative_offset_diagnosed` (the
first cut 50), `t7d1_static_assert_message_ill_formed` (S3, N1). Filed:
#2442 (`std::cout << (a.*pm)()` rejected, "operator bool is explicit"),
#2443 (p/b3: the direct virtual call on a base that is both virtual and
non-virtual — T7d-2's dispatch), #2444 (a non-constexpr function accepted
in a constant expression — probe s8); #2065 commented (p/p9b: a covariant
return through a non-zero base offset called through the base type traps —
T7d-2's thunks). Not reproduced: `!pm` on a member function pointer (data
and function, null and not, in a constant expression and through an NTTP:
42 on base and head).

Gates of round 1 (code at ddcd3946 + the test edit c1ded260, base
ea63361f, unmoved): unit 4198 passed / 0 failed / 11 skipped through
`cpplet-test` plain and STRICT and `run-unit.sh` plain and STRICT; std
STRICT 1052 / 0 / 5; `target-oracle.sh` ok (468 compilations of 94 corpus
files, 968 runs); the sweep 212 / 213 at -j 2, `named_character_table_
data.cpp` over the 45 s wall and clean alone (49 s); the ratchet 0; the
round touches the lowering (the static_assert message check), so the
census, the ladder and the judge were re-run, not scoped: the census's
`bad` counts identical to the base (MaterializeInit 7, every other kind
0), the ladder rc 0 `placeholders=6 concrete=1`, `ladder-judge.py` rc 0
with no gain and no new site; every rung at 42 — p1–p7, parser 295 s,
tparser 296 s, scopes 579 s, resolve 596 s, instantiate 574 s, lower
842 s / 3.35 GB; side by side with the base: execute 990 s / 3820 MB vs
964 s / 3789 MB, driver 1371 s / 4275 MB vs 1322 s / 4214 MB (±4 % between
pairs on this container). Callgrind: member-heavy 10.77 G Ir vs 10.82 G,
container-heavy 21.507 G vs 21.507 G, the virtual-call bench 2.471 G vs
2.460 G (+0.45 %: the subobject enumeration per call through a virtual
member pointer). Mutants (`muts.py`, rewritten for the round's code): 43
non-equivalent, all KILLED — R1–R16 over the round's code with the
round-0 ones that still apply; one documented equivalent, E2 (R2: the
overridden function searched past the NEAREST class of the primary chain —
the nearest override needs a return adjustment only if every farther one
does, because a covariant return type derives from the nearer one's, so a
farther no-adjustment slot never exists; and when the nearest needs none,
it named the farther function's slot already). Round 0's E1 is gone with
the code it mutated. The reviewer's probes (run/local/2300-t7d-review/p):
b1, b2, b3b, p2, p4, p4_a–p4_g, p6 now print what g++ does; b4 traps;
p9 / p9b / p9c (#2065, T7d-2), t0 (`printf`, pre-existing) and b3's
direct call (#2443) are the filed ones.

**T7d-1 review round 2 (2026-11-16).** Every round-1 fix confirmed; two
blocking findings, both fixed:

- *R2-1 — the P2741 check was not one-sided.* It refused valid programs
  clang accepts (and the base ran): a `size()` of class type with
  `operator size_t`, a `bool` `size()`, a `data()` of class type with
  `operator const char*`, a `nullptr_t` `data()` (which the IR spells as
  a pointer to `void`). `check_static_assert_message` now refuses only a
  PROVABLE mismatch — a `data()` of arithmetic type, of pointer to (or array
  of) anything but `char`; a `size()` of floating or pointer type — and
  converts a class operand through its conversion functions
  (`apply_user_conversion`, to `const char*` / the target's `size_t`), so
  its message is shown. Let through, unprovable in the IR: a pointer to
  `void`, a scoped-enumeration `size()` (the review's s24, a documented
  nit), an untyped operand (a missing `data()` is then reported when the
  message is evaluated). Test `t7d1_static_assert_message_conversions`
  (the four shapes and a reference to a `char` array; every message as
  clang prints it).
- *R2-2 — a dropped `Convert` (pre-existing, made a wrong final overrider
  by the anchor rule).* `static_cast<DD&>(static_cast<B2&>(a))` with A a
  repeated base of DD lowered to `AddrOf(a)` restamped `DD&`: the #2157
  restamp of a reference cast over a reference-valued operand overwrote the
  inner cast's class, so base_adjust saw `A&` -> `DD&` (two A subobjects,
  no offset) and the B2 -> DD step vanished — a wrong address for a byte
  object too (nest4: 50 on main and head). The outer cast is a `Convert` of
  the inner one now (lower_expr.cpp), which base_adjust stamps with the
  base offset (#2065) like a pointer cast's; a zero offset leaves an
  unstamped `Convert`, the relabel it was. Tests `nested_reference_static_
  cast_repeated_base` (nest4 and its zero-offset / polymorphic / four-deep
  forms; 50 on the base) and `t7d1_virtual_member_pointer_after_nested_
  casts` (r2f; 50 on round 1). r2i check 51 is right now; its check 57
  (`static_cast<X&>(static_cast<Y1&>(r))` with `Y1` a VIRTUAL base) traps
  loudly — a virtual step moves no anchor and two A subobjects remain — and
  is right once T7d-3 makes the virtual step a `Convert`.
- *Filed (pre-existing on the base, not fixed by the root-cause fix):*
  #2445 (crash1 / r2k: host SIGSEGV / heap corruption from `q += 2` on an
  array member through the second repeated-base subobject), #2446 (r2l: a
  member of that subobject through an `A*` read / written in the wrong
  subobject — a silent 50, or "one-past-the-end"; `pa->a += 5` then
  `~B1` traps "FieldAccess parent is not a struct value"), #2447 (`p + q`
  accepted at compile time), #2448 (found writing the round's test:
  `&static_cast<B2&>(dd)` as an operand of `==` lowers to a READ of `dd`);
  #2442 commented (`std::cout << !pg`: the explicit `basic_ios::operator
  bool` with the built-in shift).

Gates of round 2 (code at 979571d5 + the test edit after it, base
ea63361f, unmoved; the round touches the lowering, so nothing is scoped):
unit 4201 passed / 0 failed / 11 skipped through `cpplet-test` plain and
STRICT and `run-unit.sh` plain and STRICT; std STRICT 1052 / 0 / 5;
`target-oracle.sh` ok (468 compilations of 94 corpus files, 968 runs); the
sweep 212 / 213, `named_character_table_data.cpp` over the 45 s wall and
clean alone (48 s); the ratchet 0; the census's `bad` counts identical to
the base (MaterializeInit 7, every other kind 0); the ladder rc 0
`placeholders=6 concrete=1`, `ladder-judge.py` rc 0 with no gain and no
new site; every rung at 42 — p1–p7, parser 292 s, tparser 293 s, scopes
586 s, resolve 586 s, instantiate 574 s, lower 848 s / 3.34 GB; side by
side with the base: execute 975 s / 3821 MB vs 933 s / 3789 MB, driver
1385 s / 4266 MB vs 1338 s / 4199 MB. Callgrind: member-heavy 10.77 G Ir vs
10.82 G, container-heavy 21.507 G vs 21.507 G, the virtual-call bench
2.471 G vs 2.460 G. Mutants: 50, of which 48 non-equivalent all KILLED —
R13–R22 over the round's code with the earlier ones that still apply; R20
(an integer `data()` accepted) survived its first run and drove the `ID` /
`NA` cases of `t7d1_static_assert_message_ill_formed`. Two documented
equivalents: E2 (round 1) and E3 — the check's array arm: the builtin's
array argument is decayed by the lowering before the check (a `const char
(&)[N]` `data()` arrives as `const char*`), so the arm is a guard only.

**T7d-1 review round 3 (2026-11-16).** R2-1 and R2-2 confirmed; one
blocker, fixed:

- *The anchor rule guessed after a virtual step* (r3f: `Y1& y1 = r; X& x =
  y1;` with `R : Y2, Q`, `Q : virtual Y1` — Y2's A sits at offset 0 and the
  anchor, unmoved by the step through the virtual base, matched it: 50).
  Fixed at the root, both halves:
  - *the step is seen*: base_adjust stamps a derived -> base conversion
    through a virtual base (ONE subobject, `virtual_base_conversion`,
    ir.h) as `Convert` 6 (`Convert virtual` in a dump) on every edge it
    already covers; the executor moves a host cell's anchor to the base's
    subobject in the complete object's layout (`virtual_step_anchor`) —
    T7d-3 gives the same node a byte address's vbase-offset read;
  - *the anchor proves, or says nothing*: it now records the CLASS at its
    offset (`PtrMeta::obj_cls`, carried through a place by `Place::cls`):
    `&v` of a named class object, a `Convert` 2 / 3 whose source anchor was
    proven, a `Convert` 6 from a proven source. Every other producer — an
    anchor rebuilt from a place (which cannot tell the whole cell from the
    base subobject a cell pointer designates), `p ± n`, a fresh allocation,
    `this`, `dynamic_cast`'s result, an element `p[i]` with `i != 0` —
    leaves it classless, and a classless anchor proves nothing
    (`anchored_offset`). The only unseen steps left are zero-offset
    non-virtual relabels, which move neither the address nor the offset: the
    answer is the `want` subobject at the anchor's offset joined to its class
    by a chain of offset-0 non-virtual bases (up or down), else the call
    traps. r3f, r3e and r2i (checks 57–59) are right now; r2j's array
    element and heap object (no proven class) and r2a's `uintptr_t` round
    trip trap — loud, never a wrong subobject.
- *Nit 2.* The trap no longer names a sub-step; it says the pointer
  records a subobject only through its explicit base conversions.
- *Nit 3.* Let through as unprovable (documented): a `data()` whose class
  converts only to `const void*` (s36: the conversion yields a pointer to
  `void`, which is how `nullptr_t` lowers too), a scoped-enumeration
  `size()`.
- Tests: `t7d1_virtual_member_pointer_virtual_step` (r3f, r3e and cast
  chains; 50 on the base), `t7d1_virtual_member_pointer_unproven_subobject_
  diagnosed` (a `new DD` reached through `B2*`: the trap, never a guess).
  Filed: #2449 (a conversion function TEMPLATE yields null —
  `const char* s = P<int>{"tm"};`, the review's tconv / s37), #2450 (a
  host-cell pointer round-tripped through `uintptr_t` traps naming a host
  address); #2443 commented with the r3f shape on the direct call (the same
  name-search dispatch, T7d-2).

Gates of round 3 (code at 4a2bbee3 + the test edits after it, base
ea63361f, unmoved; the round touches base_adjust, so nothing is scoped):
unit 4203 passed / 0 failed / 11 skipped through `cpplet-test` plain and
STRICT and `run-unit.sh` plain and STRICT; std STRICT 1052 / 0 / 5;
`target-oracle.sh` ok; the sweep 212 / 213, `named_character_table_data.cpp`
over the 45 s wall and clean alone (49 s); the ratchet 0; the census's
`bad` counts identical to the base (MaterializeInit 7, every other kind
0); the ladder rc 0 `placeholders=6 concrete=1`, `ladder-judge.py` rc 0
with no gain and no new site (the whole-program dump gains 285 `Convert
virtual` nodes — std/'s iostreams through `virtual public basic_ios` —
and no Placeholder); every rung at 42 — p1–p7, parser 294 s, tparser 307 s, scopes 582 s, resolve 593 s,
instantiate 609 s, lower 856 s / 3.35 GB; side by side with the base:
execute 990 s / 3826 MB vs 992 s / 3789 MB, driver 1431 s / 4288 MB vs
1379 s / 4199 MB. Callgrind against the base (round 2's head in brackets):
member-heavy 10.94 G Ir vs 10.82 G (10.77 G), container-heavy 21.54 G vs
21.51 G (21.51 G), the virtual-call bench 2.513 G vs 2.460 G (2.471 G) —
the round costs ~1.6 % on the member-heavy loop: `Place` grew by a word
(`cls`, carried by every control-stack entry) and the pointer-metadata
record by one, the price of an anchor that proves its subobject; it ends
with the cell model (T7e). Mutants: 57, of which 52 non-equivalent all
KILLED — R7 (a classless anchor at offset 0 read as the complete object)
and R25 (the explicit-`Convert` arm of the virtual stamp) survived their
first run and drove `t7d1_virtual_member_pointer_unproven_virtual_step_
diagnosed` and check 56 of `t7d1_virtual_member_pointer_virtual_step`;
five documented equivalents: E2, E3, E4 (`p[i]` keeping the anchor's
class: a proven class names a single object, which no valid `p[i]` with
`i != 0` indexes), E5 (the virtual step keeping an anchor it cannot
follow: that anchor is classless and proves nothing either way), E6 (the
zero-offset chain: two non-empty subobjects at one offset are nested along
offset-0 bases, and the one other way — a virtual primary base — is a
virtual step that re-proves the class).

**T7d-1 review round 4 (2026-11-16).** One blocker, fixed at the root.

- *A zero-offset reference cast used as an object expression lost the
  anchor's proof* (r4b: `static_cast<B1&>(dd).callf()`, where `callf` calls
  through `&A::f` on `this` and B1's A sits at offset 0; also r4j and
  check 56 of r4a). Round 3 proved the class only at `&v` of a named
  object, which was a hook on the `AddrOf` node. The object of a member
  call reaches `this` through a place, not through `&v`, so the place
  round trip dropped the class. The fix makes the proof part of the PLACE.
  A most-derived object's own position proves its class, and every
  producer of such a place stamps it:
  - a named object (`named_object_class`, on the `VarRef` / `GlobalRef`
    place);
  - a member that is not a base subobject, and an array element
    (`prove_complete`).

  Both keep the ENCLOSING object's #645 byte anchor. An intermediate
  version of the round re-rooted the anchor at the member, and
  `(char*)&h.n - (char*)&h` broke.

  A pointer or dereference whose static type is the class of the
  complete object its anchor stands at proves that class too
  (`located_class`). This covers `*p`, `p->`, `p[i]`, and the operand of
  any `Convert`, a relabel included. "Stands at" is checked, not assumed:
  `locate_cell` descends from the anchor's root through the cells that
  contain its byte offset to find the cell's real position and whether it
  is most-derived there. `locate_in` treats an allocation's base cell as a
  run of `n` elements. The static type decides it: a `C` lvalue of a
  complete `C` object is that object, never one of its bases.

  `anchored_offset` and `virtual_step_anchor` work in the receiver cell's
  own frame. They find the cell's offset inside the anchor's root (a
  member, an element) rather than requiring root == cell. The `AddrOf`
  hook is gone.
- *The audit* (`t7d1_virtual_member_pointer_receiver_forms`, 42 checks;
  g++ / clang -m64 / -m32 = 42; the base fails it at 51, B2's subobject
  through a cast, by the name search that T7d-1 deleted). It covers:
  r4b, r4j, r4a-56; member access chains (`h.m`, `h.arr[i]`, `hp->m`);
  comma; parentheses; ternaries of lvalues; `*&x` both ways; nested casts;
  `std::move` / `std::forward` to an rvalue reference, then a call;
  by-reference parameters; structured bindings (to members, and a copy
  holding references); range-for over a `DD` array and over a member
  array; lambdas capturing by reference; a global; `this + 0`. Every check gets the
  same subobject g++ gets, and none traps.
  `t7d1_virtual_member_pointer_enclosed_objects` pins the enclosed
  objects: members, elements of a member array of an array element, a
  virtual step inside a member, a stepped element pointer (`++p`, `*p`,
  `p->`, `p[i]`), and the byte offsets (`(char*)&h.n - (char*)&h`,
  `offsetof`).
- *Consequence.* Round 3's two "unproven" tests now get g++'s answer, and
  they are renamed and extended into positive tests:
  - a `new DD` and the elements of `new DD[3]` (`p + i`, `p[i]`, `++p`):
    `t7d1_virtual_member_pointer_heap_object`;
  - a virtual step from `*hp` with `hp = new R`, and from an element of
    `new R[2]`: `..._heap_virtual_step`.

  r2j (a vector element, round 3's loud trap) also matches g++ now.
  `p + 0` keeps the anchor's class (`carry_ptr`, interp_ops.cpp); any
  other step names another object and drops it. That is the one refusal
  left, pinned by `t7d1_virtual_member_pointer_unproven_diagnosed` and
  `..._unproven_convert_diagnosed`: `this + 1 - 1` inside B1's member
  (offset 0) and inside B2's (where A is not B2's primary base, so `A* a =
  s` is an explicit `Convert`). The offset is exact but there is no
  class, and the static type is not the complete object's, so the call
  traps. g++ and clang get 42 at -m64 and -m32. No other valid program tried
  in this round reaches the trap: placement new over bytes, a union
  member, `std::launder`, a temporary bound to a reference, a by-copy
  capture, a function-local static, a pointer copied with `memcpy` (alone
  and inside a struct), and through `void*`. A pointer round-tripped
  through `uintptr_t` stops earlier, at #2450.
- Filed: #2451, pre-existing. The relational comparison of host-cell
  pointers to different members or elements of one object follows host
  allocation order (`&h.m < &h.arr[0]`; the base and the head both give
  52 where g++ gives 42). The ambiguous-base conversion (`X& sx = s;` with
  three paths, r4i's original check 54) is a duplicate of #1967 (`c7b`,
  the argument-binding form): I commented there with the
  reference-initialiser and pointer forms.

Gates of round 4 (code at the round-4 commit, base ea63361f). The change
is interpreter only (`cps_interp.cpp`, and one line of `interp_ops.cpp`), so the census, the ladder, the
sweep, the ratchet and the rungs other than execute were skipped: lowering
did not change. The runs:
unit 4207 passed / 0 failed / 11 skipped through `cpplet-test` plain and
STRICT, and through `run-unit.sh` plain and STRICT; the harness self-test
ok; std STRICT on iostream 14, sstream 5, ios 4, memory 49, functional 19,
exception 4 and format 12, all passing; the full std STRICT run 1052 / 0
/ 5; `target-oracle.sh` ok; the execute rung 42 in 1045 s / 3835 MB
against the base's 1040 s / 3789 MB. Callgrind against the base (round 3's
head in brackets): member-heavy 10.94 G Ir vs 10.82 G (10.94 G),
container-heavy 21.54 G vs 21.52 G (21.54 G), and the virtual-call bench
2.500 G vs 2.460 G (2.513 G). The round costs nothing measurable: the
descent runs only where a dynamic class's anchor carries no class yet.
After those gates, the two `unproven` tests were split and re-blessed, and
`tree_interp` passed 3298 / 0 / 10 through `cpplet-test`. Those tests also
pass under STRICT and under `run-one.sh`.

The 123 review probes against g++: r4b, r4j, r4a and r2j now match. The
remaining differences are the ones already known or filed (b3/b4 #2443,
crash1/r2k #2445, r2l #2446, r3d #2448, r3u/r2a #2450, tconv #2449,
p9* #2065, m1/m2/notpm* #2442), the compile-diagnostic s* files, `t0`
(the `printf` stub), and this round's ambig (#1967), cmpptr and order
(#2451).

Mutants: 71. 64 are killed, and every non-equivalent one is among them.
The round's new ones are:
- R27/R29: a named object's place proves no class;
- R30/R31: a member's or an element's place proves no class;
- R32/R33: a dereference or a Convert operand proves no class;
- R35: an enclosed object proves nothing;
- R36: the virtual step resolves in the anchor's object;
- R37: `locate_cell` always takes element 0;
- R39: an element is not complete;
- R40: an allocation's later elements are not located;
- R41/R42: `p + 0` drops the class, or every step keeps it.

R7 and R23 lost their killers when round 3's `unproven` tests turned
positive, and the new `unproven` tests kill them again. Seven are
documented equivalents. E2 to E6 are as before, with E4's reasoning
restated, because a class is now proven for one object (a named one, a
member, an element, a located dereference), and a valid `p[i]` re-proves
by location. Two are new:
- E7: `located_class` without `at == off`. The class it would claim off
  the object's start is the complete class, and `anchored_offset`
  accepts a candidate only along an offset-0 chain from it.
- E8: `locate_cell` taking a base slot for a complete object. The cell it
  looks for is always a pointer's target or a call's receiver, and a
  host-cell pointer to a dynamic class names the whole object.

**T7d-1 review round 5 (2026-11-16).** Landable, with one should-fix,
fixed here:

- *A class with a repeated polymorphic base, placed into byte storage,
  trapped at its offset-0 subobject* (r5b_k `callA(static_cast<B1&>
  (*pd))`, r5b_l `B1* b1 = pd; A* a = b1;`, r5b_c with DX; the base and
  g++ return 42). A placed class object is an overlay cell, and a pointer
  to it is a byte address. When the address became the cell
  (`cellify_this`), the anchor was rebuilt at the cell with no class, and
  a zero-offset relabel has no `Convert` to re-prove it. The fix: an
  address is exact, and two subobjects of one non-empty class never share
  one, so an address of static type `T` proves the `T` subobject at its
  offset (`address_class`; `cellify_this` and `place_of_ptr` carry it).
- *The same path hid an older, silent bug (base and head alike).* An
  address INSIDE a placed object, such as its `B2` subobject at `pd + 16`,
  found no overlay starting there, so it INSTALLED a fresh `B2` overlay.
  That ended the complete object: [basic.life]/1.5 storage reuse, applied
  to a mere view. The call then reached `B2`'s own `f` instead of the
  complete object's override (a `DY : B1, B2` that overrides `f`: 1 where
  g++ says 9), and the controls r5b_m and r5b_b returned 42 only because
  `B2` does not override. Now an address that is a base subobject of the
  overlay whose storage contains it names that overlay's cell at that
  offset (`GuestMemory::overlay_containing`, `overlay_cell`).
- Test: `t7d1_virtual_member_pointer_placed_objects` (22 checks; the base
  fails at 52). It covers r5b_k, r5b_l and r5b_c; member calls on each
  subobject, virtual and not; calls through pointers to member functions,
  where the address itself becomes `this`; storage reuse (DD, then DX in
  the same buffer); the interior `B2` address of a placed `DY` (virtual
  call, member pointer call, member read and write); and a
  buffer that is a member of another object, a `std::byte` array,
  `aligned_storage<>::type`, a heap `unsigned char[]`, `std::construct_at` and
  `std::launder`. Every r5b_* probe returns 42.
- The member-buffer variant met #2437: in a class member's bound (and in
  a namespace-scope `constexpr`), `sizeof` of a polymorphic class folds
  without its vptr, so `unsigned char raw[sizeof(DD)]` is 24 bytes, not
  40. A placement then overlaps the next local and traps loudly. #2437 is
  commented with these non-template shapes; the test sizes that buffer
  generously and cites #2437 at the site. `std::aligned_storage_t<sizeof(
  DD), alignof(DD)>` lowered untyped (STRICT rejects it): filed as #2452
  (an `alignof` / `sizeof` argument or default for an alias-typed
  non-type parameter; pre-existing). The test passes the arguments
  through local constants and cites #2452.

Gates of round 5 (interpreter only: `cps_interp.cpp`, `guest_memory.{h,cpp}`):
unit 4209 / 0 / 11 through `cpplet-test` and `run-unit.sh` plain. Under
STRICT, both runners rejected the first version of the new test only
(`aligned_storage_t`, #2452); the test was changed and the changed file
passes in all four modes. The full std STRICT run 1052 / 0 / 5;
`target-oracle.sh` ok; the execute rung 42 in 1048 s / 3828 MB (round 4:
1045 s / 3835 MB; the base 1040 s / 3789 MB). Callgrind: member-heavy
10.95 G Ir, container-heavy 21.55 G, the virtual-call bench 2.500 G
(round 4: 10.94 / 21.54 / 2.500; the base 10.82 / 21.52 / 2.460).

The probes: every r5b_* matches g++ but r5b_o, which is #2437's member
buffer. r5c_3 (a `std::variant<DD>` storage field) and r5d check 54 (the
relational order of cell pointers, #2451) are pre-existing: the base
gives the same answer.

Mutants: 76. 68 are killed and 8 are documented equivalents. The new
ones are:
- R43: an interior address installs a fresh overlay;
- R44: `cellify_this` keeps no offset. It survived its first run and
  drove the pointer-to-member-function checks 70 and 71, the one path
  where the address itself becomes `this`;
- R45: an address proves no class in `cellify_this`;
- R46: an address proves no class in `place_of_ptr`;
- E9 (new): `overlay_cell` taking any interior offset for the containing
  object. A byte address inside a placed object arises only from a base
  `Convert` on its address: its bytes trap when viewed as bytes, and an
  element of a placed array is its own overlay. The subobject check is a
  guard.

**T7d-1 review round 6 (2026-11-16).** Landable, with one should-fix,
fixed here (the UB model wants loud traps):

- *An access through a `T*` to the interior of a placed object, where no
  `T` subobject sits at that offset, built a fresh `T` inside it* (r6_u2:
  a DD's B2 address through `void*` into a `B1*`, then `(wrong->*&A::f)
  ()`. The head returned 42 by quietly running B1::f; the oracles and the
  base give 50). Round 5's `overlay_cell` found the containing overlay,
  found no B1 at offset 16, and fell through to `overlay_install`, which
  ended the DD. It now traps ("access through a `B1` pointer to byte
  offset 16 inside a `DD` object placed in byte storage, which has no `B1`
  subobject there"), whether or not the object's destructor has run: an
  access never installs over a placed object's interior. r6_u6 (the B2
  address reinterpreted as `B1*`, which the head and the base answered
  42) traps the same way.
- Tests: `t7d1_ub_placed_object_wrong_base_diagnosed` (r6_u2) and
  `t7d1_ub_placed_object_reinterpret_base_diagnosed` (r6_u6). The oracles
  return 50 at -m64 and -m32 for both. All r5*/r6* probes are unchanged
  except those two: r6_n1–n5 and r6_v1–v2 return 42.
- Mutants: R48 (the trap removed) is KILLED by both tests. Round 5's E9
  (`overlay_cell` taking any interior offset for the containing object)
  is no longer an equivalent, because the trap depends on the subobject
  check. It is now R49, KILLED by both tests. R43–R46 were re-run on the
  changed branch and all are KILLED.
- Filed: #2453, linked from #2300. A virtual or member-pointer call on a
  polymorphic object that was never constructed (r6_u3), already
  destroyed (r6_u4), or whose storage holds another type (r6_u1, r6_u5)
  is answered, not trapped. This is inherent to the host-cell model, and
  T7d-2's vptr bytes are the fix. Commented on #2386 (the unhonoured
  variable `alignas`) with gplace3 and gplace4: after `<memory>`, the
  namespace-scope `alignas(16)` buffer is misaligned, and a placement
  into it traps "misaligned write".

Gates of round 6 (interpreter only; the change stays inside
`overlay_cell`, whose interior-address branch round 5 added, so the
full std run, the ladder and the rungs were skipped):
- unit 4211 / 0 / 11 through `cpplet-test` and `run-unit.sh`, plain and
  STRICT;
- std STRICT on memory 49, optional 15, vector 72 (1 skipped), variant
  11 (2 skipped), new 2, inplace_vector 19 and any 4, all passing;
- `target-oracle.sh` ok;
- callgrind on the virtual-call bench: 2.500 G Ir (round 5: 2.500 G).

Mutants on the new branch: R48 and R49 KILLED, and R43–R46 re-run and
KILLED. The total is 77: 70 killed, 7 documented equivalents (R2 = E2,
E3–E8).

What T7d-2 inherits: the vtable GROUP is computed for every dynamic class
(`Class::abi_vtables`) and nothing yet allocates it; `VTableEntry` gains
the thunk adjustments with the vptr dispatch that reads them;
`virtual_member_callee`'s cell arm (the subobject offset in the dynamic
class's layout) gives way to the vptr of the object at `this + adj`.

### T7e — delete the cell path; i386 execution; CI

- **Content.** (Refreshed after T7d-4: the proxies, overlays, `flatten`,
  the cell dynamic type and the cell arms of the frame and the exception
  object are gone already; what is left is the register model of §1.11.)
  Delete `Value*` from `ValuePayload` (the null pointer becomes a null
  `GuestAddr`), `ValueList` / `ValueListBox` (an aggregate `Construct` is
  assembled in its destination's bytes — the path the `this`-naming
  aggregates take since T7d-4 review r1 B1 — and the reflection
  dispatcher reads a by-value class argument from its image),
  `PtrMeta` / `prov_*` / `obj_*`, the cell heap (`alloc_block`,
  `free_block`, `heap_*`, `block_extent`, `heap_array_count`, the string
  pools), the register codec (`encode_cells` / `decode_cells` /
  `cells_of` / `register_list_of`), `refuse_host_cell` and the remaining
  `Value*` arms it guards (`place_at`, the #642 class-assignment walk,
  `subobject_slot` / `find_subobject_path`, `construct_in_place` and the
  placement park), the variables `Env::vars` still holds (a reference,
  `this`, an untyped declaration — each a frame slot),
  `CPPLET_HEAP_POISON`. std/memory's `allocate` becomes
  `::operator new(n * sizeof(T))` raw storage (no over-construction);
  std/cstring loses its character-loop fallbacks. `compilation_supports`
  accepts `--execute` for i386. Harness: `--target=<triple>` on
  `cpplet-test` and `CPPLET_TARGET=<triple>` on run-unit.sh / run-std.sh /
  run-one.sh prepend the flag to every cpplet invocation (not to the
  `driver/` and `build/` kinds, whose `.args` are whole invocations); a
  behavioural test whose expectation differs per target branches on
  `__i386__` / `__x86_64__` inside the test; a DUMP golden that
  legitimately differs gets a `<name>.<triple>.expected` override, which
  the harness prefers under that target and counts in its summary (a
  stale override — identical to the default golden — is a FAIL). CI: a
  second unit step under i386 on every push, std under i386 nightly.
- **LOC.** −3 to −4 K net (deletion), +0.3 K harness. (T7d-4 took
  about 2 K of the cell code; the estimate stands for the register model,
  which is the larger half.)
- **Red → green.** the whole unit corpus under i386; `sizeof(Value)` ≤ 24.

**T7e stage plan (2026-11-20, at 1ba0bc50, before any change).** As T7d-4
did, a census first (`run/local/2300-t7e/census_patch.py`, a probe build
never landed: `CPPLET_DBG_CELLS=1` counts every use of a register-model
path — an `Env::vars` slot by what the variable is, a static /
thread_local / namespace-scope cell, a cell `new`, a string pool, a
`Value*` minted by `&` of a cell place or `ptr_val`, a function
designator cell, every `ValueList` built and every codec call; results
`census-unit.txt`, `census-std.txt`). Tests with a hit, over the 3498 unit
behavioural tests (tree_interp, multi_input, program) and the 1058 std
tests (923 of them hit something):

| path | unit tests | std tests |
|---|---|---|
| `Env::vars`: `this` | 1687 | 916 |
| `Env::vars`: a reference | 1042 | 681 |
| `Env::vars`: a by-address class parameter | 89 | 30 |
| `Env::vars`: a `void` variable (`std::visit`'s `__R out{}` for a `void` visitor — ill-formed C++ the std/ header declared) | 1 | 0 |
| a static / thread_local reference cell | 3 / 1 | 0 |
| a namespace-scope reference cell (#2175) | 13 | 0 |
| a function designator cell (a `Materialize` of function type), and the `Value*` to it | 6 | 0 |
| an aggregate `Construct` assembled as a `ValueList`, then `encode_cells` | 889 (+102 arrays) | 894 (+31 arrays) |
| a `default_value` list (struct / array) | 7 / 3 | 0 |
| `register_list_of` (the reflection dispatcher) | 4 | 0 |
| a cell `new` (`alloc_block`), a string pool, any other `Value*` | 0 | 0 |

(One std census process was OOM-killed while a build ran beside it; the
untyped variables the census did not see — an uninstantiated primary's
`auto` parameter, #1912, and the untyped locals of two `_diagnosed`
tests — surfaced in stage 1's own gate.)

So no object is a host cell (T7d-4), and what is left is (a) the
VARIABLES that have no byte slot — every one a binding (`this`, a
reference, a by-address parameter: an address) — and (b) the REGISTER
LISTS an aggregate is assembled in. The cell heap, the string pools and
every `Value*` other than null are already unreachable on the corpus;
they go once nothing can produce them. Four stages, each a full gate:

1. **Every variable is bytes** (`Env::vars` deleted). A reference, `this`
   and a by-value parameter of a class passed by address get a FRAME
   slot holding the address they bound (`Variable::frame_type`: the
   reference type, `T&` for the parameter — the codec writes the target's
   data or code pointer); a static / thread_local reference its own
   block, a namespace-scope reference a slot in the module's static block.
   `Env::vars`'s presence test (the cleanups' "was it reached") becomes
   `Env::live`. The variable cells (`var_slot`, `static_slot`,
   `thread_local_slot`, `global_slot`, `thread_local_global_slot`, their
   maps, `construct_slot`, `relocate_return_object`), the function
   designator cells (a function "temporary" binds the function's place)
   and their `Value*` arms go; a variable with no byte form is refused
   where it is created (`refuse_variable`: untyped — an internal error —
   or a type with no layout, Q9). std/variant's `visit` stops declaring
   `void out{}` for a `void` visitor (a std/ bug, not a compiler one: the
   header was ill-formed for such a visitor; cpplet accepted it).
2. **Registers without lists.** An aggregate `Construct` (class or
   array), a value-initialisation and `default_value` are assembled in
   their destination's bytes — the lent result object, else a temporary
   block — and yield an `ObjectImage`, as the `this`-naming aggregates do
   since T7d-4 review r1 B1; the reflection dispatcher reads a by-value
   class argument from its image. Deleted: `encode_cells` /
   `decode_cells` / `register_list_of`, the register-list arms of the
   stores and in-place checks. (As landed, the `ValueList` type itself, the
   list arms of CELL storage — a subscript or member of a list,
   `assign_in_place`, `place_cells` / `construct_in_place` /
   `PlacementPark`, `cells_of` — and the cell heap's lists stay until
   stage 3: they are the storage side, reached only through `Value*`.)
3. **No `Value*`** (landed: "T7e stage 3 as landed" below; `one_past`
   stays). The null pointer is a null `GuestAddr` (address 0, no
   provenance); `Value*` leaves `ValuePayload`; `Place` loses its cell
   form (`slot`, `root`, `one_past`); the cell heap (`alloc_block`,
   `free_block`, `heap_*`, `block_extent`, `heap_array_count`) and a `new`
   of a type with no byte form (refused, Q9), the string pools,
   `PtrMeta` / `prov_*` / `obj_*`, `refuse_host_cell`,
   `CPPLET_HEAP_POISON`; `static_assert(sizeof(Value) <= 24)`. std/memory's
   `allocate` becomes `::operator new(n * sizeof(T))`, std/cstring loses
   its character-loop fallbacks.
4. **i386 execution** (landed: "T7e stage 4 as landed" below).
   `compilation_supports` accepts `--execute` for i386 (as landed: it is
   deleted); `cpplet-test --target=`, `CPPLET_TARGET=` on the bash runners,
   `<name>.<triple>.expected` overrides (a stale one FAILs); CI's i386 unit
   step per push and std nightly. Red -> green: the unit corpus under i386.

Stages 1 and 2 are independent (either order); 3 needs both, 4 needs 3
(an i386 run must never see a host pointer's width).

**T7e stage 1 as landed (2026-11-20, 875e9e07 on 1ba0bc50).** Every
variable is bytes; `Env::vars` is gone.

- *Bindings.* `frame_slot_type` gives every parameter and local a frame
  slot: an object its type, a reference its reference type, a by-value
  parameter of a class passed by address `T&` (`Variable::frame_type`,
  `frame_binding`), `this` its pointer type — the codec writes the
  target's data pointer (a reference to function: the code address).
  A static / thread_local reference has its own block (`static_place` /
  `thread_local_place`), a namespace-scope one a slot in the module's
  static block (`layout_globals`). `bind_var` / `store_binding` store the
  address (anything but an address is an internal error), `var_referent`
  / `global_bytes` read it back as the referent's place (an unbound slot:
  "use of uninitialised reference"), `var_storage` / `global_storage` name
  the slot; `var_bytes` stays "the variable's OBJECT", false for a
  binding, so no store path can write through a binding by mistake.
- *Liveness.* `Env::live` replaces `vars`' presence test: a class object
  once reached (`note_byte_live`, as before), a local reference once
  bound; a parameter is bound for its whole activation
  (`Variable::frame_param`). Found by the gate: a destructor's member
  destruction is a `Cleanup` whose target is `this`
  (`dtor_early_return_destroys_members_releases_per_iteration`, 50).
- *Untyped variables* (an uninstantiated primary's `auto` parameter —
  `paren_init_lambda_first_argument` check 68, #1912 commented with the
  shape; the untyped locals of `c4_ownerless_member_template_alias` until d24
  and `alias_conflicting_types_two_tu`): no storage — the value is
  dropped, a USE is `refuse_variable`'s loud trap; the two goldens keep
  their Placeholder trap, which comes first. A first version refused the
  declaration itself, a false refusal of the valid check 68.
- *Deleted* (src +387 / −487, −100 net: the binding helpers replace the cell slots): `var_slot`, `static_slot`,
  `thread_local_slot`, `global_slot`, `thread_local_global_slot`, the four
  cell maps, `construct_slot` (and `take_lend`, its lend consumer: a
  placement into a cell is unreachable, the lend goes with the cell places
  in stage 3), `relocate_return_object`, `e_this_for_lifetime`, the
  function designator cells (`Shared::function_designators`; a function
  "temporary" binds `function_place`).
- *std/variant.* `visit` declared `__R out{}` for a `void` visitor (no
  object has type `void`, [basic.types.general]/9; g++ rejects it); a
  `void` visitor runs through `vrun_void` / `vcrun_void`
  (`visit_after_param_type_reduction`).
- *Test.* `t7e_bindings_in_frame_slots` (a pin — the base passes it too:
  stage 1 changes where bindings live, not an answer): references local /
  parameter / recursive / loop-rebound / static / thread_local /
  namespace-scope, `this` per frame, a by-address parameter per
  activation; g++ and clang -m64 42, g++ ASan+UBSan 42 (no -m32 toolchain
  in this container).
- *Performance* (callgrind Ir, base 1ba0bc50 → head; `run/local/2300-t7e/
  cg/`): a reference / `this` / by-address-parameter loop (`bench_refs`:
  100 k iterations of a member call, a reference parameter, a
  by-address parameter) 9.659 G → 10.023 G (+3.8 %; a first cut was +7.8 %:
  a binding's store and load went through the general codec, and every
  parameter was inserted into `Env::live` — fixed by the reference arms of
  `load_scalar_fast` / `store_scalar_fast` and `frame_param`; what is
  left is a frame block per call of a member function whose only
  variable is `this`, which had none); `fib(20)` 346.8 M → 348.6 M
  (+0.5 %); `vector<int>` growth + iteration 22.788 G → 22.883 G (+0.4 %).
  Execute rung (alone, `prlimit --as=10e9`, peak RSS sampled each second):
  rc 42, 1004 s, 3.96 GB on the final head (925 s / 3.97 GB on the first
  cut; the base was not re-run back to back — T7d-4's follow-up recorded
  1038 s / 4.1 GB for it on this container, whose wall times vary ±16 %).
- *Mutants* (`run/local/2300-t7e/mutants_s1.py`, `mutants_s1.txt`; each in
  a copy of the tree, ten tests STRICT): killed — M1 references get no
  frame slot (7 tests), M2 a by-address parameter laid out as an object
  (`t7e_bindings_in_frame_slots`), M4 `note_byte_live` never marks
  (`t7e_bindings…`, `dtor_early_return…`), M7 a thread_local reference
  shares one block (`t7e_bindings…`), M8 a namespace-scope reference read
  as its slot (`t7e_bindings…`, `global_reference_aliases_its_referent`),
  M10 the function temporary refused (`function_designator_deref_reference`,
  `lambda_pointer_unary_conversion`), M11 a parameter not bound for its
  activation (`dtor_early_return…`). Survived the targeted set: M3
  (`var_referent` asks `place_of_ptr` for the reference type — equivalent:
  `place_of_ptr` peels references), M6 (the `VarRef` value fast path
  without its reference exclusion — the lowering never evaluates a
  reference-typed `VarRef` as an rvalue, it always takes the place), M5 /
  M12 (`KUnbindTemps` / a local reference's liveness — no cleanup targets a
  temporary that is unbound twice or a reference), M9 (a binding declared
  without an initializer — no lowering emits one for a reference), M13
  (`store_binding`'s address check — an internal error no valid program
  reaches). They were not re-run over the whole kind.
- *Gates* (`run/local/2300-t7e/`): harness self-test green; unit through
  `cpplet-test` 4314 / 0 / 11 plain (298 s at -j 2) and STRICT; `run-unit.sh`
  4314 / 0 / 11 plain (182 s) and STRICT (181 s); std STRICT 1054 / 0 / 4
  (526 s at -j 3); execute rung 42. Not run: the ladder (no key, lookup or
  IR lowering moves — the lowering files changed in comments only), the
  sweep, the untyped ratchet, the other rungs, `tools/target-oracle.sh`
  (no target or std numeric header changes).
- *Issues.* #1912 commented (the abbreviated `X(auto)` direct-init shape
  calling the uninstantiated primary).

**T7e stage 2 as landed (2026-11-20, 5b38ae48).** No register value is a
host-side list of members: a class or array value is an `ObjectImage`.

- *Aggregates in bytes.* `assemble_construct` builds every aggregate — a
  class or an array — in BYTES: at its lent destination (the result object,
  where its members' producers already built theirs), else in a temporary
  heap block read back as its image. Members are stored as they are
  initialised, in declaration order; one the list does not reach is
  value-initialised in place (`default_init_bytes`), a base through
  `zero_members` only; a reference member stores its address; a discarded
  `(void)T{}` (the node typed `void`) takes its class from `class_ref`; a
  lent destination's padding is uninitialised again (`uninit_padding`),
  and `T()` zero-fills it. Found by the gate: an empty base zeroed whole
  (sizeof 1) overwrote the sibling base sharing its address
  (`functor_dependent_base_temp_dep`, 65); the discarded aggregate's
  `void` type (`cast_expr_statement`, "allocation size overflows"); a
  by-reference capture stored its referent's value
  (`visit_after_param_type_reduction`).
- *Arrays.* `load_object` / `store_object` read and write an array as one
  image; the in-place checks (`vptr_parts_in_place`, `check_in_place`) are
  the image's `built_at`, so they lost their list walks.
- *No default lists.* `unset_value` (a missing argument, a function falling
  off its end) is a class's or array's indeterminate image;
  `default_value` of a class or array is an internal error after Q9's
  refusal; `build_struct_fields(_m)` deleted. The reflection dispatcher's
  `info` argument is read from its image (`meta_arg`); `__builtin_bit_cast`
  starts from the image. Deleted from GuestMemory: `encode_cells`,
  `decode_cells`, `indeterminate_cell`; `register_list_of`.
- *Left for stage 3* (the storage side): the `ValueList` type and every
  list arm of CELL storage (the cell heap's lists, the string pools,
  `assign_in_place`, `place_cells` / `construct_in_place` /
  `PlacementPark`, `cells_of`), all reached only through a `Value*`.
- *Size*: src +266 / −696, −430 net.
- *Tests.* `t7e_aggregates_in_bytes` and
  `t7e_polymorphic_array_member_aggregate` (pins; g++ and clang -m64 42),
  `t7e_aggregate_padding_reset_diagnosed` and
  `t7e_aggregate_indeterminate_member_diagnosed` (cpplet traps the use of
  an indeterminate value; g++ / clang answer 51, and 50 / 51 — the base
  traps too: pins of the byte assembly's indeterminacy). Filed
  while writing it: #2499 (`(void)S{};` right after a statement ending in
  `}` stays unfolded — the test sidesteps it with a `;` statement).
- *Performance* (callgrind Ir, base 1ba0bc50 → stage 2 head, both measured
  in the same pass): an aggregate loop (`bench_agg`: 20 k nested brace-
  initialised structs and a partly initialised array) 2.603 G → 2.652 G
  (+1.9 %: a temporary block per non-lent aggregate instead of a list);
  `bench_refs` 9.614 G → 10.022 G (+4.2 %, stage 1's); `fib(20)` +0.4 %;
  `vector<int>` +0.4 %. Execute rung alone: rc 42, 1014 s, 3.96 GB.
- *Gates*: self-test green; unit `cpplet-test` 4315 / 0 / 11 plain and
  STRICT; `run-unit.sh` 4315 / 0 / 11 plain and STRICT; std STRICT
  1054 / 0 / 4 (591 s); execute rung 42 — on the first cut (59c2b2bb). The final head
  (the mutant-driven tests, S2-M9's redundant arm removed): unit
  `cpplet-test` 4318 / 0 / 11 plain and STRICT, `run-unit.sh` plain
  4318 / 0 / 11, std STRICT 1054 / 0 / 4; not re-run on it: the rung,
  `run-unit.sh` STRICT, the self-test. Not run at all: as stage 1.
- *Mutants* (`run/local/2300-t7e/mutants_s2.py`, `mutants_s2.txt`; a copy
  of the tree, eleven tests STRICT, then the three new tests): killed —
  S2-M1 a reference member stores its referent's value
  (`t7e_bindings…`, `visit_after_param_type_reduction`), S2-M2 a defaulted
  base zeroed whole (`functor_dependent_base_temp_dep`), S2-M3 a discarded
  aggregate sized by its `void` node (`t7e_aggregates_in_bytes`,
  `cast_expr_statement`), S2-M5 a lent class aggregate's image naming no
  object (`visit_after…`, `functor_dependent…`), S2-M8 the reflection
  argument passed as its image (`reflection_class_key_shapes`,
  `reflection_runtime_info_predicates`), S2-M4 a lent destination keeping
  its stale padding (`t7e_aggregate_padding_reset_diagnosed`, written for
  it after `mutants_s2.txt`'s runs: a placement new into zero-filled
  storage — a `VarDecl`'s slot is made indeterminate at its declaration
  anyway, so the first shape tried, a loop's local, did not kill it; the
  kill was checked by hand on the mutant binary, 51 instead of the trap),
  S2-M6 a lent ARRAY image naming no object (review r1: 31 tree_interp
  tests, e.g. `array_direct_list_init`, `range_for_raw_array`,
  `t7d2b_lambda_array_capture` — every lent array's store depends on
  `built_at`; the targeted set above did not include one, and the first
  version of this record said "survived"). Survived: S2-M7
  `check_in_place`'s array arm (an internal error no valid program
  reaches: an element relocated after its producer built it). S2-M9 (an
  indeterminate member stored as a value) was equivalent — `store_object`
  keeps an indeterminate value's bytes uninitialised itself — so the arm
  it mutated was removed; `t7e_aggregate_indeterminate_member_diagnosed`
  pins the behaviour.

**T7e review round 1 (2026-11-20, on 820463fc; fixes 762973ad).** Landable apart from:

- *A discarded untyped variable trapped* (a regression on valid code):
  `TB(auto f) : k(3) { f; }` (#1912's primary, `f` untyped) — the census
  exempts a discarded-value operand, so STRICT let it through, then
  stage 1's use refusal fired. Decision: [expr.context]/2 — a discarded
  glvalue undergoes no lvalue-to-rvalue conversion (cpplet models no
  volatile), so a discarded id-expression has NO effect, whatever the
  variable. One predicate, `ir::discarded_value_operand` (ir.h: an
  expression statement's expression, a cast to `void`'s operand), now
  drives both the census's `Exempt::Discarded` and the executor, which
  skips a discarded `VarRef` / `GlobalRef` (`discarded_id_expression`)
  instead of evaluating it. It also fixes a false trap on the base: a
  discarded uninitialised local (`int x; x;`) trapped "read of
  uninitialised variable". `(void)f` lowers with an lvalue-to-rvalue
  conversion (a value read), and `auto g = f;` / `&f` read the value: those
  stay loud refusals in plain mode, rejected by STRICT
  (`t7e_discarded_untyped_parameter`; the shapes are on #1912).
- *The no-layout refusal lost its reason*: a `_Float128` variable said
  "no object representation" instead of "floating format not implemented
  … binary128 is #2294". `refuse_no_repr` is now the one refusal of an
  object with no byte form (`refuse_variable`, `refuse_global`,
  `refuse_unless_bytes`, the array assembly, `default_value`): a class
  with no layout (Q9 a), a floating format's own message, else the
  generic one (`t7e_unimplemented_float_variable_diagnosed`). The
  untyped-variable message no longer says "internal" (it is #1912's
  compiler gap, not an executor invariant).
- *M5* (`KUnbindTemps`' `live.erase`). Three shapes aimed at it — a
  conditional temporary in a loop body, a throw before a loop's
  temporary, a short-circuited temporary in a `for` / `while` condition —
  all pass with the mutant: the #1184 constructed-guard
  (`ctor_progress_guard`) decides those temporaries' destructors first.
  The erase is reachable only for a temporary the lowering leaves
  unguarded (`note_ctor_built_temps` refuses the guard when a fill route is
  unstampable: a `VarDecl` of the temporary, a direct constructor call on
  `&temp`), and no source shape reaching one was found. It is kept, not
  turned into an internal error: an unguarded temporary is a valid lowering
  state, and dropping its binding is what keeps `Env::live` true for the
  next round. Recorded as untested.
- *N5*: a non-lent aggregate's temporary block is released however the
  assembly ends (`AssemblyBlock`). While probing it: a throw out of a
  default member initializer evaluated by a nested Machine during
  aggregate initialization is DROPPED — `(void)A{1}` with `int y =
  thrower();` does not throw (cpplet 50, g++ 42; the base too) — #2508.
- *Issues filed from the reviewer's notes* (each repro rebuilt and checked
  against g++ / clang and the base): #2500 (`int& r = ++x;` binds a copy;
  `++x = 20` traps), #2501 (`__builtin_bit_cast` of an array lvalue casts
  the decayed pointer), #2502 (a backward goto does not destroy a
  lifetime-extended temporary; a label before a declaration reached
  backward is "undeclared"), #2503 (an aggregate gives an unnamed
  zero-width bit-field an element), #2504 (an aggregate's reference member
  bound to a temporary does not extend it), #2505 (a coroutine's reference
  parameters), #2506 (a designated initializer of an anonymous-union
  member), #2507 (namespace-scope thread_locals initialised per variable,
  not per TU); comments on #2470 (a reference NSDMI in an aggregate),
  #1902 (block-scope `extern int& gr;` / `extern int gv;`), #2490 already
  covers the coroutine reference local bound to a temporary. Not
  reproduced from their one-line descriptions: a designated initializer
  plus a sibling-reading NSDMI failing a static_assert, aggregate init with
  an implicit int -> R conversion (an internal error), tuple-like
  structured bindings (each shape tried returned 42 on both cpplets).
- *Gates* (762973ad; `run/local/2300-t7e/r1/`): self-test green; unit
  `cpplet-test` 4320 / 0 / 11 plain and STRICT; `run-unit.sh` STRICT
  4320 / 0 / 11; std STRICT 1054 / 0 / 4 (635 s); execute rung alone 42,
  965 s, 3.96 GB. The census change in lower_byval.cpp only routes the
  same condition through the shared predicate (no Placeholder can move),
  so the ladder was not run.


**T7e stage 3 as landed (2026-11-20, ee3a5338, after 77967dca for #2509, on 2aa42b0f).** No register
value is a host pointer, and no object is anything but bytes.

- *Census first* (`run/local/2300-t7e/census3_patch.py` on 2aa42b0f, a
  probe build never landed; `census3.txt`): a hit counter at the head of
  every path this stage deletes — `place_at`, `subobject_slot`,
  `assign_in_place`, `place_cells`, `construct_in_place`,
  `string_const_array`, `alloc_block`, `free_block` of a non-null block,
  `ptr_val` of a non-null cell, `cells_of` of a list, `refuse_host_cell`
  of a non-null `Value*`, `addr_of` of a cell place, each of the four
  `reg_place_ = Place{cell…}` constructions, `place_of_ptr` of a non-null
  `Value*` — plus a `census_ran` line per process, so a run that died
  early cannot read as zero. Over the 4563 behavioural tests (unit
  tree_interp, multi_input, program; every std test): 4561 ran, **every
  probe read 0**. The two that did not run are `.skip` tests
  (std/variant `converting_{ctor,assignment}_selects_alternative`, #2141)
  that exhaust memory in compilation on the base as well.
- *Deleted.* `Value*` from the payload (a null data pointer is the null
  `GuestAddr`: address 0, no provenance; `GuestAddr::is_null`; a null
  function pointer stays a null `Function*`); `ValueList` /
  `ValueListBox`; the cell heap (`alloc_block`, `free_block`, `heap_*`,
  `block_extent`, `heap_array_count`) and the string pools (a literal is
  bytes in the literal region); `PtrMeta` / `prov_*` / `obj_*` and their
  side table in ir.cpp; interp_ops' `Value*` arms (`check_ptr_bounds`,
  `carry_ptr`, `ptr_diff` — a data-pointer operand reaching the
  arithmetic core is now an internal error: `gptr_bin_op` owns it, and
  `KBinComb` routes every `GuestAddr` operand there except a member
  pointer compared with the null pointer constant, which is the core's
  [expr.eq]/4 arm); `refuse_host_cell` and every arm it guarded
  (`place_at`, the #642 class-assignment walk, `subobject_slot` /
  `find_subobject_path`, `assign_in_place`, `place_cells`,
  `construct_in_place` and `PlacementPark`, `cells_of`); `Place`'s cell
  form (`slot`, `root`) and the inert lend machinery that only cell
  places used; `CPPLET_HEAP_POISON` (CLAUDE.md's env-var paragraph,
  docs/maps updated). std/cstring's `memcpy` / `memmove` / `memset` call
  the executor's intrinsics, now `void`, with no character loop behind
  them (`args.size() < 3` is an internal error). std/memory's `allocate`
  already was `::operator new(n * sizeof(T))` raw storage (T7d-4), so it
  did not change.
- *Deviation from the plan:* `Place` keeps `one_past` — it was listed with
  the cell form, but it is the #921 property of a BYTE place too (`a[N]`
  names no element: a read, a store, an increment and a member access
  through it trap; `&a[N]` is fine). Removing it with the cell form
  silently made `a[N]` an element read past the end of the object (caught
  by the corpus before landing).
- *The register value: 24 bytes* (was 40). `ir::Value` is a type word plus
  a 16-byte payload. The payload's discriminant (bits 0–3) and the
  indeterminate flag (bit 4) live in the type word's low bits, free
  because `ir::Type` is `alignas(32)` (assigning a misaligned type is an
  internal error, and `alignof(Type) >= 32` is a static_assert). The
  payload keeps `std::variant`'s interface as the executor used it
  (`ir::get_if`, `ir::get`, `ir::holds_alternative`, `index()`,
  one assignment overload per alternative) and reaches its owner by
  `offsetof`, so `Value` is standard-layout (a static_assert). The
  assignment is a set of plain overloads, with `operator=(const void*)`
  deleted, so nothing converts: an `int` is ambiguous, and a `const
  Function*` (which would otherwise become a `bool`) is refused, both
  checked with g++. It is not a constrained member template, because
  cpplet materialises a member template once per call site
  (`instantiate_on_demand` -> `fold_variable_templates_in`, a walk of the
  whole TU each time). Its own compilation of cps_interp.cpp took 80 s
  instead of 21 s, and the first execute rung was killed after 60 minutes
  still in compilation. `static_assert(sizeof(Value) <= 24)`
  with its reason: the widest alternatives are 16 bytes by NATURE — a
  128-bit integer, a guest address with its provenance, a member
  pointer's two words — not by any ABI, so 24 holds whatever the host's
  pointer width. Every alternative but `ObjectImage`'s box is trivially
  copyable and destructible, so `reset` only clears the index. The first
  cut also zeroed the 16 bytes in an out-of-line `reset`, and the
  micro-loops then ran 0.4–1.9 % SLOWER than the base. cpplet itself runs
  the layout pattern (`run/local/2300-t7e/s3/pl.cpp`, 42) and honours an
  `alignas(32)` `new` (`al.cpp`, 42) — the self-interp rungs depend on it.
- *Null audit.* Every `get_if<GuestAddr>` that adjusts or dereferences
  was checked for the null address: a derived -> base conversion of a
  null pointer stays null ([conv.ptr]/3 — `target_t7c_base_conversions`
  caught it), and an indirect call through a null `GuestAddr` traps as
  "indirect call through null fn-ptr". A call through a pointer to member
  function on a null object (`(p->*pf)()`, [expr.mptr.oper]/4) now traps
  "null pointer deref", as `p->g()` does (2842a5e5). The base ran it with
  an unadjusted `this`, and so do g++ and clang with UBSan (7); the virtual
  form already trapped. `value_truth`, `to_bool`, the comparisons and
  `delete` / `free` of null read the null address.
- *#2509, found by the overloads*: cpplet typed the built-in `!b` as the
  promoted operand (`int`), so under cpplet `out.payload = !eq_;` (8
  sites) ranked `bool` and `float` alike and took `operator=(const Wide&)`,
  a Placeholder. The fix (77967dca, deduce.cpp's UnaryOp arm: `!` over an
  arithmetic, pointer or member-pointer operand is `bool`) landed first,
  with `logical_not_is_bool`. It was gated alone (unit 4321 / 0 / 11 plain
  and STRICT, std STRICT 1054 / 0 / 4) and checked on the ladder, A/B with
  the base and head binaries on this corpus: concrete 10 -> 1, 0 functions
  gaining. The 9 sites that go are exactly these; the 1 left
  (validate_member_access.cpp, `no conversion from int to Node`) predates
  this work.
- *Size*: src +737 / −2913, −2176 net (cps_interp.cpp −1819); std −15.
- *Tests.* driver `null_object_member_fn_ptr_call_traps` (the trap above;
  the pointer names a member of the second base, so the call would adjust
  `this`), `t7e_null_pointer_forms` (every null form a valid program
  makes and uses; g++ / clang -m64 42; base 42) and std
  `cstring/t7e_intrinsic_returns` (the intrinsics return `dest`, a
  backward overlapping memmove, zero counts; g++ / clang 42; base 42).
- *Performance* (callgrind Ir, base 2aa42b0f -> head, same machine):
  `bench_refs` 10.054 G -> 8.536 G (−15.1 %), `fib(20)` 348.2 M ->
  294.6 M (−15.4 %), `vector<int>` 22.885 G -> 22.136 G (−3.3 %),
  `bench_agg` 2.653 G -> 2.244 G (−15.4 %). Execute rung alone: 42, 1106 s, 3.85 GB; the base 2aa42b0f
  in the same session took 1134 s, 3.96 GB (it read 965 s earlier in the
  day: the machine's speed varies, so only same-session pairs compare).
  In the guest, the tag bits cost an integer -> pointer cast at each type
  read, which resolves by address (the "exposed" rule). That cost is not
  visible in the rung's total.
- *Gates* on the landed tree (`run/local/2300-t7e/s3h/`): self-test
  green; unit `cpplet-test` 4322 / 0 / 11 plain and STRICT; `run-unit.sh`
  4322 / 0 / 11 plain and STRICT; std STRICT 1055 / 0 / 4 (706 s at -j3);
  execute rung 42 (above); ladder as under #2509. 2842a5e5 (the
  null-object trap) was gated again (`s3i/`): self-test, unit 4323 / 0 /
  11 through both runners plain and STRICT, std STRICT 1055 / 0 / 4. The
  rung was not re-run on it, because cpplet never makes that call.
- *Mutants* (`run/local/2300-t7e/mutants_s3.py`, `mutants_s3.txt`; a copy
  of the tree; tests/unit/tree_interp and std/cstring STRICT, the
  one-past and null-call ones again with tests/unit/driver). Killed:
  S3-M1 a Value copy-assignment dropping the indeterminate bit (8
  `t7c2b_ub_indeterminate_*_diagnosed`), S3-M2 the same in the copy
  constructor (2 of them), S3-M3 assigning a type clearing the payload's
  discriminant (2735), S3-M4 the null data pointer reading true (144),
  S3-M5 a member pointer compared with `nullptr` routed as a data pointer
  (6, `member_pointer_values`, `null_data_member_pointer_storage`, …),
  S3-M6 a null derived pointer adjusted to its base
  (`t7e_null_pointer_forms`, `target_t7c_base_conversions`), S3-M7 / M8
  the one-past check disabled / the subscript not marking it (driver
  `one_past_end_read_traps` — no tree_interp test can assert a trap),
  S3-M11 the null-object member-function-pointer call running
  (driver `null_object_member_fn_ptr_call_traps`), S3-M12 `memcpy`
  returning its source (`t7e_intrinsic_returns`), S3-M13 #2509's arm
  removed (`logical_not_is_bool`). Survived, both equivalent on what they
  can reach: S3-M9, a zero count reaching the copy, which copies nothing
  and only differs for a null or dangling pointer with a zero count (C
  leaves that undefined; the guard accepts it). S3-M10, a null
  `GuestAddr` looked up as code: a null function pointer is a null
  `Function*`, and a forged zero address traps either way, with another
  message. The re-run's first pass had a harness artifact, recorded in
  `mutants_s3.txt`: make reused S3-M13's object file because the copy
  kept the source's old mtime. The deleted `operator=(const void*)` is a
  compile-time guard; g++ rejects an `int`, a `char`, a `const Function*`
  and `nullptr`, and accepts `!b` and a `Function*`.

**T7e stage 4 as landed (2026-11-22, 94a12fab..2a47eeeb, the gate
opening 1bfbe2c7 and CI 4d5e5b50).** i386 executes; the driver
refuses no mode for a known target.

- *Harness first* (94a12fab-3c586338): `cpplet-test --target=` and
  `CPPLET_TARGET=` on run-unit.sh / run-std.sh / run-one.sh;
  `<name>.<triple>.expected` / `.exit` overrides and `.skip`s, stale ones
  FAILing; a per-target bless refused when the target run did not enter
  main while the default run does (the `[enter-main]` liveness line);
  every rule pinned by tests/run-harness-selftest.sh.
- *Corpora made green under i386 with the gate opened locally*, failure
  by failure, each classified against freestanding i386 binaries built by
  g++ / clang `-m32`: an LP64 or FLT_EVAL_METHOD-0 assumption in a TEST
  was made per-target (7051e1c7 tree_interp / program, ead336ff std;
  x86_64 token-identical; 25 override files), and every real ILP32
  defect was fixed at its root with a test: caae04f5 + 87a54959
  (reference binding by IR type identity — a distinct same-width
  arithmetic type, a bit-field glvalue and an xvalue source bind a
  temporary; a non-const reference to a bit-field spelled in non-template
  source is refused), 2cc45778 (a reference member's default member
  initializer binds), b5fef00c (a tuple-like structured binding is a
  reference to `tuple_element<i, E>::type`), 215d4145 (FNV-1a in the
  target's `size_t` width), 0d39bbe1 (`char_traits` / <cwctype> member
  types are glibc's). An enumeration-vs-underlying-type rule was tried and
  REMOVED in review (it guessed from IR types that do not carry the
  enum's identity and miscompiled two shapes): #2548.
- *Gate opening* (1bfbe2c7): src/driver/run.cpp's `compilation_supports` and its
  refusal are deleted; the driver tests that pinned the refusal now pin
  execution (`target_i386_execute_runs` and its `--program`, alias and
  `build` siblings, `target_i386_no_mode_stub`); the refusal string the
  runners matched is gone, the liveness refusal stays, pinned by a fixture
  whose `static_assert` fails on ILP32 (tests/harness-fixtures
  `target_rejected`); tools/target-corpus-cpplet.sh grades `--execute`.
  CI: the whole unit suite for i386 on every push and the std suite for
  i386 nightly, both runners, `CPPLET_UNTYPED_STRICT=1`.
- *Open*: #2548 (enum identity in the IR `Type`), #2539 (the one i386-only
  `.skip`), #2549 / #2550 (a bit-field's `const` in deduction; a deduced
  non-const reference to a bit-field accepted), the target-independent
  defects the classification surfaced (#2540-#2547, #2551-#2558), and T6
  (soft binary128, #2294), which no registered target needs.

## 4. As landed: T7a (and T7b, §4.1)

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

### 4.1 T7b as landed: the tests

T7b's tests (same contract; base 5e885fcc's answer in the last column):

| test | pins | base |
|---|---|---|
| `target_t7b_local_byte_views` | #2064's probe `((char*)arr)[1]` over a local `int[2]`; parameter, function-static and global bytes; a write through a view; a local pointer's bytes = its address, copied through a local `unsigned char[]` (b05) | 50 |
| `target_t7b_memcpy_locals` | #2298 over locals: memcpy / memmove (overlap both ways) / memset, punning through memcpy, pointers to locals copied | 51 |
| `t7b_ub_dangling_local_diagnosed` | a local's address used after its function returned (ASan: stack-use-after-return) | a wrong `bad_array_new_length` |
| `t7b_ub_dangling_local_reused_frame_diagnosed` (round 2) | the same while a later activation occupies the very frame address: only the dead id tells them apart | 50 (reads the later local) |
| `t7b_ub_uninit_local_read_diagnosed` | a default-initialised local read, on a loop's second pass (MSan); the message names the variable | 51 |
| `target_t7b_global_addresses` | `(uintptr_t)&global` aligned, stable across frames and heap traffic, round-tripped; zero-then-dynamic init; a static's and a thread_local's | 56 |
| `t7b_global_address_determinism` | the exact addresses of the static block (cpplet's own; no oracle) | 50 |
| `t7b_class_pointer_slots` | class pointers in frame / heap / global bytes; slot-owned proxy entries survive the original's overwrite and its block's release | 42 |
| `target_t7b_host_handle_index` | a FILE* / `__cpplet_DIR*` is a handle address in the code region; round trips; never reissued | 52 |
| `t7b_ub_closed_file_handle_diagnosed` | a closed file handle used again | 51 |
| `t7b_ub_forged_file_handle_diagnosed` (round 1) | `(FILE*)(uintptr_t)1` names no handle | 139 (host crash) |
| `target_t7b_brace_elision` (round 1) | brace elision into 2-D / 3-D arrays, mixed with braced and partial sub-lists and string literals, local / static / namespace scope; the zeroed tail; re-initialisation per pass | a trap |
| `target_t7b_static_thread_zero_init` (round 1) | a static / thread_local without initializer reads zero, per thread | 42 |
| `t7b_ub_dead_thread_local_diagnosed` (round 1) | a finished thread's thread_local used afterwards | 50 |
| `target_t7b_class_brace_elision` (round 2) | class elements: the unreached tails of elided and braced rows default-constructed exactly once, at every depth, local / static / namespace scope; a default-initialised namespace-scope class array | 0 (silent) or a trap |
| `t7b_ub_handle_arith_diagnosed` (round 2) | `char*` arithmetic from one handle to another traps | 139 (host crash) |
| `t7b_ub_dead_fn_local_thread_local_diagnosed` (round 2) | a finished thread's block-scope thread_local | 50 |
| `t7b_cell_proxy_release` (round 1) | the proxy census (`__cpplet_debug_cell_proxies`) is back where it started after 10 000 calls holding and copying class pointers | no intrinsic |
| driver `target_i386_t7b_host_handle_types` | i386, dump mode: the intrinsics' std typedefs (4-byte FILE*, size_t) | no header |

The unchanged `indeterminate_var_read` keeps its P2795 message through the
init bits. run/local/2300-t7b/muts.sh kills a mutant of each mechanism
with a T7b test (20 mutants: frame release, the frame id, init bits, the
[[indeterminate]] message, the array brace list's value-initialisation,
brace elision and the class-element tails of elided rows (local and
namespace-scope), the globals' alignment and zero fill, static /
thread_local zero fill, namespace-scope and block-scope thread_local
release, the handle's address, close, forgetting, forging and arithmetic,
the proxy copy and its release). The script touches every file it
restores: `mv` keeps the backup's old mtime, so before round 2 a restored
file was not rebuilt and the earlier mutants' objects stayed in the
build — round 1's tally was polluted by them. The first clean run showed
the frame-id mutant (a released frame's id reissued) surviving
t7b_ub_dangling_local_diagnosed, whose dangling read happens after the
reusing frame has gone too; t7b_ub_dangling_local_reused_frame_diagnosed
reads while it is live and kills it. tests/std/type_traits/
invoke_result keeps its class-functor and lambda checks; the two
function-pointer checks moved to invoke_result_fnptr, skipped on #2381.

### 4.2 T7c-1 as landed: the tests

Same contract (each returns 42 or is a `_diagnosed` trap; g++ and clang at
-m64 and -m32 agree on every positive test; base e5cc83ce's answer in the
last column):

| test | pins | base |
|---|---|---|
| `target_t7c_base_conversions` | #2065: every spelling of a derived → non-first-base conversion moves the address by the base offset (`(char*)pb - (char*)&d == sizeof(A)`), and back; a reference, a call's return, an argument, `this`, a conditional, a comparison, an array element, two levels down, an empty base at 0; null stays null | 51 |
| `target_t7c_class_bytes` | `offsetof` == a `char*` walk; the bytes of a local / heap / global object through `unsigned char*` (#2064's class half), a write through the view; memcpy of a whole object; the flat walk `(&a[0][0][0])[i]` over a nested class array; a store through a base reference writes the base's data size only (a derived member in its tail padding survives) | 56 |
| `target_t7c_union_overlap` | real overlap: float bits through an `unsigned`, a byte of the shared storage, a 1-byte member over an 8-byte one, an anonymous union, a union copied by value; #2347 (`long double` read as an aggregate, `__builtin_bit_cast` to one); #2377 (x87 padding a program wrote inside a placed member survives) | 1 (trap) |
| `t7c_bitfield_memcpy_locals`, `t7c_bitfield_placed_bytes` | bit-fields are bit ranges of their unit: memcpy, a `char` view, a write of one field leaves its neighbours, truncation, a zero-width break; a byte written into a placed object's unit changes its fields (were the T7a `_diagnosed` refusals) | 1 (refused) |
| `t7c_ub_class_member_default_init_{read,local,placement}_diagnosed` | a default-initialised member of `new S`, of a local `S s;` and of `new (buf) S` over bytes that held values reads as uninitialised (review round 4's e01–e04) | 0 |
| `t7c_ub_dangling_class_member_diagnosed` | #2382: a pointer to a member of a dead class local is a use after free | 139 (host crash) |
| `t7c_ub_copied_indeterminate_member_diagnosed` | a copy carries the init bits (an indeterminate member stays indeterminate) | 0 |
| `t7c_ub_copied_pointer_member_dangling_diagnosed` | a copy carries the provenance of a pointer member (a dangling pointer is not resolved by its bare address in a later frame) | 5 / 7 |
| `t7c_ub_char_view_cell_class_diagnosed` | a `char*` view of a class still held as cells traps instead of walking cells | 139 (host crash) |

Review round 1 (the last column is the reviewed T7c-1 head, bc367e26):

| test | pins | T7c-1 |
|---|---|---|
| `target_t7c_bitfield_places` | compound assignment on bit-fields of every width leaves the neighbours (R1, also through `p->`, an indexed element evaluated once, a 33-bit field); structured bindings to bit-fields by copy and by reference read and write the member (R2) | 50 |
| `t7c_ub_bitfield_unwritten_bits_diagnosed` | an unwritten bit-field sharing a byte with a written one is indeterminate (per-bit init; X5) | 0 |
| `target_t7c_value_init_once` | every default member initializer runs once and the rest is zero under `: B()`, `: B{}`, a delegating `: DD()`, `: m()` / `: m{}` (class, defaulted ctor, NSDMI, array members), `new N`, a static, `T()`, `T{}`, `new T()` (R3, R4) | 52 |
| `target_t7c_base_adjust_edges` | B at a non-zero offset through every edge: NSDMI, `B* const&`, a function pointer, an aggregate element (prvalue, assignment, `new H{..}`), a ctor argument, `new K(..)`, `new B*(..)`, an array element, a return, `throw` / `catch (B*)`, `reinterpret_cast` keeping the address; two and three levels of non-zero intermediate bases (R5–R9, X1) | 50 |
| `class_param_void_ptr_converting_ctor` | `f(&x)` at an `H(void*)` parameter runs the converting constructor (`H`, one pointer member, passed only through the executor's guess; `K`, two members, trapped "not an object") | 1 (trap) |
| `target_t7c_zero_init_padding` | zero-initialisation zeroes padding: `T()`, `Q{}` with a defaulted ctor, `new P()`, a static, a copy of one (clang 42; g++ 13 at -O0 leaves the padding of an automatic object: 50) | 1 (trap) |
| `t7c_ub_aggregate_padding_diagnosed` | the padding of `P{1, 2}` is indeterminate (q10c, owner decision) | 0 |
| `t7c_ub_defaulted_ctor_default_init_diagnosed` | `D d;` with `D() = default` leaves `v` indeterminate; `D d{}` zeroes it | 0 |
| `t7c_ub_byvalue_param_indeterminate_member_diagnosed` | a by-value parameter copied from a local at a non-64-aligned frame offset keeps the init bits (X2) | trap |
| `target_t7c_union_into_cell_class` | a byte union stored into a cell class's member decodes as the widest covering member (X3) | 42 |
| `target_t7c_store_drops_stale_provenance` | a class store replaces the destination's provenance (X7) | 42 |

Review round 2 (the last column is the r1 head, 83137bae):

| test | pins | r1 head |
|---|---|---|
| `target_t7c_base_adjust_glvalue_sources` | a `C*` GLVALUE into a `B*`: a forwarded `U&&` member init (S6), `B* const&` from a `C*` lvalue / forwarded `C*&&` (a temporary), a forwarded pack into `initializer_list<B*>` (S4), a forwarded call (S5), an aggregate element from a forwarded `int*&&` (S8); `catch (B* const&)`, `catch (void*)`, `catch (const B*)`, a rethrow keeping the `C*` | 50 |
| `t7c_base_adjust_std_forwarding` | `make_pair` into `pair<B*, int>` (S1), `make_tuple` into `tuple<B*>` (S2: std::tuple's converting constructors), `map::emplace` (S3), `vector::push_back` / `emplace_back` | 50 |
| `t7c_ub_bitfield_unwritten_low_bits_diagnosed` | per-bit init the other way round: the high bits written, the low field read (Y2) | trap (correct already; the Y2 mutant survived every test) |

Review round 3 (the last column is the r2 head, 462cd03a):

| test | pins | r2 head |
|---|---|---|
| `t7c_base_adjust_compare_glvalues` | `==` / `!=` / `<` … / `-` with a glvalue pointer operand: `B*& == C*&`, a `const T&` template, `std::find` / `std::count` of a `C*` in a `vector<B*>`, a by-reference lambda capture (42 under g++ / clang++ -m64 / -m32) | 50 |
| `t7c_catch_pointer_handler_forms` | `B*&`, `BP&`, `RR` (aliases) refuse a thrown `C*`; `const BP&`, `BP const&`, an alias of `B* const&`, `B* volatile const&`, `C*&` match (g++ / clang: 50 — they match `B*&`, against /3.3's text) | 51 |
| `t7c_ub_catch_cref_temporary_after_handler_diagnosed` | the `catch (B* const&)` temporary read after the handler traps (was a host use-after-free) | null-deref trap |
| `std/tuple/converting_ctors` | std::tuple's converting constructors construct the elements (copying / moving), the element-wise constructor too; `tuple<B*>` from `tuple<C*>` (constraint enforcement and conditional explicit: #2397) | 1 (rejected) |

`target_t7c_zero_init_padding`'s copy check copies the object
representation byte by byte (`P b = a;` is memberwise,
[class.copy.ctor]/14: its padding is unspecified). 9cf15256's message
says its new test's `K` case returned 53 under the old executor guess; it
trapped ("not an object"), as the row above says.

Adapted: `heap_delete_recycles_block`, `heap_free_size_class_reuse` and
`t7b_cell_proxy_release` pin the CELL heap's and the proxies' policies, so
their classes gain a user-provided destructor (still cells);
`t7a_ub_overlay_invalid_bool_diagnosed` traps at the read now (a byte
store is valid; the invalid `bool` is read); `class_conversion_indirect_
nonconst_ref_diagnosed` (an ill-formed binding cpplet accepts) traps on
the uninitialised byte it reads instead of a cell-shape mismatch;
`il_ctor_new_expr`'s placement buffer is a `long double[8]` (#2386).

### 4.3 T7c-2a as landed: the tests

Same contract (42 or a `_diagnosed` trap; g++ and clang at -m64 and -m32
agree on every positive test; the last column is base b522a462):

| test | pins | base |
|---|---|---|
| `target_t7c2_member_pointer_bytes` | the bytes of a data member pointer (its offset; −1 null; offset 0 is not null) and of a member function pointer (`{ptr, adj}`, `adj` across a non-zero base); zero-initialisation writes −1 into a static, a member, an array element, a union's first member, `T{}`, `new T()`, `int C::* p{}`, a defaulted-ctor class; bytes written through a union or memcpy designate the member they name; a class holding member pointers copied as bytes | 1 (memcpy trapped) |
| `target_t7c2_member_pointer_conversions` | #2329's two shapes; `&C::m` of an inherited member is an `int B::*`; every conversion edge (initialisation, argument, return, assignment, conditional, aggregate and array elements, comparison, `static_cast` back, a cast of `&B::m` itself, a reference bound to a converted temporary); member function pointers across a non-zero base; a virtual function through a converted pointer; member pointers held by a cell class, applied to bytes and to cells; a union member named by its type on a cell object | 51 |
| `t7c2_member_pointer_templates` | NTTP member pointers, a deduced `T C::*`, `std::function` from `&M::add` / `&M::get`, `&N::x` of an inherited member | 1 (Placeholder) |
| `t7c2_member_pointer_value_init` (review r1) | every value-initialisation of data and member function pointers — `PM()`, `PM{}`, templates, NSDMI, `new`, mem-initializers, `vector<PM>(3)`, `resize`, `pair`, `tuple`, `array{}`, `exchange(x, PM{})`; `&C::first` is true | 42 (the T7c-2a head before r1: 65 / traps) |
| `t7c2_member_pointer_null_constants` | `0`, `NULL`, `nullptr`, a cast of `0`, `constexpr` / static member pointers, `static_assert` (a guard: the base passed it; an intermediate state of this landing trapped) | 42 |
| `t7c2_ub_member_pointer_forged_offset_diagnosed` | a data member pointer forged to an offset outside the object's allocation | trap at memcpy (no bytes) |
| `t7c2_ub_member_pointer_misaligned_offset_diagnosed` | forged to a misaligned offset inside the object | trap at memcpy |
| `t7c2_ub_member_pointer_no_member_in_cell_diagnosed` | forged, applied to an object held as cells: no member of its type there | trap at memcpy |
| `t7c2_ub_member_function_pointer_forged_diagnosed` | a member function pointer whose `ptr` names no function | trap at memcpy |
| `t7c2_ub_member_function_pointer_virtual_form_diagnosed` | an odd `ptr` (the Itanium virtual form) before vtables exist | trap at memcpy |
| `t7c2_ub_null_member_function_pointer_call_diagnosed` | a call through a null member function pointer, named as such | "indirect call through null fn-ptr" |


### 4.4 T7c-2b + 2c + 2d as landed: the tests

Same contract (42 or a `_diagnosed` trap; g++ and clang at -m64 and -m32
agree on every positive test, and the `target_t7c2[bcd]_*` ones are in the
target corpus `tools/target-oracle.sh` checks); the last column is base
3388898c:

| test | pins | base |
|---|---|---|
| `target_t7c2b_indeterminate_char_copies` | every flow of [basic.indet]/2: a partly written `unsigned char` buffer and a `std::byte` one copied by a loop, conditional arms, the right of a comma, a cast, a parameter and return, a discarded value, a class copied byte by byte through `unsigned char` (its padding indeterminate), memcpy for comparison, a constant right after an indeterminate copy | trap (the read) |
| `t7c2b_ub_indeterminate_{arith,compare,bool,subscript,switch,widen,cast_copy}_diagnosed` | each use of an indeterminate `unsigned char` traps, naming it — also after a cast to `unsigned char`, which only copies it | trap at the read |
| `t7c2b_ub_indeterminate_signed_char_diagnosed` | `signed char` / `char` (signed on x86) are no exception: the copy traps | trap |
| `target_t7c2c_nontrivial_class_bytes` | a class with a user destructor / copy operations viewed through `unsigned char*` at `offsetof`, written through it, at namespace scope, as an array element; reference members as data pointers to their referents; a copy names the same referents | trap (a cell has no bytes) |
| `target_t7c2c_result_object_in_place` | `this` recorded by a constructor IS the object's address through a returned prvalue, NRVO, a forwarded return, a conditional, an aggregate element (lvalue and call), a mem-initializer, a reference to a temporary, a placement new, a static local; the relocation fallback (`two`) keeps the self-pointers; `new S(make())`; an aggregate prvalue's relocated element | 50 (`self != this`, q01) |
| `target_t7c2c_member_default_init_runs` | [class.base.init]/9: a member whose class has only copy / move constructors materialised still runs its default member initialisers (a `Box head_{}`); std::variant assignment over such a slot | 50 |
| `t7c2c_variant_slot_member_constructed` | std::variant's resident storage: assigning an alternative of a class with user copy operations runs its slot's constructor first (cpplet-only) | 52 |
| `ctor_arg_class_conversion_function` | #2421: a declared object, `new`, a forwarding `make` (make_unique's shape), a mem-initializer and a placement new pass a `Str` to a by-value `View` parameter through `operator View()` | 50 (no constructor ran) |
| `target_t7c2d_array_cookie` | the count in front of `new D[3]`, `delete[]` destroying three in reverse order, an over-aligned element (16-byte cookie, aligned elements), a destructor through a member, a runtime count of 0 | trap (no cookie) |
| `t7c2c_ub_dangling_returned_local_diagnosed` (renamed from `…_relocated_source_…`) | a pointer published by the constructor of a returned local, read after the return (the local is copied since review r1) | a host-cell shape error |
| `t7c2c_ub_reference_member_{dangling,unbound}_diagnosed` | a reference member bound to a dead local; one never bound | trap / 50 |
| `t7c2d_ub_array_cookie_corrupted_diagnosed`, `t7c2d_ub_delete_array_interior_diagnosed`, `t7c2d_ub_delete_scalar_of_array_diagnosed`, `t7c2d_ub_no_cookie_read_before_array_diagnosed` | a forged count, `delete[]` of the second element, `delete` of a `new[]`, a read before an array with no cookie | out of bounds / 42 / 42 / out of bounds |

Review round 1 (last column: base 3388898c / the round-0 head 1b50dfd7 as reviewed, before the rebase onto 0c0cf983):

| test | pins | base / r0 |
|---|---|---|
| `t7c2b_ub_indeterminate_convert_{int,signed_char,long_long,short,bool,double,pointer,enum}_diagnosed`, `t7c2b_ub_indeterminate_to_integer_diagnosed` | F1: every arm of the conversion of an indeterminate value traps, naming the destination type | trap at the read (T7a) / 50 (a zero) |
| `t7c2b_ub_bit_cast_indeterminate_diagnosed`, `target_t7c2b_bit_cast_tolerated`, `t7c2b_ub_indeterminate_bit_cast_copy_diagnosed` | [bit.cast]/2 both ways: an indeterminate `int` subobject traps; `unsigned char` subobjects, a union with one, an `unsigned char` result copy; a scalar bit cast's copy stays indeterminate (the use after it traps — mutant N2) | 42 / 42; trap / trap; trap / trap |
| `target_t7c2c_aggregate_member_in_place` | F2 (1)–(3): a sentinel list (copy and move deleted) as an aggregate element through a returned aggregate, a braced return, a braced declaration, nested aggregates, an array of aggregates, `new` with braces, a default member initializer (declared, in `new`, returned, as a by-value argument), two namespace-scope aggregates | trap / trap |
| `target_t7c2c_return_one_of_two_locals_moves` | F2 (4), #2420: one of two returned locals is MOVED (one move, no copy), a local-or-prvalue function moves only on the local's path, the list stays linked | 52 / use after free |
| `target_t7c2c_exception_object_in_place` | F2 (5): a sentinel list thrown as a prvalue, a call's result and a copy of a local; caught by reference, by value (copy-constructed, destroyed), as a base at a non-zero offset, rethrown; an operand that throws; constructor and destructor counts balance | trap / trap |
| `t7c2c_coroutine_local_in_place` | F2 (6): a coroutine local from a call is built in the byte frame across suspensions | 42 / use after free |
| `target_t7c2c_namespace_scope_in_place` | #2416: `this` of a namespace-scope, `thread_local` and block-scope static object (a default constructor, a copy, an array of copies, an aggregate element, a call's result) is the object | 50 / 50 |
| `t7c2c_std_containers_in_place` | F2 on std::map / set / list / string through aggregates, pair / tuple / optional, two returned locals, a throw caught by reference and by value | segfault / trap |
| `t7c2c_result_lend_dropped_on_throw` | F3: a lend whose call's argument threw is not picked up by a later unlent evaluation (a dead slot, a freed object, a live array) | 50 / 51 |
| `target_t7c2c_union_variant_member_not_destroyed` | #1771: neither a union's destructor nor a throwing constructor destroys a variant member | trap / trap |
| `t7c2d_ub_delete_array_through_base_diagnosed`, `t7c2d_ub_delete_through_nonvirtual_base_diagnosed`, `t7c2c_ub_delete_exception_object_diagnosed` | [expr.delete]/3 named; `delete` of the exception object | 50 / cookie message; 51 / 50; 50 / 50 |
| `ctor_arg_class_conversion_function_const_ref` (`.skip`: #2421) | the open `const P&` half of #2421, red | 50 / 50 |
| `target_t7c2c_converted_element_in_place`, `t7c2c_converted_element_coroutine_eptr` | review r2, R2-1: an element by an implicit converting construction (`D{4, "y"}` with `M(const char*)`, a `std::string` from a literal) in place through a declaration, a returned / braced-returned aggregate, a global, `new`, an array, a nested aggregate, a by-value argument, a thrown aggregate caught by reference and by value, `co_yield` / `co_return` of a returned aggregate, an `exception_ptr` | 50 / 50 |
| `t7c2c_ub_new_storage_freed_{ctor,element}_throws_diagnosed` | R2-3: a pointer the constructor published into a new-expression's storage dangles once its initializer threw | 50 / 50 |
| `target_t7c2c_union_variant_member_not_destroyed` (extended), `target_t7c2c_exception_object_in_place` (extended) | R2-2: a throwing constructor destroys the variant member it built (anonymous union, union); a thrown operand of a derived class is copied as the static type | trap / trap |
| `coroutine_param_self_pointer` (`.skip`: #2095) | a coroutine's by-value parameter's `this`, red | 51 / 51 |
| `t7c2c_std_no_default_ctor_elements` | review r3, B1: 25 std container shapes (vector, deque, list, forward_list, map, set, multimap, unordered_map / set, optional, variant, stack, queue, priority_queue, nested) of an element without a usable default constructor (a user constructor only; an aggregate holding one) — the reviewer's v03 / v04 / v05 among them | 42 / trap (base 908994d2 / round 2's head) |
| `target_t7c2d_array_new_throw_unwinds`, `t7c2d_ub_array_new_storage_freed_{,ctor_}diagnosed` | review r3, S1: a throwing default constructor in `new Thr[5]`, a throwing braced element, an over-aligned element (64-byte cookie), a braced list with a default-constructed tail — completed elements destroyed, storage freed | 50 / 50; 50 / 50 |
| `t7c2c_ub_bridge_{defarg_ctor,defarg_out_of_line,defarg_class_template,ctor_template}_diagnosed` | review r4, S-1: a class whose default constructor has default arguments (in class, out of line, in a class template) or is a constructor template — the member it never writes reads as indeterminate under `new[]` (trap), not a bridge-zeroed 0 | trap / 50 (base / round 3's head) |

Re-pinned (what they pin is the bridge, now only for polymorphic classes):
`t7b_cell_proxy_release`, `heap_delete_recycles_block`,
`heap_free_size_class_reuse`, `t7a_ub_overlay_nontrivial_{read,write}_diagnosed`,
`t7a_ub_overlay_scalar_placement_read_diagnosed`,
`t7c_ub_char_view_cell_class_diagnosed`. Five T7a / T7c `_diagnosed`
goldens trap at the USE of the indeterminate byte now (the return) instead
of at its read. Fixed (undefined behaviour the zero cells hid):
`dtor_call_via_alias`, `template_id_default_args_one_type_identity`,
`std/memory/destroy_nontrivial` (a local destroyed twice), std/inplace_vector
`swap` (read slots past the shorter size).
