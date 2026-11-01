#pragma once

#include "diagnostics/diagnostics.h"
#include "preprocessor/preprocessed_token.h"
#include "target/target.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

// Phase 5: Each escape sequence and source-set character inside a string or
// character literal is converted to its execution-character-set byte.
//
// The lexeme structure is preserved: it still looks like `prefix + " + content
// + "` (or with single quotes). What changes is the bytes of the content:
// `\n` becomes 0x0A, `\x41` becomes 'A', etc. Subsequent phases can therefore
// still peel off the prefix and quotes the same way they did before.
class LiteralEscapeResolver {
public:
    // `file_path` is captured by reference for diagnostic output and must
    // outlive the resolver. Typically points at the compilation unit's input
    // path; locations from included files report that line/column under this
    // path (we don't yet carry per-token file information across the
    // preprocessor boundary). `ti`: the compilation's target — a code
    // unit is the size of the prefix's character kind there (D12,
    // lexer/literal_encoding.h); it must outlive the resolver.
    LiteralEscapeResolver(Diagnostics& diagnostics, std::string_view file_path,
                          const target::TargetInfo& ti);

    std::vector<PreprocessedToken> run(const std::vector<PreprocessedToken>& input);

private:
    std::string resolve_literal(std::string_view lexeme,
                                char quote,
                                SourceLocation lexeme_loc) const;

    Diagnostics& diagnostics_;
    std::string_view file_path_;
    const target::TargetInfo& ti_;
    std::deque<std::string> resolved_storage_;
};
