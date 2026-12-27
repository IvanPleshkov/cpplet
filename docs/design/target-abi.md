# Target and ABI layer (`src/target/`)

**Status: ACCEPTED (2026-10-28, owner). Tracking issue #2300.** Precedes #2048: the byte heap
is the first big consumer of this layer and is re-specified on top of it
(§6). Inventory this design answers: 73 findings at main 47da9610, kept
in run/local/abi/inventory.md (local); the bugs it found against the
current target are filed separately (#2289–#2297, plus the open #2064,
#2065) and are fixed independently of this design.

## 0. Decisions

| # | Decision |
|---|---|
| 1 | Two layers: **`TargetInfo`** (language-neutral: data model, float formats, byte order, C record layout, C calling convention) and **`CXXABI`** (C++ on top of it: class layout with bases/vptr, vtables, member pointers, RTTI, array cookies, class passing, later mangling and exceptions). C reuses `TargetInfo` alone. |
| 2 | **The interpreter has no ABI of its own.** It is an executor parameterised by the module's target: it reads layout, widths and encodings from the target and never invents them. A "virtual" target, if ever wanted, is just one more description. |
| 3 | Default target is exactly **`x86_64-unknown-linux-gnu`** (LP64, Itanium, x87 80-bit `long double`, signed `char`, 32-bit signed `wchar_t`) — g++ on x86-64 is the oracle of every differential corpus and every host comparison. |
| 4 | **A pointer is an address of the target**: an unsigned integer of the target pointer width in a virtual address space owned by the executor. Provenance is side metadata, never bits of the address. The `bit63\|block31\|off32` handle of the #2048 draft is withdrawn — it is exactly a 64-bit leak (a 4-byte pointer cannot carry it). |
| 5 | **A floating format is a target fact**, and the executor implements every format a target names *exactly* or refuses it loudly. Never a silent substitution (today every format is host `double`). x87-80 and binary128 get an own soft implementation, staged (T6). |
| 6 | **Native libraries**: C-level FFI is designed for (a host-mapped address space + C calling convention), not built. C++-level interop (vtables crossing the boundary, unwinding, header templates) is a codegen/JIT concern and out of scope for the interpreter. |
| 7 | Questions are asked **by kind, never by width**: `width(IntKind::Long)`, not "64". No consumer outside `src/target/` may spell a size, width, alignment or encoding of a target type as a literal. |

## 1. Why — the shape of the problem

There is no target object. The LP64/Itanium facts are spelled
independently in at least 12 width tables across the AST semantics (5),
the IR lowering (4), the interpreter (2) and std/ (dozens of literals),
and the preprocessor publishes none of them. Worse, the IR's integer type
is `Int{bits, sgn}` (ir.h `IntPayload`), so the data model is baked into
IR type identity: on LP64 `long` and `long long` are one `TypePtr`, so
are `int`/`wchar_t` and `char`/`signed char` (#2292). There are three
layout engines (`class_layout` in lower_type.cpp, `layout_of_simple_class`
in constraint.cpp, and the interpreter's one-cell-per-field storage), and
the interpreter leaks the host in three places: pointer → integer is the
host address (ASLR-dependent hashing and ordering), every float is a host
`double`, and host `FILE*`/`DIR*` round-trip through guest `long`.

## 2. Layering and dependencies

```
            src/target/      (no dependency on anything in src/)
   ┌────────────┼──────────────────┬─────────────────┐
preprocessor  semantics          ir            backends/cps_interp
(macros)      (constant folding,  (types,      (scalars, floats,
              conversions,        layout,      address space,
              literal typing)     sizeof)      encodings)
```

`src/target/` depends on nothing in src/ (it is the bottom of the graph,
under the lexer). It must be self-hostable plain C++17 — no `__int128`,
no host `long double`, no compiler builtins — because cpplet compiles and
runs its own sources.

A `Target` is created once per compilation from a triple and handed down:
`Compiler` owns it, the preprocessor receives it before phase 4, the
semantic passes reach it through the compilation context, and the IR
`Module` holds a `const target::Target*` that the backend reads. No global
"current target" — two compilations of different targets in one process
must work (the harness runs many tests in one process, #906).

**As landed (T2): the target flows explicitly — there is no
process-wide target** (owner's decision on the T2 review, 2026-10-31,
which replaced a first cut that installed one in a RAII binding). The
semantics compilation context is the `SymbolTable`: it is constructed
FROM the target (`SymbolTable st(target)`, no default constructor; the
self-interp probes name `target::default_target()` themselves, as they do
for `lower_to_ir`) and answers `st.target_info()`. Every §3.1 rule takes
the `TargetInfo` as an explicit argument, and every caller passes the one
its own context holds — never a default:

- code that has the table: `st.target_info()` (deduce, overload,
  intrinsics, specialize, instantiate, apply_ctad, the validate_* passes);
- code that holds only a Declaration or a Scope (the qualified-lookup
  walk, the instance-scope speller): `target_of(scope)` — the table
  stamps `Scope::target_info` on every scope it makes;
- the constant folder: its `EvalCtx` is built from a target (required
  constructor argument), and its public entry points take one
  (`try_fold_constant`, `sizeof_of_type_ast`, `nttp_value`,
  `nttp_literal_type`, `fold_template_arg`, `stamp_literal_as_type`,
  `fold_nttp_argument_as_type`, `enumerator_value`,
  `enum_underlying_type`, `underlying_type_for`, …); its per-EnumDecl
  memo belongs to one target;
- the canonical key speller: `canonical::Contract::target_info`, set by
  every preset (`registry_key(ti)`, `as_registered(ti, …)`, …), so a key
  is always spelled for the compilation that asks; the per-argument
  spellers (`SpellRef`) receive it;
- `substitute(…, ti)`; fold_variable_templates' `TargetMaps` and
  overload_types.cpp's `StructuralTypeIdentity` are built from a target;
- the IR lowering: `module_->target.info`.

## 3. `TargetInfo` — the language-neutral layer## 3. `TargetInfo` — the language-neutral layer

`TargetInfo` is **data**, not behaviour: a plain struct built by the
target registry, queried on hot paths (interpreter arithmetic), so
lookups are table reads, not virtual calls. Behavioural differences
between targets that do not fit a table are enums of a policy
(`BitFieldPolicy`), interpreted by one shared engine.

```cpp
namespace target {

// Every scalar kind the C and C++ type systems distinguish. A kind is
// IDENTITY; its width and signedness are target facts.
enum class IntKind : uint8_t {
    Bool, Char, SChar, UChar, WChar, Char8, Char16, Char32,
    Short, UShort, Int, UInt, Long, ULong, LongLong, ULongLong,
    Int128, UInt128,
};
// _BitInt(N) is a separate type constructor (width in the type, not in
// the target) — not an IntKind.

enum class FloatKind : uint8_t {
    Float, Double, LongDouble, Float16, BFloat16, Float128,
};
enum class FloatFormat : uint8_t {
    IEEEHalf, BFloat16, IEEESingle, IEEEDouble,
    X87DoubleExtended, IEEEQuad, PPCDoubleDouble,
};
enum class Endian : uint8_t { Little, Big };
enum class AddressSpace : uint8_t { Data, Code };   // fn pointers may differ
enum class BitFieldPolicy : uint8_t { SysV, Microsoft };

struct ScalarRep { uint16_t width_bits; uint16_t size; uint16_t align; };

struct TargetInfo {
    std::string triple;
    uint8_t char_bit;               // 8 for every description; asserted by the heap
    Endian endian;

    ScalarRep   int_rep(IntKind) const;      // width, storage size, alignment
    bool        is_signed(IntKind) const;    // Char, WChar: target-dependent
    FloatFormat float_format(FloatKind) const;
    ScalarRep   float_rep(FloatKind) const;  // x87: width 80, size 16 (LP64) / 12 (i386)
    ScalarRep   pointer_rep(AddressSpace) const;

    // The types the standard library's typedefs name ([support.types],
    // [cstdint]) — a C library ABI fact, so it lives here:
    IntKind size_type, ptrdiff_type, intptr_type, uintptr_type,
            intmax_type, uintmax_type, wint_type;
    IntKind int_least[4], int_fast[4], int_exact[4];   // 8/16/32/64

    uint16_t max_align;             // alignof(max_align_t)
    uint16_t default_new_align;     // __STDCPP_DEFAULT_NEW_ALIGNMENT__
    uint16_t max_atomic_inline_width;
    // Field alignment inside a record may differ from the type's own
    // alignment on some ABIs (AIX power alignment). NOT on i386 SysV:
    // there `alignof(double)` and `alignof(long long)` are 4 both alone
    // and as a member (clang 18, g++ 13); the 8 is GCC's PREFERRED
    // alignment (`__alignof__`, used for standalone objects), which T0
    // does not model — a future fact, needed for `__alignof__` and for
    // clang's `max_align_t`:
    uint16_t record_field_align(IntKind) const;
    uint16_t record_field_align(FloatKind) const;
    BitFieldPolicy bitfield_policy;

    void predefine_macros(MacroSink&) const;    // §3.2
};

const Target* lookup(std::string_view triple);   // nullptr: unknown triple
}
```

### 3.1 What does NOT belong to `TargetInfo`

Language rules stay in semantics and are written **in kinds plus width
queries**: integral promotion ([conv.prom]/2 for `wchar_t`/`char16_t`:
"the first of int, unsigned int, long, … that can represent all
values"), the usual arithmetic conversions ([expr.arith.conv]/1.5.3:
"the signed type can represent all values of the unsigned type" — a
width comparison, not "higher rank wins", which is only true on LP64),
integer-literal typing ([lex.icon]/3, the base-dependent ladder), enum
underlying types ([dcl.enum]/7). Each of these exists today in 2–4
copies with the LP64 answer folded in; each becomes ONE function in
semantics over `IntKind` that asks `TargetInfo` only for widths.

**As landed (T2).** src/semantics/builtin_kinds.{h,cpp}:

- THE mapping: `int_kind_of(BuiltinType)` / `float_kind_of` and the
  inverse `int_kind_type_node` / `float_kind_type_node`.
  `std::float32_t` / `std::float64_t` have no kind of their own (they are
  distinct TYPES); for a representation question `float_kind_of` answers
  the kind whose format they have, and only when the target's `float` /
  `double` has exactly that format.
- The rules: `promoted_int_kind` ([conv.prom]/1-2, /6),
  `promoted_bit_field_kind` ([conv.prom]/5), `usual_arithmetic_int_kind`
  ([expr.arith.conv]/1.5, the 1.5.4 leg by `int_kind_holds_all_of`, a
  width comparison), `integer_literal_kind` ([lex.icon]/3, Table 8),
  `floating_literal_kind_of`, `character_literal_kind_of`,
  `unfixed_enum_underlying_kind` ([dcl.enum]/7) and the value helpers
  the constant folder needs (`convert_to_int_kind`,
  `int_kind_holds_value`). Kind algebra that is the same on every target
  (`unsigned_counterpart` / `signed_counterpart`) moved into target.h,
  replacing the two private copies in src/target/.
- The lexer keeps the two literal facts [lex.icon]/3 needs besides `u` /
  `l` / `ll`: the base and the `z` suffix (`Node::int_literal_form`,
  `kIntLitNonDecimal` / `kIntLitSizeSuffix`; `z` used to collapse into
  `l`). A literal the folder SYNTHESISES carries the suffix that names
  its kind exactly (`stamp_int_literal_kind`).
- The five AST width tables, deleted: the constant folder's `IntTy {I32,
  U32, I64, U64}` model with `promoted_ity` / `literal_ity` /
  `narrow_to_builtin`'s width switch (fold_constants.cpp); the AST
  `sizeof` table `sizeof_of_type_ast` (now `builtin_sizeof`); the key
  speller's `nttp_cast_target` / `nttp_narrow` (canonical_name.cpp); the
  narrowing validator's `classify_builtin` LP64 table (floating
  precisions are now the format's digits, so `long double` is judged);
  the enumerator ladder's "long is 64-bit here". The copies of the
  rules, deleted and routed: deduce.cpp's keyword-ordinal ladder
  (`arith_rank_of` / `arith_stays_unsigned` / `make_canonical_arith` —
  its 1.5.4 leg was "higher rank wins", wrong even on LP64 for `long long
  + unsigned long`) and its literal typing; overload_conversions.cpp's
  `is_integral_promotion` / `is_unsigned_int` (plain `char` hard-wired
  signed) and its static `unsigned long` size_t node;
  validate_ambiguous_calls.cpp's `Arith` table with its own promotion and
  literal rule; intrinsics.cpp's signedness table (`is_signed<wchar_t>`
  was false); lower_class_init.cpp's scalar identity table; the `size_t`
  synthesis in specialize.cpp and lower_type.cpp.
- The IR reaches the same rules through `ir::int_type_of_kind` /
  `float_type_of_kind` (ir.h) — the seam T3 turns into `types.int_t(k)`:
  lower_type's BuiltinType arm (its keyword -> width table is gone), every
  literal typing (IntegerLit, FloatLit — #2289 —, the three constexpr-init
  folds that typed a literal `int` whatever its suffix, `lower_for_fold`),
  `sizeof` / `std::size_t`, `p - q` (#2290) and the enumerator fallback.
  IR identity is unchanged (`Int{bits, sgn}`), and so are the IR-side
  rules over IR types (`arith_conv.h`, `second_standard_conversion_rank`,
  the IR -> AST reading in lower_class_init.cpp): they read `.bits` and
  are T3's. *(Done in T3: the seam is `types.int_t(k)` / `float_t(k)`
  and the IR-side copies are gone — §5 "As landed (T3)".)*

Decisions (2026-10-31):

- An enumeration with no fixed type is stored in the FIRST type of the
  int / unsigned / long / unsigned long / long long / unsigned long long
  ladder that holds every enumerator — the pre-T2 choice, now by width.
  That type is also the [conv.prom]/3 promotion (the ladder kinds have
  full-width ranges, so the first one holding the enumerators holds the
  enumeration's value range), so storage and promotion share one answer.
  g++ and clang instead store an all-non-negative enumeration in the
  first UNSIGNED type that holds it (`enum { a = 1 }` is `unsigned int`,
  `enum { a = 1LL << 32 }` `unsigned long`); `std::underlying_type` is
  observably different there, on every target alike. Separating storage
  from promotion needs the IR to promote enumeration operands by the
  enumeration's range rather than by its storage type (T3), so it is a
  separate defect, reported with T2; the corpus pins only the cases both
  readings agree on. *Superseded in T3 (#2314, §5 "As landed (T3)"):
  storage follows the target's `EnumUnderlyingPolicy`, the promotion is
  `unfixed_enum_promoted_kind`, and the IR promotes by the range.*
- A literal no type of its candidate list can represent
  (`9223372036854775808`, `18446744073709551615` without `u`, with or
  without `l` / `ll`; `2147483648z` on ILP32) is **ill-formed**
  ([lex.icon]/4: only an extended integer type could hold it, and cpplet
  has none, #2304). `integer_literal_kind` answers no type and the
  `validate_integer_literals` pass reports an error at the literal (T2
  review N1). Neither compiler's extension is taken: g++ gives such a
  decimal literal `__int128` with a pedantic warning, clang `unsigned long
  long` with a warning. (The first T2 cut silently typed it `unsigned
  long`; its "matches g++" claim was wrong.)
- A synthesised integer literal (the folder's result, a non-type argument
  stamped with its parameter's type) states its KIND exactly
  (`kIntLitExactKind` + the kind in `int_literal_form`), so a negative
  value is not misread as a source magnitude above INT64_MAX, and a
  `short` / `char` / `wchar_t` argument keeps its PARAMETER's type
  ([temp.arg.nontype]/2, T2 review N2); the folder promotes where it reads.
- Every front-end fold of `sizeof` / `sizeof...` is a `std::size_t`
  literal of the target (T2 review B2), and so is the length argument a
  string-literal operator is ranked with (N3).
- The narrowing pass ([dcl.init.list]/7) evaluates an integral constant
  with the ONE folder and fits it with the target's widths, naming the
  constant's own type (B1); floating narrowing is judged by
  floating-point conversion RANK, the format's digits only deciding the
  7.3 constant-value exception (N4).
- A user-defined literal is a call: the constant folder no longer folds
  `13_x` to 13.
- **`compilation_supports` stays closed for i386** (src/driver/run.cpp).
  With the gate opened locally, every T2 corpus file passes its i386
  static_asserts under `--target=i386-unknown-linux-gnu --dump-tree-ir`
  except the ones that reach layout: `sizeof(void*)` is still 8 (the IR's
  `type_layout`, T3/T4). No frontend-only mode is target-correct either:
  `--dump-resolved-ast` runs constraint.cpp's AST layout engine
  (`layout_of_simple_class`: alignment = size, an LP64 rule —
  `alignof(long long)` is 4 on i386) in every `requires` / concept
  `sizeof` atom, and the earlier modes (`--dump-ast`, `--dump-symbols`)
  still run the lexer's character-literal payload encoding (D12: `L` is
  4-byte UTF-32 by a hand table, right for both x86 descriptions but
  not derived from the target) — and none of them could show a T2 answer
  the corpus checks. T4 (one layout engine) is the first step that can
  open a frontend mode.

**As landed (T4): D12, the literal payload encoding.** A character /
string literal of prefix P is code units of P's character kind (none
`char`, `u8` `char8_t`, `u` `char16_t`, `U` `char32_t`, `L` `wchar_t`),
each the target's `int_rep(kind).size` — UTF-8, UTF-16 or UTF-32 by that
size (a 2-byte `wchar_t` is UTF-16); a size with no encoding form is an
error, never a substitution (lexer/literal_encoding.h). Phases 5 and 6
(`LiteralEscapeResolver`, `StringLiteralConcatenator`) take the
compilation's `TargetInfo`; their two `element_width` hand tables are
gone. The payload stays little-endian whatever the target's byte order:
it is the lexer's channel to the IR, not target memory (that is the
byte heap's, T7). Every decoder reads the same facts:
`ast_literals::character_kind` is THE prefix -> kind mapping (semantics'
`character_literal_kind_of` delegates to it), `character_value(lit, ti)`
reads the unit with the kind's size and signedness on the target, and the
IR's `char_lit_element_shape` / `string_lit_units` /
`string_lit_array_cells` take the target. The parser's conversion-
function-id speller has no target, and its spelling is compared only with
itself (#1223): it spells the zero-extended code unit
(`character_code_unit`), so `operator W<'\xff'>` is named alike on every
target. Corpus: `target_t4_char_literals`.

### 3.2 The preprocessor publishes the target

`predefine_macros` emits the GCC/Clang-compatible set: `__SIZEOF_*__`,
`__CHAR_BIT__`, `__LP64__`/`_LP64` or `__ILP32__`, the architecture and
OS macros (`__x86_64__`, `__linux__`), `__SIZE_TYPE__`,
`__PTRDIFF_TYPE__`, `__INTPTR_TYPE__`, `__INT64_TYPE__` …,
`__INT_MAX__` …, `__BYTE_ORDER__`, `__CHAR_UNSIGNED__` (when unsigned),
`__WCHAR_TYPE__`/`__WCHAR_MAX__`, `__FLT_*`/`__DBL_*`/`__LDBL_*`,
`__STDCPP_DEFAULT_NEW_ALIGNMENT__`. Compatible names because std/ must
match the oracle and because `clang --target=<t> -dM -E` is then a
golden for the whole set.

std/ headers (`cstdint`, `climits`, `cfloat`, `limits`, `cstddef`,
`stdatomic.h`) are rewritten to derive everything from these macros —
no literal width, limit or typedef target left in std/. That fixes
#2295 and #2296 as a consequence.

**As landed (T1).** The seam is `TargetInfo::predefine_macros(MacroSink&)`
(src/target/predefine_macros.cpp). `MacroSink` is a two-method interface
in target.h (`define(name, body)`, the name carrying a parameter list for
a function-like macro); the preprocessor's sink collects the lines into
a `<built-in>` buffer that the ordinary `#define` parser processes, so a
function-like built-in (`__INT64_C(c)`) needs no second parser.
`Preprocessor` takes the `Target` as a REQUIRED constructor argument
(`Compiler` passes its own; embedders without one pass
`default_target()`), and the language macros (`__cplusplus`,
`__STDC_HOSTED__`, …) stay in the preprocessor — everything a target
decides, `__STDCPP_DEFAULT_NEW_ALIGNMENT__` included, moved out.

Spelling conventions (the two oracles differ in spelling, never in what
is compared — value and type):

- types as clang spells them (`unsigned long`), from the one
  `target::spelling(IntKind)` table that `--dump-target` uses too;
- integer limits in decimal with the suffix of the kind's literal
  (`9223372036854775807L`); a kind narrower than `int` gets an `int`
  literal, as both oracles give it;
- floating constants as **hex-float literals** (`__FLT_MAX__
  0x1.fffffep+127F`, `__LDBL_DENORM_MIN__ 0x1p-16445L`): exact by
  construction from `FormatParams` (target.h: significand digits,
  `max_exp`, `min_exp`, the three IEEE capabilities), with no host
  floating arithmetic and no multi-precision decimal conversion, which
  the self-interpreted driver would pay on every TU. The digit counts
  (`DIG`, `DECIMAL_DIG`, `*_10_EXP`) are `floor(n·log10 2)` by bracketed
  integer arithmetic that aborts rather than publish an ambiguous digit.
  The oracle compares each constant with its own decimal spelling by
  exact value (`static_assert(__FLT_MAX__ == CPPLET___FLT_MAX__)`);
- where only one oracle has a name, cpplet publishes the UNION: g++'s
  `__INT64_C(c)`, `__WCHAR_MIN__`, `__WINT_MIN__`, `__SIG_ATOMIC_*__`,
  `__SCHAR_WIDTH__`, `__LONG_LONG_WIDTH__` and clang's
  `__INT64_C_SUFFIX__`, `__LLONG_WIDTH__`, `__POINTER_WIDTH__`,
  `__U*_WIDTH__` and the `__INT64_FMTd__ "ld"` family (which
  `<cinttypes>`'s `PRI*` / `SCN*` are spelled with, so they follow the
  typedef's kind by construction).

Decisions (2026-10-28):

- `__STDCPP_DEFAULT_NEW_ALIGNMENT__` is "an integer literal of type
  std::size_t" ([cpp.predefined]/1): its suffix is `size_type`'s —
  `16UL` on LP64, `16U` on i386, clang's spelling. g++'s plain `16` (an
  `int`) is a documented oracle divergence.
- `__WCHAR_TYPE__` (C's `wchar_t` typedef, which in C++ is NOT the kind
  `WChar`) is a new fact, `TargetInfo::wchar_type`, following g++ /
  glibc: `int` on x86_64, `long` on i386. clang's `int` on i386 is a
  documented divergence.
- `int_fast*` follow glibc (the T0 table): the published
  `__INT_FAST*_TYPE__` equal g++'s; clang's `short` / `int` are
  documented divergences.
- Further facts T1 needed, each checked by the oracles: `arch` / `os` /
  `environment` (the arch and OS macros), `sig_atomic_type`,
  `flt_eval_method` (0 on x86_64, 2 on i386 — x87; both oracles agree)
  and `format_params(FloatFormat)`.
- `__BIGGEST_ALIGNMENT__` is published from `max_align`: on both
  descriptions g++'s `alignof(max_align_t)` and its BIGGEST_ALIGNMENT
  are the same 16 (clang's i386 max_align_t is 8 — a divergence of
  `max_align`, not of this macro). A description that separates them
  (x86_64 with AVX: 32 vs 16) makes it its own fact. std/cstddef's
  `max_align_t` is opaque storage aligned to it, of size
  `max_align_size` (g++'s: 32 on x86_64, 48 on i386, where GCC's struct
  gains a `__float128` member — its members sit at their PREFERRED
  alignment, which T0 does not model, so the size is a fact of its own).
- `__SIZEOF_INT128__` / `__SIZEOF_FLOAT128__` are WITHHELD although the
  facts are true: they are how code feature-tests `__int128` /
  `__float128`, which the front end cannot compile yet (#2304). The
  oracle lists them as `missing:` divergences tied to that issue.
- The C library's ABI facts that NO compiler predefines are TargetInfo
  facts published under cpplet's own reserved names, so no oracle macro
  is shadowed: `__CPPLET_TIME_TYPE__` / `__CPPLET_CLOCK_TYPE__`
  (glibc: `long`), `__CPPLET_OFF_TYPE__` (`off_t`, the position in
  `fpos_t`: `long`), `__CPPLET_JMP_BUF_WORDS__` (glibc's `__jmp_buf`
  register area: 8 longs on x86_64, 6 on i386) and
  `__CPPLET_MAX_ALIGN_SIZE__`. std/ctime, cstdio (`fpos_t`), csetjmp
  (`jmp_buf`) and cstddef derive from them; `streamoff` is libstdc++'s
  `int64_t` (`__INT64_TYPE__`), `streamsize` its `ptrdiff_t`, and
  `mbstate_t` glibc's 8-byte struct (the same on every glibc target).
- Atomics are lock-free, decided once in `<atomic>`: cpplet's
  cooperative scheduler runs every atomic operation without pre-emption
  and without a lock, so `ATOMIC_*_LOCK_FREE` are the target's
  `__GCC_ATOMIC_*_LOCK_FREE` and `is_always_lock_free` is the target's
  answer for the object's size; `<stdatomic.h>` includes `<atomic>`
  instead of spelling its own macros.
- `<cinttypes>`: `SCN*` are the `__X_FMTy__` strings (scanf needs `hh` /
  `h`); `PRI*` follow glibc — a type narrower than `int` is promoted in
  a printf argument list, so it has no length modifier (`PRId8 "d"`) —
  decided per target by a width test in the header.

Verification: `cpplet --dump-predefined-macros` (no input; any target;
`-std=` honoured) prints the set `-dM -E` style, and
`tools/target-macro-oracle.py` — run by `tools/target-oracle.sh`, so by
CI — compares every published macro with clang++ `--target=<t>` and
g++ `[-m32]` by value and type, with the T0 divergence-table + STALE
rule, applied per member of a glob entry; a macro only the other oracle
defines is accepted only when that oracle AGREES with it; every
`__X_FMTy__` is also checked against `__X_TYPE__` by the oracles' format
checkers (`-Werror=format` on scanf / printf); a macro the oracle defines
that cpplet lacks FAILs when it is in the T1 set and is listed
report-only otherwise. The target corpus
(`tests/unit/tree_interp/target_t*.in`, §7) is compiled by
`tools/target-corpus-oracle.sh` with both oracles for both triples —
with cpplet's OWN std/ (`-nostdinc++ -I std`, plus cpplet's macros the
oracle lacks `-include`d behind `#ifndef` — all but the
`__STDCPP_{B,}FLOAT*_T__` "this type exists" flags, which only the
oracle can answer: clang 18 has no `_Float32` in C++) and with the real libstdc++ /
glibc: x86_64 always, i386 when its libc is installed (since T6 S1 the
i686 cross toolchain, `g++-i686-linux-gnu libc6-dev-i386-cross`, which
CI installs — tools/target-oracles.txt; in CI its absence is a FAIL,
elsewhere the script says the i386 libc values are verified by
documentation only) — so the i386 expectations of the std/ derivation
are checked before cpplet can compile for i386.

What std/ still spells, deliberately: C-library facts that are not part
of the data model and that no compiler predefines (`MB_LEN_MAX`,
`RAND_MAX`, `FILENAME_MAX`, `FLT_ROUNDS` — the one rounding mode); the
cache-line `hardware_*_interference_size` (g++'s `__GCC_*_SIZE`, a
micro-architecture fact TargetInfo does not carry); and
algorithms written for 64-bit words
(`<stdbit.h>`'s `_ul` bodies, the FNV-1a constants of the string hashes),
which are correct on x86_64 and are to be made width-generic before
i386 executes (T7).

## 4. `CXXABI` — the C++ layer

`CXXABI` is **behaviour**: Itanium and Microsoft differ in algorithms,
not in table entries, so it is an interface with one implementation per
ABI family (`ItaniumCXXABI` with its documented variants — the ARM
member-function-pointer encoding, the AArch64 array cookie — as
parameters of that implementation, not subclasses per triple).

```cpp
namespace target {

// A neutral description of a record, built by BOTH callers (the AST
// level for constant evaluation, the IR level for lowering): replaces
// the two engines with one.
struct FieldShape  { TypeShape type; int32_t bit_width = -1; bool no_unique_address = false; };
struct BaseShape   { const RecordShape* record; bool is_virtual; };
struct RecordShape {
    bool is_union, is_dynamic, pod_for_layout;   // pod: Itanium tail-padding rule
    std::vector<BaseShape> bases;                // declaration order
    std::vector<FieldShape> fields;
};
// TypeShape: a scalar kind, a pointer (address space), a member pointer
// (record + data/function), an array (elem, count), or a record.

struct RecordLayout {
    uint64_t size, align, nvsize, nvalign, dsize;
    std::vector<uint64_t> base_offsets, vbase_offsets, field_offsets;
    std::vector<uint32_t> bit_offsets;            // for bit-fields
    std::optional<uint64_t> vptr_offset;
    // + the empty-subobject bounds class_layout computes today (#785)
};

class CXXABI {
public:
    virtual RecordLayout layout(const RecordShape&) const = 0;

    // Polymorphism: WHERE things are, not how the executor stores them.
    virtual VTableLayout vtable_layout(const RecordShape&, const VirtualSet&) const = 0;
    //   slot index of each virtual function, offset-to-top / RTTI
    //   slots, vbase-offset and vcall-offset slots; MS: vftable+vbtable.

    // Member pointers: size/align AND the encoding, because the encoding
    // is what differs (Itanium x86: virtual bit in ptr&1; ARM: in adj;
    // MS: size depends on the class's inheritance model).
    virtual ScalarRep member_pointer_rep(const RecordShape&, MemberKind) const = 0;
    virtual void encode(const MemberPtrValue&, Bytes out) const = 0;
    virtual MemberPtrValue decode(const RecordShape&, MemberKind, ConstBytes) const = 0;
    //   MemberPtrValue = {null | field byte offset | non-virtual Function* |
    //                     virtual slot index} + this-adjustment

    // `new T[n]` cookie ([expr.new]/16 makes it observable through the
    // size passed to operator new[]):
    virtual uint64_t array_cookie_size(const TypeShape& elem, bool elem_needs_dtor) const = 0;

    // [class.temporary]/3 "non-trivial for the purposes of calls" and who
    // destroys the parameter — today Class::passed_by_address, Itanium's
    // answer hard-wired in lowering (D2').
    virtual ClassPassing class_passing(const ClassCallFacts&) const = 0;

    // RTTI: type_info layout, name() string, equality by address vs name.
    virtual TypeInfoModel type_info_model() const = 0;
};
}
```

**Declared when a consumer exists, designed now:** the mangler
(`type_info::name()` needs it first; linkage names when codegen arrives),
exception object layout/unwind (the interpreter's `Unwind` register is an
executor detail until FFI unwinding exists), and the C calling-convention
classifier in `TargetInfo` (FFI). These are part of the design — their
place and shape are fixed here — but no unimplemented virtual is added to
the code ahead of its first caller.

**As landed (T4).** src/target/cxx_abi.h declares the interface with
exactly the two questions that have a caller; the other virtuals of the
sketch above (`vtable_layout`, `encode` / `decode`, `array_cookie_size`,
`class_passing`, `type_info_model`) are not declared until their first
consumer exists (T7 and later):

```cpp
namespace target {
enum class MemberKind : uint8_t { Data, Function };
class CXXABI {
public:
    virtual ~CXXABI() = default;
    virtual RecordLayout layout(const RecordShape&) const = 0;
    virtual ScalarRep member_pointer_rep(MemberKind) const = 0;
};
class ItaniumCXXABI final : public CXXABI {
public:
    explicit ItaniumCXXABI(const TargetInfo&);
    ...
};
}
```

A `Target` owns its `CXXABI` (`Target::cxx_abi()`; `Target(TargetInfo,
CXXABIKind)` builds it in place, so a `Target` is neither copyable nor
movable — the ABI reads its `info`). Both x86 descriptions are
`CXXABIKind::Itanium`. Itanium's documented variants (the 32-bit ARM
member-function-pointer encoding — the virtual flag in `adj`, not `ptr` —
the AArch64 array cookie, arm64 Darwin's C++11-POD tail-padding rule) are
to be PARAMETERS of `ItaniumCXXABI`, never subclasses — each declared with
its first consumer (review N6 removed a `Params` member that nothing read:
no variant read today differs between the two x86 descriptions).
`SymbolTable::cxx_abi()`
reaches it from semantics, `module_->target.cxx_abi()` from the IR; there
is still no default and no process-global target.

**As landed (T7c-2a, the member-pointer encoding).** The sketch's
`encode` / `decode` of a `MemberPtrValue` landed with its first consumer,
the executor's member pointers (docs/design/interp-byte-heap.md §3
T7c-2a), as

```cpp
struct MemberPointer {   // the decoded, ABI-neutral value
    enum class Form : uint8_t { Null, Data, Function, Virtual };
    Form form; int64_t offset; uint64_t code; int64_t vtable_offset; int64_t adjustment;
};
virtual bool encode_member_pointer(MemberKind, const MemberPointer&, uint8_t* out) const = 0;
virtual bool decode_member_pointer(MemberKind, const uint8_t* in, MemberPointer&) const = 0;
virtual bool member_pointer_null_is_zero(MemberKind) const = 0;
```

Deviations from the sketch: no `RecordShape` parameter (as
`member_pointer_rep`: no ABI described here needs it; the Microsoft ABI
adds it with its description); a non-virtual member function is named by
its CODE ADDRESS, not a `Function*` (the ABI layer names nothing of the
IR), and a virtual one by its slot's vtable OFFSET (the Itanium encoding's
own unit), not a slot index; `member_pointer_null_is_zero` answers what
zero-initialisation writes ([dcl.init.general]/6.1 — Itanium's null data
member pointer is −1). The Virtual form is decoded (an odd `ptr`) and
refused by encode until T7d emits vtables. 32-bit ARM's variant (the
virtual flag in `adj`) is to be a parameter of `ItaniumCXXABI`.

**As landed (T7d-1, the vtable layout).** The sketch's `vtable_layout`
landed with its first consumer, the Virtual form of a member function
pointer (docs/design/interp-byte-heap.md §3 T7d-1):

```cpp
struct VirtualFunctionRef { const VirtualSet* set; std::uint32_t index; };
struct VirtualFunctionShape { bool is_destructor; std::vector<Overridden> overrides; };
struct VirtualSet { std::vector<const VirtualSet*> bases;   // parallel to RecordShape::bases
                    std::vector<VirtualFunctionShape> functions; const void* tag; };
struct VTableEntry { Kind kind;   // Function, CompleteDtor, DeletingDtor
                     VirtualFunctionRef slot, overrider; };
struct VTable { const RecordShape* record; std::int64_t offset; bool in_virtual_base;
                std::int64_t address_point; std::vector<VTableEntry> functions; };
struct VTableLayout { bool valid; std::int64_t size, entry_size; std::vector<VTable> vtables;
                      std::vector<std::int64_t> method_offsets; };   // the slot `&C::f` names
virtual VTableLayout vtable_layout(const RecordShape&, const RecordLayout&,
                                   const VirtualSet&) const = 0;
```

Deviations from the sketch: the caller passes the record's layout (the
engine's own answer) with the shape, so the vtable builder never lays a
record out; a function is named by its declaring class's `VirtualSet` and
index, never by anything of the IR; each function lists EVERY base function
it overrides (cpplet's override rule is the caller's), with whether its
covariant return needs adjusting. Itanium (src/target/itanium_vtable.cpp):
a primary vtable is the primary base's slots, then new slots for each
declared function unless it overrides, with no return adjustment, a
function of the nearest class of the primary chain that declares one — it
then NAMES that slot (`method_offsets`, clang's `getMethodVTableIndex`;
two slots for a destructor); each entry's final overrider for its subobject
(the thunk adjustments to it are declared with their consumer, T7d-2's
dispatch); the group's primary, then secondary vtables of
the non-virtual bases in preorder, then of the virtual bases. A component
is one pointer of the target (`pointer_rep(Code)`, checked equal to the data
pointer and `ptrdiff_t`). Not yet declared, with their consumer T7d-3: the
vcall- and vbase-offset components and the construction vtables. The
Virtual form is encoded since T7d-1 (`ptr` = 1 + the slot's offset).

The neutral description, as the real algorithm needed it (deviations from
the sketch, each deliberate):

- **A nested record is named by its `RecordShape` AND its already
  computed `RecordLayout`** (`BaseShape{record, layout, is_virtual}`, and
  `TypeShape::record` / `record_layout`). The engine never lays out a
  nested record: each caller lays its records out bottom-up and caches the
  pair where it caches classes (the IR on `Class::layout`, the AST on the
  SymbolTable). The shape's ADDRESS is the record's identity for
  [intro.object]/9 (two subobjects of one type never share an address).
  A null layout is an incomplete or self-containing record: no layout.
- **`TypeShape`** is a kind — `Int` (`IntKind`, `bool` included),
  `Float`, `Pointer` (an address space; a reference member is a data
  pointer), `MemberPointer` (`MemberKind`), `Record`, `Unknown` (no
  layout) — and an ARRAY is its element with `array_count` elements: a
  multidimensional array is laid out exactly as the flat array of its
  innermost elements, so there is no nested array shape.
- **`FieldShape`** adds `unnamed_bit_field` (an unnamed bit-field pads
  but does not raise the alignment) and `align_req` (the member's
  `alignas`); a bit-field's `type` is its DECLARED type, the allocation
  unit (an enumeration's underlying kind). **`RecordShape`** adds the
  class's own `align_req` and **`ClassDeclFacts`** (review B1, below). An
  **anonymous struct / union member** is a
  `Record` member of its own (its members are the class's,
  [class.union.anon]) — the IR used to flatten an anonymous union into
  the class and lay an anonymous struct's members out as the class's own.
- **`RecordLayout`** is `valid` plus `int64_t` quantities (-1 when not
  valid) instead of optionals; `field_offsets` (the byte holding the
  field's first bit) with `field_bit_offsets` (absolute, for bit-fields);
  `base_offsets` parallel to the direct bases (a virtual base's is its
  offset in a complete object); `vbases` — every virtual base subobject,
  direct or indirect, as `{record, layout, offset}` in placement order —
  instead of an index-parallel `vbase_offsets` (an indirect virtual base
  has no index in the shape); `primary` / `primary_is_virtual` as a record
  pointer (a virtual primary base may be an indirect one); `vptr_offset`
  and `own_vptr`; `empty` (the Itanium empty class, EBO-eligible — a
  union included: the ABI's definition does not exclude one, and g++ and
  clang lay `union UE { UE() {} }` out as empty beside a `char`, re-review
  3 N4; `std::is_empty` is false for every union, a different question);
  and the
  #785 empty-subobject bounds `max_empty_nv` / `max_empty`, which window
  the on-demand [intro.object]/9 walk (the subobjects themselves are never
  stored — an array of N empty-holding elements has N of them).
- **`member_pointer_rep` takes no class.** No ABI described here needs
  one, and a member pointer is sized where its class may be incomplete
  (`struct S { void (S::*p)(); };`). The Microsoft ABI — size by the
  class's inheritance model — adds the record with its own description.

**One engine** (src/target/itanium_cxx_abi.cpp, `ItaniumCXXABI::layout`)
is the IR's #785 algorithm (lower_type.cpp `class_layout`) moved onto the
shapes, completed where it had been one-sided, following the ABI's text
and, where it leaves a choice, clang's ItaniumRecordLayoutBuilder (the
corpus oracles agree with it):

- the primary base (2.4 II.3): the first non-virtual dynamic base; else
  the first nearly empty virtual base (nvsize = a data pointer), direct or
  indirect in inheritance-graph preorder, that is not an indirect primary
  of another base, else the first nearly empty one — the old engine gave
  `struct P : virtual V {}` (V nearly empty) a second vptr: 16 bytes
  instead of 8 on x86_64; a virtual base that is the primary of a base
  subobject is placed at that subobject's offset by the subobject that
  CLAIMS it (clang's BaseSubobjectInfo);
- virtual bases after the non-virtual part in inheritance-graph PREORDER
  (the old flattening placed a virtual base's own virtual bases first);
- SysV bit-fields: a bit-field starts at the next bit unless `(pos mod
  alignof(T)) + width > sizeof(T)` — the old "would straddle an
  alignment-sized unit" test put an i386 `long long : 40` after a `char`
  at bit 32 instead of 8; width 0 aligns the next member; an unnamed one
  does not raise the alignment; a union bit-field occupies its width
  rounded to bytes; the `BitFieldPolicy` of the description is asked, and
  a policy other than SysV gets no layout rather than the SysV answer;
- "POD for the purpose of layout" — whose tail padding is NOT lent to
  what follows — is the ABI's rule, applied in the engine
  (`itanium_pod_for_layout`, review B1 and re-review R1): Itanium 1.1's
  POD for the purpose of layout AS g++ AND clang IMPLEMENT IT — where the
  ABI's text (C++03 TC1 POD) and the Linux compilers differ, the
  compilers win, because they are the ABI in practice: an aggregate-shaped
  class (no user-declared constructor read by the CURRENT aggregate rule,
  [dcl.init.aggr]/1 as of C++20 — g++'s reading in the `-std=c++23` /
  `c++26` modes cpplet has; g++ -std=c++17 keeps `P() = default` POD —
  no private / protected non-static data member, no default member
  initializer, no base, no virtual function) with no member of non-POD
  class type (or array thereof) or of reference type and no user-provided
  copy assignment or destructor. The text's further exclusion of a class
  with a bit-field wider than its type is implemented by neither compiler
  (`struct W { long long x; char c; char b : 9; }` keeps its tail
  padding), so the engine does not apply it (the first review round did:
  `target_t4_review2_r1_wide_bitfield`). The caller states the
  declaration's facts
  (`target::ClassDeclFacts`: a user-declared constructor, a user-provided
  copy assignment / destructor, a non-public or reference data member, a
  default member initializer) through ONE function,
  `semantics::class_decl_facts` (intrinsics.cpp) — the AST reads it and
  the IR's `Class::decl_facts` is stamped from it; the engine reads bases,
  the vptr, member records' own verdict (`RecordLayout::pod_for_layout`)
  and `[[no_unique_address]]` members from the shape. A NON-POD union, as
  a base-like or potentially-overlapping subobject, occupies its data (the
  largest member, unrounded), like a non-POD class's `nv_extent` (re-review
  N-b). The first cut used arm64 Darwin's
  C++11 reading (standard-layout and trivial — the predicate #785 had
  verified against Apple clang), so a class with a base or only private /
  protected members kept tail padding g++ and clang on Linux reuse
  (`struct P7 : E { int i; char c; }; struct D7 : P7 { char d; }` was 12,
  not 8, in the concept atom and the static_assert alike);
- the rest unchanged: empty bases and empty `[[no_unique_address]]`
  members at 0 unless a same-type empty subobject is there, a non-empty
  potentially-overlapping member occupying max(dsize, nvsize), `alignas`,
  every scalar's size and member alignment (`record_field_align`) and the
  vptr from `TargetInfo`.

**Both callers build the shape; neither computes a layout.**

- The IR (lower_type.cpp `class_layout`): the class's direct bases
  (`Class::bases` / `base_is_virtual`, declaration order — an
  unresolvable null base had no slot and has no place), its own members
  by IR type (a scalar by kind, a pointer, a member pointer, an array, a
  class by its own cached `Class::Layout::shape` / `record`), each
  anonymous struct / union member as a member record
  (`Field::anon_anchor`, `Class::anon_records`, stamped by
  `flatten_class_fields`); `is_union` from the ClassDecl, `is_dynamic`
  from the vtable / virtual subobjects, the declaration facts from
  `Class::decl_facts`. The answer is mapped back onto the flattened
  `fields` (virtual-base slots by record, base slots by index, members
  through their anonymous records). `type_byte_size` /
  `type_byte_align` / `field_byte_offset` / `precompute_class_layouts`
  and the executor's pointer stepping take the module's `Target`.
- The AST (semantics/ast_layout.cpp): the same description from the
  ClassDecl — base specifiers resolved as types (`class_decl_for_type`,
  an instance only if it is already filed), non-static data members with
  their `alignas` / `[[no_unique_address]]` / bit-field width folded by
  the one folder, member types through pinned aliases and enumerations'
  underlying types, anonymous members as member records,
  `class_decl_facts` (what `Class::decl_facts` is stamped from), dynamic
  when a member is `virtual` or a base is dynamic
  or virtual. Cached per class Declaration on the SymbolTable
  (`ast_layout_cache()`). Anything it cannot state exactly answers -1.
  Its callers: constraint.cpp's `fold_sizeof_in_place` (every `requires`
  / concept `sizeof` AND `alignof` atom) and `__builtin_offsetof`.

Deleted (file:line at a598d62b): the IR's engine, lower_type.cpp:31-531
(`class_layout` :223 with its placement lambdas, `walk_class_empties`
:129, `walk_type_empties` :159, `walk_comp_empties` :195, `EmptyComp`
:186, `type_max_empty` :103, `field_layout` :86), whose algorithm now
lives in the target layer (`type_layout` :532 stays: a scalar's size is a
`TargetInfo` read, a class's the engine's); and the AST's
second engine, constraint.cpp:1845-2063 (`struct ClassLayout` /
`LayoutCtx` :1845-1850, `layout_class_decl` :1890, `layout_of_simple_class`
:1906, `layout_of_member_type` :2013, `sizeof_of_simple_class` :2052): no
base, nothing virtual, no `alignas`, every scalar aligned to its own size
capped at 16 and every pointer 8/8 — wrong for i386's `long long`,
`double` and `long double` — and an undecided atom (any class it could
not walk) read as SATISFIED. `canonical_class_decl` and
`names_placeholder_nttp_template` moved to ast_layout.cpp, one copy each.
No other record-layout computation existed (grep for `class_layout`,
`layout_of`, `align_up`, `offsetof`, empty-base logic; the constant
folder and the key speller fold `sizeof` of builtin shapes only and leave
a class operand unfolded — they have no symbol table — as before).

**`alignof` is its own question.** Every front-end fold read a
`SizeofExpr` / `SizeofType` as `sizeof` whatever its keyword: the concept
atom folded `alignof(char[4])` as 4, and the constant folder and key
speller would have folded i386's `alignof(double)` as 8. They read
`builtin_alignof` / `builtin_sizeof_or_alignof` (builtin_kinds; an array
aligns as its element, [expr.alignof]/3) and the concept atom
`ast_alignof`.

**#2291 — member pointers.** A pointer to member is a type of its own in
the IR: the carrier the executor computes with (a `Pointer` to the
member's `Function` type with `this` first; for a data member the +1-biased
field index in the target's `ptrdiff_t` kind) decorated with
`Type::member_of` (and `member_type` for a data member), built only by
`TypeArena::member_function_pointer_to` / `data_member_pointer_t` — by the
MemberPointerType arm, `&C::f` (the class whose `this` the member takes,
[expr.unary.op]/3) and `&C::m`. Its size and alignment are
`member_pointer_rep` — Itanium `{ptr, adj}` 16/8 on x86_64, 8/4 on i386;
a data member pointer a `ptrdiff_t` — so `sizeof`, alignment, the layout
of a record holding one (the shape's `MemberPointer`), `typeid`
(`void (C::*)()` is not `void (*)(C*)`, `int C::*` is not `long`), the
dump (`(MemberPointer C …)`) and the executor's diagnostics agree. The
runtime representation is unchanged (the encoding is T7's).

**#2297 — `offsetof`.** `__builtin_offsetof(type, member-designator)` is
folded by the intrinsic pass (intrinsics.cpp) to a `std::size_t` literal
from the same engine (`semantics::ast_offsetof`): a member, `m.n`,
`a[i]`, through anonymous members and non-virtual bases; a bit-field, a
member of a virtual base, a dependent operand or an unknown layout leaves
the call unfolded — the loud "call target unresolved" Placeholder, never
a guessed offset. std/cstddef's `offsetof` expands to it, as libstdc++'s
does. Making it resolve needed no parser change: the parser already
builds `CallExpr(__builtin_offsetof, ArgList(type, designator))`.

Decisions (T4):

- **POD for the purpose of layout follows g++ where the Linux oracles
  split** (review B1, §0 decision 3). A "user-defined" copy assignment /
  destructor is a user-PROVIDED one (a defaulted or deleted one keeps the
  class POD; both oracles agree), a move assignment, an `operator=`
  template or `operator=(int)` is not a copy assignment, but a
  "user-declared constructor" is ANY constructor the class declares — a
  defaulted / deleted one included: `struct P3 { int i; char c; P3() =
  default; }` is non-POD (g++ reuses its tail padding, `D : P3 { char d;
  }` is 8; clang 18 reads "user-provided" and says 12). ANY
  `[[no_unique_address]]` member makes the class non-POD under g++
  (`struct P { [[no_unique_address]] E e; int i; char c; }`: `D : P`
  is 8; clang judges the member's type and says 12 — re-review N-a). A
  capturing closure type is not an aggregate, yet g++ lays it out as POD
  (a class derived from `[a, c]{…}` keeps its tail padding; clang does
  not), and so is an INIT-capture closure: the default member
  initializers lower_lambdas synthesises for `[a = 1, c = …]` are no fact
  of the closure's declaration — `class_decl_facts` skips them for a
  closure type, and otherwise no fact marks a closure (re-review N-c).
  The corpus pins g++'s answer and checks clang's under `__clang__`
  (`target_t4_review_b1_pod_for_layout`, `target_t4_review2_na_*`,
  `target_t4_review2_nc_*`) — for the closure rows on the IR side only:
  the AST's description cannot state a `decltype(closure)` type yet
  (#2331), so a concept atom over one is undecided and would check
  nothing, and the corpus asks none; three #785
  unit tests that pinned Apple clang's arm64 answers
  (`class_layout_padding_alignment`, `layout_pod_tail_padding_reuse`,
  `layout_nua_dsize_ctor_template`) now pin the x86_64 Linux ones, each
  row re-read from g++ and clang.
- **`alignas` has ONE reader** (review B2): `semantics::read_alignas`
  (semantics/ast_layout.h) reads the specifier's operand list for both
  describers — each operand a type (`alignof`, through the describer's
  own representation and so the one engine) or a constant (the
  describer's folder); a substituted pack is one operand per element and
  the strictest wins; `alignas(0)` asks for nothing; an operand that does
  not evaluate, an unexpanded pack or an invalid alignment leaves the
  class with NO layout (the IR's `align_req` -1), never the 0 ("ignore")
  the IR's own reader answered — `template <class... Ts> struct
  alignas(Ts...) H3` was aligned 1 in the IR, 8 in the concept atom. (A
  NON-type pack is read the same way, as clang does; g++ 13 answers its
  last element, a g++ defect the corpus does not pin.)
- **Layout attributes and pragmas the engine does not model are
  refused** (review N1): `[[gnu::packed]]`, `[[gnu::aligned(N)]]`,
  `ms_struct`, `gcc_struct` (any spelling, parser/layout_attributes.h) on
  a class — recorded on the ClassDecl
  (`Node::unmodelled_layout_attribute`; the class-decl rule used to
  discard every class-head attribute) — or on a member give the class NO
  layout in both describers, so a `sizeof` / `alignof` / `offsetof` of it
  in an expression or a static_assert is a loud error. Inside a
  `requires` / concept atom the refusal leaves the atom UNDECIDED, which
  the general fail-open policy reads as satisfied (`static_assert(
  SizeIs<PackedS, 77>)` passes): making a layout refusal inside an atom
  loud is #2336 (a narrow way is described there; the general policy is
  #2253). `#pragma pack` / `#pragma ms_struct` (and their
  `_Pragma` forms) are preprocessor errors. Before, all of them were
  silently ignored (`struct [[gnu::packed]] { char c; long long i; }` was
  16 / 8 with `i` at 8; g++ 9 / 1, `i` at 1). Modelling them (a field-
  alignment cap in the engine and a pragma channel from the preprocessor)
  is a separate step; the GNU `__attribute__((…))` syntax does not parse
  at all yet (#2333), nor does a class-head `alignas` over a multi-word
  builtin type (`alignas(long double)`, #2334).
- **`offsetof` reaches only into the object** (review N2): a designator
  through a reference member (`r.x`) or naming a bit-field is reported as
  an error at the call (g++ rejects both; clang rejects the bit-field and
  accepts `r.x` under `-Winvalid-offsetof`), never folded through the
  reference.
- **An unresolvable base is no layout** (review N5): the IR used to drop
  a null `Class::bases` entry from the shape and lay the class out
  without it.
- **An incomplete class is no layout** (re-review N-e): the IR collected
  `struct Inc;` as a Class with no members and laid it out as `struct {}`
  (1 / 1), so `struct alignas(Inc) S { char c; }` and a member `alignas(
  Inc)` silently got 1 / 1 (g++ rejects the program). `Class::incomplete`
  (stamped by `flatten_class_fields` when the class has no body) gives it
  no layout; the AST's description already refused it.
- **An unflattened class is no layout** (re-review 3 N1): the IR asked
  the layout of an `alignas` operand while it was still flattening
  classes, before that operand's class had been flattened, and laid the
  class's still-empty member list out as an EMPTY class — `struct
  alignas(Q<int>) AQ { char c; }` was aligned 1 (g++ and clang: 8 on
  x86_64, 4 on i386), and so was a member `alignas(Q<int>)`. A class
  without `Class::flattened` now has no layout (`class_layout`, the same
  invariant as an incomplete one), and a layout question asked while
  flattening — an `alignas` operand, any `sizeof` / `alignof` the IR
  folds (a member's array bound) — flattens the class it names, and the
  classes of its by-value members, first (`Lowerer::flatten_for_layout`).
  Nothing else lays out an unflattened class: every IR size question is
  `class_layout`'s.

- **The engine is complete Itanium for what the shapes say; the
  description is the caller's.** A shape the caller cannot state exactly
  is refused there (the AST answers -1; the IR's class gets no layout),
  never approximated in the engine.
- **The IR describes anonymous structs as records.** The executor's
  storage keeps one Value per member (#685's storage model is unchanged);
  only the offsets change, which is what `sizeof`, `offsetof` and the
  byte anchors read.
- **Not modelled** (one-sided, sizes stay consistent): the empty
  subobjects of a virtual base reached only as the claimed primary of a
  base subobject do not enter the [intro.object]/9 map (it would take an
  empty base or empty `[[no_unique_address]]` member of a nearly empty
  class); the target's preferred alignment (`__alignof__`, §3); a
  derived-to-base pointer conversion in the executor still keeps the
  complete object's byte anchor (#2065, T7) — the layout is right, the
  executor's `(char*)(B*)&d - (char*)&d` reads 0.
- **`compilation_supports` opens every dump mode for i386** (§7).
- **Refusals filed, not fixed** (review N3 / N4): the AST description
  gives up on a `decltype(…)` member and on a `typename U::type` member of
  an instance (#2331), and the IR on a named member of an unnamed class
  inside an anonymous union (#2332) — each loud (an unfolded `offsetof`,
  an undecided atom, an unknown `sizeof`), never a wrong number.

## 5. The IR becomes target-independent in identity

- `Type`'s `IntPayload{bits, sgn}` becomes `IntKind`; `FloatPayload{bits}`
  becomes `FloatKind`. `TypeArena::int_t(bits, sgn)` is removed
  (57 sites), `int_t(IntKind)` replaces it. `long` and `long long` are
  different `TypePtr`s on every target; `typeid`, IR-side overload
  ranking (`callable_select.cpp`) and diagnostics' type rendering answer
  from the kind (#2292 is fixed by construction).
- Everything that read `.bits` (37 reads / 13 files) asks the module's
  `TargetInfo` instead; the "promotion ⇔ to 32 bits" style checks
  (`second_standard_conversion_rank`, `arith_conv.h`) become the one
  semantics-side rule of §3.1.
- `type_byte_size` / `type_byte_align` / `field_byte_offset` (ir.h) stay
  as THE layout entry points but take the module's target; `class_layout`
  moves into `ItaniumCXXABI::layout` and lowering builds the
  `RecordShape`. constraint.cpp's `layout_of_simple_class` builds the same
  shape from the AST and calls the same engine. *(Done in T4, §4 "As
  landed (T4)": the AST's description is semantics/ast_layout.cpp.)*
- `sizeof`/`alignof` keep folding during lowering — that is legitimate
  *because* the IR is per-target (one module = one target), the way
  clang's AST is target-specific. The claim in docs/tree_ir.md that the IR
  is target-independent is corrected: IR **identity** is target-
  independent, IR **contents** (folded sizes, layouts) belong to the
  module's target.

**As landed (T3).** IR identity is the kind; every width is the
module's target's.

- `ir::Type` (ir.h): `IntPayload { IntKind kind; field_bits;
  has_enum_promotion; enum_promotion }`, `FloatPayload { FloatKind kind }`.
  `TypeArena::int_t(bits, sgn)` / `float_t(bits)` are deleted, replaced
  by `int_t(IntKind)` (`int_t(Bool)` is the `Bool` type, so every kind
  has an answer) and `float_t(FloatKind)`. Two decorations are SOURCE
  facts, part of the identity, and never target facts:
  `bit_field_t(k, bits)` / `enum_bit_field_t` ([class.bit]: a field
  declared narrower than its kind — a store truncates to it, [conv.prom]/5
  promotes by it, a field of enumeration type promotes as its enumeration
  does) and `unfixed_enum_t(storage, promoted)` ([conv.prom]/3, below).
  T2's seam `ir::int_type_of_kind` / `float_type_of_kind` is gone — every
  caller asks `types.int_t(k)` / `types.float_t(k)`.
- The target facts of an IR scalar type have ONE set of readers (ir.h):
  `int_value_bits(ti, t)` (the bit-field's width, else the kind's
  `width_bits`), `int_value_signed`, `same_int_rep` (a REPRESENTATION
  question — does a conversion between the two change the bits?),
  `float_format_of`, `is_single_precision`. Identity questions ask
  `same_int_kind_identity` (the kind and the enum decoration, not the
  bit-field width — the type of `s.bf` is its declared type,
  [class.bit]/1) and the float kind: `operator long` and `operator long
  long` are two destinations (callable_select.cpp
  `same_scalar_destination`, lower_byval.cpp's `same_destination`,
  lower_internal.h `same_scalar_type`, lower_class_init.cpp
  `lowers_exactly_to` / `conversion_yields_exactly`). A CAST asks
  identity too (review B1): its value has the destination type,
  decorations included, so every change of integer type emits a
  `Convert` (lower_expr.cpp's named / C-style casts, lower_call.cpp's
  functional cast) — the executor computes with the type of the VALUE an
  operand read produces, which restamping the IR node cannot reach, and
  the first cut's "one representation, no Convert" made
  `static_cast<unsigned>(e)` of an `enum { a = 1 }` compare signed.
  Representation (`int_value_bits` / the format) is asked only where the
  question IS the bits: [dcl.init.ref]/5's one-sided arithmetic-temporary
  rule (lower_internal.h) and the compound assignment's narrowing back to
  E1 (`same_int_rep`, lower_operators.cpp).
- `--dump-tree-ir` prints the kind: `(Int long)`, `(Int unsigned int :
  3)`, `(Int unsigned int promotes int)`, `(Float long double)`, so the
  dump reads the same for every target. 105 unit goldens were re-blessed;
  each diff was checked mechanically to be ONLY the spelling (every kind
  mapped back to its x86_64 width spelling reproduces the old golden
  byte for byte).
- `typeid` (lower_expr.cpp `spell_runtime_type`), the executor's
  diagnostics (`render_type`) and the IR's overload re-pick
  (callable_select.cpp: the CB-115 exact-match tie-break,
  `types_structurally_match`) answer from the kind, and both IR scorers
  (`ctor_param_score`, `repick_method_by_score`) rank a PROMOTION between
  the exact match and a conversion through
  `second_standard_conversion_rank` (review B2: without that tier a
  `wchar_t` / `char32_t` / unfixed-enum argument, which used to tie its
  width's constructor "exactly", scored the conversion band against every
  integer constructor; `short` / `bool` → `int` over `unsigned`, wrong on
  b174c3f5 too, is right now) — #2292 is fixed by
  construction (`typeid(long) == typeid(long long)` was true; `V(const
  long&)` / `V(const long long&)` tied on a `long long` argument, and
  copy-initialisation reported "no viable constructor").
- The IR-side copies of the rules, deleted (file:line at b174c3f5):
  `src/ir/arith_conv.h:27` `promoted_int_shape` ("everything narrower
  than 32 bits → a 32-bit signed int") and `:54` `common_int_shape`
  ("rank modelled by width"), `:98` the floating "greater width wins";
  callable_select.cpp `:606` `second_standard_conversion_rank`'s
  promotion arm ("to `Int(32, signed)` from an Int below 32 bits",
  `:622` "Float(32) → Float(64)"); lower_operators.cpp `:2749` (the
  shift's "sub-int → int32"), `:2929` (unary `+`), `:3055` (unary `-` /
  `~`) and `:2220` (compound assignment's "E1 below 32 bits"); the
  executor's re-derivations in interp_ops.cpp `:59` / `:269` / `:315`
  (the same two width rules, through arith_conv.h); the IR → AST reading
  in lower_class_init.cpp `:2980-3016` (an IR width → a keyword: 8 →
  `char`, 64 → `long`, 128 → `long double` — #2131's residue); the width
  spellings of `spell_runtime_type` (lower_expr.cpp `:3956`) and
  `render_type` (cps_interp.cpp `:128`). Each is now a call of the ONE
  rule: arith_conv.h maps an IR type to its kind (plus its decorations)
  and asks `semantics::promoted_int_kind` / `promoted_bit_field_kind` /
  `usual_arithmetic_int_kind` / `usual_arithmetic_float_kind` (new:
  [expr.arith.conv]/1.4 with [conv.rank]/2, the extended kinds ranked by
  their formats' value sets) with the module's target; the IR → AST
  reading is `semantics::int_kind_type_node` / `float_kind_type_node`.
  #2321 (an `unsigned long : 33` bit-field computed at 33 bits) is fixed
  by this: the field keeps its kind, and `promoted_bit_field_kind` does
  not promote it.
- Every `.bits` read and width-keyed build asks the target — 39 builds
  and 73 reads (grep lines) in 14 files at b174c3f5. The `int_t(32, true)` index
  constants are `int_t(IntKind::Int)`; the data member pointer carrier
  and its null / `&C::m` constants are the target's `ptrdiff_type` (the
  Itanium representation, an offset); `initializer_list::end()`'s count
  is `size_type`.
- `type_byte_size` / `type_byte_align` / `field_byte_offset` /
  `precompute_class_layouts` take the module's `TargetInfo`: a scalar's
  size and alignment are `int_rep` / `float_rep`, a data pointer's and a
  reference's `pointer_rep(Data)`, a function's `pointer_rep(Code)`, and
  a dynamic class's own vptr is a data pointer of the target. The class
  layout ALGORITHM is unchanged (it moves into `ItaniumCXXABI::layout` in
  T4): only the target is threaded through it.
- The executor (cps_interp.cpp, interp_ops.cpp) has no widths of its
  own: `Machine::tinfo()` is `module_->target.info`, and `apply_bin_op`
  / `apply_unary_op` / `ptr_elem_bytes` take it. The wrap of a result
  (`narrow_int`), the signed / unsigned decision of a comparison or a
  division (`common_int_shape`), a shift's width, a `Convert` to an
  integer (`int_value_bits` / `int_value_signed`), the rounding to single
  precision (`is_single_precision` — the format, not "32 bits"), a
  string literal's code-unit size (the element kind's `int_rep().size`)
  and the byte anchors (`type_byte_size`, `field_byte_offset`) are all
  asked of it. The carrier is still the host `int64_t` / `double` (T5);
  an operand the executor holds with no integer type takes part as `long
  long`, the carrier's kind.
- **#2314 — the storage and the promotion of an unfixed enumeration
  split.** `TargetInfo::enum_underlying_policy` (`EnumUnderlyingPolicy::
  UnsignedIfNonNegative` on both descriptions; `--dump-target` pins it as
  `fact:enum_underlying_policy`) is the ABI's [dcl.enum]/7 choice, and
  `semantics::unfixed_enum_underlying_kind` answers it: `enum { a = 1 }`
  is `unsigned int`, `enum { a = 1LL << 32 }` `unsigned long` on LP64
  and `unsigned long long` on ILP32 (g++, clang++, g++ -m32, clang
  --target=i386). The [conv.prom]/3 promotion is
  `unfixed_enum_promoted_kind` (the old ladder, by the range), reached
  through `semantics::enum_promotion_type` by every promotion reader —
  deduce.cpp's operand typing, overload.cpp's enum-argument ranking, the
  constant folder's enumerator value — and by the IR, whose type of such
  an enumeration is its storage kind decorated with the promotion where
  the two differ (`Lowerer::enum_ir_type`).
- Corpus: `tests/unit/tree_interp/target_t3_*.in` — the four issue tests
  (each fails on b174c3f5 and returns 42 now), `target_t3_scalar_
  layout` (the IR's sizes and class layout over the target's scalars;
  its i386 answers are checked by the oracles) and the two review tests
  `target_t3_review_cast_keeps_destination_type` (B1; fails on
  fe7c78a9) and `target_t3_review_ctor_promotion_rank` (B2; fails on
  fe7c78a9 and, for its `short` / `bool` / `unsigned short` checks, on
  b174c3f5).

Decisions (T3):

- **A bit-field's width and an unfixed enumeration's promotion are IR
  identity decorations, not new kinds.** Both are source facts the IR
  needs to promote and to truncate, and neither is a target fact; a kind
  stays exactly the C++ type it names.
- **The IR still has no enumeration identity.** `typeid(E)` spells the
  storage kind, as before T3 — an enumeration is not its underlying type
  ([basic.fundamental]/12), a pre-existing gap T3 does not widen. For the
  same reason `try_instantiate_conversion_template` deduces T as the
  storage kind for an enumeration destination it has no node for.
- **The executor still trusts the VALUE's type where lowering elides an
  implicit conversion.** Casts carry their destination type (B1), and
  every binding point (variable / parameter / return / assignment)
  converts to the slot's type; two pre-existing places do not, on
  b174c3f5 as now: a namespace-scope `unsigned g = e;` keeps the
  initialiser's type, and a conditional `c ? e : 1u` yields the taken
  arm's value with that arm's type, so a comparison of either reads the
  enumeration's (or, on b174c3f5, `int`'s) signedness. Reported with T3 (#2325); *fixed in T5 (§6 "As landed (T5)"): both are binding points and every operation reads its operand nodes' static types.*
- **`std::float32_t` / `std::float64_t` share `float` / `double`'s IR
  type** (`semantics::float_kind_of`'s representation reading): there is
  no `FloatKind` for them, so `typeid` cannot tell them apart. A target
  whose `float` / `double` lacks their format gets no IR type (an honest
  null), never a guessed width.
- **`compilation_supports` stays closed for i386.** With the gate opened
  locally, every corpus file passes its i386 static_asserts under
  `--target=i386-unknown-linux-gnu --dump-tree-ir` — T2's blocker, the
  IR's `sizeof(void*)` of 8, is gone. But no mode is target-correct yet:
  constraint.cpp's AST layout engine (`layout_of_simple_class`) still
  answers every `requires` / concept `sizeof` atom with the LP64
  alignment-equals-size rule (`concept Twelve = sizeof(T) == 12` is false
  for `struct { char c; long long v; }` on i386 while
  `static_assert(sizeof(S) == 12)` through the IR holds — T4), the
  lexer's character payload encoding is still a hand table (D12), and the
  executor cannot represent a 4-byte pointer (T5 / T7). T4 remains the
  first step that can open a frontend mode. *(Done in T4, §4 "As landed
  (T4)" and §7: the layout is the ABI's, the literal encoding the
  target's, and every dump mode is open for i386.)*

**As landed (T4), the IR side.** `class_layout` (lower_type.cpp) no
longer lays anything out: it describes the class to `CXXABI::layout`
(§4 "As landed (T4)") and maps the answer onto `Class::fields`;
`type_byte_size` / `type_byte_align` / `field_byte_offset` /
`precompute_class_layouts` and the executor's pointer stepping
(`ptr_elem_bytes`, `apply_bin_op`) take the module's `Target`, whose
`TargetInfo` answers a scalar and whose `CXXABI` a class or a member
pointer. A pointer to member is an IR type of its own (`Type::member_of`,
#2291). IR goldens: no unit golden moved — the corpus's offsets are
checked by static_asserts and run-time checks, not by dumps.
- `ScalarConversionPick::unproven` (H5 r1: a tie whose candidates all
  yield ONE IR type "may be an artifact of the identity the IR type
  cannot carry") is kept: since T3 such a tie is a real one-type tie, and
  removing its accepting side is a separate behaviour change.

## 6. The executor (cps_interp) and #2048

**Scalars.** An integer register value is a target-width integer up to
128 bits (`Wide` — two `uint64_t`, self-hostable), with arithmetic that
wraps at `int_rep(kind).width_bits` and honours `is_signed(kind)`. The
`int64_t` payload cap (V2) and the sign-ignoring int→float conversion
(#2293) go with it.

**Floats.** A float register value is `{FloatFormat, bits}`; each
operation dispatches on the format. `IEEESingle`/`IEEEDouble` use host
`float`/`double` (asserted `is_iec559`), and a `float` operation is
computed in `float` — no excess precision, matching the published
`FLT_EVAL_METHOD 0`. `X87DoubleExtended` and `IEEEQuad` use an own soft
implementation (x87 landed in T5; binary128 is T6, #2294); until it lands
a format is a loud "floating format not implemented" error, not double.

**As landed (T5).** The executor's scalars are target values; the host's
64-bit carrier and host `double` are gone as semantics.

- **`Wide`** (src/ir/wide.h, header-only, plain C++17: two `uint64_t`,
  32-bit limb multiplication, shift-subtract division, no `__int128` and no
  builtins) is the integer register value and `ir::Value`'s integer
  alternative (`ValuePayload` lost its `int64_t`, V2). ONE representation
  invariant: the value of a kind of `w` value bits holds its `w`-bit
  pattern extended per the kind's signedness (`wide_wrap`), so for every
  kind narrower than 128 bits the 128-bit two's-complement reading IS the
  mathematical value; `make_int_value` is the producer (IntConst, a
  character cell, every conversion). Every operation takes its width from
  `int_rep(kind).width_bits` (a bit-field's own width through
  `int_value_bits`) and is written for 1..128 bits; the `w <= 64` arms are
  host fast paths, not a cap. `sizeof(Value)` is 40 (32 before: the
  16-byte register widened the variant; the #2048 assert moved to 40).
- **Floats** are `{FloatFormat, bits}` with the format spelled by the
  payload alternative: `float` is IEEESingle, `double` IEEEDouble, each the
  host type of exactly that format (interp_ops.cpp asserts `is_iec559`,
  the digit counts and a host `FLT_EVAL_METHOD` of 0). `float_carrier`
  (interp_ops.cpp) is the ONE map from a format to its implementation;
  every floating operation, literal, conversion and zero asks it, and
  `None` is the loud "floating format not implemented: `long double` is
  X87DoubleExtended on …" refusal. A `float` operation is computed in host
  `float`: rounded to binary32 at every operation (#2323), in a literal
  (the lexer's `single_value`, the spelling rounded ONCE by `strtof` —
  `node->float_value` used to round the double again), a conversion (a
  64-bit integer rounds straight to binary32 through a sticky word, never
  via binary64), a compound assignment, a comparison and every binding
  point. The target's `flt_eval_method` decides the EVALUATION format of a
  binary floating operation (`eval_float_format`, [expr.pre]/6): 0 on
  x86_64; 2 on i386, where `float` / `double` operations are evaluated in
  `long double`'s format (see the interim below) and rounded at the next
  binding point or cast.
- **Static types, not runtime types (#2325).** `apply_bin_op` takes the
  operand NODES' static types (`KBinComb` carries the BinaryOp in `aux`)
  and reads every integer operand in its own kind (`int_operand`: the
  static type's, the value's only where no node exists, the target's
  `uintptr_t` for an address an integer payload carries); the usual
  arithmetic conversions, the promotions and the shift's promoted left
  operand are the ONE semantics rules. A `Convert` reads its source in the
  operand node's type (`KConvert` carries it), so an int → float
  conversion honours the source's signedness (#2293: `(double)ULONG_MAX`,
  `double(1ul << 63)`, `(float)ULLONG_MAX` are positive) and an integer
  of no integer type is refused, never guessed at 64 bits. Binding points
  convert to their slot's type: a namespace-scope (and `thread_local`)
  initialiser joined VarDecl, parameter, return and assignment. A
  conditional's result (`KNarrow`) is converted to the conditional's
  type ([expr.cond]/7) but is NOT a binding point: a floating arm
  carrying the evaluation method's excess keeps it (`keeps_excess`,
  review round 2 N6). `narrow_arith` converts every
  arithmetic value — `bool` and every floating format included, with no
  `v.type == t` shortcut (a node may be typed narrower than its promoted
  value). A character cell built from a string literal, `argv`, a
  `typeid` name or a host string holds a value of its element kind
  (`"\xff"[0]` is -1 for a signed `char`; it was 255).
- **Conversions.** float → integer truncates toward zero; a value whose
  truncation does not fit the destination KIND is undefined
  ([conv.fpint]/1) and traps, as division by zero and an out-of-bounds
  pointer do (a bit-field then keeps its own low bits). A negative integer
  converts to an unsigned one modulo 2^N.
- **Undefined behaviour with an obvious wrap.** At run time signed
  overflow keeps the documented two's-complement wrap at the kind's
  width; a shift count that is negative or not below the promoted left
  operand's width traps (x86's count masking is not "the" answer). Under
  CONSTANT evaluation (`EvalMode`, the Machine's `const_eval_`) signed
  overflow of `+ - *`, `-INT_MIN`, `INT_MIN / -1` (and `%`) and `++` /
  `--` is refused, and `evaluate_static_asserts` reports it as "condition
  is not a constant expression" (#2319). The AST folder
  (fold_constants.cpp `signed_exact`) declines the same shapes instead of
  wrapping, so the executor decides; a namespace-scope initialiser that
  `const_evaluable_init` took for a constant expression but overflows is
  re-run as a dynamic initialisation ([basic.start.static]/2).
- **#2315** — `b += 1` on a `bool` is `true`: the store converts, and the
  compound assignment's operation type (lower_operators.cpp) is the
  operands' COMMON type, not E1's (`b &= 2`, `uc /= 300`, `uc %= 256`
  converted E2 to E1's type first); a shift's is the promoted E1.
- **i386 constant evaluation** runs on this executor: `long` / `unsigned
  long` wrap at 32 bits, `long + unsigned` is `unsigned long`, and the
  corpus's i386 static_asserts are cpplet's own answers
  (tools/target-corpus-cpplet.sh). `--execute` under i386 stays refused
  (T7).
- **The soft formats — T6's x87 pulled into T5 (owner's decision).**
  Measured first: making X87DoubleExtended a loud refusal would have
  regressed 17 unit and 7 std tests that pass on 3cb6f6e6 (every cooked
  floating UDL takes a `long double`; `<cfloat>`'s `LDBL_*`; `strtold` /
  `from_chars` / `stold` / the istream extractor; long double members
  default-initialised) and no self-interp TU. So x87 is implemented
  exactly instead: src/ir/softfloat.h is ONE integer engine for every
  binary format of at most 64 significand digits, parameterised by the
  target's `format_params` (p, emin, emax — never spelled per format):
  `soft_unpack` / `soft_round_pack` (any exact value m · 2^e, m up to 128
  bits plus a sticky bit, to the nearest value of the format — ties to
  even, subnormals, overflow to infinity, the inexact / tiny / overflow
  flags), `+ - * /` (the quotient by 67-bit long division with the
  remainder as sticky), comparison (unordered NaN, ±0 equal), negation,
  integer (up to 128-bit `Wide`) ↔ soft, soft ↔ soft, and binary32 /
  binary64 ↔ soft through the same rounding (a `long double` converted to
  `double` is rounded ONCE by the engine; the host receives the bits). No
  host `long double` and no host floating operation anywhere in it, so
  it is exact on every host and under cpplet itself. NaN results are
  bit-exact with x87 (`soft_propagate_nan`, Intel SDM vol. 1 table 4-7,
  measured on the host): an invalid operation (`inf - inf`, `0 * inf`,
  `0 / 0`) gives the "real indefinite" (sign set, quiet, no payload); an
  INVALID ENCODING of the explicit-leading-bit format (unnormal,
  pseudo-zero, pseudo-NaN, pseudo-infinity — `SoftClass::Invalid`) is an
  invalid operand: the indefinite again, and unordered in a comparison;
  one NaN operand propagates quieted, sign and payload kept (`a - b`
  never flips a NaN subtrahend's sign); an SNaN and a QNaN give the QNaN;
  two of a kind give the larger significand, of two equal significands
  the positive one. binary16 / bfloat16 (computed in SSE on x86) take the
  first NaN operand. A floating division by zero traps, as it does for
  `float` / `double`. The storage, `SoftFloat {sig, se,
  FloatFormat}`, is the x87 encoding made uniform (explicit leading bit,
  sign and biased exponent), so an x87 value is held bit-for-bit as the
  hardware holds it: `__builtin_bit_cast` between `long double` and a
  scalar of the same size sees those bits, and a size mismatch
  (`bit_cast<unsigned long long>(1.0L)`, 16 vs 8 bytes) is the
  compile-time error g++ and clang give. A union member or a bit_cast
  of CLASS type over a `long double` is not observable until objects are
  bytes (T7): #2347; IEEEHalf and BFloat16 use the same engine (their IEEE bits drop
  the leading bit). The payload is 16 bytes: `sizeof(Value)` stays 40.
  `float_carrier` maps X87DoubleExtended / IEEEHalf / BFloat16 to `Soft`;
  IEEEQuad (113 significand bits, beyond the engine's 128-bit products —
  #2294, which stays open for it) and PPCDoubleDouble are the loud
  "floating format not implemented" refusal.
- **Exact text.** A `long double` literal is rounded ONCE from its
  spelling (`FloatingValue::spelling` → `Node::float_spelling` →
  `FloatConst::text`; `soft_parse`: decimal through an exact
  arbitrary-precision quotient, hexadecimal exactly, digit separators),
  never from its binary64 reading — `0.1L != 0.1`. strtold / stold /
  `from_chars(long double&)` / `istream >> long double` reach the new
  intrinsic `__cpplet_parse_long_double` (std/cstdlib's `__parse_as`
  overloads pick the conversion by TYPE, not by `sizeof`): the host's
  strtod decides the subject sequence, the engine rounds the span into
  the return type's format; ERANGE = overflow, or a tiny inexact result
  (glibc's rule). `nan(seq)` carries glibc's payload (the sequence as
  strtoull(seq, 0) when all of it is that number, else 0): strtold
  ("nan(5)") is 7fff:c000000000000005; `nanXYZ` is not a spelling. A
  soft-format `FloatConst` is parsed once per node and cached
  (`Shared::soft_literals`; re-parsing per evaluation cost 22.8 s on a
  loop that now takes 0.037 s).
- **Exact text out (review B1; round 2 B5 for float / double).**
  `__cpplet_format_{float,double,long_double}` → `soft_format`
  (softfloat.h): the exact decimal expansion of the value in its own
  format, printf's %e / %f / %g / %a with every flag and precision, and
  to_chars' shortest round-trip forms of that format, spelled as glibc /
  libstdc++ spell them (x87 hex leads with the 64-bit significand's top
  nibble, `0xa.aaaaaaaaaaaaaabp-5`, binary32 / binary64 with `1.`; %La /
  %a keep a subnormal raw, to_chars' shortest hex normalises it; glibc's
  `%#.Pg` whose rounding carries a fixed-style value into the exponential
  style keeps no fraction digit, `1.e+02`, and so does cpplet). ostream
  (`float` is inserted as its `double`), `to_chars` of all three types,
  std::format and std::to_string all call it through one overloaded
  `__cpplet_fmt`; the hand-rolled double formatters (std/ios
  `__format_double` / `__format_float`, std/format `__fmt_double`, the
  to_chars-through-to_string path, to_string(double)) are gone — they
  printed 8.9e-17 as 0, `{}` / `{:a}` as fixed, and trapped on
  `{:.30g}`. tests/std/iostream/long_double_text and double_text are
  byte-identical to libstdc++; tools/softfloat-oracle.sh compares the
  engine with glibc's printf and libstdc++'s to_chars in all three
  formats.
- **<cmath> in the format (review B1, #2346; round 2 B5).** Every
  function of std/cmath — for `float`, `double` and `long double` alike —
  calls `__cpplet_{f,d,ld}math` / `__cpplet_{f,d,ld}math_i` (through the
  type-overloaded helpers of `__cpplet_ldm`) → `ir::soft_math` in the
  type's own format (src/ir/softmath.h; op numbers are a contract with
  std/cmath's `__cpplet_ldm::k_*`). The hand-rolled binary64 series
  (Taylor sin without reduction — `sin(1e300)` trapped —, Lanczos gamma,
  A&S erf, ties-away nearbyint, a `fmod(x, 0)` of 0) are gone, and
  `float` no longer detours through `double`. The EXACT operations (softmath.cpp —
  rounding to integers, ldexp / frexp / logb / ilogb / modf, nextafter /
  nexttoward / nextup / nextdown, sqrt, fma with one rounding, fmod /
  remainder / remquo, copysign / fabs, fmin / fmax / fdim, the C23
  fmaximum family, fpclassify / signbit, lrint / lround) work on the
  encoding and are bit-identical to glibc. The TRANSCENDENTALS
  (softtrans.cpp — exp exp2 expm1 log log10 log2 log1p pow cbrt hypot
  sin cos tan asin acos atan atan2 sinh cosh tanh asinh acosh atanh erf
  erfc tgamma lgamma) are evaluated by an integer-only extended-precision
  evaluator, `XF`: a 256-bit significand, an int64 exponent (no overflow
  or underflow inside), truncating operations that keep an exact result
  exact and carry a sticky bit, rounded ONCE into the format. Reductions:
  exp by ln 2 then 2^-8 and squaring; log as k ln 2 + 2 atanh((m-1)/(m+1));
  atan by argument halving; sin / cos / tan through 2/pi held to 16832
  bits (computed once by Machin and long division — Payne-Hanek, so
  `sin(0x1p16000L)` is right); erf by the positive series below 3,
  erfc by Laplace's continued fraction above; tgamma / lgamma by
  Stirling at z >= 200 (B2..B30, first omitted term < 2^-213) after the
  recurrence, the reflection formula below 0. Edge semantics are glibc's
  x87 libm, i.e. Annex F: poles (`log(0)`, `tgamma(±0)`, `lgamma` of a
  non-positive integer, `atanh(±1)`), domain errors return the default
  NaN with the sign glibc leaves (`log` / `log10` / `log2` / `asin` /
  `acos` / `tgamma`: +nan; `sqrt` / `log1p` / `acosh` / `atanh` / trig of
  an infinity / `pow` / `fmod` / `remainder` / `fma`: the real
  indefinite), signed zeros kept, `pow`'s full table (a quiet NaN to the
  0th power is 1, a signalling one propagates), `hypot(inf, qNaN)` =
  inf. binary32 / binary64 follow glibc's SSE code where it differs
  from x87: `log` / `log2` of a negative number give -nan (`log10` +nan);
  `floor` / `ceil` / `trunc` / `rint` return a signalling NaN unquieted;
  `fmin` / `fmax` of equal operands return the second; `fma(inf, 0,
  sNaN)` returns the NaN quieted. A binary32 / binary64 function with
  NaN operands returns ONE OF THE INPUT NaNs (`soft_lib_nan2`: the
  second if it is a NaN, else the first): IEEE 754 leaves the choice
  open (6.2.3), and glibc varies — by function, by compiled operand
  order and by version (fmod picks the first on glibc 2.39, the second
  on the glibc the oracle first ran on; pow keeps or drops the sign by
  path, nearbyint quiets where rint does not). So for these the oracle
  checks only that the result is a NaN carrying one NaN operand's
  payload; x87 results stay bit-exact with glibc. The ARITHMETIC
  operators are not left open, and cpplet relies on that (a NaN's
  payload and sign are observable through bit_cast, signbit and the
  text): `float` / `double` arithmetic is the host's float / double
  operation, i.e. SSE's rule on x86-64 (the first operand that is a
  NaN, quieted, sign and payload kept) — pinned against g++ and clang by
  tests/unit/tree_interp/nan_arith_operand_rule; the soft formats
  implement the rule themselves (`soft_propagate_nan`: x87's for the
  explicit-leading-bit format, SSE's first-operand rule for binary16 /
  bfloat16), bit-compared with the host hardware by
  tools/softfloat-oracle.sh on every CI run. No errno (math_errhandling stays MATH_ERREXCEPT) and
  no floating-point exception flags. MEASURED bound: every transcendental is within
  0.5 ulp — correctly rounded — on every case of the mpmath oracle
  (tools/softmath-oracle.sh: random and hard arguments — 2^16000
  trigonometric arguments, neighbours of multiples of pi/2, the poles
  and the zeros of tgamma / lgamma, overflow and underflow edges of exp
  / exp2 / expm1 / pow / sinh / cosh / tgamma / erfc, the erf / erfc
  tails to 110 — 1500 draws per function at landing, 35 000 cases after the infinities and zeros the glibc pass checks: the largest error of any function 0.500000 ulp, at underflow / near-tie cases, the typical maximum 0.4995); the documented bound is 0.501 ulp,
  the evaluator's own error being far below 2^-128 relative. glibc's
  x87 libm, the second check, is up to 1–4 ulp away on the same inputs
  (it is not correctly rounded). Round 2 extends both checks to
  binary64 and binary32: the exact ops bit-identical to glibc's double /
  float functions (NaNs as above), and the mpmath pass over the same
  hard cases scaled to each format: 600 draws per function and format,
  42 813 measured cases, every function in every format within 0.5 ulp
  (largest 0.500000, at near-tie cases). `fpclassify` & co.
  classify every type from its encoding (they returned FP_NORMAL /
  false); nan / nanf / nanl return a NaN with glibc's payload.
- **The other std/ paths through double (review round 2).** std/complex
  computes complex<T> in T (abs = hypot, arg = atan2, every function the
  std:: overload of T — it built abs in binary64 and called std::f((double)
  x)); std/numbers spells its constants as `long double` literals, as
  libstdc++ does (pi_v<long double> was binary64's pi); wcstod / wcstof /
  wcstold narrow the wide subject sequence and use strtod's exact
  conversion (they were a per-digit double accumulator). CI installs
  mpmath==1.4.1 for tools/target-oracle.sh, and a missing mpmath fails
  the oracle under $CI (a loud SKIPPED locally).
- **Census (round 1 measurements, explained in round 2).** The
  ownership census's "skipped untyped value slots" grew 281 -> 545 on the
  tree_interp corpus: +33 per <iostream> TU (8 files), all in the
  uninstantiated primary of the member template
  `basic_istream::__scan_float<F>` that round 0 made generic over the
  floating type — exempt by construction (the untyped census skips an
  uninstantiated primary; STRICT unit / std and the ratchet are clean).
  Round 2 adds +4 per <iostream> TU (545 -> 577): the primary of the
  member template `basic_ostream::__put_fp<F>` that now formats every
  floating type — exempt the same way (CPPLET_DBG_UNTYPED on
  iostream_cout_basic: 107 untyped operands, all exempt, 0 non-exempt).
  The key-stat surplus (instances minus distinct keys) 100 -> 102 is two
  instances in tests/unit/tree_interp/static_assert_format_msg{,_pass}:
  std/format's floating formatter concatenates strings with two different
  `operator+` templates (`basic_string + const CharT*` and `basic_string +
  basic_string`) whose template arguments, hence registry keys
  (`operator+<char, char_traits<char>, allocator<char>>`), coincide —
  two overloads of a function template, not one entity filed twice, so
  not a decoy.
- **Verified against hardware.** tools/softfloat-oracle.sh (run by
  tools/target-oracle.sh, so by CI) bit-compares the engine with the
  host's x87 `long double` over random operands of every class — +, -,
  *, /, comparison, to / from binary64 and binary32, to / from 64-bit
  integers, strtold of boundary and random spellings: 3 million operand
  pairs with 0 differences at landing (300 000 per CI run). The corpus
  file `target_t5_x87_long_double` holds the cases whose binary64 answer
  differs (literals, ties at bit 64, subnormals to LDBL_TRUE_MIN,
  overflow, NaN propagation, integers at 2^64 - 1 and -2^63, conversions
  rounded once, mixed `long double` / `double`, `++` and `+=`) under g++
  and clang at -m64 and -m32.
- **The evaluation method uses it (review B2).** i386's
  `flt_eval_method` of 2 is C 5.2.4.2.2/9: "all operations AND
  constants" of `float` / `double` are evaluated in `long double`'s
  format, the exact x87 engine — `float_const_value` reads a literal's
  spelling in x87, so `0.1 == 0.1L` and `0.1 + 0.2 == 0.3` — and, by C
  6.3.1.8/2, an assignment, an initialisation, a parameter, a return
  and every cast or conversion, to the SAME type included, strip the
  excess (an fp -> fp cast is always a `Convert`); `__builtin_bit_cast`
  of such a `double` sees its binary64 bits; negation and the
  conditional operator keep it (`b ? 1.0 / 3 : 0.0` is the x87 value
  under g++ -m32 — review round 2, N6). The oracles disagree: g++ -m32
  applies the method inside constant expressions, clang -m32 evaluates
  them without excess precision. cpplet follows the published method
  (g++); the corpus (target_t5_flt_eval_method, and its i386 leg
  tests/unit/driver/target_i386_flt_eval_method_2) pins the facts both
  share unguarded and g++'s method-2 facts under `!defined(__clang__)`.
- **Constant-evaluation diagnostics (review N9).** Every undefined
  operation the executor traps — integer or floating division / modulo
  by zero, a float -> int conversion out of range, an out-of-range
  shift, signed overflow — says "…, so not allowed in a constant
  expression ([expr.const]/5.8)" under constant evaluation, so a
  static_assert reports each as a non-constant condition. Floating `++`
  / `--` is `x + 1` through `apply_bin_op` (review N10).
- **Floating template arguments (review B5).** A floating NTTP is
  identified by its value in its type's format ([temp.type]/2):
  `stamp_float_literal_values` stamps a soft literal's exact x87 bits
  on its node, the registry key appends them, and `types_equal` / the
  overload fingerprint compare them (`same_float_literal_value`):
  `X<1.0L>` and `X<1.0000000000000000001L>` are two specialisations.
- **Cost** (4-core container, 3cb6f6e6 vs T5): the unit suite through
  `cpplet-test -j 4` 133.1 s vs 133.0 s (best of two; compile-bound);
  the `execute` rung (cpplet's whole pipeline interpreting a guest under
  cpplet) 1360 s vs 1389 s and 1423 s in two runs, +2.1 % / +4.6 %; a
  pure integer / floating arithmetic
  loop (run/local/2300-t5/bench.cpp) +12.7 % — the 40-byte `Value` and the
  per-operand kind reads (instructions +5.6 %, the rest is memory).
  After review round 1 (e74c4364, back-to-back on an otherwise idle
  container): the `execute` rung 1471 s (3cb6f6e6) vs 1541 s, +4.8 %
  (round 0 measured +0.7 %; the new costs are the literal-stamping pass
  and the evaluation-format literal path, which cpplet runs on its own
  source under self-interpretation); the reviewer's soft-literal loop
  (B3) 22.8 s -> 0.034 s (3cb6f6e6, which computed it in binary64:
  0.032 s); its other two repros 283 / 1355 ms vs 300 / 1392 ms.
  After review round 2 (4c560417, back-to-back, idle): the `execute`
  rung 1427 s (3cb6f6e6) vs 1546 s (+8.3 %; head 1541 s after round 1,
  so routing float / double through the engine costs the rung nothing
  measurable — the base's own run-to-run spread is 1427-1525 s); the
  unit suite through cpplet-test -j 4 in 168 s and the std suite in
  523 s (both faster than round 1's runs: the guest-side Taylor /
  Lanczos series are gone); the reviewer's repros perf1 421 -> 281 ms,
  perf3 1312 -> 1302 ms, and a 5000-iteration long double sin / exp /
  lgamma / pow / erfc loop with 2^15000-scaled arguments 0.94 s (on
  3cb6f6e6 it does not finish in 600 s). Round 3 (N3): perf3, a pure
  int / double loop, was +7.8 % instructions over 3cb6f6e6 (callgrind)
  — the integer arm's per-operand kind lookups, convert_scalar on every
  float store and ++, the 40-byte Value; `fast_int_bin_op` (plain kinds
  of rank >= int, <= 64 bits, at run time), an in-place integer ->
  integer convert, the same-format float store and the own-promotion ++
  bring it to +2.9 % (the rest is the wider Value's copies); wall time
  over 11 interleaved runs: base 1215 ms, before 1348 ms, after 1265 ms
  (medians). std/random (N4) computes every real distribution in its
  RealType and generate_canonical makes [rand.util.canonical]'s k draws
  (libstdc++'s values, draw for draw).
- Corpus: `tests/unit/tree_interp/target_t5_*.in` — each fails on
  3cb6f6e6 and returns 42 (or, for the `_diagnosed` file, is refused
  with its pinned diagnostics) now; every expectation was compiled AND
  run with g++ 13 and clang++ 18 at -m64 and -m32.

**Memory (#2048 re-specified).** An `AddressSpace` interface owns
allocation and translation:

```cpp
class AddressSpace {                 // executor-side, not part of the target
    virtual Address allocate(uint64_t size, uint64_t align, BlockKind) = 0;
    virtual void    release(Address) = 0;
    virtual Resolved resolve(Address, uint64_t len) const = 0;  // block + offset, or trap
};
```

`VirtualAddressSpace` (the only one built): deterministic first-fit over
`[guard, 2^pointer_width)` with guard gaps between blocks, null = 0, an
interval map from address to block. Objects are bytes in **target
layout** (sizes, alignment, padding and byte order from the target), so
`(char*)` views (#2064), base-subobject adjustment (#2065) and
`offsetof` agree with `sizeof` by construction. Pointer → integer is the
target address: deterministic per run and per host (closes H1/H2), and
ILP32 works by construction.

**Provenance** is side metadata in the block (a sparse per-offset map of
which stored bytes carry a pointer and from which allocation — the Miri
model), so bounds and use-after-free traps survive storing a pointer to
memory and reading it back, without stealing address bits.

**Encodings through the ABI.** vptrs are pointer-sized fields at
`vptr_offset` pointing into the code address space; member pointers are
stored as `CXXABI::encode` bytes; `new T[n]` reserves
`array_cookie_size`. The interpreter's knowledge of std/ class layouts by
field NAME (`_data`/`_size`, V8) is replaced by intrinsics.

**Host boundary.** `RuntimeHost` handles (`FILE*`, `DIR*`) become indices
into a host handle table; the guest never sees a host address, so a
32-bit `long` cannot truncate one. `__cpplet_*` intrinsic signatures use
the std typedefs, not `long`. Reserved for FFI: `HostMappedAddressSpace`
(guest address = host address in a reserved mapping, only when the
target data model equals the host's) and foreign calls classified by
`TargetInfo`'s C calling convention — interfaces only, no code.

**The plan and T7a.** T7 lands in five sub-steps, specified in
docs/design/interp-byte-heap.md §3 (rewritten against this section; the
`bit63|block31|off32` handle and the per-block `ObjMap` of its first
draft are withdrawn): **T7a** the address space, the codec, provenance
and init bits, heap allocations of scalars, string literals, typeinfo
names and argv in bytes, function addresses in a code region, the
Miri-like UB traps; **T7b** every scalar object (frames, temporaries,
globals, statics, TLS) and the host handle table; **T7c** class objects,
unions, member pointers and the array cookie through `CXXABI`; **T7d**
vptrs and vtables (the dynamic type IS the vptr), exceptions and
coroutine frames; **T7e** the deletion of the cell path, i386
`--execute`, and the harness / CI target leg. *T7a as landed:*
src/backends/address_space.{h,cpp} (`AddressSpace`,
`VirtualAddressSpace`: deterministic first fit in a code and a data
region, 16-byte guard gaps, null page, interval map, never-reused
allocation ids, a release quarantine), src/backends/cps_interp/
guest_memory.{h,cpp} (`GuestMemory`: the scalar codec over `TargetInfo`,
per-byte init bits, the per-pointer-slot provenance map, the code
region, and the two migration bridges — cell proxies and overlays — that
T7c / T7e delete), `ir::GuestAddr {addr, prov}` as a register value
(`sizeof(Value)` stays 40), byte `Place`s; corpus
`tests/unit/tree_interp/target_t7a_*.in` and `t7a_ub_*_diagnosed.in`.
*T7b as landed:* every scalar object in bytes — one `Frame` block per
activation from a per-Function frame record (`Function::frame`,
`Variable::frame_offset`), released at its end; the module's globals in
one `Static` block, zeroed first; function statics and thread_locals in
blocks of their own; default-initialised scalars uninitialised (P2795's
erroneous read traps) — and the host handle table: a `std::FILE*` /
`__cpplet_DIR*` the guest holds is an index, never a host address, and the
`__cpplet_fs_*` intrinsics (std/__cpplet_host) take the std typedefs, so
nothing on the host boundary depends on the width of `long`
(interp-byte-heap.md §1.5, §1.6; corpus `target_t7b_*.in`, `t7b_*.in`,
driver `target_i386_t7b_host_handle_types`).

## 7. Verification — proving nothing leaks

A second description, **`i386-unknown-linux-gnu`** (ILP32, Itanium, x87
`long double` of size 12/align 4, `double` and `long long` with `alignof`
4 — alone and as a member; their 8 is the preferred alignment
`__alignof__`, not modelled yet), is added in T0, before any consumer
migrates. It is cheap (data only — it shares `ItaniumCXXABI`) and it is
the leak detector: from the first consumer step on, every stage's gate
runs a target corpus under both triples. Until then the driver accepts a
non-default target only with `--dump-target` (T0: compiling for i386
would silently give LP64 answers, which decision 5 forbids); each step
lifts that gate (`compilation_supports`, src/driver/run.cpp) as far as
its consumers reach.

The oracle exists on this machine without any cross toolchain:
`clang++ --target=<triple> -fsyntax-only` (and `g++ -m32 -fsyntax-only`)
check compile-time facts written as `static_assert`s — sizes, alignments,
offsets, member-pointer sizes, `is_same` of std typedefs, `numeric_limits`
— and `clang --target=<triple> -dM -E -x c++ /dev/null` is the golden for
§3.2. In T0 that corpus is ONE file per triple: `cpplet --target=<t>
--dump-target` prints the description as tagged static_asserts, and
`tools/target-oracle.sh` (a CI step) checks it with clang and g++. A
`tests/unit/target/` corpus of static_assert files, each run by cpplet
`--target=<t>` and by clang with the same triple, starts with the first
consumer step (T1/T2), when cpplet can compile for i386 at all; the
oracle is checked in as a script under tools/, not trusted from memory.
**As started in T1:** the corpus lives in the existing behavioural kind,
`tests/unit/tree_interp/target_t*.in` (a new kind touches three runners,
and every file must also be an ordinary `return 42` test the unit suite
gates); each file carries its expectations for BOTH triples under
`#if defined(__x86_64__)` / `__i386__`. cpplet runs them on x86_64;
`tools/target-corpus-oracle.sh` compiles them with clang++ and g++ for
both triples. Until a step lifts the `compilation_supports` gate for
i386, cpplet's own i386 run of the corpus is the missing third leg — the
oracles' i386 run of cpplet's std/ is what covers that triple. A file
that pins a known compiler bug is `.skip`ped under cpplet on its issue
and still compiled by the oracles. Execution under i386 is gated on T7 (the cell heap can't
represent a 4-byte pointer).
**As landed (T4): the third leg.** `compilation_supports(target, cmd)`
(src/driver/run.cpp) accepts a non-default target in every mode whose
stages are all target-correct — the five token dumps, `--dump-ast`,
`--dump-symbols`, `--dump-resolved-ast`, `--dump-instantiations`,
`--dump-instance-symbols` and `--dump-tree-ir` (alone, with `--program`
/ `--dump-after`, or under `cpplet build`) — and refuses `--execute`
(and `build` without a dump mode, which executes) until T5 / T7, and the
phases-1-3 stub (not a compilation). tools/target-corpus-cpplet.sh, run
by tools/target-oracle.sh and so by CI (with `CPPLET_UNTYPED_STRICT=1`),
runs every `target_t*.in` for every non-default triple of the registry
(read from the driver, not spelled — review N7) in each of the 11
accepted modes and requires exit 0 — `--dump-tree-ir` checks every
static_assert, so each i386 expectation is held to cpplet's own answer —
holds a `_diagnosed` file (a construct cpplet refuses) to its pinned exit
and diagnostics under `--dump-tree-ir`, honours `.skip` (a stale one
FAILS) and asserts both refusals. It also counts, for every file and
every triple the default one included, the `static_assert`s in the
preprocessed tokens against the StaticAssertDecls in `--dump-ast`: the
parser drops `static_assert(!C<T, N + 1>, "")` (a `!` before a
template-id with a binary-operator argument) without a word (#2337), and
the first T4 corpus lost 47 assertions that way — every wrong-value guard
of `target_t4_concept_layout` and the review-2 files, which therefore
never ran. The guards are now written `!(C<T, N + 1>)`, each corpus
assertion was shown live by mutation (a wrong value fails the file on
both triples), and a dropped one fails this leg. tests/unit/driver/target_* pin the
accepted and the refused modes. The decision rests on that run: with the
gate open, all 37 corpus files (the T4 ones and the review's included)
pass all 11 modes for i386 — or, for the three `_diagnosed` ones, are
refused exactly as on x86_64 — except the one `.skip`ped under its own
issue (#2301), and a deliberately wrong (x86_64)
expectation fails under i386 (tests/unit/driver/
target_i386_static_assert_is_i386s).
**As landed (T7e stage 4): i386 executes.** With every object in the
target's bytes and every scalar in the target's format (T5, T7a-T7e
stage 3), `compilation_supports` is DELETED, not widened: the driver runs
every mode for every target the registry knows (`--execute`, `--program
--execute`, `cpplet build`, the no-mode stub), and an unknown triple is
refused when the command line is parsed. tests/unit/driver/target_* pin
it (`target_i386_execute_runs`, `target_i386_program_execute_runs`,
`target_alias_i686_execute_runs` return 44 = `sizeof(long) + 10 *
sizeof(void*)` on ILP32; `target_i386_build_runs`,
`target_i386_no_mode_stub`). tools/target-corpus-cpplet.sh adds
`--execute` as the corpus's twelfth mode, graded by the per-target
`.<triple>.exit` / `.expected` override where one exists and the default
otherwise, and holds the no-mode stub to the default target's answer.
The corpora were made green under i386 first, by classifying every
failure: a test that assumed LP64 or FLT_EVAL_METHOD 0 was made
per-target (an `__i386__` branch in the test, or a `<name>.<triple>.exit`
/ `.expected` override; x86_64 token-identical), and every real ILP32
defect was fixed at its root with a test — reference binding decided by
IR type identity (a distinct same-width arithmetic type, a bit-field
glvalue and an xvalue source bind a temporary; a non-const reference to a
spelled bit-field is refused), a reference member's default member
initializer, a tuple-like structured binding's `tuple_element` type,
FNV-1a in the target's `size_t` width, glibc's `char_traits` / <cwctype>
member types. CI: the whole unit suite for i386 through `cpplet-test
--target=` and `CPPLET_TARGET=` run-unit.sh on every push, the std suite
the same way nightly, all with `CPPLET_UNTYPED_STRICT=1`. Open: #2548 (an
enumeration and its underlying type are one IR type, so `const unsigned&
r = e;` binds directly — the rule needs the enum's identity in `Type`,
not a guess), #2539 (the one i386-only skip,
`ctor_template_unparenthesized_requires_clause`), #2549 / #2550
(deduction drops a bit-field's `const`; a deduced non-const reference to
a bit-field is accepted), and the target-independent defects the
classification surfaced (#2540-#2547, #2551-#2558). T6 (soft binary128,
#2294) is not on i386's path: its `long double` is x87, exact since T5.
`x86_64-pc-windows-msvc` (LLP64 +
Microsoft ABI) is the description that would prove the `CXXABI` split;
it is not on the plan, but nothing in this design assumes it away.

## 8. Migration order

Each step is a landing with the usual gates (unit + std strict, sweep,
rungs, ratchet; ladder-judge for T3/T4), plus the description oracle
(`tools/target-oracle.sh`, in CI) from T0 on and the target corpus under
both triples from the first consumer step on.

| Step | Content | Fixes |
|---|---|---|
| **T0** | `src/target/`: `TargetInfo`, the registry, the two descriptions, `--target=<triple>` (default x86_64-linux-gnu), `Compiler` owns the `Target`, `Module` carries it. No consumer changes; a non-default target is accepted only by `--dump-target`. Corpus: the `--dump-target` file per triple + `tools/target-oracle.sh` (clang and g++, in CI). | — |
| **T1** | `predefine_macros`; std/ numeric headers derive from macros. | #2295, #2296 |
| **T2** ✓ | Semantics: one `IntKind` mapping from `BuiltinType`; the five AST width tables, literal typing, promotions, arithmetic conversions, enum underlying type become the §3.1 rules over `TargetInfo`. *Landed (§3.1 "As landed (T2)"): src/semantics/builtin_kinds.{h,cpp}; the IR asks the same rules through `ir::int_type_of_kind` without changing IR identity; corpus `tests/unit/tree_interp/target_t2_*.in`; the driver gate stays closed for i386.* | #2289 (semantics half — and the IR's literal typing, which no longer needs T3), #2290, #2299 |
| **T3** ✓ | IR identity: `IntKind`/`FloatKind` in `Type`; all `int_t(bits,…)`/`.bits` sites. *Landed (§5 "As landed (T3)"): the kind is the IR identity (a bit-field's width and an unfixed enumeration's promotion are decorations); every width, size, alignment and format is the module's target's, the executor's included; the IR-side rule copies (arith_conv.h, `second_standard_conversion_rank`, the shift / unary / compound-assignment arms, the IR → AST reading) call the §3.1 rules; an unfixed enumeration is stored as the ABI does and promoted by its range; corpus `tests/unit/tree_interp/target_t3_*.in`; the driver gate stays closed for i386.* | #2292, #2289 (IR identity), #2314, #2321 |
| **T4** ✓ | One layout engine: `RecordShape` + `ItaniumCXXABI::layout`, both callers; member-pointer `rep` from the ABI. *Landed (§4 "As landed (T4)"): `target::CXXABI` with `layout` and `member_pointer_rep` only, `ItaniumCXXABI` owned by the `Target`; the IR's `class_layout` and the AST's `layout_of_simple_class` are gone — both callers build a `RecordShape`; the engine completes Itanium 2.4 (nearly empty virtual primary bases, virtual-base preorder, the SysV bit-field rule, anonymous members as records); `alignof` folds as itself; `__builtin_offsetof` / `offsetof` folds from the engine; D12 (§3.1): the literal code unit is the target's; the driver opens every dump mode for i386 (§7) with the corpus's third leg in CI; corpus `tests/unit/tree_interp/target_t4_*.in`.* | #2291, #2297 |
| **T5** ✓ | Executor scalars: `Wide` integers, format-dispatched floats (IEEE32/64 exact, `float` computed as `float`). *Landed (§6 "As landed (T5)"): `ir::Wide` is the integer register (128 bits, one representation invariant), `float` / `double` payloads ARE IEEESingle / IEEEDouble and `float_carrier` is the one format → implementation map; every operation reads the IR operand types, every binding point converts, constant evaluation refuses signed overflow; x87 double-extended, binary16 and bfloat16 are exact on the soft integer engine src/ir/softfloat.h (T6's x87 pulled forward), binary128 is a loud refusal; review round 1: exact `long double` text and <cmath> (softmath / the XF evaluator, correctly rounded transcendentals), x87 NaN rules, FLT_EVAL_METHOD 2 as C specifies, floating NTTP identity; corpus `tests/unit/tree_interp/target_t5_*.in`, tests/std/cmath/long_double_*, tests/std/iostream/long_double_text.* | #2293, #2323, #2325, #2315, #2319, #2346, #2294 (x87; binary128 remains); #2347 (object representation, T7) |
| **T6** ✓ | Soft binary128 (x87-80 landed in T5), exercised by a third description, aarch64-unknown-linux-gnu, whose `long double` is binary128 (§8.1: slices S0-S7). *Landed (§8.1 "S7 as landed"). binary128 runs on the soft engine. The unit and std corpora pass for aarch64 with three measured overrides and no aarch64 skip. CI runs them for aarch64 as it does for i386: the unit suite on every push and std nightly, through both runners, STRICT.* | #2294 |
| **T7** ✓ | **#2048**: `VirtualAddressSpace`, byte objects in target layout, provenance side map, ABI encodings (vptr, member pointers, array cookie), host handle table; i386 execution enabled. docs/design/interp-byte-heap.md is rewritten against this section. *Landed in stages T7a-T7e (docs/design/interp-byte-heap.md, "As landed" per stage); T7e stage 4 opened i386 `--execute` (§7 "As landed (T7e stage 4)"): the driver gate is deleted, the unit suite runs for i386 on every push and std nightly, both runners, STRICT. Open: #2548 (enum identity in the IR type), #2539 (the one per-target skip), the issues §7 lists.* | #2048, #2064, #2065, #2298, H1–H4 |

T1 and T2 are independent after T0; T5 needs T3; T7 needs T4 and T5.
T6 can run any time after T5.

### 8.1 T6 — soft binary128 and a third target (aarch64)

T6 keeps its row: soft IEEE binary128 (#2294). A format is only exercised
by a target that names it, so T6 adds a third description,
**aarch64-unknown-linux-gnu** (LP64, `char` unsigned, `long double`
IEEE binary128). It is checked against `clang++ --target=aarch64-linux-gnu`
and `aarch64-linux-gnu-g++` the way i386 was, and its programs also run
natively under `qemu-aarch64`. Slices, each landable on its own:
S0 census + S1 groundwork (no new target) · S2 the NaN rules as a target
fact · S3 one soft engine for significands up to 128 bits, with
`tools/quad-oracle` against libquadmath · S4 binary128 in the executor +
S5 the aarch64 description, landed in one push · S6 the corpora green
under aarch64 · S7 CI matrix and docs.

**S0 census (2026-11-22, on c935e375).** Every place a third target or a
113-bit significand meets an x86 / x87 assumption:

- *Description.*
  - `set_common_x86_linux` was the only shared helper, and it mixed glibc
    facts with x86 psABI facts (`char` signed, `wchar_t` signed,
    `__float128`, atomics, function alignment, SysV bit-fields).
  - `jmp_buf_words` counted "longs", but glibc's `__jmp_buf` is `long[8]`
    on x86_64, `int[6]` on i386 and `unsigned long long[22]` on aarch64.
  - `dump_target.cpp` picked the arch macro with a two-way ternary.
  - The three oracle scripts spelled the two triples and the `-m32`
    rule.
  - S1 fixes all four (below). `predefine_macros`' arch switch is already
    per-arch; `__CHAR_UNSIGNED__` / `__WCHAR_UNSIGNED__` are already
    derived from the tables.
- *The C++ ABI.* AArch64's Itanium variant puts a member-function
  pointer's virtual bit in the adjustment (GCC
  `ptrmemfunc_vbit_in_delta`, clang `UseARMMethodPtrABI`), and AAPCS64
  has its own bit-field rules (zero-length / unnamed bit-field
  alignment). Both go into `ItaniumCXXABI::Params` and `BitFieldPolicy`
  in S5, decided by the oracle's static_asserts.
- *The soft engine (src/ir/softfloat.h).*
  - Significands are capped at 64 bits (`soft_supports`); products and
    `round_pack` inputs at 128.
  - `SoftFloat` (`u64 sig`, `u16 se`, format) fills the 16-byte register
    payload (`sizeof(Value) <= 24`, ir.h), so binary128 needs its own
    16-byte alternative, the interchange encoding, with the format taken
    from the type.
  - The NaN rules are keyed on the format's shape ("explicit-lead =
    x87, hidden-bit = SSE"), and `float` / `double` take the HOST's NaN
    behaviour. On an aarch64 target `0.0 / 0.0` would carry x86's sign,
    a silent wrong answer. S2 makes it a target fact.
  - `cps_interp.cpp`'s bit_cast arms and `guest_memory.cpp`'s load /
    store dispatch on `X87DoubleExtended` by name. That is correct for
    the formats that exist today; S4 adds IEEEQuad.
  - `interp_ops.cpp` `float_carrier` refuses IEEEQuad loudly
    ("floating format not implemented … binary128 is #2294").
- *Literals and constant identity.*
  - A non-binary32/64 literal is parsed once in the front end
    (`stamp_float_literal_values`) into `Node::float_ext_sig` (u64) /
    `float_ext_se` (u16), an x87-shaped payload.
  - `canonical_name.cpp` and `overload.cpp` spell that payload into
    instance keys (floating NTTP identity).
  - S4 widens the payload to the format's 128-bit encoding, so two
    binary128 literals that differ only below bit 64 stay two keys.
  - Every other front-end `float_value` use is binary64 by design (the
    `double` reading of the literal, never an arithmetic answer).
- *<cmath>.* softmath's exact operations are written over the ≤64-bit
  engine. The XF evaluator (softtrans.h) carries 256 bits, with a
  documented relative error below 2^-128: about 15 guard bits for
  binary128's 113. The 0.501-ulp bound is measured with mpmath in S3
  before deciding whether XF needs more limbs.
- *std/.*
  - <cfloat> / <limits> derive from `__LDBL_*__`, which `format_params`
    already computes for IEEEQuad.
  - std/numbers spells its constants with 34 significant digits: enough
    for x87, NOT enough to round correctly to binary128 (36 are needed).
    Rewritten in S5 with the oracle's (libstdc++'s) spellings.
  - Comments in std/cfloat, cstdlib, complex, cmath and numbers that say
    "x87" are corrected when their code becomes per-format.
- *Tests.*
  - 98 conditional groups in 94 corpus files tested `__i386__` /
    `__x86_64__` with an `#else` that silently meant "the other x86
    target" (S1 below).
  - Outside conditionals:
    - 25 test files reference x87 `long double` facts (`LDBL_MANT_DIG` 64, x87
      constants and text, `sizeof(long double)` 16 with 6 padding
      bytes).
    - 4 assume a signed `char` or `wchar_t`: target_t1_climits_limits
      (`CHAR_MIN == SCHAR_MIN`, line 35; a signed `wchar_t`'s
      `WCHAR_MIN`, line 68), target_t1_predefined_macros (no
      `__CHAR_UNSIGNED__`, line 50), int_signedness_cast
      (`(char)255 == -1`). Found by grep, so a lower bound.
  - Under `aarch64-linux-gnu-g++` + qemu, 3 of the rewritten files fail
    on a fact the rewrite does not decide (review of S1):
    strtold_x87_exact (52) and wcstod_exact (57) assume x87
    `long double`; class_layout_padding_alignment (68) assumes the SysV
    bit-field rule, `sizeof(struct { char; unsigned : 0; char; }) == 5`.
  - These become per-target in S6. S6 runs EVERY unit and std test
    under the aarch64 oracle and qemu, not just the files a grep finds.

**S1 as landed.** No new target, and x86 behaviour unchanged.

- *Description.*
  - `set_linux_glibc` (OS, C library, the integer kinds every
    ILP32 / LP64 glibc psABI agrees on, binary32 `float`, glibc's
    data-model-free typedefs, the Itanium enum rule) and `set_x86_psabi`
    (byte order, `char` / `wchar_t` signedness, `__float128`, alignment,
    atomics and bit-field facts) replace `set_common_x86_linux`.
  - `jmp_buf_elem` + `jmp_buf_count` replace `jmp_buf_words`. They are
    published as `__CPPLET_JMP_BUF_ELEM_TYPE__` /
    `__CPPLET_JMP_BUF_COUNT__`, and std/csetjmp declares glibc's
    `__jmpbuf` with them: i386's is now `int[6]` as in glibc, not
    `long[6]`.
  - `target::arch_macro` serves `--dump-target`.
  - `--dump-target` is byte-identical on both triples; the predefined
    macros differ only by the jmp_buf pair.
  - target_t1_libc_typedefs now also binds a `T_JMP_ELEM (&)[T_JMP_N]`
    to `jmp_buf`'s `__jmpbuf`, which the oracles check against the real
    glibc and against cpplet's std/. cpplet itself would accept a
    mismatch (#2566). The direct `decltype` / deduction spellings are
    #2564.
- *Oracles.*
  - tools/target-oracles.txt is the one triple → GCC-oracle table
    (`g++`, `i686-linux-gnu-g++`, and each triple's hosted packages).
    i386's GCC oracle is the i686 cross g++, not `g++ -m32`:
    `g++-multilib` conflicts with every gcc cross package on Ubuntu
    24.04 (installing one removes the other), and the aarch64 oracle is
    a cross g++.
  - tools/lib/target-oracles.sh and target-macro-oracle.py read the
    registry's triples from the driver.
  - No oracle script spells a triple any more, and a registered triple
    without a table line FAILS.
  - CI installs the hosted packages from the same table.
- *Corpus.* a mechanical rewrite of the 98 groups:
  - An `#if defined(__i386__) … #else …` now tests the PROPERTY its
    branches differ by, with an explicit second arm and an `#error` for
    any other value:
    - `defined(__ILP32__)` / `defined(__LP64__)` for the data model (69
      groups: `WIDE`, `ABI(lp64, ilp32)` over `long` / pointer widths,
      size_t's type);
    - `__FLT_EVAL_METHOD__ == 2` / `== 0` for excess precision (10);
    - `__SIZEOF_SIZE_T__ == 4` / `== 8` for size_t-wide hashes (3).
  - 9 groups decide a fact no predefined macro names, so they stay per
    triple (`__i386__` / `__x86_64__`, `#error` otherwise):
    - the executor's process image (t7b_global_address_determinism);
    - the SysV i386 psABI's 4-byte alignment of `double` and
      `long long` in a class (7 layout tests). armv7 and riscv32 are
      ILP32 with an 8-aligned `double`, so the data model is the wrong
      key: the first rewrite keyed these on `__ILP32__` (review of S1,
      F1);
    - the x87 NaN rule (nan_arith_operand_rule). It is a hardware fact,
      not `FLT_EVAL_METHOD`: another FEM-2 target would bring its own
      unit's rule.
  - The target corpus's `__x86_64__` / `__i386__` chains without a final
    `#else` gained `#error "target corpus: unknown triple"` (7).
  - Proof of no behaviour change, both registered targets:
    - Every changed file's preprocessed token stream, with positions
      stripped, is identical before and after. 188 comparisons; the one
      difference is the intended i386 `__jmpbuf` element type.
    - The verdicts of the 94 affected tests are identical through
      cpplet-test and run-one.sh.
    - The F1 re-keying was proved the same way: the 8 files' token
      streams and verdicts are identical on both targets.

**S2 as landed: NaN rules are a target fact.** IEEE 754 fixes when an
operation returns a NaN but leaves its sign and which operand's payload
survives to the implementation (6.2.3), and the implementations differ.
The executor now answers as the TARGET does, never as the host it runs
on: cpplet on an aarch64 host gives x86_64's `-NaN` for `inf - inf`.

- *The fact.* `target::NanRules`, per floating FORMAT
  (`TargetInfo::nan_rules`):
  - the propagation rule: `FirstNaN` (SSE), `SignalingFirst` (AArch64,
    libgcc soft-fp) or `X87` (Intel SDM table 4-7);
  - the default NaN's sign;
  - the NaN operand an fma carries (`ProductFirst`, glibc's x87 fmal;
    `FirstOfBAC`, glibc's binary32 / binary64 fma on x86 — FMA3's
    operand order; `AddendFirst`, AArch64 FMADD);
  - the C library's choices:
    - PER FUNCTION (`NanRules::libm`, one entry per `target::LibmFn`:
      nextafter, nexttoward, fmod, remainder, remquo, atan2, pow, hypot,
      fmin / fmax, fdim, the eight fmaximum / fminimum): which of two
      NaN operands it
      returns (`Arithmetic` = the format's rule over (x, y), `Swapped`
      over (y, x), `First`, `X87LoadedFirst`), and whether a signalling
      NaN argument reaches it quiet;
    - fmin / fmax of equal operands (`Second` x86_64, `First` i386,
      `X87Fcmov` the x87 format, `OrderedZeros` AArch64);
    - "glibc computes this format in x87 code" (`libm_x87`);
    - "an SNaN argument arrives quiet" for every function without its
      own entry (`libm_quiets_args`, i386's binary32 / binary64);
    - whether log / log2 and log10 of a negative GENERATE their NaN (the
      default NaN, its sign the target's) or return glibc's positive
      `NAN` (`libm_log_nan_generated`, `libm_log10_nan_generated` — once
      decided from the format's encoding, softtrans.cpp).
  - Every field is a stated fact: the booleans are `std::optional`, the
    enums have an `Unset` that throws where it is read, and
    `Target::Target` refuses a description whose rules for a format it
    uses leave any field unset (review F4 — no field silently means
    "what x86 does").
  - Every value is read off the target, not written from memory.
- *Where it applies.*
  - Host binary32 / binary64 `+ - * /` rebuild a NaN result from the
    operands by the rules (ir/nan_result.h, one header the executor and
    the oracle share).
  - The soft engine takes the rules at every NaN-producing entry
    (`soft_params(f, rules)`); an operation reached without them throws
    instead of guessing.
  - An x87 INVALID encoding reads as the format's own indefinite, so
    conversions need no rules.
  - <cmath> (`soft_math`) takes the rules of its format.
- *Defects found and fixed by the oracle* (on x86_64, where cpplet had
  agreed with its own host only by accident):
  - `copysign` / `fabs` of a signalling NaN came back quiet: the soft
    engine re-packed a same-format result. `soft_to_ieee` of the same
    format is now the encoding itself.
  - `fmaximum_num` and its family let a signalling NaN beat a number.
    glibc 2.39's SSE, x87 and aarch64 code, and C23, return the number.
  - `floor` / `ceil` / `trunc` / `rint` of an SNaN "unchanged" was a
    measurement of another glibc. Every unit measured quiets it.
- *i386* (binary32 / binary64 live in x87): the x87 propagation rule,
  glibc's i386 `fmax` / `fmin` (the first of equal operands), x87-code
  library choices and quieted arguments. It was previously answered with
  x86_64's library rules: `fmax(sNaN, inf)`, `pow(sNaN, 0)` and
  `hypot(sNaN, inf)` returned a NaN where i386 returns the number.
  i386's `log` / `log2` of a negative are the generic code's `-NaN`, as
  on x86_64. Per function (measured with real signalling operands,
  review F1 / F5): `fmax` / `fmin` / `pow` return the FIRST of two NaNs,
  where every other two-NaN function follows x87 over the quieted pair;
  binary32's `powf` / `hypotf` / `nextafterf` read their operands' bits,
  so a signalling NaN stays signalling there (`powf(sNaN, 0)` is a NaN,
  `pow(sNaN, 0)` is 1), and `hypotf` / `nextafterf` add y from memory to
  x loaded into x87 (`X87LoadedFirst`); `fma` takes the first NaN of b,
  a, c, as x86_64's FMA3 code does.
- *Re-review fixes* (09800ed8's review, measured on all three legs):
  - `remquo` has its own entry. glibc's x86_64 binary64 remquo returns
    the FIRST of two NaNs where its remainder returns the second (12
    lines cpplet answered with remainder's rule).
  - `nexttoward(double | float, long double)` of a NaN was a std/cmath
    bug: `x == y` and `x < y` are false against a NaN, so x stepped
    toward -inf (`nexttoward(2.5, NaN)` = 2.4999…). It is now glibc's
    `x + y` in long double, with its own entry (`LibmFn::NextToward`):
    the add's choice in the long double format, and per x's format
    whether a signalling x reaches it signalling — binary64's is widened
    through x87's `fld` and quieted, binary32's is added from memory and
    signals (`nexttowardf(sNaN, qNaN)` is the quiet y), on x86_64 and
    i386 alike. Pinned by tests/std/cmath/nexttoward_nan.
  - C++17's `hypot(x, y, z)` is the C++ library's code, not a C library
    function: std/cmath now spells libstdc++'s `__hypot3` (fabs first,
    so a NaN comes out WITHOUT its sign; `a * sqrt(...)` scaled by the
    largest magnitude). The engine's correctly-rounded op kept the NaN's
    sign — 116 binary64 lines differed on x86_64, 160 on i386. Its
    value is in the accuracy allowance: on i386 glibc's sqrtf returns
    its x87 result unrounded, one ulp from cpplet's in one line.
  - `_Float16` / `__bf16` (binary32's rules: computed in `float`, no
    binary16 <cmath> in glibc) and `__float128` (until T6 S3) are
    marked UNMEASURED at their description entries.
- *The oracle* (tools/nan-oracle.sh, run by tools/target-oracle.sh and
  so by CI).
  - One probe (tools/nan-oracle-probe.cpp) covers:
    - the operators, fma and the conversions;
    - the 54 <cmath> functions (fma included), remquo, nexttoward (on
      x86, where the probe has `long double` operands) and the
      three-operand hypot;
    - binary32 / binary64 and, on x86, the x87 format;
    - quiet and signalling NaNs of both signs, infinities, zeros and two
      finite values — 14230 results on x86, 9280 on aarch64.
  - The probe is built by each triple's g++ (tools/target-oracles.txt)
    and run on the target. i386 runs natively through its sysroot's
    loader, not qemu-i386, whose x87 answered 22 results differently.
    aarch64 runs under qemu-aarch64.
  - Every operand reaches the operation as its exact bits (review F5).
    The volatiles are written with memcpy, never through a function
    returning a float — on i386 that return passes x87's st(0), and
    loading a binary32 / binary64 signalling NaN into x87 quiets it, so
    the first version had NO i386 sNaN coverage at all. i386 calls the C
    library through a pointer typed with the operands' bits (its
    convention passes a float on the stack, where an integer of that
    width lies bit for bit), since `f(vd[i])` would `fld` / `fstp` the
    operand on the way.
  - What the OPERATOR lines measure is the probe's code pattern (review
    F6): which of two NaN operands of `+` or `*` survives depends on the
    order the compiler hands them to the unit — its choice for a
    commutative operator (g++ -O2 and clang may swap them). For `r = a
    op b` over locals at g++ -O0, g++ and cpplet both give the unit `a`
    first; "no allowance for the operators" pins the target's rule over
    (a, b), not every compiler's operand order.
  - That caveat extends to MIXED formats, which the executor does not
    model exactly (the S4+S5 re-review, measured): when one operand is
    converted — a `_Float16` in a `float` or `double` operation on
    x86_64 and aarch64, a `float` in a `double` operation on aarch64 at
    -O0 — g++ hands the CONVERTED operand's NaN to the unit first for `+`
    and `*`, whichever side it is on; cpplet takes the first operand's.
    A volatile and a non-volatile operand are reordered too (g++ puts the
    volatile first, every format, both targets), and x86 g++ -O0 and -O2
    differ for `double r = dq + fq`. Operand order is the compiler's
    choice at each of these sites; the probe pins only the pure-format
    `r = a op b` pattern.
  - It is compared bit for bit with:
    - `cpplet --target=<t> --execute` of the same source;
    - for the FLT_EVAL_METHOD-0 triples, the engine model
      (tools/nan-oracle.cpp: the probe with every operation routed to
      the executor's code). The model's x86_64 output must also equal
      cpplet's, line for line.
  - aarch64, not a registered target yet, runs the model under its
    candidate rules, which move into the description in S5.
  - Every leg must be COMPLETE before anything is compared (review F3):
    each exits 0, and each output has exactly the number of lines the
    probe's SOURCE says it prints, the last one its `end` mark. The line
    count is computed by nan-oracle.py from the probe's tables and ONE /
    TWO lists and from the target compiler's `long double`, never from
    an output under test. An empty, truncated or crashed leg fails.
  - Two documented allowances, each bounded:
    - a transcendental's finite value: the same sign and at most 4 ulps
      apart (the worst real difference is 2; accuracy is
      softmath-oracle's business). Review F2: the first version had no
      bound, and `exp(2.5)` → 1.0 or a flipped `sin` sign passed;
    - which of two NaN operands fma and fmod return. Only these two,
      each because the code that runs is not a fact of the target:
      - fma: x86_64's `fma` is an ifunc. On a CPU with FMA3 it runs the
        instruction (the first NaN of b, a, c — measured here, an FMA3
        CPU, and the rule the descriptions state); on one without, it
        runs glibc's generic C code, whose NaN path is `x * y + z` (the
        product's operands first). The same probe on two x86_64
        machines can differ.
      - fmod: the choice moved with a glibc release. The softmath
        oracle's first measurement, on an older glibc, saw the second
        NaN (the comment it left in softmath.h, now replaced); glibc
        2.39 returns the first, which the descriptions state.
      Every other function — atan2, nextafter, nexttoward, remainder,
      remquo, fmin, fmax, fdim, pow, hypot, the eight fmaximum /
      fminimum, the three-operand hypot — is pinned bit for bit. Review
      F1b narrowed the allowance from every <cmath> function to five,
      after it hid the i386 per-function regression (F1: 12 fmax /
      fmin, 12 pow and 156 fma lines right on the base and wrong on the
      first S2 head). The re-review narrowed it to two, after mutant M1
      (x86_64 atan2's rule flipped) passed inside it.
  - A missing toolchain FAILS under CI.
  - Results: x86_64 and i386 agree on all 14230 results (15 / 13
    accuracy, worst 2 / 1 ulp); aarch64's 9280 under its candidate
    rules (8, worst 2 ulp). The two-NaN allowance is used 0 times on
    every leg: the descriptions model this machine's choice for fma and
    fmod too.
  - Eight rule mutants each fail it, among them: x86's default NaN
    positive, SSE propagation signalling-first, i386's fmax rule and
    argument quieting, aarch64 first-NaN, fma product-first, unordered
    zeros, and a host NaN not rebuilt. Four more fail for the review's
    strictness:
    - i386's fmax / fmin back to the x87 rule fails 24 results (F1);
    - `exp(2.5)` → 1.0, a flipped `sin(2.5)` and a 5-ulp `sin(2.5)`
      each fail (F2), where a 4-ulp one passes;
    - a runner that prints nothing, one that exits 1, a cpplet that
      prints nothing and a cpplet that dies each fail (F3);
    - a description that leaves `libm_log10_nan_generated` unset makes
      every cpplet invocation fail loudly at registry construction (F4).
    And four for the re-review: x86_64 atan2 back to `Arithmetic` (M1,
    24 results), binary64 remquo with remainder's rule (12), std::hypot
    of three operands back to the engine's op (696), and binary32
    nexttoward's x arriving quiet (4).
- *Self-interpretation.* A one-line lambda in `target_nan_bits` (a
  function template) made the execute rung more than 6x slower: every
  late constructor-template instantiation re-stamps closure decoys over
  the whole tree (#2568). The NaN test is spelled out instead; the rung
  passes in 1064 s (277b074e: 1159 s).
- *Out of reach.* The two allowances above, filed with the oracle's
  counts (#2567). And the binary128 `long double` of aarch64, whose rules join
  the probe when the engine computes it (S3 / S4). Found on the way:
  `std::cout << std::hex << true` prints 0 (#2569, std/ostream); and a
  range-for over a member array with a named bound, reached through a
  reference, does not lower (#2570 — the execute rung caught it in
  `set_libm`, which spells the loop with an index until it is fixed).

**S3 as landed: one soft engine for significands up to 126 bits.**
Binary128 is computed by the same engine as x87, binary16 and bfloat16.
Nothing in the executor uses it yet: binary128's register form,
`--execute` of `long double` on aarch64 and the literal payload are S4.

- *The value types.*
  - `SoftFloat` is `{Wide sig; u16 se; format}` (24 bytes), the stored
    significand up to 126 bits; `soft_supports` admits p ≤ 126.
  - The executor's register payload stays 16 bytes (`sizeof(Value) <=
    24`): `SoftReg` (`u64 sig`, `se`, format) for p ≤ 64, converted by
    `soft_reg` / `soft_of_reg`. A binary128 value has no register form
    yet, and `soft_reg` throws on one (`sig.hi != 0`) rather than
    truncate: S4 adds it.
  - `SoftUnpacked.sig` is a `Wide` normalised at bit 127 (a NaN's quiet
    bit is 126). `soft_ieee_wide` / `soft_from_ieee_wide` are the
    128-bit interchange encodings, and the u64 `soft_ieee_bits` /
    `soft_from_ieee_bits` wrap them.
- *One engine, chosen by callgrind.* The kernels of p ≤ 64 keep their
  64-bit arithmetic on `sig.hi`. p > 64 goes through the XF evaluator:
  `soft_wide_arith` adds and multiplies exactly, divides with a sticky
  bit, and rounds once with `soft_round_pack`. A template over the
  significand width would be a second engine to keep bit-exact, so it
  was rejected.
  - Measured with callgrind on a `cpplet --execute` of x87 arithmetic,
    conversions and <cmath> (3000 loop iterations of `+ - * /` and 119
    of sqrt / floor / fmod / exp / log), against 24ab63e0: the whole run
    is 901.20M Ir against the base's 902.39M; `soft_bin_op` (inclusive) is 18.87M against 18.63M (+1.3%);
    `soft_math` is 43.22M against 43.19M.
  - The first version was +13.8% on `soft_bin_op`, because
    `soft_unpack` stopped being inlined once it carried the 128-bit
    path. `soft_unpack` now keeps a 64-bit body for p ≤ 64 and calls
    `soft_unpack_wide` only for binary128.
- *The XF transcendental bound.* XF carries 256 bits. Before anything
  changed there, its error was measured against mpmath at 2^-236 to
  2^-255 relative: 120 guard bits over binary128's 113, so XF was not
  widened.
- *lgamma near its zeros.* q128 lgamma was 6551 ulp off one ulp below 1
  (and 1781 at -2.457…, 3275 near 2).
  - Cause: near a zero the result is as small as the format's spacing
    there (about 2^-p one ulp from 1), so its absolute error must be
    below about 2^(-2p): 2^-226 for binary128. Stirling's series after
    the z ≥ 200 shift truncates at 2^-213.
  - Fix, per format (`gamma_shift_limit`): binary128 shifts to z ≥ 400,
    where the first omitted term is below 2^-244 and what remains is the
    evaluator's own error (about 2^-240 after `stirling(x + n) − log
    prod` cancels two values near 2400). p ≤ 64 keeps z ≥ 200. Its bound
    is about 2^-128, met with some 85 bits to spare, and the review
    measured the doubled shift loop at ~20% on small x87 / binary64
    arguments. An A/B of every x87 / binary64 / binary32 lgamma and
    tgamma in the softmath dump (12308 results, hard arguments included)
    is bit-identical to 24ab63e0.
  - A cancellation-free form around 1 and 2 was also tried. It gave the
    same result on every hard argument, so it was dropped as code
    without effect.
  - The softmath oracle dumps lgamma's hard arguments, four ulps around
    1, 2 and the fourteen negative zeros down to -9, in every format.
    q128 lgamma is 0.491 ulp at worst; z ≥ 200 for binary128 fails with
    1781 ulp. (The review also checked 50 more zeros down to -34: every
    format ≤ 0.4997 ulp.)
- *`__float128`'s NaN rules, measured* (target::NanRules for IEEEQuad on
  x86), bit for bit — sign, quietness and payload — against libgcc and
  glibc's *f128:
  - `propagation` is libgcc soft-fp's x86 `_FP_CHOOSENAN`
    (`NanPropagation::SoftFp`): a quiet NaN beats a signalling one; of
    two of a kind, the larger significand; of two EQUAL significands, the
    operation decides — `+` and `*` the first, `-` and `/` the second.
    The x87 unit takes the positive one there. The first S3 version said
    `X87`: random 111-bit payloads never tie, so the oracle could not
    tell them apart (review of S3).
  - The <cmath> facts are glibc's *f128 functions: the C library's for
    the format, and the same ldbl-128 code as aarch64's `long double`.
    - fma is soft-fp's FP_FMA (`FmaNanOrder::SoftFp`): the product's NaN
      (two NaN factors chosen by `*`, one quieted, an invalid `inf * 0`
      the default NaN) meets a NaN addend by `+`. This was fitted to all
      729 combinations of {2, ±qNaN, ±sNaN} and then checked by the
      oracles. x87 `fmal` keeps `ProductFirst`, where `inf * 0` lets a
      quiet NaN addend through.
    - fmin / fmax: a signalling operand gives `x + y`, two quiet NaNs
      give the first (`LibmTwoNan::SignalingArithmeticElseFirst`, glibc's
      generic template), and the first of two equal operands.
    - nextafter is `x + y` (`Arithmetic`; binary32's is `y + x`, which
      chooses the same NaN except between two of equal payload), fdim
      `x − y`, atan2 `y + x`, and fmod / remainder / remquo `(x * y) /
      (x * y)`.
    - Every domain error's NaN is GENERATED (the default NaN, negative on
      x86): log, log2, log10, asin / acos, acosh, atanh, sin / cos / tan
      of an infinity, tgamma of a negative integer or -inf, pow, fmod,
      remainder, sqrt. The first S3 version borrowed binary32's positive
      `NAN` constant for asin / acos, tgamma and log10 (review of S3).
      These are now the facts `libm_asin_acos_nan_generated` and
      `libm_tgamma_nan_generated` (with the log pair) for every format
      of every target; glibc's binary32 / binary64 / x87 code returns the
      constant.
    - log1p of a NaN returns it without its sign
      (`libm_log1p_nan_unsigned`).
  - Unmeasured, said so at the entry: nexttoward's entry (its x is
    binary32 / binary64) and the `quiets_args` flags (no x87 path
    reaches the format).
  - llrint / llround whose correctly rounded value does not fit `long
    long` (a NaN, an infinity, |round(x)| > 2^63) are C-unspecified.
    glibc's binary128 code saturates by sign, except that a value which
    only ROUNDS past 2^63 wraps to LLONG_MIN; x87's indefinite is always
    LLONG_MIN. That is T6 S5's per-target fact. Every result that fits
    is compared, LLONG_MIN and LLONG_MAX included.
- *x87 pseudo-denormal → binary128, an S4 decision.* An x87 encoding with
  exponent 0 and the J bit set reads, in the engine, as the x87 unit
  reads it: J counts, the value 2^-16382 × 1.f. libgcc's `__extendxftf2`
  ignores J and gives a different binary128. The code is unchanged in
  S3: no executor path converts x87 to binary128 yet. S4, which adds that
  path, decides whether the conversion follows the unit or GCC's
  runtime. The quad oracle's conv mode generates only valid x87
  encodings, and says why.
- *The oracles.*
  - tools/quad-oracle.sh, run by tools/target-oracle.sh (loud NOT
    CHECKED on a host without `__float128` + libquadmath + glibc
    `_Float128`; a FAILURE under CI). Every mode is bit for bit (string
    for string), with no allowance:
    - arith: `+ − × ÷` and the comparison over every class, equal-payload
      NaN twins included, plus targeted cases: exponent differences 0 to
      261 (every alignment, past the significand and its guard bits),
      operands near the subnormal range, products and quotients whose
      result sits at the subnormal and overflow boundaries, exact
      quotients, and sqrt of the same operands against glibc.
    - conv: to binary64 / binary32 / x87 with every bit (NaNs' sign,
      quietness and payload included — the first version skipped NaNs
      for binary32 and x87 and accepted a quiet-bit difference for
      binary64); from binary32, binary64 and every valid x87 encoding,
      NaNs included; from 64- and 128-bit integers of both signednesses;
      and to 128-bit integers of both signednesses against the exact
      truncation computed from the encoding, refusals included (NaN,
      infinity, out of range), with the 64-bit results checked against
      the host where they fit. The first version only checked to_i128
      for |x| < 10^38.
    - math: the exact <cmath> operations, the eight C23 ones, and atan2 /
      pow / hypot / sqrt of a NaN or an infinity, against glibc's *f128,
      with equal-payload NaN twins; fma midpoints (x·y exactly halfway,
      ±tiny or 0 addend) and near-cancelling sums; every domain error
      and special operand of eighteen functions, plus pow / fmod /
      remainder / atan2 / fma over special pairs; llrint / llround
      around ±2^63.
    - text: strtoflt128 / quadmath_snprintf against soft_parse /
      soft_format, plus the review's edge spellings (subnormal and
      overflow boundaries, decimal and hexadecimal halfway points, long
      digit strings, NaN payloads), exact decimal halfway points ((a + b)
      / 2 of a value and its successor, printed exactly, and a unit in
      its last digit above and below), and the printf forms of special
      and boundary values at every precision class.
  - libquadmath (GCC's own *q library) is compared in math mode too. It
    differs from glibc in exactly two ways, each checked as an exact
    transform of glibc's result and counted: `sqrtq` returns a
    signalling NaN unquieted, and `hypotq` returns a NaN without its
    sign. Any other difference FAILS.
  - tools/softmath-oracle.sh builds with `-std=gnu++23`. Its q128 leg
    (the host's `std::float128_t`, glibc's *f128) is bit for bit like
    x87's, NaN sign and quietness included (the first version accepted
    any NaN for a NaN there), in both the glibc and mpmath passes. A
    host compiler without it is loud (a FAILURE under CI).
    - It calls the library's fma through a volatile pointer: g++ -O2
      swaps `std::fma`'s two factors (multiplication commutes), which
      changes the answer for two NaN factors of equal payload — the
      compiler's operand order, not the library's rule.
    - Its `payload()` no longer shifts a 64-bit word by 111 bits.
  - Mutants, each failing its oracle: the review's ten at the default
    size — M1 (sticky dropped) 27, M2 zero sign, M3 payload bit, M4
    ties-away, M6 high-word compare, M8 / M9 / M10 (binary32 NaN sign,
    to_u64 off by one, x87 NaN sign — all three survived the first
    version) — and one per new fact: asin / acos, tgamma, log10, log1p,
    the tie rule, fma's order, nextafter. M5 (the decimal parser's
    quotient p + 4 -> p + 1 bits) survives and is EQUIVALENT: the
    quotient keeps nb or nb + 1 bits above an exact sticky remainder, and
    correct rounding needs p + 1; nb = p fails 32907 cases, 9824 of them
    on text mode's exact decimal halfway points.
- *Self-interpretation.* No closure in a template (#2568). The execute
  rung passes in 1073 s (S2: 1058 s). The ladder against 24ab63e0:
  rc 0 on both,
  `concrete` 1 = 1, and `tools/ladder-judge.py` finds no function gaining a
  concrete Placeholder, no new site and no new body-less call.

**S4 + S5 as landed: binary128 executes, and aarch64 is a target.** One
push (branch wip/t6-s45).

- *The register form names its format (review decision 1).* A
  `Payload` alternative per FORMAT, not per width: `SoftReg` (p ≤ 64,
  the format stored in it) and `SoftBinary128 { Wide bits; }` — the
  binary128 interchange encoding, whose format IS the alternative's
  identity. Chosen over "a 128-bit alternative plus the format from the
  IR type at every use" because every reader then needs no second
  source of truth: `payload_soft` / `holds_soft` are the only readers,
  `soft_binary128` refuses any other format, `soft_reg` refuses a format
  wider than 64 digits by FORMAT (a binary128 zero has a zero high word
  and must not become a `SoftReg`), and `Payload = SoftFloat` picks the
  format's alternative. IBM double-double or an x87 value stored in 16
  bytes would each get an alternative of its own; nothing infers a
  format from 16 bytes. 11 of the 16 discriminant values are used
  (static_assert).
- *Two binary128 kinds.* `FloatKind::Float128` is ISO `_Float128`, the new
  `FloatKind::GnuFloat128` GNU `__float128` (keyword, `q` / `Q`
  suffix): two types g++ overloads on. The usual arithmetic conversions
  follow g++ (`__float128 + _Float128` is `_Float128`, `__float128 +
  long double` is `__float128`), and the semantic `decltype` ladder asks
  the same `usual_arithmetic_float_kind` as the IR. Every floating
  suffix names its type (`1.0f128`, `f16`, `bf16`, `f32`, `f64` were all
  `double`); `_Float32` / `_Float64`'s own identity is #2571. A
  binary128 literal's identity carries the significand's high word.
- *Presence is a fact.* `TargetInfo::float_presence` per kind, measured
  with each g++: x86_64 has every kind; i386 has no `_Float16` / `__bf16`;
  aarch64 has no `__float128` (its `long double` and `_Float128` are two
  binary128 types). A use of an absent kind is diagnosed in g++'s words
  ("'_Float16' is not supported on this target") by
  `validate_target_float_kinds`; `float_format` of an absent kind throws.
  `__SIZEOF_FLOAT128__` is published where `__float128` exists.
  <cmath> over `_Float128` / `__float128` is #2572: a call is LOUD there.
- *x87 → another format: whose reading (review decision 2).* Not a fact
  of the destination format but of the operation the target emits, so
  it is a PARAMETER of every conversion of an explicit-leading-bit source
  (`target::X87Reading`; `soft_convert(x, to, r)`, `soft_to_ieee(x, to,
  r)`; the two-argument forms refuse an x87 source) and a per-target,
  per-destination fact (`TargetInfo::x87_conversion_reading`, refused
  unset by `Target::Target` on a target with x87):
  - `Unit` — binary32 / binary64 on x86: the x87 unit's FSTP. An
    unnormal, pseudo-zero, pseudo-infinity or pseudo-NaN is invalid (the
    default NaN); a pseudo-denormal counts its J.
  - `IgnoreJ` — binary16 / bfloat16 / binary128 on x86: libgcc's
    `__truncxfhf2` / `__truncxfbf2` / `__extendxftf2`, which read the
    exponent and the 63-bit fraction as an IEEE format's: an unnormal is
    the normal of its fields, a pseudo-zero 4000:0 is 2.0, a
    pseudo-denormal is the denormal of its fraction alone, a
    pseudo-infinity an infinity, a pseudo-NaN a NaN keeping its payload
    (quieted).
  So the S3 pseudo-denormal question is answered by measurement: it
  follows the operation g++ emits, per target. Measured on every class
  (tools/softfloat-oracle.sh now draws binary16 / bfloat16 too, over
  every encoding class including the invalid ones; tools/quad-oracle.sh's
  conv mode draws EVERY x87 encoding, J independent of the exponent;
  t6s4_x87_conversion_reading pins nine encodings to g++'s bits on both
  x86 triples). The f16 / bf16 half was an existing silent mismatch.
- *aarch64-unknown-linux-gnu (S5).* Every fact explicit, none inherited
  from x86 (`make_aarch64_linux_gnu`; checked by tools/target-oracle.sh
  against aarch64-linux-gnu-g++ 13 and clang 18 — the dump, the macros,
  the corpus, the NaN rules under qemu):
  - LP64; `char` and `wchar_t` unsigned (`__WCHAR_TYPE__` `unsigned
    int`); `long double` and `_Float128` binary128 16/16; `_Float16`,
    `__bf16`; `__int128` (its macro withheld, #2304); glibc's LP64
    typedefs; `__jmp_buf` `unsigned long long[22]` (`jmp_buf` 312
    bytes); `max_align_t` 32/16; new-alignment 16; 16-byte atomics not
    always lock-free (g++; clang says so — a listed divergence);
    function alignment 4 (A64's, what g++'s `.p2align 4,,11` and clang
    both guarantee); the arch macros `__aarch64__`, `__AARCH64EL__`,
    `__ARM_64BIT_STATE`, `__ARM_ARCH` 8, `__ARM_ARCH_ISA_A64`,
    `__ARM_PCS_AAPCS64`.
  - `BitFieldPolicy::AAPCS64`: SysV's placement, but every bit-field —
    unnamed, zero-width — raises the record's alignment
    (`{char; int : 0; char;}` is 8/4, SysV's 5/1).
  - `ItaniumVariant::VirtualBit::InAdj`, the ARM member-function-pointer
    form (`&B::w` is {8, 1}, not {9, 0}); the generic array cookie.
  - g++'s empty-subobject rule, which AAPCS64 makes visible: an empty
    base or `[[no_unique_address]]` member raises the enclosing record's
    alignment only when its alignment is a user request
    (`RecordLayout::user_aligned`, g++'s TYPE_USER_ALIGN). Under SysV an
    empty class is 1-aligned unless asked, so x86 is unchanged; clang
    differs on aarch64 (target_t6s5_abi_variants pins g++'s answer under
    `!__clang__`).
  - `va_list` has the size and alignment of the target's (std/cstdarg,
    #2561: 24, 4 and 32 bytes), but holds one address on every target
    (docs/design/cstdio.md).
  - The NaN rules move from nan-oracle's `aarch64_candidate` into the
    description, and the probe gains a binary128 `long double` leg (lines
    `q`). Measured under qemu, three facts are new:
    - `default_payload_all_ones`: libgcc soft-fp's aarch64 default NaN
      has EVERY fraction bit set (`inf - inf` is 7fff ffff … ffff); the
      hardware formats' and x86's carry the quiet bit alone.
    - glibc's `long double` wrappers return the positive `NAN` constant
      for sqrt, log / log2 / log10, asin / acos, acosh / atanh, tgamma,
      fmod / remainder and pow domain errors, while log1p, remquo and
      sin / cos / tan of an infinity generate theirs
      (`libm_sqrt_nan_generated`, `libm_acosh_atanh_nan_generated`,
      `libm_fmod_remainder_nan_generated`, `libm_pow_nan_generated`;
      true everywhere on x86, measured). `dnan(false)` now builds the
      constant itself rather than the default NaN with its sign cleared.
    - nexttoward's two-NaN entry is its x's format's (nexttoward and
      nexttowardf are two functions): aarch64's double one returns y's
      NaN, its float one x's, both after the widening quiets x.
  - lrint / llrint / lround / llround out of range
    (`NanRules::libm_lrint_out_of_range`): `Indefinite` on x86 in every
    format but binary128; `Saturate` (a NaN 0) for aarch64's FPU formats;
    `SaturateBySign` for glibc's ldbl-128 code (x86 binary128 and
    aarch64 `long double`): a NaN by its sign, and a positive value that
    only ROUNDS to 2^63 wraps to LLONG_MIN. tools/quad-oracle.sh and
    tools/softmath-oracle.sh now compare the out-of-range results
    instead of skipping them; t6s5_lrint_out_of_range pins all three
    targets.
  - std/numbers spells libstdc++'s 37-digit constants: the 34 digits it
    had rounded 10 of the 13 wrongly in binary128. Each is checked
    against mpmath at binary128, x87, binary64 and binary32;
    t6s5_numbers_long_double pins them as exact hex literals.
- *The corpus.* 36 target-corpus files had no aarch64 branch; each now
  has one, read off the oracles (`T6(x86_64, i386, aarch64)` where
  aarch64 differs from x86_64's column: AAPCS64 bit-fields, binary128
  `long double`, unsigned `char` / `wchar_t`, `jmp_buf`). The x87 file
  keeps its x87 content for x86 and target_t6s5_binary128_long_double
  is its binary128 counterpart (aarch64's `long double`, x86's
  `_Float128`).
- *The aarch64 unit suite (S6's work, reported, not gated; no skip
  added).* `./cpplet-test --target=aarch64-unknown-linux-gnu --suite
  tests/unit`, STRICT: 4332 passed, 22 failed, 11 skipped. By cause:
  - 10 — a per-triple expectation chain with no aarch64 arm (`#error "no
    expectation for this target's …"`): seven layout tests keyed on the
    SysV i386 double / long long alignment, the two NaN-rule tests, and
    t7b_global_address_determinism (the executor's process image).
  - 4 — `*_diagnosed` goldens of the member-function-pointer traps whose
    numbers are the GENERIC form's (offset 16 vs ARM's 8; a forged
    `ptr` decoded differently). The trap is right; the text is per form.
  - 3 — tests of GNU `__float128`, which aarch64 has not (diagnosed, as
    g++ does): an aarch64 override, or `_Float128`.
  - 2 — a signed `char` / `wchar_t` assumed (int_signedness_cast,
    wide_character_constant_identity).
  - 1 — x87 padding: t7a_ub_long_double_padding_diagnosed (binary128 has
    no padding byte to read).
  - 1 — a dump golden that expands std/'s `CHAR_MIN` / `CHAR_MAX`
    (parser/structured_bindings_variants): a per-target golden.
  - 1 — a cpplet bug the target exposed: ambiguous_call_diagnosed's
    `three(long)` against `int` / `char` / `double` is not diagnosed when
    `char` is unsigned, and the same holds for `unsigned char` on every
    target (#2573).
- *Gates.*
  - Unit, STRICT, both runners: x86_64 4354/0/11, i386 4353/0/12.
  - The full std suite, STRICT (std/numbers changed): x86_64 1060/0/4,
    i386 1060/0/4.
  - tools/target-oracle.sh over the three triples: rc 0.
  - 21 mutants of the S5 facts, each killed, besides the four of the x87
    reading (8b7c3b3f).
  - Self-interpretation: the execute rung passes in 1178 s (S3: 1073
    s). The ladder, against 4818aea1 on one corpus: rc 0 on both,
    `concrete` 1 = 1, and `tools/ladder-judge.py` finds no function
    gaining a concrete Placeholder, no new site and no new body-less
    call.
  - callgrind against 4818aea1: the x87 bench 901.2 M → 905.3 M Ir
    (+0.46%), a binary64 / binary32 bench 982.1 M → 983.1 M (+0.10%).

**S4 + S5 review fixes.**
- *B1 — distinct template keys and literal types for the extended
  floating types (not yet full type identity).* `keyword_spelling` had no
  arm for the six extended keywords: each spelled `<kw>`, so
  `count<__float128>()` then `count<_Float128>()` shared a static and
  `half<_Float32>` ran its binary32 body on a later `half<_Float128>`'s
  value — a silent wrong answer S4 had made reachable. Every keyword now
  spells itself and the switch is exhaustive (no `default`, a value
  outside the enumeration throws). The audit, by `-Wswitch-enum` over
  every TU filtered to the floating enumerators, then by hand over the
  `== Float || == Double` chains:
  - one predicate, `semantics::is_floating_type_keyword`, now answers
    "is this a floating type" for `__is_floating_point`,
    `__is_arithmetic`, `__is_signed`,
    `__has_unique_object_representations`, overload ranking's
    `is_numeric_builtin` and compound-assignment arm, deduce's
    `denotes_arithmetic` and `<=>` category, and the defaulted `<=>`'s
    floating-member test;
  - the conversion-function name speller, the out-of-line head
    recogniser, `builtin_scalar_identity` (an identity per extended
    type) and the token dump name the six;
  - `standard_floating_rank` and validate_narrowing's rank are
    exhaustive over `FloatKind`;
  - a floating literal's type is its suffix's keyword (`1.0f32` is a
    `_Float32`), so overloads on the extended types resolve (#2571's
    repro passes; its `float + _Float32` subrank stays open there);
  - not changed, and why: the IR type arena keys a representation (a
    `_Float32` value IS binary32 — type identity is the front end's,
    above); [over.built]'s synthesised candidates list the standard
    three, so a class operand converting only to an extended type finds
    no built-in candidate (loud, not wrong).
  - target_t6s4_float_type_identity pins every pair: one static per
    type, `is_same`, each type's own overload, a body per type.
  - What this does NOT give: `target::FloatKind` has no `_Float32` /
    `_Float64` (#2571), so every place that maps a type through its KIND
    still identifies `_Float32` with `float` and `_Float64` with
    `double` — the arithmetic ladder (deduce.cpp
    `usual_arith_result_type` / `promoted_arith_type`: `-a`, `a + c`,
    `a * 2`, `cond ? a : c` are `float`, #2571), the IR type arena,
    handler matching (`catch (float)` catches a `_Float32`, #2600),
    overriding (`D::f(_Float32)` overrides `B::f(float)`, #2601) and
    `typeid` (#2602). Pre-existing on main, silent; the fix is a kind
    per extended type. FIXED by #2571: `FloatKind::Float32` /
    `Float64` (each target states them; `float` / `double`'s format and
    layout), `float_kind_of` names them, the rank algebra gives them
    `float` / `double`'s rank with the greater subrank, the overload
    ranking applies [over.ics.rank]/4.3 (overload_internal.h
    `kSubConvFloatingOtherRank`), and `TargetInfo::
    evaluation_float_kind` widens them under FLT_EVAL_METHOD as g++'s
    mode-based rule does; pinned by tree_interp/ext_float_{arith_type,
    catch,override,typeid}. `_Float32x` / `_Float64x` still have no
    keyword at all. Related gaps the re-review found:
    `numeric_limits` of the extended types is the primary template's
    zeros (#2603); a floating NON-TYPE template argument is keyed by
    value and format, not type, so `nt<1.0f>` and `nt<1.0>` share an
    instance and on aarch64 `nt<1.0L>` and `nt<1.0f128>` do (#2604,
    silent); a floating NTTP that is an expression is an unresolved call
    (#2605, loud).
- *B2 — binary16 / bfloat16 NaN rules measured.* nan-oracle.sh's probe
  gains an `h` / `b` leg (the four operators and the conversions to and
  from binary32) on every target that has the types. Measured:
  - aarch64: g++ widens each operand with FCVT, which quiets a
    signalling NaN, so of two NaNs the FIRST wins (`FirstNaN`, not the
    FPU's SignalingFirst the S5 copy guessed);
  - x86_64: SSE's first-NaN rule, but g++ hands `+` and `*` their
    operands swapped — the new fact
    `NanRules::commutative_operands_swapped` (false for every other
    format; a hardware-computed format must state false);
  - their <cmath> entries stay binary32's copies, marked UNREACHABLE:
    std/cmath has no binary16 / bfloat16 overloads (#2572 must measure
    them when it adds them).
- *B3 — the member-function pointer's form is explicit.* (A store of a
  pointer whose bytes name a code address at or above 2^63 traps at the
  STORE — "cannot be stored" — where g++ fails only at a call through it:
  undefined either way, and loud; kept.) The executor's `MemberPtr` read "low bit set = virtual", the GENERIC form's
  convention, so an ARM-form non-virtual pointer with an odd code
  address (`{ptr 1, adj 0}`) called vtable slot 0 (cpplet 7, g++
  SIGSEGV). The form is now the word's top bit (`MemberPtr::kVirtual`;
  `virtual_slot` / `function` build it), never inferred; an address no
  code space reaches is `kNoCode`, and a call through either traps
  "no function has the address". Five `*_diagnosed` member-pointer
  tests carry aarch64 overrides: there the same bytes are non-virtual
  pointers to no function (one of them, the destructor-slot test, had
  passed on aarch64 only because its bytes read as slot 0 — this bug).
  The aarch64 unit fallout is 18 now: the 22 above less the four
  member-pointer goldens.
- *S1 — lrint out of range gated.* The probe prints lrint / llrint /
  lround / llround of every operand and of six values past 2^63 in every
  format (`i` lines), and one that only rounds there in `long double`;
  t6s5_lrint_out_of_range and t6s5_numbers_long_double move into the
  target corpus (its cpplet leg runs every non-default triple).
- *S2 — nan payloads.* Measured with `-fno-builtin`, glibc's nan / nanf /
  nanl read the sequence as strtoull does, SATURATING at 64 bits for
  every format, binary128 included; a wider value seen in the review
  was g++ folding `nanl("literal")` itself at 128 bits — a compiler
  choice, not the library's. std/cmath's reader missed the saturation of
  a decimal that wraps to exactly 0 ("18446744073709551616" read 0); it
  now tests before the step. target_t6s5_nan_payload pins it (strings
  built at run time).
- *Filed, found by the review:* #2574 (`__builtin_{inf,nan,nans}{f,l}`
  are `double` literals; `signaling_NaN()` of `long double` and `float`
  is quiet), #2575 (`__builtin_bit_cast` from a class reference reads 0;
  `bit_cast<W>(long double)` refused), #2576 (`is_lock_free`), #2577
  (`hash<long double>`), #2578 (a cast floating array bound folds to 0),
  #2579 (`float f{1e39L}` undiagnosed).
- *S6, three more:* the std tests long_double_exact,
  long_double_transcendental and numbers/all_types_exact expect x87
  values under aarch64.
- *The re-review's nits.* target_t6s5_member_function_pointer_arm_odd_code
  follows the 42 / 50+ convention; the trap text for a Virtual-form
  offset outside the target's `ptrdiff_t` range names a negative one too
  (`{-8, 1}` on aarch64 said "above the target's largest `ptrdiff_t`").
- *Gates of the fixes.* Unit, STRICT, both runners: x86_64 4357/0/11,
  i386 4356/0/12; the full std suite, STRICT: 1060/0/4 on both;
  tools/target-oracle.sh over the three triples: rc 0 (the corpus 807
  compilations of 104 files and 2352 cpplet runs; nan-oracle 15226
  results on x86_64 and aarch64, 14426 on i386); seven new mutants,
  each killed (a colliding spelling, the literal identity, x86 binary16
  unswapped, aarch64 binary16 SignalingFirst, the low-bit virtual test,
  aarch64 lrint Indefinite, the old payload overflow test). The ladder
  against 4818aea1: `concrete` 1 = 1, ladder-judge finds no function
  gaining a Placeholder, no new site, no new body-less call; the execute
  rung passes in 1092 s. aarch64's
  unit suite (S6): 4338 passed, 18 failed after the destructor-slot
  override.

**S6 as landed: the corpora are green under aarch64.** Every failure
was fixed by its cause. Every new expectation was measured with
aarch64-linux-gnu-g++ 13 + glibc under qemu-aarch64; none was blessed
from cpplet's own output. Two real cpplet bugs were fixed. No skip was
added.

- *cpplet bugs the target exposed.*
  - #2573: the ambiguity pass ranked an arithmetic conversion with
    sign and numeric-family sub-bands that the picker's ladder does not
    have. So `three(long)` against `int` / `unsigned char` / `double`
    was not diagnosed. That shape was reached through aarch64's
    unsigned `char`, and by `unsigned char` on every target. The
    sub-bands are gone. ambiguous_call_unsigned_narrow_candidate_diagnosed
    pins it.
  - The review (t6-review7) found that the bands had hidden what the
    pass never modelled. With them gone, valid programs were refused
    as ambiguous:
    - overloads declared after the call, or in a later reopening of
      the namespace, were ranked;
    - ref-qualified and `volatile` member candidates were ranked.
  - The pass now ranks the picker's own set:
    - `lookup_visible_at`, then #682's `drop_declarations_after`. The
      latter moved to overload.h so both share one rule, and ADL adds
      nothing for fundamental-typed arguments.
    - It stands down on a set with a ref-qualified or `volatile` member,
      on `::f(x)`, and on an argument whose variable is declared later
      in its block (#2612).
  - Its numeric -> `bool` band went too. [over.ics.rank]/4.1 is
    pointer -> `bool` only, and g++ / clang reject `f(int)` / `f(bool)`
    with an `unsigned` argument. The picker keeps that band for argument
    shapes the pass does not type: #2611.
  - overload_boolean_conv had pinned the wrong reading and now pins the
    pointer rule.
  - The reviewer's batteries (2052 free + 2112 member calls, x86_64 and
    aarch64, cached g++ / clang verdicts) now match g++ in every case.
  - std/cmath gained FP_ILOGB0 / FP_ILOGBNAN, from the ilogb fact below
    (`__CPPLET_FP_ILOGB0__` / `__CPPLET_FP_ILOGBNAN__`).
  - ilogb of a zero / a NaN is a C-library fact:
    `NanRules::libm_ilogb_int_min`.
    - glibc's x86 code (x86_64 and i686, every format, `ilogbf128`
      included) returns INT_MIN for both.
    - Its generic bits/fp-logb.h, which aarch64 uses, returns -INT_MAX
      (FP_ILOGB0) and INT_MAX (FP_ILOGBNAN) in every format.
    - The soft engine had answered INT_MIN on every target.
    - target_t6s6_ilogb_sentinels pins it; each triple's g++ returns
      42 on it.
- *Per-triple chains with no aarch64 arm (10 unit tests).*
  - Seven layout tests take x86_64's LP64 column. One expectation is
    AAPCS64's own: `struct { char; unsigned : 0; char; }` is 8, not
    SysV's 5.
  - The two NaN-rule tests: aarch64's FPU answers as SSE does for the
    pairs tested; its default NaN is positive; long double is
    binary128.
  - t7b_global_address_determinism: aarch64 has the same data base as
    x86_64, 2^44.
- *`__float128` (3 unit tests).* aarch64 has no `__float128`. Each test
  gained an aarch64 arm that pins the same facts on `_Float128` and the
  binary128 `long double`:
  - two types of one format, literal precision and identity, the usual
    arithmetic conversions by subrank;
  - a binary128 class member;
  - binary128 -> `_Float128` / `double` / `float` conversions over NaN
    payloads, a tie, an overflow and denormals. There is no x87 there.
- *Plain `char` signedness (2 unit tests).* int_signedness_cast spells
  `signed char` for the signed narrowing it means, and its new check 6
  follows `__CHAR_UNSIGNED__`. wide_character_constant_identity's
  '\x80' is 128 or -128 by that same macro.
- *x87 values in std tests (7).* Each now keys on `__LDBL_MANT_DIG__`:
  - long_double_exact and the x87 parts of strtold_x87_exact,
    wcstod_exact, numbers/all_types_exact and random/real_type_precision
    get binary128 constants. The last one's distribution draws the
    type's own 113 bits (4 draws).
  - long_double_transcendental expects the correctly rounded binary128
    result (mpmath at 600 bits). glibc's ldbl-128 code agrees on 37 of
    the 41 shared values and is one ulp off on four near-halfway cases;
    the file names them.
  - glibc's aarch64 edge choices are pinned: the positive `NAN`
    constant for sqrt / acosh / pow domain errors, fmaxl of equal
    operands returning x, llround / llrint saturating by sign.
- *Per-target overrides (3), each measured:*
  - `t7a_ub_long_double_padding_diagnosed.aarch64-unknown-linux-gnu.{exit,expected}`:
    exit 42, no output. binary128 has no padding byte, so the aarch64
    arm reads all sixteen value bytes and does not trap. The harness
    refuses to bless a run that executes nothing, so the arm runs real
    checks.
  - `parser/structured_bindings_variants.aarch64-unknown-linux-gnu.expected`:
    the dump expands std/'s numeric_limits. Exactly 41 lines differ
    (char / wchar_t min and max, long double digits / digits10 /
    max_digits10 / epsilon), and each value matches aarch64 g++'s
    predefined macros.
  - `std/iostream/long_double_text.aarch64-unknown-linux-gnu.expected`:
    byte-identical (cmp) to libstdc++'s output for the program under
    qemu.
- *Gates.* Every unit / std run is STRICT (`CPPLET_UNTYPED_STRICT=1`).
  - Unit, cpplet-test and run-unit.sh, on ee02a298: x86_64 4385/0/11,
    i386 4384/0/12, aarch64 4385/0/11.
  - The full std suite, both runners, on 82ad6e15 (src/ and std/ are
    unchanged since): 1062/0/4 on each target.
  - The harness self-test and tools/target-oracle.sh: rc 0.
  - The ladder against af552848: `concrete` 18 = 18. ladder-judge finds
    no function gaining a Placeholder, no new site and no new body-less
    call.
  - The self-interp sweep: 213 TUs ALL clean.
    named_character_table_data.cpp timed out and, re-run alone, is
    clean in 62 s.
  - The execute rung passed (1179 s) on 18f8c520. It was not re-run
    after the review fixes, which change only the ambiguity pass, the
    target macros and std/cmath.
- *Rebase onto main b1eaf649 and review8.* The rebase had no conflicts. It needed one golden change:
  `structured_bindings_variants`' aarch64 override now carries #1681's
  `<compare>` lines, the same change the default golden received.
  - #2283 (5e920bc4) and S6 both change overload ranking. The two rules
    never judge the same call: 2464 constructor-argument combinations
    give the same answer before and after S6.
  - The reviewer found a false "ambiguous" that S6 introduced. The
    ambiguity pass runs before `instantiate_all`. It typed an argument
    name from an outer variable when the name was really a member of a
    template base. `struct D : B<int> { D() : v(f(x)) {} };`, with a
    global `long x` and `f(int)` / `f(unsigned)`, was refused.
  - The fix (45e33d9b): the pass types an argument name only where lookup
    can read every class scope it crosses. A template base can supply the
    name unless the pattern of its primary and of every explicit or
    partial specialization lacks the name, and their bases recursively
    lack it too. A lambda outside any block is followed to the class it
    was written in.
  - After four rounds the reviewer judged it LANDABLE. The tests are
    `ambiguous_call_template_base_member_arg` (6 shapes, 42 as clang)
    and `ambiguous_call_readable_base_diagnosed` (3 errors, the same
    positions as clang).
  - Filed from the review: #2639 (an out-of-class static data member's
    initializer does not look names up in its class) and #2640 (a call
    to a member of an undefined specialization resolves to the enclosing
    function; this is the corpus' one old hang).
- *Gates on 45e33d9b over b1eaf649.* Every unit and std run is STRICT.
  - Unit, both runners: x86_64, i386 and aarch64 4419/0/10 each.
  - std: 1066/0/5 on each target.
  - The self-test and tools/target-oracle.sh: rc 0.
  - The review7 batteries: 4165/4165 cases agree with g++ on x86_64 and
    aarch64.
  - The corpus A/B against main: no regression.
  - The self-interp sweep: 213/214 clean. named_character_table_data.cpp
    timed out and, re-run alone, is clean in 37 s.
  - All seven rungs, driver included: rc 42.
  - ladder-judge against the b1eaf649 ladder: 0 functions gaining, 0 new
    sites.
- *Left for S7:* the CI matrix entry for aarch64.

**S7 as landed: aarch64 in CI.** The workflows run aarch64 the way they run
i386.
- ci.yml, on every push: `./cpplet-test --target=aarch64-unknown-linux-gnu
  --suite tests/unit` and `CPPLET_TARGET=aarch64-unknown-linux-gnu`
  tests/run-unit.sh. The job's timeout goes from 50 to 70 minutes.
- nightly-std.yml: the same two runners over tests/std. The timeout stays
  240 minutes.
- Every step runs with `CPPLET_UNTYPED_STRICT=1`. None of them needs a
  cross toolchain, because the expectations were measured once (S6). The
  aarch64 g++ and qemu-user the oracle step already installs check the
  target description and the corpus leg, as before.
- GitHub Actions was unavailable when S7 landed (billing), so the four
  steps were run by hand on Linux at b1eaf649 + S6, pinned to 4 cores
  (`taskset`, the hosted runner's width), with these exact command lines:

  | step | result | seconds |
  |---|---|---|
  | unit, cpplet-test, aarch64 | 4419/0/10 | 158 |
  | unit, run-unit.sh, aarch64 | 4419/0/10 | 196 |
  | std, cpplet-test, aarch64 | 1066/0/5 | 400 |
  | std, run-std.sh, aarch64 | 1066/0/5 | 382 |

  The x86_64 unit step under the same pinning took 158 s. Every run
  reports its per-target overrides as passing: 8 in unit, 1 in std.
- The first run of the workflows once billing is restored is the
  confirmation still owed.
