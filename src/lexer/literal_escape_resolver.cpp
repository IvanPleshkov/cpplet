#include "lexer/literal_escape_resolver.h"

LiteralEscapeResolver::LiteralEscapeResolver() = default;

std::vector<PreprocessedToken> LiteralEscapeResolver::run(
    const std::vector<PreprocessedToken>& input) {
    std::vector<PreprocessedToken> out;
    out.reserve(input.size());
    for (const PreprocessedToken& token : input) {
        if (token.kind != PreprocessedTokenKind::StringLiteral
            && token.kind != PreprocessedTokenKind::CharacterLiteral) {
            out.push_back(token);
            continue;
        }
        const char quote = (token.kind == PreprocessedTokenKind::StringLiteral)
                               ? '"' : '\'';
        std::string resolved = resolve_literal(token.lexeme, quote);
        resolved_storage_.emplace_back(std::move(resolved));
        PreprocessedToken result = token;
        result.lexeme = resolved_storage_.back();
        out.push_back(result);
    }
    return out;
}

std::string LiteralEscapeResolver::resolve_literal(std::string_view lexeme,
                                                   char quote) const {
    // Step over any encoding prefix (L, u, u8, U) by finding the first quote.
    std::size_t prefix_end = 0;
    while (prefix_end < lexeme.size() && lexeme[prefix_end] != quote) {
        ++prefix_end;
    }
    if (prefix_end >= lexeme.size()) return std::string(lexeme);

    // Determine where the content ends. The lexeme should normally end with
    // the closing quote; tolerate unterminated input by reading to EOF.
    std::size_t content_end = lexeme.size();
    if (content_end > prefix_end + 1 && lexeme[content_end - 1] == quote) {
        --content_end;
    }

    std::string result;
    result.reserve(lexeme.size());
    result.append(lexeme.substr(0, prefix_end + 1));  // prefix + opening quote

    std::size_t i = prefix_end + 1;
    while (i < content_end) {
        const char c = lexeme[i];
        if (c != '\\') {
            result += c;
            ++i;
            continue;
        }

        ++i;  // consume the backslash
        if (i >= content_end) break;
        const char esc = lexeme[i];
        switch (esc) {
            case 'n':  result += '\n'; ++i; break;
            case 't':  result += '\t'; ++i; break;
            case 'r':  result += '\r'; ++i; break;
            case '\\': result += '\\'; ++i; break;
            case '\'': result += '\''; ++i; break;
            case '"':  result += '"';  ++i; break;
            case 'a':  result += '\a'; ++i; break;
            case 'b':  result += '\b'; ++i; break;
            case 'f':  result += '\f'; ++i; break;
            case 'v':  result += '\v'; ++i; break;
            case '?':  result += '?';  ++i; break;
            case 'x': {
                ++i;
                int value = 0;
                int count = 0;
                while (count < 2 && i < content_end) {
                    const char h = lexeme[i];
                    int digit = -1;
                    if (h >= '0' && h <= '9') digit = h - '0';
                    else if (h >= 'a' && h <= 'f') digit = 10 + (h - 'a');
                    else if (h >= 'A' && h <= 'F') digit = 10 + (h - 'A');
                    if (digit < 0) break;
                    value = value * 16 + digit;
                    ++i;
                    ++count;
                }
                result += static_cast<char>(value);
                break;
            }
            default:
                if (esc >= '0' && esc <= '7') {
                    int value = 0;
                    int count = 0;
                    while (count < 3 && i < content_end
                           && lexeme[i] >= '0' && lexeme[i] <= '7') {
                        value = value * 8 + (lexeme[i] - '0');
                        ++i;
                        ++count;
                    }
                    result += static_cast<char>(value);
                } else {
                    // Unrecognised escape: keep the character verbatim.
                    result += esc;
                    ++i;
                }
                break;
        }
    }

    if (content_end < lexeme.size() && lexeme[content_end] == quote) {
        result += quote;
    }
    return result;
}
