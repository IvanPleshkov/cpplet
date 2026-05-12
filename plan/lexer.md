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

**Missing**
- ❌ Universal-character-name decoding in source text (`¡` in an
  identifier). Not handled in phase 1 nor anywhere else.
- ❌ Source-character-set ↔ execution-character-set conversion. We treat
  the input as UTF-8 / ASCII bytes.
- ➖ Trigraphs (`??=` etc). N/A — removed in C++17.

---

## Phase 2 — Line Splicing

`src/lexer/line_splicer.cpp`

**Implemented**
- ✅ `\` followed by `\n` is deleted (standard splice).

**Missing**
- ❌ C++23: trailing whitespace permitted between `\` and `\n`.
- ❌ C++23: final `\n` is appended if the source did not end in one.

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

**Missing**
- ❌ **Raw string literals** `R"delim(...)delim"` (and `LR`, `u8R`, `uR`, `UR`)
- ❌ **Unicode identifiers** (we are ASCII-only)
- ❌ **UCN in identifiers** (`¡foo`)
- ❌ **Digraphs**: `<:` `:>` `<%` `%>` `%:` `%:%:`
- ❌ **`<=>`** (spaceship operator, C++20)
- ❌ User-defined literal suffixes — deferred (see phase 7)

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
- ❌ **C++23**: `#elifdef`, `#elifndef`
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
- 🟡 Hex `\xHH` — **limited to 2 digits** (standard says unlimited)
- ✅ Octal `\NNN` — 1 to 3 digits (correct)
- 🟡 Unknown escape → the character is emitted as-is (UB pre-C++23,
  conditionally supported in C++23)

**Missing**
- ❌ **UCN in literals**: `\uXXXX` (4 hex), `\UXXXXXXXX` (8 hex)
- ❌ **C++23 delimited escapes**: `\o{...}`, `\x{...}`, `\u{...}`
- ❌ **C++23 named Unicode**: `\N{NAME}`
- ❌ **Greedy hex escape** — `\xABCD` should yield a single value `0xABCD`;
  we truncate to `\xAB` + literal `CD`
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
- ✅ Keyword resolution with ~70 keywords covering C++98 through C++17
  (types, control flow, OO, modifiers, casts, pseudo-literals
  `true`/`false`/`nullptr`/`this`)
- ✅ **Alternative tokens** (`and`, `or`, `not`, `bitand`, `bitor`, `xor`,
  `compl`, `and_eq`, `or_eq`, `xor_eq`, `not_eq`) are mapped to their
  punctuator equivalents per [lex.digraph]
- ✅ Punctuator → `PunctuatorId` enum
- ✅ **Integer literal parser**: dec / hex (`0x`) / oct (leading-`0`) / bin
  (`0b`), digit separators `'`, suffix combinations `U`/`L`/`LL`
- ✅ `uint64_t` overflow detection → `Invalid`
- ✅ **Floating literal parser** (decimal and **hex floats** like
  `0x1.8p+3`) via `std::strtod`, suffixes `F` / `L`
- ✅ String / character literal payload extraction: encoding prefix
  stripped into `LiteralPrefix` enum, content kept as a `string_view`

**Missing keywords**
- ❌ `asm`
- ❌ `static_assert` (C++11)
- ❌ `register` (deprecated)
- ❌ C++20: `concept`, `consteval`, `constinit`, `co_await`, `co_return`,
  `co_yield`, `requires`, `export`
- ❌ Identifiers with special meaning (NOT reserved keywords —
  context-sensitive): `final`, `override`, `import`, `module`. These can
  be resolved later by the parser.
- ❌ C++26: `contract_assert`

**Missing punctuators**
- ❌ **`<=>`** (spaceship operator, C++20)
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

What real C++ code will hit first, in roughly decreasing severity:

1. **Variadic macros (`__VA_ARGS__`)** — every non-trivial header uses them
2. **`__has_include` / `__has_cpp_attribute`** — pervasive in the standard
   library
3. **Predefined macros** (`__LINE__`, `__FILE__`, `__cplusplus`) — used by
   assertions and feature detection
4. **Raw string literals** `R"(...)"` — uncommon in headers, common in test
   fixtures and embedded SQL/HTML
5. **UCN in string literals** (`\uXXXX`) — Unicode-aware programs
6. **`#error`** — for proper diagnostic flow
7. **`<=>`** spaceship — modern C++20 code
8. **Modules** (`module` / `import` / `export`) — only required for C++20
   modules

Safe to defer indefinitely for our subset:
- Digraphs (essentially unused in practice)
- C++23 delimited escapes
- Trigraphs (N/A)
- C++23 float suffixes
- UDL suffixes
- Strict wide-character conversion (if we stay on UTF-8 / single-byte
  interpretation)
- `#line` (no debug info yet)
- Strict placemarker semantics
- Prefix-mixing checks in phase 6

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
