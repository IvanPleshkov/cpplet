#pragma once

#include <string>
#include <string_view>

// Phase 1: physical source bytes -> basic source character set.
// Normalises end-of-line sequences (CRLF / CR -> LF). Trigraphs (removed in
// C++17) and \uXXXX universal-character-names are decoded here.
class SourceCharacterMapper {
public:
    explicit SourceCharacterMapper(std::string_view source);

    std::string run();

private:
    std::string_view source_;
};
