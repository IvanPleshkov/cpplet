#pragma once

// =============================================================================
// C++ Translation Phases — [lex.phases] in the standard.
// =============================================================================
//
// Reference:
//   https://eel.is/c++draft/lex.phases                          (working draft)
//   https://en.cppreference.com/w/cpp/language/translation_phases
//
// The C++ standard defines 9 translation phases. cpplet implements each phase
// as its own module with an explicit input and output type, so the pipeline
// reads top-to-bottom as a sequence of well-typed transformations.
//
// -----------------------------------------------------------------------------
// Phase 1.  Physical source bytes are mapped to the basic source character set.
//           End-of-line sequences are normalised (CRLF / CR -> LF). Trigraphs
//           (removed in C++17) and universal-character-names (\uXXXX,
//           \UXXXXXXXX) are decoded.
//             module:  SourceCharacterMapper
//             input:   std::string_view  (raw file bytes)
//             output:  std::string       (normalised source characters)
//
// Phase 2.  Line splicing. Each backslash immediately followed by a newline is
//           deleted; the two physical lines become one logical line.
//             module:  LineSplicer
//             input:   std::string_view  (normalised source)
//             output:  std::string       (spliced source)
//
// Phase 3.  The source is decomposed into preprocessing tokens and whitespace.
//           Each comment is replaced by a single space. The lexer is
//           context-sensitive: a header-name token <header> is recognised only
//           inside a #include directive; a # at the start of a logical line is
//           a directive starter.
//             module:  PreprocessingTokenLexer
//             input:   std::string_view  (spliced source)
//             output:  std::vector<PreprocessingToken>
//
// Phase 4.  Preprocessor directives are executed; macros are recursively
//           expanded (with the "blue paint" rule preventing self-recursion);
//           _Pragma is processed. A #include causes the included file to
//           re-enter phases 1-4 and its preprocessing-token output is
//           interleaved into the stream.
//             module:  Preprocessor
//             input:   std::vector<PreprocessingToken>
//             output:  std::vector<PreprocessedToken>
//
// Phase 5.  Each character in character literals and string literals, and each
//           escape sequence within them, is converted to the corresponding
//           member of the execution character set (\n -> 0x0A, etc).
//             module:  LiteralEscapeResolver
//             input:   std::vector<PreprocessedToken>
//             output:  std::vector<PreprocessedToken>  (literal payload owned)
//
// Phase 6.  Adjacent string literals are concatenated into a single string
//           literal.
//             module:  StringLiteralConcatenator
//             input:   std::vector<PreprocessedToken>
//             output:  std::vector<PreprocessedToken>
//
// Phase 7.  Whitespace is no longer significant. Preprocessing tokens are
//           converted into tokens: pp-identifier becomes either a keyword or
//           an identifier via the keyword table; pp-number is parsed into its
//           integer or floating-point value.
//             module:  TokenLexer
//             input:   std::vector<PreprocessedToken>
//             output:  std::vector<Token>
//           Syntactic and semantic analysis, and code generation, consume the
//           Token stream and follow.
//
// Phase 8.  Template instantiation.   (parser / sema, outside this subsystem.)
// Phase 9.  Linking of external references.            (backend, outside.)
//
// -----------------------------------------------------------------------------
// Pipeline overview:
//
//   bytes
//     | SourceCharacterMapper          (phase 1)
//   source characters
//     | LineSplicer                    (phase 2)
//   spliced source
//     | PreprocessingTokenLexer        (phase 3)
//   PreprocessingToken[]
//     | Preprocessor                   (phase 4)
//   PreprocessedToken[]
//     | LiteralEscapeResolver          (phase 5)
//   PreprocessedToken[]
//     | StringLiteralConcatenator      (phase 6)
//   PreprocessedToken[]
//     | TokenLexer                     (phase 7)
//   Token[]
//     |
//     v
//   parser
// =============================================================================

// Umbrella header for the lexer subsystem. The architecture comment above is
// the single reference for how the phases connect; the headers below declare
// the individual phase modules.

#include "lexer/source_character_mapper.h"
#include "lexer/line_splicer.h"
#include "lexer/preprocessing_token_lexer.h"
#include "lexer/literal_escape_resolver.h"
#include "lexer/string_literal_concatenator.h"
#include "lexer/token_lexer.h"
