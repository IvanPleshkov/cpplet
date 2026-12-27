#pragma once

#include "diagnostics/diagnostics.h"
#include "preprocessor/preprocessed_token.h"
#include "target/target.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

// Phase 6: Adjacent string literals are merged into a single string literal.
// Operates on lexemes shaped as `prefix + " + content + "` (i.e. the form
// preserved through phase 5). The first literal of a run keeps its prefix and
// location; the contents of the rest are appended inside its quotes.
// GNU's `__extension__` ends here too: no later phase sees it.
class StringLiteralConcatenator {
public:
    // `ti`: the compilation's target — the code unit of each prefix (D12,
    // lexer/literal_encoding.h); it must outlive the concatenator.
    StringLiteralConcatenator(Diagnostics& diagnostics,
                              std::string_view file_path,
                              const target::TargetInfo& ti);

    std::vector<PreprocessedToken> run(const std::vector<PreprocessedToken>& input);

private:
    std::string merge_lexemes(const PreprocessedToken& left,
                              const PreprocessedToken& right);

    Diagnostics& diagnostics_;
    std::string_view file_path_;
    const target::TargetInfo& ti_;
    std::deque<std::string> merged_storage_;
};
