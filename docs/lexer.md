# Lexer Coverage Audit

This document audits the cpplet lexer pipeline against the C++ standard
(referencing [cppreference.com](https://en.cppreference.com/)) so we know what
is covered and what is still missing.

The pipeline implements all 9 standard translation phases relevant to lexing
plus the preprocessor; it is organised in seven module groups:

```
bytes
  ↓ SourceCharacterMapper        (phase 1)
source characters
  ↓ LineSplicer                  (phase 2)
spliced source
  ↓ PreprocessingTokenLexer      (phase 3)
PreprocessingToken[]
  ↓ Preprocessor                 (phase 4)
PreprocessedToken[]
  ↓ LiteralEscapeResolver        (phase 5)
PreprocessedToken[]
  ↓ StringLiteralConcatenator    (phase 6)
PreprocessedToken[]
  ↓ TokenLexer                   (phase 7)
Token[]
  ↓
parser
```

References:
- [translation_phases](https://en.cppreference.com/w/cpp/language/translation_phases)

**Legend**:
- ✅ implemented per the standard
- 🟡 partially implemented / simplified (deviation from the standard, but
  works for common cases)
- ❌ not implemented
- ➖ not applicable (e.g. removed from the standard before our target
  version)

---

## Phase 1 — Source Character Mapping

`src/lexer/source_character_mapper.cpp`

**Implemented**
- ✅ End-of-line normalisation (CRLF / CR → LF)
- ✅ UTF-8 BOM stripping at the start of the file

**Design decision — UTF-8 only**
- ➖ Source-character-set ↔ execution-character-set conversion is **not
  implemented by design**. We require the source to be UTF-8 (or pure ASCII
  subset), and the execution character set is also UTF-8 — the case for
  our WASM target and for virtually all modern code. Legacy encodings
  (Windows-1252, Shift-JIS, etc.) are not supported.
- ➖ Trigraphs (`??=` etc). N/A — removed in C++17.

Raw-UTF-8 and UCN handling for identifiers is implemented in phase 3;
see the next section.

---

## Phase 2 — Line Splicing

`src/lexer/line_splicer.cpp`

**Implemented**
- ✅ `\` followed by `\n` is deleted (standard splice).
- ✅ C++23: horizontal whitespace (spaces / tabs) permitted between `\`
  and `\n`.
- ✅ C++23: a final `\n` is appended if a non-empty translation unit did
  not end in one.

---

## Phase 3 — Preprocessing Tokens

`src/lexer/preprocessing_token_lexer.cpp`

References:
- [comments](https://en.cppreference.com/w/cpp/comment)
- [identifiers](https://en.cppreference.com/w/cpp/language/identifiers)
- [string_literal](https://en.cppreference.com/w/cpp/language/string_literal)

**Implemented**
- ✅ ASCII identifiers (`alpha|_` start, `alnum|_` continue)
- ✅ pp-numbers per [lex.ppnumber]: digit-or-`.digit` start; continue with
  digit, letter, `.`, `'digit`, `'nondigit`, `e±`, `E±`, `p±`, `P±`
- ✅ String literals `"..."` with prefixes `L`, `u`, `u8`, `U`; escape
  sequences kept opaquely (`\"` doesn't terminate)
- ✅ Character literals `'...'` with the same prefixes
- ✅ Header names `<...>` / `"..."` recognised only inside a `#include`
  directive (context-sensitive state machine)
- ✅ Comments `//` and `/* */` (multi-line block comments)
- ✅ Full single-character / multi-character punctuator table (~50, longest
  match)
- ✅ Significant newline tokens
- ✅ Flags `at_line_start` and `has_leading_space` on every token
- ✅ Unterminated literals and unterminated block comments → `Invalid`
- 🟡 Universal-character-names in identifiers: `\uHHHH` (4 hex) and
  `\UHHHHHHHH` (8 hex) are accepted as part of identifier lexemes (both
  at the start and as continuation). The UCN is kept verbatim in the
  lexeme.
- 🟡 Raw-UTF-8 (non-ASCII bytes) in identifiers: any valid UTF-8
  multi-byte sequence (2-4 bytes, lead `0xC2-0xF4` with valid
  continuation bytes) is accepted as part of an identifier, both at the
  start and as continuation. We do NOT validate per-Unicode-class
  identifier rules from [lex.name] — we accept any valid UTF-8 sequence,
  which is more permissive than the standard. We also do NOT normalise
  UCN-form vs raw-UTF-8 form, so `café` and `café` are distinct
  identifiers (the lexemes are different byte sequences).

**Missing**
- ✅ **Raw string literals** `R"delim(...)delim"` and the prefixed forms
  `LR`/`u8R`/`uR`/`UR`. The pp-lexer scans the delimited body without
  interpreting escape sequences; phase 5 copies the content verbatim and
  re-encodes per element width (so `LR"(café)"` yields four `wchar_t`
  units). The result is normalised to a non-raw lexeme (`L"café"`) so the
  later phases need no special-case logic. Limitation: phase 2 (line
  splicing) does not currently exempt raw-string regions, so `\<newline>`
  *inside* a raw string is spliced out — the standard requires it to be
  preserved. This is a rare construct (newlines need no escaping in raw
  strings) and is acceptable until we revisit phase 2.
- ✅ **Digraphs**: `<:`, `:>`, `<%`, `%>`, `%:`, `%:%:` are recognised by
  the pp-lexer and rewritten in-place to their canonical spellings (`[`,
  `]`, `{`, `}`, `#`, `##`), so later phases never see a digraph form.
  The `<::X` disambiguation from [lex.pptoken]/3.2 is honoured: `<` is
  emitted standalone when the subsequent character is neither `:` nor `>`
  (so `vector<::std::string>` still parses).
- ✅ User-defined literal suffixes — pp-lexer now consumes a trailing
  identifier as part of a string/character pp-token (`"hi"_s`); pp-numbers
  already absorb their suffix. Resolution into the payload happens in
  phase 7.
- 🟡 Column counting in SourceLocation is byte-based, not Unicode-character
  based. Diagnostics with multi-byte identifiers may show shifted columns.

---

## Phase 4 — Preprocessor

`src/preprocessor/preprocessor.cpp`, `src/preprocessor/expression_evaluator.cpp`

References:
- [preprocessor](https://en.cppreference.com/w/cpp/preprocessor)
- [replace](https://en.cppreference.com/w/cpp/preprocessor/replace)
- [conditional](https://en.cppreference.com/w/cpp/preprocessor/conditional)

**Implemented**
- ✅ `#define` — object-like AND function-like
- ✅ `#undef`
- ✅ `#include "..."` / `<...>` via `VirtualFileSystem`; included files
  re-enter phases 1-4 recursively
- ✅ `#if` / `#elif` / `#else` / `#endif` with constant integer expressions
  (full operator precedence: ternary, logical, comparison, shift,
  arithmetic, bitwise, unary)
- ✅ `#ifdef` / `#ifndef`
- ✅ C++23: `#elifdef` / `#elifndef` (shorthand for `#elif defined(...)` /
  `#elif !defined(...)`)
- ✅ `defined NAME` and `defined(NAME)` (no macro expansion of the operand)
- ✅ Macro expansion with **rescan + blue paint** (proper hide-set semantics
  per [cpp.rescan])
- ✅ **Argument pre-expansion** with the "do not pre-expand arguments used
  with `#` or `##`" rule per [cpp.subst]
- ✅ **`#` (stringify)** — emits a `StringLiteral`; `\` and `"` inside
  string / character literals get escaped
- 🟡 **`##` (paste)** — chained left-to-right; **simplified** placemarker
  handling (an empty operand drops the neighbouring `##`). Standard
  placemarker semantics not fully implemented.
- ✅ Include cycle protection via `kMaxIncludeDepth = 200`

- ✅ **Variadic macros**: parameter list may end with `...` (`#define M(a,
  ...)` or `#define M(...)`); `__VA_ARGS__` expands to the comma-joined
  variadic arguments (raw form when adjacent to `#` or `##`, pre-expanded
  otherwise). C++20 `__VA_OPT__(content)` is supported as a pre-pass that
  replaces the construct with `content` when the variadic args contain at
  least one pp-token, and with nothing otherwise. GCC's legacy
  `, ##__VA_ARGS__` extension is also honoured: an empty `__VA_ARGS__`
  swallows the preceding comma, and a non-empty one suppresses the paste
  (so the leading punctuation is preserved).

**Missing**
- ✅ **`#line N`** / **`#line N "file"`** — adjusts `__LINE__` (via a
  per-source offset) and optionally `__FILE__` (override stored in
  `synthetic_lexeme_storage_`). Affects only the *current* source; an
  `#include` opens a new source with its own (zero) offset.
  Pp-tokens-arg form (`#line MACRO`) is not yet macro-expanded.
- ✅ **`#error message`** — emits an Error diagnostic with the raw
  directive text (no macro expansion); the build fails but processing
  continues so later errors are still reported.
- ✅ **`#warning message`** (C++23) — emits a Warning diagnostic; doesn't
  affect the exit code. Both directives respect conditional inclusion
  (silenced inside `#if 0` and friends).
- 🟡 **`#pragma`** and **`_Pragma(...)`**: `#pragma once` is honoured
  (paths are tracked in a `pragma_once_paths_` set; subsequent `#include`
  resolutions of the same canonical path are silently skipped). The
  `_Pragma("text")` operator is recognised at macro-expansion time (so
  macros like `#define ONCE _Pragma("once")` work); its argument is
  destringified per [cpp.pragma.op]/3 (`\\`→`\`, `\"`→`"`) and dispatched
  to the same pragma logic. Other pragma bodies are silently dropped.
- ✅ **`__has_include(...)`** — accepted inside `#if`/`#elif`. Both
  `"..."` and `<...>` forms resolve through the same VFS path used by
  `#include`; returns 1 if findable, 0 otherwise. Arguments are NOT
  macro-expanded (matches the standard).
- ✅ **`__has_cpp_attribute(name)`** — accepted inside `#if`/`#elif`. The
  argument may be a bare identifier (`nodiscard`) or scoped
  (`gnu::pure`). Standard attributes return the version from
  [tab:cpp.attr] (`nodiscard` → `201907L`, etc.); vendor-scoped names
  return 0 until we add per-vendor entries.
- 🟡 **`__has_embed(...)`** (C++26): returns `__STDC_EMBED_NOT_FOUND__` (0),
  `__STDC_EMBED_FOUND__` (1), or `__STDC_EMBED_EMPTY__` (2) based on
  `resolve_include` plus a `.contents.empty()` check. The
  `embed-parameter-seq` is silently ignored, so `limit(0)` won't yet
  downgrade FOUND to EMPTY.
- 🟡 **`#embed`** (C++26): reads the named resource via the VFS and emits
  its bytes as comma-separated `PreprocessingNumber` tokens directly into
  the preprocessed stream (so `unsigned char d[] = { #embed "f.bin" };`
  works for typical uses). Computed form (`#embed MY_MACRO`) is also
  supported — the directive line is macro-expanded and the header form
  is parsed at the start of the expansion. The `embed-parameter-seq`
  (`limit`, `prefix`, `suffix`, `if_empty`) is parsed but ignored.
- 🟡 **Predefined macros** — implemented:
  - Location-sensitive: `__LINE__` (use-site line, expands to a pp-number)
    and `__FILE__` (canonical path as a string literal); both also report
    true under `defined(...)`.
  - Constants: `__cplusplus` = `202302L`, `__STDC_HOSTED__` = `1`,
    `__STDC__` = `1`, `__STDCPP_DEFAULT_NEW_ALIGNMENT__` = `16`,
    `__DATE__` / `__TIME__` are the build clock formatted per
    `[cpp.predefined]` (non-reproducible — a SOURCE_DATE_EPOCH-style
    override can be added later).
  - Not yet defined: the `__cpp_*` feature-test macros. We deliberately
    skip them until the parser can claim the matching feature support;
    library code falls back to non-feature paths in their absence.
- ✅ **Computed includes**: when the token after `#include` is not a
  `HeaderName`, the rest of the directive line is macro-expanded and the
  result must form either a `StringLiteral` (`"..."`) or a `<...>`
  sequence. Angled-form lexemes are reconstructed by concatenating the
  inner tokens without spaces (sufficient for normal header paths).
- ❌ Modules: `module` / `import` / `export`
- ✅ Diagnostics infrastructure — `Diagnostics` class
  ([src/diagnostics/diagnostics.h](../src/diagnostics/diagnostics.h))
  with severity levels Note/Warning/Error/Fatal, locations
  ({file, line, column}), Clang/GCC-style emission to stderr at end of
  each entry point. `Compiler` owns the sink and threads it through the
  preprocessor and lexer phases 3, 5, 6, and 7. Wired diagnostics:
  - **Preprocessor**: `#include`/`#embed` not found,
    `#define`/`#undef` missing name, malformed macro parameter lists,
    `#line` without a number,
    `#elif`/`#elifdef`/`#else`/`#endif` without matching `#if`,
    `#elif` after `#else`, duplicate `#else`, unknown directive,
    `#error`, `#warning`.
  - **Phase 3 (pp-lexer)**: stray byte, unterminated string / char /
    raw-string literal, unterminated header-name, unterminated block
    comment.
  - **Phase 5 (escape resolver)**: unknown escape `\q`; malformed
    `\u` / `\U` / `\u{}` / `\x{}` / `\o{}` / `\N{}`; unknown
    `\N{NAME}` (warning).
  - **Phase 6 (concat)**: mismatched encoding prefixes or ud-suffixes
    in adjacent string literals.
  - **Phase 7 (token_lexer)**: invalid numeric / string / character
    literal; unknown punctuator.

  Caveat: phases 5+ operate on the post-preprocessor stream where each
  token only carries `SourceLocation` (line/column) — no per-token
  file identity. Diagnostics from those phases attribute the file to
  the main compilation unit even when the literal originated from an
  included header. A SourceManager-style file index would fix this.

---

## Phase 5 — Escape Sequence Resolution

`src/lexer/literal_escape_resolver.cpp`

References:
- [escape](https://en.cppreference.com/w/cpp/language/escape)

**Implemented**
- ✅ Simple escapes: `\n` `\t` `\r` `\\` `\'` `\"` `\a` `\b` `\f` `\v` `\?`
- 🟡 Hex `\xHH` — **limited to 2 digits** (standard says unlimited; use the
  C++23 delimited form `\x{...}` for longer values)
- ✅ Octal `\NNN` — 1 to 3 digits (correct)
- ✅ UCN in literals: `\uHHHH` (4 hex) and `\UHHHHHHHH` (8 hex) are decoded
  into UTF-8 byte sequences. Surrogates (D800-DFFF) and out-of-range code
  points (>0x10FFFF) are replaced with U+FFFD (`�`).
- ✅ C++23 delimited escapes: `\x{H...}`, `\o{O...}`, `\u{H...}` with
  arbitrary digit count. `\x{}` and `\o{}` emit the low byte of the
  parsed value (values >0xFF are truncated for byte-typed literals);
  `\u{}` UTF-8-encodes the code point with the same surrogate / range
  rules as `\u` / `\U`.
- 🟡 C++23 named Unicode escapes `\N{NAME}` — supported with a curated
  subset of ~5,500 commonly hand-written Unicode names (Latin diacritics,
  Greek, Cyrillic, Math operators, Currency, Arrows, Punctuation, Box
  drawings, common emoji). Names match the canonical Unicode Character
  Database spelling, case-sensitive. Unknown names yield U+FFFD. The
  table is encoded as a path-compressed (radix) trie in a ~98 KiB
  constexpr byte blob in `src/lexer/named_character_table_data.cpp`,
  auto-generated by `tools/unicode/generate_named_chars.py` from
  `tools/unicode/curated_names.txt`. Shipping the full UCD (40K+ names)
  would add hundreds of KiB more for marginal practical benefit.
- 🟡 Unknown escape → the character is emitted as-is (UB pre-C++23,
  conditionally supported in C++23)

- ✅ **Greedy hex escape** — `\xABCD` is one escape with value `0xABCD`,
  not `\xAB` followed by literal `CD`. Oversized values for byte literals
  are truncated to the low byte (matching `\x{H...}`).

- ✅ **Wide-character / Unicode literal encoding** — `u"..."`, `U"..."`,
  `L"..."` and their character-literal counterparts produce content
  encoded as code units of the correct width:
  `u` → UTF-16 LE (`char16_t`, surrogate pairs for supplementary planes),
  `U` → UTF-32 LE (`char32_t`), `L` → UTF-32 LE (`wchar_t`, width 4 — our
  choice; WASM has no native `wchar_t`).
  UTF-8 source characters are decoded into code points then re-encoded
  at the target width. Numeric escapes (`\x`, `\o`, octal) write the
  parsed value into `width` bytes little-endian; UCN escapes
  (`\u`, `\U`, `\u{}`, `\N{}`) write the code point via the same UTF-X
  encoder as content characters.

---

## Phase 6 — String Literal Concatenation

`src/lexer/string_literal_concatenator.cpp`

References:
- [string_literal](https://en.cppreference.com/w/cpp/language/string_literal)

**Implemented**
- ✅ Adjacent `StringLiteral` tokens are merged into one
- ✅ Common encoding prefix per [lex.string]/13: equal prefixes pass
  through, an unprefixed piece adopts the other's prefix
- ✅ Width-aware re-encoding when concatenating `""` with `u""`/`U""`/`L""`:
  each piece's content is decoded at its own width and re-encoded at the
  common width
- 🟡 Mismatched non-empty prefixes (`u"a" U"b"`): ill-formed per the
  standard. We currently keep the first prefix and re-encode the rest
  best-effort instead of emitting a diagnostic — the diagnostic system
  is not yet in place

---

## Phase 7 — Final Tokenisation

`src/lexer/token_lexer.cpp`, `src/lexer/token.h`

References:
- [keyword](https://en.cppreference.com/w/cpp/keyword)
- [integer_literal](https://en.cppreference.com/w/cpp/language/integer_literal)
- [floating_literal](https://en.cppreference.com/w/cpp/language/floating_literal)
- [operator_alternative](https://en.cppreference.com/w/cpp/language/operator_alternative)
- [user_literal](https://en.cppreference.com/w/cpp/language/user_literal)

**Implemented**
- ✅ Keyword resolution with ~80 keywords covering C++98 through C++26,
  including all reserved keywords through C++20 modules / concepts /
  coroutines and the C++26 `contract_assert`. The four "identifiers with
  special meaning" (`final`, `override`, `import`, `module`) are
  deliberately kept as plain identifiers per the standard — they are
  context-sensitive and will be resolved by the parser.
- ✅ **Alternative tokens** (`and`, `or`, `not`, `bitand`, `bitor`, `xor`,
  `compl`, `and_eq`, `or_eq`, `xor_eq`, `not_eq`) are mapped to their
  punctuator equivalents per [lex.digraph]
- ✅ Punctuator → `PunctuatorId` enum (including `<=>` spaceship, C++20)
- ✅ **Integer literal parser**: dec / hex (`0x`) / oct (leading-`0`) / bin
  (`0b`), digit separators `'`, suffix combinations `U`/`L`/`LL`
- ✅ `uint64_t` overflow detection → `Invalid`
- ✅ **Floating literal parser** (decimal and **hex floats** like
  `0x1.8p+3`) via `std::strtod`, suffixes `F` / `L`
- ✅ String / character literal payload extraction: encoding prefix
  stripped into `LiteralPrefix` enum, content kept as a `string_view`

**Missing keywords**
- ➖ `final`, `override`, `import`, `module` — NOT reserved keywords per
  the standard, they are "identifiers with special meaning" and remain
  plain `Identifier` tokens; the parser will resolve them by context.

**Missing punctuators**
- ➖ Digraphs are handled at phase 3 (canonicalised before reaching phase 7)

- ✅ **C++23 integer suffix `z`/`Z`** — produces `IntegerValue::Width::SizeT`;
  paired with `U`/`u` it means `std::size_t`, otherwise `std::ptrdiff_t`.
  Combining `z` with `l`/`ll` is rejected.
- ✅ **C++23 floating suffixes** `f16`/`f32`/`f64`/`f128`/`bf16` (and their
  uppercase forms) produce `FloatingValue::Width::Float16` etc. Suffixes
  containing digits are matched longest-first against the lexeme tail so
  the exponent body (e.g. `0x1.8p+3f16`, `1e10f32`) is not mistaken for
  part of the suffix.

- ✅ **User-defined literal suffixes** (`123_km`, `1.5_m`, `"abc"_s`,
  `'x'_id`) — the standard numeric/encoding suffix is parsed first and
  any remaining identifier becomes `ud_suffix` on the token payload
  (`IntegerValue`, `FloatingValue`, `LiteralContent`). Both `_`-prefixed
  (user) and STL-reserved (no underscore) suffixes are accepted at the
  lexer level; the "reserved suffix" rule from [lex.ext]/3 belongs to
  the future diagnostic system.

**Missing literal features**
- 🟡 The exact C++ integer type implied by magnitude + suffix per
  [conv.lit] is left to the parser/semantics; we only carry `magnitude`,
  `is_unsigned`, and a `Width` hint from the suffix

---

## Real-world Impact (priority order)

What real C++ code will hit first, in roughly decreasing severity. Items
marked done are already in the codebase; the rest are listed in the order
we will likely want to tackle them.

1. ✅ **Variadic macros** (`__VA_ARGS__`, `__VA_OPT__`, GCC `, ##__VA_ARGS__`).
2. ✅ **`__has_include` / `__has_cpp_attribute`** — implemented as
   pre-expansion substitutions in the `#if`/`#elif` expression evaluator.
3. 🟡 **Predefined macros**: location-sensitive (`__LINE__`, `__FILE__`)
   and constants (`__cplusplus`, `__DATE__`, `__TIME__`, `__STDC_HOSTED__`,
   `__STDC__`, `__STDCPP_DEFAULT_NEW_ALIGNMENT__`) implemented; `__cpp_*`
   feature-test family pending parser readiness.
4. ✅ **Raw string literals** `R"(...)"` — implemented (phase 3 + phase 5);
   the phase-2 splice exemption is the only remaining gap.
5. ✅ **`#error` / `#warning`** with diagnostic emission.
6. **Modules** (`module` / `import` / `export` directives in phase 4) —
   only required if we want to consume C++20 modules; module-aware code
   bases still rare in 2026.

Already done (recent work):
- ✅ Universal-character names in string literals (`\uXXXX`, `\UXXXXXXXX`)
- ✅ Universal-character names in identifiers
- ✅ Raw UTF-8 in identifiers (`café`, `数値`, `π`)
- ✅ `<=>` spaceship operator (C++20)
- ✅ C++20 keywords: `concept`, `consteval`, `constinit`, `co_await`,
  `co_return`, `co_yield`, `requires`, `export`
- ✅ C++11 keyword `static_assert` and the asm/register keywords
- ✅ C++23 line-splice: horizontal whitespace allowed between `\` and `\n`;
  missing trailing newline auto-appended
- ✅ C++23 conditional directives: `#elifdef`, `#elifndef`
- ✅ C++23 delimited escape sequences in literals: `\x{...}`, `\o{...}`,
  `\u{...}`
- 🟡 C++23 named Unicode escape `\N{NAME}` with a curated ~5,500-entry
  radix-trie (~98 KiB embedded blob)
- ✅ C++23 integer suffix `z`/`Z` (`std::ptrdiff_t`/`std::size_t`)
- ✅ C++23 floating suffixes `f16`/`f32`/`f64`/`f128`/`bf16` (fixed-width
  and bfloat extended floating types)
- ✅ Width-correct encoding for `u""`/`U""`/`L""` and their character
  counterparts: UTF-16 LE, UTF-32 LE (wchar_t width = 4), with surrogate
  pairs for supplementary plane code points
- ✅ User-defined literal suffixes (`123_km`, `1.5_m`, `"abc"_s`, `'x'_id`)
  — full lexer support, payload carries the suffix string
- ✅ Digraphs (`<:`, `:>`, `<%`, `%>`, `%:`, `%:%:`) with the `<::X`
  disambiguation rule

Safe to defer indefinitely for our subset:
- Full Unicode database for `\N{NAME}` — we ship a curated ~5,500-name
  subset (~98 KiB blob); the full UCD has 40K+ names that would add
  hundreds of KiB more for minimal practical benefit
- Trigraphs (removed in C++17, N/A)
- Strict wide-character set conversion for `L"..."` (we stay on UTF-8
  bytes throughout)
- Strict placemarker semantics for `##` (simplified version is in place)
- Strict diagnostic for ill-formed mixed-width concat in phase 6
  (`u"a" U"b"`): currently we keep the first piece's prefix and
  best-effort re-encode the rest, rather than emitting an error
- Per-Unicode-class validation of identifier characters per `[lex.name]`
  (we accept any valid UTF-8 sequence, which is more permissive than the
  standard but never less)
- Unicode-aware column counting (currently byte-based — diagnostics on
  lines containing multi-byte characters may show shifted column numbers)

---

## Architectural Follow-ups

Beyond feature gaps, these simplifications will eventually bite:

- **Diagnostics infrastructure** — most malformed inputs currently fall
  through to `Invalid`. We need a centralised error sink with source
  locations and severity.
- **Source manager** — locations are `offset / line / column` in the
  *spliced* source, not the original. After phase 2 splices a backslash-
  newline pair, columns shift. For error messages that match the original
  file we need a mapper.
- **Memory ownership** — token `string_view` lexemes point into several
  different storages (source spliced buffer, phase 5/6 `deque<string>`,
  phase 4 synthetic-lexeme `deque<string>`). Today this works because all
  of them live on the `Compiler` stack frame for the duration of a single
  invocation. As soon as the parser wants to hold tokens longer-lived,
  we'll need a SourceManager-style pool.

---

## Self-host Minimum

To get cpplet compiling itself, the minimum set of additions, in priority
order:

1. ✅ Variadic macros / `__VA_ARGS__` / `__VA_OPT__`
2. ✅ `static_assert` keyword
3. ✅ `<=>` (C++20)
4. ✅ Predefined macros (`__LINE__`, `__FILE__`, `__cplusplus`, etc.)

Everything else can wait until after the compiler self-hosts.
