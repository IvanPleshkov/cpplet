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
- ❌ **Raw string literals** `R"delim(...)delim"` (and `LR`, `u8R`, `uR`, `UR`)
- ❌ **Digraphs**: `<:` `:>` `<%` `%>` `%:` `%:%:`
- ❌ User-defined literal suffixes — deferred (see phase 7)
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

**Missing**
- ❌ **Variadic macros**: `__VA_ARGS__`, `__VA_OPT__`
- ❌ **`#line`** — silently skipped
- ❌ **`#error`** — silently skipped (no diagnostic emitted)
- ❌ **`#warning`** (C++23) — silently skipped
- ❌ **`#pragma`** — silently skipped; **`_Pragma`** operator — not
  implemented
- ❌ **`__has_include`**, **`__has_cpp_attribute`**, `__has_embed`
- ❌ **Predefined macros**: `__LINE__`, `__FILE__`, `__cplusplus`, `__DATE__`,
  `__TIME__`, `__STDC_HOSTED__`, all `__cpp_*` feature-test macros
- ❌ Computed includes (`#include MACRO_NAME`) — explicitly unsupported
- ❌ Modules: `module` / `import` / `export`
- ❌ Diagnostics infrastructure — most ill-formed inputs are silently
  dropped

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

**Missing**
- ❌ **Greedy hex escape** — `\xABCD` should yield a single value `0xABCD`;
  we truncate to `\xAB` + literal `CD`. Workaround: use the C++23
  delimited form `\x{ABCD}`.
- ❌ **Wide-character conversion** — `L"..."` should produce `wchar_t`
  units; we currently keep raw byte sequences

---

## Phase 6 — String Literal Concatenation

`src/lexer/string_literal_concatenator.cpp`

References:
- [string_literal](https://en.cppreference.com/w/cpp/language/string_literal)

**Implemented**
- ✅ Adjacent `StringLiteral` tokens are merged into one
- ✅ The first literal's encoding prefix is kept

**Missing**
- ❌ **Prefix compatibility checks**: mixing prefixes such as `L"a" u"b"`
  is ill-formed per the standard; we silently merge them
- ❌ Widening rules when mixing unprefixed and prefixed literals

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
- ❌ Digraphs (covered above under phase 3)

**Missing literal features**
- ❌ **User-defined literal suffixes** (`123_km`, `"abc"_s`)
- ❌ **C++23 integer suffixes**: `z` / `Z` (`std::size_t`)
- ❌ **C++23 floating suffixes**: `f16` / `f32` / `f64` / `f128` / `bf16`
- 🟡 The exact C++ integer type implied by magnitude + suffix per
  [conv.lit] is left to the parser/semantics; we only carry `magnitude`,
  `is_unsigned`, and a `Width` hint from the suffix

---

## Real-world Impact (priority order)

What real C++ code will hit first, in roughly decreasing severity. Items
marked done are already in the codebase; the rest are listed in the order
we will likely want to tackle them.

1. **Variadic macros** (`__VA_ARGS__`, `__VA_OPT__`) — every non-trivial
   header uses them. This is the single biggest gap.
2. **`__has_include` / `__has_cpp_attribute`** — pervasive in modern
   standard-library and feature-detection code.
3. **Predefined macros** (`__LINE__`, `__FILE__`, `__cplusplus`, `__DATE__`,
   `__TIME__`, and the `__cpp_*` family) — assertions and feature
   detection rely on them.
4. **Raw string literals** `R"(...)"` — uncommon in production headers,
   common in test fixtures, embedded SQL/HTML, multi-line strings.
5. **`#error`** with diagnostic emission — important for proper error
   reporting flow during preprocessing.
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

Safe to defer indefinitely for our subset:
- Digraphs (`<:`, `:>`, `<%`, `%>`, `%:`, `%:%:` — essentially unused)
- Full Unicode database for `\N{NAME}` — we ship a curated ~5,500-name
  subset (~98 KiB blob); the full UCD has 40K+ names that would add
  hundreds of KiB more for minimal practical benefit
- Trigraphs (removed in C++17, N/A)
- C++23 float suffixes (`f16`, `f32`, `f64`, `f128`, `bf16`)
- C++23 integer suffix (`z` / `Z`)
- User-defined literal suffixes (`123_km`, `"abc"_s`)
- Strict wide-character set conversion for `L"..."` (we stay on UTF-8
  bytes throughout)
- `#line` (no debug-info infrastructure yet)
- Strict placemarker semantics for `##` (simplified version is in place)
- Prefix-mixing checks in phase 6 (mixed-prefix concat silently allowed)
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

1. Variadic macros (audit our own code to see whether we use them)
2. `__VA_ARGS__` / `__VA_OPT__`
3. `static_assert` as a keyword
4. Predefined macros — at least `__LINE__` and `__FILE__`
5. Possibly `<=>` (if we adopt C++20)

Everything else can wait until after the compiler self-hosts.
