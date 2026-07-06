#include "compiler.h"

#include "runtime/default_runtime_host.h"
#include "file_system/virtual_file_system.h"
#include "lexer/lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "preprocessor/preprocessor.h"
#include "semantics/abbreviated_templates.h"
#include "semantics/bind_capture_types.h"
#include "semantics/apply_ctad.h"
#include "semantics/derive_comparison_ops.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/lower_lambdas.h"
#include "semantics/overload.h"
#include "semantics/desugar_range_for.h"
#include "semantics/desugar_tuple_like_bindings.h"
#include "semantics/expand_structured_binding_packs.h"
#include "semantics/expand_template_for.h"
#include "semantics/complete_aggregates.h"
#include "semantics/fold_reflection_operator.h"
#include "semantics/parser_rescue.h"
#include "semantics/lower_coroutines.h"
#include "semantics/resolve_auto.h"
#include "semantics/resolve_coroutines.h"
#include "semantics/resolver.h"
#include "semantics/scope_builder.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_designated_inits.h"

#include "backends/cps_interp/cps_interp.h"
#include "ir/constexpr_eval.h"
#include "ir/dump.h"
#include "ir/ir.h"
#include "ir/lower.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

std::vector<PreprocessingToken> tokenize_through_phase_3(
    const std::string& raw_source,
    std::string& spliced_storage,
    Diagnostics& diagnostics,
    std::string_view file_path,
    CppStandard cpp_standard) {
    SourceCharacterMapper mapper(raw_source);
    const std::string mapped_source = mapper.run();
    LineSplicer splicer(mapped_source);
    spliced_storage = splicer.run();
    PreprocessingTokenLexer lexer(spliced_storage, diagnostics, file_path,
                                   cpp_standard);
    return lexer.run();
}

std::string_view pp_token_kind_name(PreprocessingTokenKind kind) {
    switch (kind) {
        case PreprocessingTokenKind::Identifier:           return "Identifier";
        case PreprocessingTokenKind::PreprocessingNumber:  return "PreprocessingNumber";
        case PreprocessingTokenKind::StringLiteral:        return "StringLiteral";
        case PreprocessingTokenKind::CharacterLiteral:     return "CharacterLiteral";
        case PreprocessingTokenKind::HeaderName:           return "HeaderName";
        case PreprocessingTokenKind::Punctuator:           return "Punctuator";
        case PreprocessingTokenKind::Newline:              return "Newline";
        case PreprocessingTokenKind::EndOfFile:            return "EndOfFile";
        case PreprocessingTokenKind::Invalid:              return "Invalid";
    }
    return "?";
}

std::string_view preprocessed_token_kind_name(PreprocessedTokenKind kind) {
    switch (kind) {
        case PreprocessedTokenKind::Identifier:           return "Identifier";
        case PreprocessedTokenKind::PreprocessingNumber:  return "PreprocessingNumber";
        case PreprocessedTokenKind::StringLiteral:        return "StringLiteral";
        case PreprocessedTokenKind::CharacterLiteral:     return "CharacterLiteral";
        case PreprocessedTokenKind::Punctuator:           return "Punctuator";
        case PreprocessedTokenKind::EndOfFile:            return "EndOfFile";
        case PreprocessedTokenKind::Invalid:              return "Invalid";
    }
    return "?";
}

void write_escaped(std::ostream& out, std::string_view s) {
    out.put('"');
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        switch (c) {
            case '\\': out << "\\\\"; break;
            case '"':  out << "\\\""; break;
            case '\n': out << "\\n";  break;
            case '\t': out << "\\t";  break;
            case '\r': out << "\\r";  break;
            default:
                if (uc < 0x20 || uc == 0x7f) {
                    char buffer[5];
                    std::snprintf(buffer, sizeof(buffer), "\\x%02x", uc);
                    out << buffer;
                } else {
                    out.put(c);
                }
        }
    }
    out.put('"');
}

// RAII wrapper around the per-input `<path>.trace` sink. Each parse
// run gets a fresh file (the trace is overwritten, not appended) so
// the artefact reflects the most-recent invocation. Opt-in via
// CPPLET_TRACE=1: without it no file is written, so test/agent runs
// don't litter `<input>.trace` next to every compiled source.
struct StepTraceFile {
    std::FILE* f = nullptr;
    StepTraceFile() = default;
    explicit StepTraceFile(const std::string& input_path) {
        const char* on = std::getenv("CPPLET_TRACE");
        if (!on || !*on || *on == '0') return;
        const std::string p = input_path + ".trace";
        f = std::fopen(p.c_str(), "w");
    }
    StepTraceFile(const StepTraceFile&) = delete;
    StepTraceFile& operator=(const StepTraceFile&) = delete;
    ~StepTraceFile() { if (f) std::fclose(f); }
    std::FILE* get() const { return f; }
};

}  // namespace

Compiler::Compiler(std::string input_path,
                   std::string output_path,
                   VirtualFileSystem& file_system)
    : input_path_(std::move(input_path)),
      output_path_(std::move(output_path)),
      file_system_(file_system) {}

int Compiler::run() {
    const auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    std::string spliced_source;
    const std::vector<PreprocessingToken> tokens =
        tokenize_through_phase_3(source_file->contents, spliced_source,
                                 diagnostics_, input_path_, cpp_standard_);

    // TODO: phases 4-7 not yet implemented.
    std::fprintf(stderr,
                 "cpplet: %s -> %s "
                 "(read %zu bytes, %zu preprocessing tokens; pipeline incomplete)\n",
                 input_path_.c_str(), output_path_.c_str(),
                 source_file->contents.size(), tokens.size());
    diagnostics_.emit_to(std::cerr);
    return 1;
}

int Compiler::dump_pp_tokens() {
    const auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    std::string spliced_source;
    const std::vector<PreprocessingToken> tokens =
        tokenize_through_phase_3(source_file->contents, spliced_source,
                                 diagnostics_, input_path_, cpp_standard_);

    bool any_invalid = false;
    for (const PreprocessingToken& token : tokens) {
        std::cout << pp_token_kind_name(token.kind) << ' ';
        write_escaped(std::cout, token.lexeme);
        std::cout << ' ' << token.location.line << ':' << token.location.column;
        if (token.at_line_start) std::cout << " start";
        if (token.has_leading_space) std::cout << " ws";
        std::cout << '\n';
        if (token.kind == PreprocessingTokenKind::Invalid) any_invalid = true;
    }
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

int Compiler::dump_preprocessed_tokens() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> tokens = preprocessor.run();

    bool any_invalid = false;
    for (const PreprocessedToken& token : tokens) {
        std::cout << preprocessed_token_kind_name(token.kind) << ' ';
        write_escaped(std::cout, token.lexeme);
        std::cout << ' ' << token.location.line << ':' << token.location.column << '\n';
        if (token.kind == PreprocessedTokenKind::Invalid) any_invalid = true;
    }
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

namespace {

void print_preprocessed_tokens(const std::vector<PreprocessedToken>& tokens,
                               bool& any_invalid) {
    for (const PreprocessedToken& token : tokens) {
        std::cout << preprocessed_token_kind_name(token.kind) << ' ';
        write_escaped(std::cout, token.lexeme);
        std::cout << ' ' << token.location.line << ':' << token.location.column << '\n';
        if (token.kind == PreprocessedTokenKind::Invalid) any_invalid = true;
    }
}

}  // namespace

int Compiler::dump_escape_resolved_tokens() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    bool any_invalid = false;
    print_preprocessed_tokens(resolved, any_invalid);
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

int Compiler::dump_concatenated_tokens() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    bool any_invalid = false;
    print_preprocessed_tokens(concatenated, any_invalid);
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

namespace {

std::string_view token_kind_name(TokenKind kind) {
    switch (kind) {
        case TokenKind::Keyword:          return "Keyword";
        case TokenKind::Identifier:       return "Identifier";
        case TokenKind::IntegerLiteral:   return "IntegerLiteral";
        case TokenKind::FloatingLiteral:  return "FloatingLiteral";
        case TokenKind::CharacterLiteral: return "CharacterLiteral";
        case TokenKind::StringLiteral:    return "StringLiteral";
        case TokenKind::Punctuator:       return "Punctuator";
        case TokenKind::EndOfFile:        return "EndOfFile";
        case TokenKind::Invalid:          return "Invalid";
    }
    return "?";
}

std::string_view keyword_id_name(KeywordId id) {
    switch (id) {
        case KeywordId::Invalid:         return "Invalid";
        case KeywordId::Void:            return "Void";
        case KeywordId::Bool:            return "Bool";
        case KeywordId::Char:            return "Char";
        case KeywordId::Char8T:          return "Char8T";
        case KeywordId::Char16T:         return "Char16T";
        case KeywordId::Char32T:         return "Char32T";
        case KeywordId::WCharT:          return "WCharT";
        case KeywordId::Short:           return "Short";
        case KeywordId::Int:             return "Int";
        case KeywordId::Long:            return "Long";
        case KeywordId::Signed:          return "Signed";
        case KeywordId::Unsigned:        return "Unsigned";
        case KeywordId::Float:           return "Float";
        case KeywordId::Double:          return "Double";
        case KeywordId::Const:           return "Const";
        case KeywordId::Volatile:        return "Volatile";
        case KeywordId::Constexpr:       return "Constexpr";
        case KeywordId::Consteval:       return "Consteval";
        case KeywordId::Constinit:       return "Constinit";
        case KeywordId::Mutable:         return "Mutable";
        case KeywordId::Static:          return "Static";
        case KeywordId::Extern:          return "Extern";
        case KeywordId::ThreadLocal:     return "ThreadLocal";
        case KeywordId::Register:        return "Register";
        case KeywordId::Inline:          return "Inline";
        case KeywordId::Auto:            return "Auto";
        case KeywordId::Class:           return "Class";
        case KeywordId::Struct:          return "Struct";
        case KeywordId::Union:           return "Union";
        case KeywordId::Enum:            return "Enum";
        case KeywordId::Public:          return "Public";
        case KeywordId::Private:         return "Private";
        case KeywordId::Protected:       return "Protected";
        case KeywordId::Virtual:         return "Virtual";
        case KeywordId::Friend:          return "Friend";
        case KeywordId::Explicit:        return "Explicit";
        case KeywordId::If:              return "If";
        case KeywordId::Else:            return "Else";
        case KeywordId::Switch:          return "Switch";
        case KeywordId::Case:            return "Case";
        case KeywordId::Default:         return "Default";
        case KeywordId::For:             return "For";
        case KeywordId::While:           return "While";
        case KeywordId::Do:              return "Do";
        case KeywordId::Break:           return "Break";
        case KeywordId::Continue:        return "Continue";
        case KeywordId::Goto:            return "Goto";
        case KeywordId::Return:          return "Return";
        case KeywordId::New:             return "New";
        case KeywordId::Delete:          return "Delete";
        case KeywordId::Try:             return "Try";
        case KeywordId::Catch:           return "Catch";
        case KeywordId::Throw:           return "Throw";
        case KeywordId::Noexcept:        return "Noexcept";
        case KeywordId::StaticCast:      return "StaticCast";
        case KeywordId::DynamicCast:     return "DynamicCast";
        case KeywordId::ConstCast:       return "ConstCast";
        case KeywordId::ReinterpretCast: return "ReinterpretCast";
        case KeywordId::Sizeof:          return "Sizeof";
        case KeywordId::Alignof:         return "Alignof";
        case KeywordId::Alignas:         return "Alignas";
        case KeywordId::Typeid:          return "Typeid";
        case KeywordId::Decltype:        return "Decltype";
        case KeywordId::Typename:        return "Typename";
        case KeywordId::Template:        return "Template";
        case KeywordId::Namespace:       return "Namespace";
        case KeywordId::Using:           return "Using";
        case KeywordId::Typedef:         return "Typedef";
        case KeywordId::Operator:        return "Operator";
        case KeywordId::StaticAssert:    return "StaticAssert";
        case KeywordId::Asm:             return "Asm";
        case KeywordId::Concept:         return "Concept";
        case KeywordId::Requires:        return "Requires";
        case KeywordId::Export:          return "Export";
        case KeywordId::CoAwait:         return "CoAwait";
        case KeywordId::CoReturn:        return "CoReturn";
        case KeywordId::CoYield:         return "CoYield";
        case KeywordId::ContractAssert:  return "ContractAssert";
        case KeywordId::This:            return "This";
        case KeywordId::Nullptr:         return "Nullptr";
        case KeywordId::True:            return "True";
        case KeywordId::False:           return "False";
    }
    return "?";
}

std::string_view punctuator_id_name(PunctuatorId id) {
    switch (id) {
        case PunctuatorId::Invalid:          return "Invalid";
        case PunctuatorId::LeftBrace:        return "LeftBrace";
        case PunctuatorId::RightBrace:       return "RightBrace";
        case PunctuatorId::LeftBracket:      return "LeftBracket";
        case PunctuatorId::RightBracket:     return "RightBracket";
        case PunctuatorId::LeftParen:        return "LeftParen";
        case PunctuatorId::RightParen:       return "RightParen";
        case PunctuatorId::Semicolon:        return "Semicolon";
        case PunctuatorId::Comma:            return "Comma";
        case PunctuatorId::Colon:            return "Colon";
        case PunctuatorId::Question:         return "Question";
        case PunctuatorId::Dot:              return "Dot";
        case PunctuatorId::Ellipsis:         return "Ellipsis";
        case PunctuatorId::ScopeResolution:  return "ScopeResolution";
        case PunctuatorId::Arrow:            return "Arrow";
        case PunctuatorId::ArrowStar:        return "ArrowStar";
        case PunctuatorId::DotStar:          return "DotStar";
        case PunctuatorId::Plus:             return "Plus";
        case PunctuatorId::Minus:            return "Minus";
        case PunctuatorId::Star:             return "Star";
        case PunctuatorId::Slash:            return "Slash";
        case PunctuatorId::Percent:          return "Percent";
        case PunctuatorId::PlusPlus:         return "PlusPlus";
        case PunctuatorId::MinusMinus:       return "MinusMinus";
        case PunctuatorId::Assign:           return "Assign";
        case PunctuatorId::PlusAssign:       return "PlusAssign";
        case PunctuatorId::MinusAssign:      return "MinusAssign";
        case PunctuatorId::StarAssign:       return "StarAssign";
        case PunctuatorId::SlashAssign:      return "SlashAssign";
        case PunctuatorId::PercentAssign:    return "PercentAssign";
        case PunctuatorId::AmpAssign:        return "AmpAssign";
        case PunctuatorId::PipeAssign:       return "PipeAssign";
        case PunctuatorId::CaretAssign:      return "CaretAssign";
        case PunctuatorId::LeftShiftAssign:  return "LeftShiftAssign";
        case PunctuatorId::RightShiftAssign: return "RightShiftAssign";
        case PunctuatorId::Amp:              return "Amp";
        case PunctuatorId::Pipe:             return "Pipe";
        case PunctuatorId::Caret:            return "Caret";
        case PunctuatorId::Tilde:            return "Tilde";
        case PunctuatorId::LeftShift:        return "LeftShift";
        case PunctuatorId::RightShift:       return "RightShift";
        case PunctuatorId::Equal:            return "Equal";
        case PunctuatorId::NotEqual:         return "NotEqual";
        case PunctuatorId::Less:             return "Less";
        case PunctuatorId::Greater:          return "Greater";
        case PunctuatorId::LessEqual:        return "LessEqual";
        case PunctuatorId::GreaterEqual:     return "GreaterEqual";
        case PunctuatorId::Spaceship:        return "Spaceship";
        case PunctuatorId::LogicalNot:       return "LogicalNot";
        case PunctuatorId::LogicalAnd:       return "LogicalAnd";
        case PunctuatorId::LogicalOr:        return "LogicalOr";
        case PunctuatorId::CatEars:          return "CatEars";
        case PunctuatorId::LeftSplice:       return "LeftSplice";
        case PunctuatorId::RightSplice:      return "RightSplice";
    }
    return "?";
}

void print_token_payload(std::ostream& out, const Token& token) {
    std::visit([&out](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            // nothing
        } else if constexpr (std::is_same_v<T, KeywordId>) {
            out << ' ' << keyword_id_name(value);
        } else if constexpr (std::is_same_v<T, PunctuatorId>) {
            out << ' ' << punctuator_id_name(value);
        } else if constexpr (std::is_same_v<T, std::string_view>) {
            out << ' ';
            write_escaped(out, value);
        } else if constexpr (std::is_same_v<T, IntegerValue>) {
            out << ' ' << value.magnitude << " (";
            // The C++23 `z`/`uz` family names its own types regardless of the
            // unsigned bit position; print it that way for clarity.
            if (value.width == IntegerValue::Width::SizeT) {
                out << (value.is_unsigned ? "size_t" : "ptrdiff_t");
            } else {
                if (value.is_unsigned) out << "unsigned ";
                switch (value.width) {
                    case IntegerValue::Width::Int:      out << "int"; break;
                    case IntegerValue::Width::Long:     out << "long"; break;
                    case IntegerValue::Width::LongLong: out << "long long"; break;
                    case IntegerValue::Width::SizeT:    break;  // handled above
                }
            }
            out << ')';
            if (!value.ud_suffix.empty()) {
                out << " ud=" << value.ud_suffix;
            }
        } else if constexpr (std::is_same_v<T, FloatingValue>) {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%g", value.value);
            out << ' ' << buffer << " (";
            switch (value.width) {
                case FloatingValue::Width::Double:     out << "double"; break;
                case FloatingValue::Width::Float:      out << "float"; break;
                case FloatingValue::Width::LongDouble: out << "long double"; break;
                case FloatingValue::Width::Float16:    out << "float16_t"; break;
                case FloatingValue::Width::Float32:    out << "float32_t"; break;
                case FloatingValue::Width::Float64:    out << "float64_t"; break;
                case FloatingValue::Width::Float128:   out << "float128_t"; break;
                case FloatingValue::Width::BFloat16:   out << "bfloat16_t"; break;
            }
            out << ')';
            if (!value.ud_suffix.empty()) {
                out << " ud=" << value.ud_suffix;
            }
        } else if constexpr (std::is_same_v<T, LiteralContent>) {
            switch (value.prefix) {
                case LiteralPrefix::None:                          break;
                case LiteralPrefix::L:    out << " L";             break;
                case LiteralPrefix::u8:   out << " u8";            break;
                case LiteralPrefix::u:    out << " u";             break;
                case LiteralPrefix::U:    out << " U";             break;
            }
            out << ' ';
            write_escaped(out, value.content);
            if (!value.ud_suffix.empty()) {
                out << " ud=" << value.ud_suffix;
            }
        }
    }, token.payload);
}

}  // namespace

int Compiler::dump_tokens() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    bool any_invalid = false;
    for (const Token& token : tokens) {
        std::cout << token_kind_name(token.kind);
        print_token_payload(std::cout, token);
        std::cout << ' ' << token.location.line << ':' << token.location.column << '\n';
        if (token.kind == TokenKind::Invalid) any_invalid = true;
    }
    diagnostics_.emit_to(std::cerr);
    return (any_invalid || diagnostics_.has_errors()) ? 1 : 0;
}

int Compiler::dump_ast() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()});
    print_ast(*root, std::cout);
    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

int Compiler::dump_symbols() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()});
    semantics::parser_rescue(*root);
    SymbolTable st;
    lower_lambdas(st, *root);
    derive_comparison_ops(*root);
    abbreviate_function_templates(st, *root);
    semantics::fold_noexcept_operator(*root);
    desugar_range_for_loops(st, *root);
    // C5 / P1306 — expand `template for (T e : { … }) body` into a
    // Block of N inner Blocks before scope-builder runs so the
    // per-iteration local decls register normally and the
    // substituted body sees its literal element value at fold time.
    semantics::expand_template_for(*root);
    synth_coroutine_frames(st, *root);
    build_scopes(st, *root);
    bind_capture_types(st, *root);
    expand_structured_binding_packs(st, *root);
    desugar_tuple_like_bindings(st, *root);
    validate_designated_inits(st, diagnostics_, *root);
    resolve_coroutine_promise_types(st, *root, diagnostics_);
    st.dump(std::cout);
    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

int Compiler::dump_resolved_ast() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()});
    semantics::parser_rescue(*root);
    SymbolTable st;
    lower_lambdas(st, *root);
    derive_comparison_ops(*root);
    abbreviate_function_templates(st, *root);
    semantics::fold_noexcept_operator(*root);
    desugar_range_for_loops(st, *root);
    // C5 / P1306 — expand `template for (T e : { … }) body` into a
    // Block of N inner Blocks before scope-builder runs so the
    // per-iteration local decls register normally and the
    // substituted body sees its literal element value at fold time.
    semantics::expand_template_for(*root);
    synth_coroutine_frames(st, *root);
    build_scopes(st, *root);
    bind_capture_types(st, *root);
    expand_structured_binding_packs(st, *root);
    desugar_tuple_like_bindings(st, *root);
    validate_designated_inits(st, diagnostics_, *root);
    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    // `fold_reflection_operator` runs before `fold_intrinsics` so
    // that `^^X` operand NameRefs (already resolved by
    // `mark_dependent_names`) propagate to the wrapping
    // `ReflectionExpr.resolved_decl` BEFORE the metafunction
    // folder reads it. Order matters: `identifier_of(^^Foo)` is
    // folded by `fold_intrinsics`, which needs the pinned
    // Declaration on the inner ReflectionExpr.
    semantics::fold_reflection_operator(*root, st);
    semantics::fold_splicer(*root, st);
    // Splicer rewrites can introduce new `QualifiedName(NameRef,
    // …)` shapes from `[: ^^ns :]::member` and add bare NameRefs
    // that previously sat behind a `SpliceExpr` shell. Re-run
    // `mark_dependent_names` so those names get `resolved_decl`
    // pinned. Idempotent on already-resolved NameRefs.
    mark_dependent_names(st, *root);
    // C++26 reflection Tier 13 — `define_aggregate` recognised
    // pre-`fold_intrinsics`; if anything fired, re-run dependent-
    // name resolution so references to synth'd members can bind.
    if (semantics::complete_aggregates(st, *root)) {
        mark_dependent_names(st, *root);
    }
    InstanceRegistry registry;
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    // On-demand instantiation from the picker may add entries to
    // `registry`; we don't run the batch `instantiate_all` here
    // because dump-resolved-ast historically left explicit
    // TemplateIds raw. Tests that need full instantiation use
    // --dump-instantiations.
    resolve_auto_types_with_instances(st, *root, registry);
    if (resolve_overloads(st, registry, diagnostics_, *root)) {
        // Init-capture fields in hoisted closure classes can't resolve
        // outer locals through their own scope chain. After the first
        // overload-resolve pass has pinned the LambdaExpr's CaptureList
        // init NameRefs in the original site, mirror those pins onto
        // the closure-field's deep-copied init slot so the next
        // `resolve_auto` can infer the field's type properly (covers
        // `[v = std::move(obj)]` with class-typed `obj`).
        sync_closure_init_resolutions(st, *root);
        resolve_auto_types_with_instances(st, *root, registry);
        // Auto-chain settling: each extra (resolve_overloads,
        // resolve_auto_types) pair lets one more `auto = obj.method()`
        // hop along the chain. Two extra cycles cover the common
        // range-based-for shape:
        //   1.  auto __range = expr;                    // cycle 1
        //   2.  auto __it    = __range.begin();          // cycle 2
        //   3.  operator!= dispatch on __it / __end      // cycle 3
        // Short-circuit each step when the picker reports the chain
        // has settled.
        if (resolve_overloads(st, registry, diagnostics_, *root)) {
            resolve_auto_types_with_instances(st, *root, registry);
            if (resolve_overloads(st, registry, diagnostics_, *root)) {
                resolve_auto_types_with_instances(st, *root, registry);
            }
        }
    }
    resolve_coroutine_promise_types(st, *root, diagnostics_);
    lower_coroutines(st, *root, diagnostics_);
    resolve_auto_types_with_instances(st, *root, registry);  // Resolves `auto` in coroutine temps
    print_ast(*root, std::cout);
    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

int Compiler::dump_instantiations() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()});
    semantics::parser_rescue(*root);
    SymbolTable st;
    lower_lambdas(st, *root);
    derive_comparison_ops(*root);
    abbreviate_function_templates(st, *root);
    semantics::fold_noexcept_operator(*root);
    desugar_range_for_loops(st, *root);
    // C5 / P1306 — expand `template for (T e : { … }) body` into a
    // Block of N inner Blocks before scope-builder runs so the
    // per-iteration local decls register normally and the
    // substituted body sees its literal element value at fold time.
    semantics::expand_template_for(*root);
    synth_coroutine_frames(st, *root);
    build_scopes(st, *root);
    bind_capture_types(st, *root);
    expand_structured_binding_packs(st, *root);
    desugar_tuple_like_bindings(st, *root);
    validate_designated_inits(st, diagnostics_, *root);
    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    // `fold_reflection_operator` runs before `fold_intrinsics` so
    // that `^^X` operand NameRefs (already resolved by
    // `mark_dependent_names`) propagate to the wrapping
    // `ReflectionExpr.resolved_decl` BEFORE the metafunction
    // folder reads it. Order matters: `identifier_of(^^Foo)` is
    // folded by `fold_intrinsics`, which needs the pinned
    // Declaration on the inner ReflectionExpr.
    semantics::fold_reflection_operator(*root, st);
    semantics::fold_splicer(*root, st);
    // Splicer rewrites can introduce new `QualifiedName(NameRef,
    // …)` shapes from `[: ^^ns :]::member` and add bare NameRefs
    // that previously sat behind a `SpliceExpr` shell. Re-run
    // `mark_dependent_names` so those names get `resolved_decl`
    // pinned. Idempotent on already-resolved NameRefs.
    mark_dependent_names(st, *root);
    // C++26 reflection Tier 13 — `define_aggregate` recognised
    // pre-`fold_intrinsics`; if anything fired, re-run dependent-
    // name resolution so references to synth'd members can bind.
    if (semantics::complete_aggregates(st, *root)) {
        mark_dependent_names(st, *root);
    }
    InstanceRegistry registry;
    // Inline-expand variable templates (`is_class_v<T>` → `is_class<T>::value`,
    // etc.) BEFORE `fold_intrinsics` so any intrinsic calls in the
    // var-template body (`__is_class(T)`) — and the class-template
    // references created by the substitution — flow through the same
    // fold and instantiation passes that handle hand-written code.
    semantics::fold_variable_templates(*root, &st);
    // CB-213: rebind `Declaration::constraint_expr` raw pointers
    // that may now reference freed Nodes after fold rewrites.
    rebind_constraint_exprs(st);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    // C5 second pass — see compiler.cpp:run() for rationale.
    semantics::expand_template_for(*root);
    semantics::expand_template_for_tuple_like(st, *root);
    mark_dependent_names(st, *root);
    semantics::apply_ctad(st, *root);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    semantics::fold_template_arg_constants(*root);
    instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_);
    semantics::evaluate_if_constexpr(*root);
    resolve_auto_types_with_instances(st, *root, registry);
    if (resolve_overloads(st, registry, diagnostics_, *root)) {
        sync_closure_init_resolutions(st, *root);
        resolve_auto_types_with_instances(st, *root, registry);
        // Auto-chain settling: each extra (resolve_overloads,
        // resolve_auto_types) pair lets one more `auto = obj.method()`
        // hop along the chain. Short-circuit each step when the
        // picker reports the chain has settled.
        if (resolve_overloads(st, registry, diagnostics_, *root)) {
            resolve_auto_types_with_instances(st, *root, registry);
            if (resolve_overloads(st, registry, diagnostics_, *root)) {
                resolve_auto_types_with_instances(st, *root, registry);
            }
        }
    }
    resolve_coroutine_promise_types(st, *root, diagnostics_);
    lower_coroutines(st, *root, diagnostics_);
    resolve_auto_types_with_instances(st, *root, registry);  // Resolves `auto` in coroutine temps

    print_ast(*root, std::cout);
    std::cout << '\n';
    print_instances(registry, std::cout);

    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

int Compiler::dump_instance_symbols() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()});
    semantics::parser_rescue(*root);
    SymbolTable st;
    lower_lambdas(st, *root);
    derive_comparison_ops(*root);
    abbreviate_function_templates(st, *root);
    semantics::fold_noexcept_operator(*root);
    desugar_range_for_loops(st, *root);
    // C5 / P1306 — expand `template for (T e : { … }) body` into a
    // Block of N inner Blocks before scope-builder runs so the
    // per-iteration local decls register normally and the
    // substituted body sees its literal element value at fold time.
    semantics::expand_template_for(*root);
    synth_coroutine_frames(st, *root);
    build_scopes(st, *root);
    bind_capture_types(st, *root);
    expand_structured_binding_packs(st, *root);
    desugar_tuple_like_bindings(st, *root);
    validate_designated_inits(st, diagnostics_, *root);
    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    // `fold_reflection_operator` runs before `fold_intrinsics` so
    // that `^^X` operand NameRefs (already resolved by
    // `mark_dependent_names`) propagate to the wrapping
    // `ReflectionExpr.resolved_decl` BEFORE the metafunction
    // folder reads it. Order matters: `identifier_of(^^Foo)` is
    // folded by `fold_intrinsics`, which needs the pinned
    // Declaration on the inner ReflectionExpr.
    semantics::fold_reflection_operator(*root, st);
    semantics::fold_splicer(*root, st);
    // Splicer rewrites can introduce new `QualifiedName(NameRef,
    // …)` shapes from `[: ^^ns :]::member` and add bare NameRefs
    // that previously sat behind a `SpliceExpr` shell. Re-run
    // `mark_dependent_names` so those names get `resolved_decl`
    // pinned. Idempotent on already-resolved NameRefs.
    mark_dependent_names(st, *root);
    // C++26 reflection Tier 13 — `define_aggregate` recognised
    // pre-`fold_intrinsics`; if anything fired, re-run dependent-
    // name resolution so references to synth'd members can bind.
    if (semantics::complete_aggregates(st, *root)) {
        mark_dependent_names(st, *root);
    }
    InstanceRegistry registry;
    // Inline-expand variable templates (`is_class_v<T>` → `is_class<T>::value`,
    // etc.) BEFORE `fold_intrinsics` so any intrinsic calls in the
    // var-template body (`__is_class(T)`) — and the class-template
    // references created by the substitution — flow through the same
    // fold and instantiation passes that handle hand-written code.
    semantics::fold_variable_templates(*root, &st);
    // CB-213: rebind `Declaration::constraint_expr` raw pointers
    // that may now reference freed Nodes after fold rewrites.
    rebind_constraint_exprs(st);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    // C5 second pass — see compiler.cpp:run() for rationale.
    semantics::expand_template_for(*root);
    semantics::expand_template_for_tuple_like(st, *root);
    mark_dependent_names(st, *root);
    semantics::apply_ctad(st, *root);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    semantics::fold_template_arg_constants(*root);
    instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_);
    semantics::evaluate_if_constexpr(*root);
    resolve_auto_types_with_instances(st, *root, registry);
    if (resolve_overloads(st, registry, diagnostics_, *root)) {
        sync_closure_init_resolutions(st, *root);
        resolve_auto_types_with_instances(st, *root, registry);
        // Short-circuit each step when the picker reports the chain
        // has settled.
        if (resolve_overloads(st, registry, diagnostics_, *root)) {
            resolve_auto_types_with_instances(st, *root, registry);
            if (resolve_overloads(st, registry, diagnostics_, *root)) {
                resolve_auto_types_with_instances(st, *root, registry);
            }
        }
    }
    resolve_coroutine_promise_types(st, *root, diagnostics_);
    lower_coroutines(st, *root, diagnostics_);
    resolve_auto_types_with_instances(st, *root, registry);  // Resolves `auto` in coroutine temps

    st.dump(std::cout);
    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

int Compiler::dump_tree_ir() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    // Optional per-phase timing, enabled by `CPPLET_PHASE_TIMING=1`.
    // Lives directly in this entry point so the cost when disabled is
    // a single env-var probe per phase; we measure by walking the
    // pipeline rather than instrumenting every callee.
    const bool dbg_timing = std::getenv("CPPLET_PHASE_TIMING") != nullptr;
    using Clock = std::chrono::steady_clock;
    auto t = [&](const char* name, auto&& fn) {
        if (!dbg_timing) { fn(); return; }
        auto t0 = Clock::now();
        fn();
        auto t1 = Clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::fprintf(stderr, "[phase] %-46s %5lld ms\n", name, (long long)ms);
    };

    NodePtr root;
    StepTraceFile step_trace(input_path_);
    t("parse_tokens_spike", [&] { root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()}); });
    SymbolTable st;
    t("parser_rescue", [&] { semantics::parser_rescue(*root); });
    t("lower_lambdas", [&] { lower_lambdas(st, *root); });
    t("derive_comparison_ops", [&] { derive_comparison_ops(*root); });
    t("abbreviate_function_templates", [&] { abbreviate_function_templates(st, *root); });
    t("fold_noexcept_operator", [&] { semantics::fold_noexcept_operator(*root); });
    t("desugar_range_for_loops", [&] { desugar_range_for_loops(st, *root); });
    t("expand_template_for", [&] { semantics::expand_template_for(*root); });
    t("synth_coroutine_frames", [&] { synth_coroutine_frames(st, *root); });
    t("build_scopes", [&] { build_scopes(st, *root); });
    t("bind_capture_types", [&] { bind_capture_types(st, *root); });
    t("desugar_tuple_like_bindings", [&] { desugar_tuple_like_bindings(st, *root); });
    t("validate_designated_inits", [&] { validate_designated_inits(st, diagnostics_, *root); });
    t("resolve_ambiguous", [&] { resolve_ambiguous(st, *root); });
    t("mark_dependent_names", [&] { mark_dependent_names(st, *root); });
    t("fold_reflection_operator", [&] { semantics::fold_reflection_operator(*root, st); });
    t("fold_splicer", [&] { semantics::fold_splicer(*root, st); });
    t("mark_dependent_names#splice", [&] { mark_dependent_names(st, *root); });
    // C++26 reflection Tier 13 — `define_aggregate` is recognised
    // here, before fold_intrinsics consumes its operands, because
    // the call's effect (synthesising members onto a target class)
    // shifts what later name-binding sees. If anything fired we
    // re-run mark_dependent_names so references to the freshly
    // synthesised members can resolve.
    bool any_aggregates_completed = false;
    t("complete_aggregates", [&] {
        any_aggregates_completed = semantics::complete_aggregates(st, *root);
    });
    if (any_aggregates_completed) {
        t("mark_dependent_names#aggregates", [&] { mark_dependent_names(st, *root); });
    }
    InstanceRegistry registry;
    // Inline-expand variable templates (`is_class_v<T>` →
    // `is_class<T>::value`, etc.) BEFORE `fold_intrinsics` so any
    // intrinsic calls created by the substitution (`__is_class(T)`
    // in the var-template's body) get folded in the same pass.
    t("fold_variable_templates", [&] { semantics::fold_variable_templates(*root, &st); });
    // CB-213 — see same call site in `execute()` for rationale.
    t("rebind_constraint_exprs", [&] { rebind_constraint_exprs(st); });
    t("fold_intrinsics", [&] { semantics::fold_intrinsics(*root, st, input_path_,
                                                            &registry, &diagnostics_); });
    // C5 second pass — `template for (auto m : nonstatic_data_members_of(^^Cls))`
    // shapes only become recognisable after `fold_intrinsics` turns
    // `nonstatic_data_members_of(^^Cls)` into an `InitList` of synth
    // reflections. Re-run expand_template_for; the unrolled bodies
    // need name-binding re-applied (substituted literals carry their
    // own resolved_decl, but newly-substituted CallExprs need
    // mark_dependent_names + fold_intrinsics to reduce them).
    t("expand_template_for#pass2", [&] { semantics::expand_template_for(*root); });
    // C5 — tuple-like range form. Runs after instantiation +
    // fold_intrinsics so range expressions have inferable types
    // (e.g. an `auto` local declared via `std::make_tuple(…)` has
    // its type pinned). Replaces each tuple-like TemplateForStmt
    // with a synthesised Block of N iterations + manually-
    // registered per-iter loop-var Declarations; the subsequent
    // mark_dependent_names re-resolves the unrolled body's
    // NameRefs uniformly.
    t("expand_template_for_tuple_like", [&] {
        semantics::expand_template_for_tuple_like(st, *root);
    });
    t("mark_dependent_names#tfor", [&] { mark_dependent_names(st, *root); });
    t("apply_ctad", [&] { semantics::apply_ctad(st, *root); });
    t("fold_intrinsics#tfor", [&] { semantics::fold_intrinsics(*root, st, input_path_,
                                                                  &registry, &diagnostics_); });
    t("fold_template_arg_constants", [&] { semantics::fold_template_arg_constants(*root); });
    t("instantiate_all", [&] { instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_); });
    // Re-fold intrinsics on the newly-materialised instance bodies.
    // The pre-instantiate pass bails on dependent args; after
    // substitution, calls like `__is_integral(T)` become
    // `__is_integral(char)` and can fold. mark_dependent_names#post
    // refreshes `is_dependent` flags for the substituted subtrees so
    // the intrinsic bail-out doesn't trip on stale dependent marks.
    // Cover both `root` (user TU) AND every instance body —
    // `materialize_one` ran a single mark_dependent_names sweep on
    // each new instance at materialisation time, before later
    // instances in the queue existed. Names like
    // `allocator_traits<allocator<int>>::allocate` inside
    // `vector<int, allocator<int>>` only become resolvable once
    // both instances are present, which is here.
    t("mark_dependent_names#post-instantiate", [&] {
        mark_dependent_names_with_instances(st, *root, registry);
    });
    // Re-fold variable templates on newly-materialised instance
    // bodies. The pre-instantiate pass folds `Var<T>` references in
    // the user TU, but when an instance is produced — e.g. the body
    // of `make_any<int, int>` substituted from a primary template —
    // the substituted body may now contain freshly-revealed
    // `Var<int>` TemplateIds that the original fold never saw.
    // Without this re-fold, `make_any<T>(args...) -> any(
    // in_place_type<T>, ...)` leaves `in_place_type<int>` as a raw
    // TemplateId inside the instance body; the picker then can't
    // see the in_place_type_t<int> tag-typed first argument and
    // fails overload resolution against `any(in_place_type_t<T>,
    // Args&&... args)`. CB-197.
    t("fold_variable_templates#post-instantiate", [&] {
        semantics::fold_variable_templates(*root, &st);
    });
    t("rebind_constraint_exprs#post-instantiate", [&] {
        rebind_constraint_exprs(st);
    });
    t("fold_intrinsics#post-instantiate", [&] {
        semantics::fold_intrinsics(*root, st, input_path_,
                                    &registry, &diagnostics_);
    });
    t("evaluate_if_constexpr", [&] { semantics::evaluate_if_constexpr(*root); });
    t("resolve_auto_types#1", [&] { resolve_auto_types_with_instances(st, *root, registry); });
    // resolve_overloads + resolve_auto chain: each (overloads, auto)
    // pair makes one hop along the auto-deduction chain (e.g. `auto
    // x = foo();` deduces x via foo's return type, but foo() itself
    // may have been an overload that needed deduction). The picker
    // signals "this pass made progress" via its bool return; once
    // a pass produces no new resolutions and no new instances, the
    // chain is settled — skipping the remaining iterations cuts
    // hundreds of ms off heavy std-header translation units that
    // typically settle after 1 pass.
    bool ro_progress = true;
    {
        const char* labels[3] = {
            "resolve_overloads", "resolve_overloads#chain",
            "resolve_overloads#chain2"};
        const char* auto_labels[3] = {
            "resolve_auto_types#2", "resolve_auto_types#chain",
            "resolve_auto_types#chain2"};
        for (int i = 0; i < 3; ++i) {
            t(labels[i], [&] {
                ro_progress = resolve_overloads(st, registry,
                                                  diagnostics_, *root);
            });
            t(auto_labels[i], [&] { resolve_auto_types_with_instances(st, *root, registry); });
            if (!ro_progress) break;
        }
    }
    // Second eager instantiation pass — see execute() for rationale.
    // The C3 picker's on-demand path may have produced function
    // instances whose substituted bodies mention non-dependent class
    // templates (`LessTmpl<int> cmp;`). Re-running `instantiate_all`
    // picks those up via the registry's unscanned-instance queue,
    // and a follow-up `resolve_overloads` settles any new call
    // sites that need the freshly-materialised class's methods.
    // When this pass adds no new instances, the post-instantiate
    // mark / fold / overload cascade has nothing to do — skip it
    // (~250 ms savings on heavy std-header translation units).
    // CB-200 transitive residual — iterate (instantiate, mark,
    // fold, resolve_overloads, resolve_auto) until no new
    // instances are added. The single-shot version missed the
    // chain produced by a value-form template instance whose
    // body needs ITS pointer-form materialised after the value
    // form is itself materialised on demand by resolve_overloads.
    // Cap at 8 rounds defensively — each round only fires when
    // the previous one created something new, so a stable TU
    // converges in 1–2 rounds.
    int chain_round = 0;
    int inst_created2 = 0;
    do {
        ++chain_round;
        std::string label = "instantiate_all#chain";
        if (chain_round > 1) label += std::to_string(chain_round);
        inst_created2 = 0;
        t(label.c_str(), [&] {
            inst_created2 = instantiate_all(st, registry, diagnostics_,
                                             *root, max_instantiation_depth_);
        });
        if (const char* dbg = std::getenv("CPPLET_DBG_CHAIN"))
            if (dbg && *dbg == '1')
                fprintf(stderr, "[DBG-CHAIN] round=%d inst_created=%d\n",
                        chain_round, inst_created2);
        if (inst_created2 <= 0) break;
        std::string mark_label = "mark_dependent_names#chain";
        std::string fold_label = "fold_intrinsics#chain";
        std::string ro_label = "resolve_overloads#chain3";
        std::string auto_label = "resolve_auto_types#chain3";
        if (chain_round > 1) {
            mark_label += std::to_string(chain_round);
            fold_label += std::to_string(chain_round);
            ro_label += std::to_string(chain_round);
            auto_label += std::to_string(chain_round);
        }
        t(mark_label.c_str(), [&] {
            mark_dependent_names_with_instances(st, *root, registry);
        });
        t(fold_label.c_str(), [&] {
            semantics::fold_intrinsics(*root, st, input_path_,
                                        &registry, &diagnostics_);
        });
        t(ro_label.c_str(), [&] {
            resolve_overloads(st, registry, diagnostics_, *root);
        });
        t(auto_label.c_str(), [&] {
            resolve_auto_types_with_instances(st, *root, registry);
        });
    } while (chain_round < 8);
    t("resolve_coroutine_promise_types", [&] { resolve_coroutine_promise_types(st, *root, diagnostics_); });
    t("lower_coroutines", [&] { lower_coroutines(st, *root, diagnostics_); });
    t("resolve_auto_types#coro", [&] { resolve_auto_types_with_instances(st, *root, registry); });
    // Final fold_intrinsics after the resolve chain — see execute()
    // for rationale. Lazy instantiations triggered by overload
    // resolution may still carry unfolded dependent intrinsic calls
    // until we get one more pass.
    t("mark_dependent_names#final", [&] { mark_dependent_names(st, *root); });
    t("fold_intrinsics#final", [&] {
        semantics::fold_intrinsics(*root, st, input_path_,
                                    &registry, &diagnostics_);
    });

    std::unique_ptr<ir::Module> module;
    t("lower_to_ir", [&] { module = ir::lower_to_ir(*root, st, diagnostics_, registry); });
    // C2 / P2900 — TU-level contract semantic, read by the tree-interp's
    // `ContractCheck` handler. 0=ignore 1=observe 2=enforce 3=quick_enforce.
    module->contracts_semantic = static_cast<int>(contracts_semantic_);
    module->source_file_path = input_path_;
    ir::CpsInterpBackend backend;
    // C++26 reflection — let the interpreter route runtime
    // metafunction calls back through the SymbolTable's reflection
    // registry. Non-reflection programs ignore the pointer.
    backend.set_symbol_table(&st);
    t("compile_module", [&] { backend.compile_module(*module); });

    // Second wave: backend-aware NTTP fold (CallExpr in template
    // args) AND consteval call enforcement (anywhere). Either may
    // rewrite the AST; if so, re-instantiate + re-lower.
    bool any_folded = false;
    t("fold_template_arg_constants_with_backend", [&] {
        any_folded = semantics::fold_template_arg_constants_with_backend(
            *root, *module, backend, diagnostics_);
    });
    t("enforce_consteval_calls", [&] {
        any_folded = semantics::enforce_consteval_calls(
            *root, *module, backend, diagnostics_) || any_folded;
    });
    if (any_folded) {
        t("instantiate_all#2", [&] { instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_); });
        t("evaluate_if_constexpr#2", [&] { semantics::evaluate_if_constexpr(*root); });
        t("resolve_auto_types#3", [&] { resolve_auto_types_with_instances(st, *root, registry); });
        t("resolve_overloads#2", [&] { resolve_overloads(st, registry, diagnostics_, *root); });
        t("resolve_auto_types#4", [&] { resolve_auto_types_with_instances(st, *root, registry); });
        t("lower_to_ir#2", [&] { module = ir::lower_to_ir(*root, st, diagnostics_, registry); });
        t("compile_module#2", [&] { backend.compile_module(*module); });
    }

    t("evaluate_static_asserts", [&] { ir::evaluate_static_asserts(*module, backend, diagnostics_); });
    t("dump_module", [&] { ir::dump_module(std::cout, *module); });

    diagnostics_.emit_to(std::cerr);
    return diagnostics_.has_errors() ? 1 : 0;
}

int Compiler::execute() {
    auto source_file = file_system_.read(input_path_);
    if (!source_file) {
        std::fprintf(stderr, "cpplet: cannot open %s\n", input_path_.c_str());
        return 1;
    }

    Preprocessor preprocessor(file_system_,
                              diagnostics_,
                              std::move(source_file->path),
                              std::move(source_file->contents),
                              cpp_standard_);
    const std::vector<PreprocessedToken> preprocessed = preprocessor.run();

    LiteralEscapeResolver resolver(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> resolved = resolver.run(preprocessed);

    StringLiteralConcatenator concatenator(diagnostics_, input_path_);
    const std::vector<PreprocessedToken> concatenated = concatenator.run(resolved);

    TokenLexer token_lexer(diagnostics_, input_path_);
    const std::vector<Token> tokens = token_lexer.run(concatenated);

    StepTraceFile step_trace(input_path_);
    NodePtr root = parse_tokens_spike(tokens, ParserOptions{step_trace.get()});
    semantics::parser_rescue(*root);
    SymbolTable st;
    lower_lambdas(st, *root);
    derive_comparison_ops(*root);
    abbreviate_function_templates(st, *root);
    semantics::fold_noexcept_operator(*root);
    desugar_range_for_loops(st, *root);
    // C5 / P1306 — expand `template for (T e : { … }) body` into a
    // Block of N inner Blocks before scope-builder runs so the
    // per-iteration local decls register normally and the
    // substituted body sees its literal element value at fold time.
    semantics::expand_template_for(*root);
    synth_coroutine_frames(st, *root);
    build_scopes(st, *root);
    bind_capture_types(st, *root);
    expand_structured_binding_packs(st, *root);
    desugar_tuple_like_bindings(st, *root);
    validate_designated_inits(st, diagnostics_, *root);
    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    // `fold_reflection_operator` runs before `fold_intrinsics` so
    // that `^^X` operand NameRefs (already resolved by
    // `mark_dependent_names`) propagate to the wrapping
    // `ReflectionExpr.resolved_decl` BEFORE the metafunction
    // folder reads it. Order matters: `identifier_of(^^Foo)` is
    // folded by `fold_intrinsics`, which needs the pinned
    // Declaration on the inner ReflectionExpr.
    semantics::fold_reflection_operator(*root, st);
    semantics::fold_splicer(*root, st);
    // Splicer rewrites can introduce new `QualifiedName(NameRef,
    // …)` shapes from `[: ^^ns :]::member` and add bare NameRefs
    // that previously sat behind a `SpliceExpr` shell. Re-run
    // `mark_dependent_names` so those names get `resolved_decl`
    // pinned. Idempotent on already-resolved NameRefs.
    mark_dependent_names(st, *root);
    // C++26 reflection Tier 13 — `define_aggregate` recognised
    // pre-`fold_intrinsics`; if anything fired, re-run dependent-
    // name resolution so references to synth'd members can bind.
    if (semantics::complete_aggregates(st, *root)) {
        mark_dependent_names(st, *root);
    }
    InstanceRegistry registry;
    // Inline-expand variable templates (`is_class_v<T>` → `is_class<T>::value`,
    // etc.) BEFORE `fold_intrinsics` so any intrinsic calls in the
    // var-template body (`__is_class(T)`) — and the class-template
    // references created by the substitution — flow through the same
    // fold and instantiation passes that handle hand-written code.
    semantics::fold_variable_templates(*root, &st);
    // CB-213: rebind `Declaration::constraint_expr` raw pointers
    // that may now reference freed Nodes after fold rewrites.
    rebind_constraint_exprs(st);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    // C5 second pass — see compiler.cpp:run() for rationale.
    semantics::expand_template_for(*root);
    semantics::expand_template_for_tuple_like(st, *root);
    mark_dependent_names(st, *root);
    semantics::apply_ctad(st, *root);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    semantics::fold_template_arg_constants(*root);
    instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_);
    // Re-fold intrinsics on the instance bodies — pre-instantiate
    // bails on dependent args; after substitution `__is_integral(T)`
    // becomes `__is_integral(char)` and can collapse to a literal.
    // `_with_instances` is essential here: instance bodies reference
    // other instances by canonical name (e.g.
    // `allocator_traits<allocator<int>>::allocate` inside
    // `vector<int, allocator<int>>`'s ctor) and those names only
    // resolve after every instance has landed in the registry.
    mark_dependent_names_with_instances(st, *root, registry);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);
    semantics::evaluate_if_constexpr(*root);
    resolve_auto_types_with_instances(st, *root, registry);
    if (resolve_overloads(st, registry, diagnostics_, *root)) {
        sync_closure_init_resolutions(st, *root);
        resolve_auto_types_with_instances(st, *root, registry);
        // Short-circuit each step when the picker reports the chain
        // has settled.
        if (resolve_overloads(st, registry, diagnostics_, *root)) {
            resolve_auto_types_with_instances(st, *root, registry);
            if (resolve_overloads(st, registry, diagnostics_, *root)) {
                resolve_auto_types_with_instances(st, *root, registry);
            }
        }
    }
    // CB-200 transitive residual — iterate (instantiate, mark,
    // fold, resolve_overloads, resolve_auto) until no new
    // instances are added AND no new callsites are resolved.
    // Both `instantiate_all` (templates found by scanning) and
    // `resolve_overloads` (templates picked by overload
    // resolution) can add instances; either path can produce
    // bodies whose inner callsites need a follow-up pass.
    for (int chain_round_x = 0; chain_round_x < 8; ++chain_round_x) {
        const std::size_t entries_before = registry.entries().size();
        (void)instantiate_all(st, registry, diagnostics_, *root,
                               max_instantiation_depth_);
        mark_dependent_names_with_instances(st, *root, registry);
        semantics::fold_intrinsics(*root, st, input_path_,
                                    &registry, &diagnostics_);
        bool ro_progress = resolve_overloads(st, registry, diagnostics_, *root);
        resolve_auto_types_with_instances(st, *root, registry);
        const std::size_t entries_after = registry.entries().size();
        if (entries_after == entries_before && !ro_progress) break;
    }
    resolve_coroutine_promise_types(st, *root, diagnostics_);
    lower_coroutines(st, *root, diagnostics_);
    resolve_auto_types_with_instances(st, *root, registry);  // Resolves `auto` in coroutine temps
    // Final fold_intrinsics after the resolve chain — overload
    // resolution may have triggered lazy instantiations (user-defined
    // function templates instantiated on demand by their call sites)
    // whose bodies still contain `__is_integral(T)`-shaped intrinsic
    // calls that bailed before substitution.
    mark_dependent_names(st, *root);
    semantics::fold_intrinsics(*root, st, input_path_,
                                &registry, &diagnostics_);

    auto module = ir::lower_to_ir(*root, st, diagnostics_, registry);
    // C2 / P2900 — thread TU-level contract config into the module
    // so the tree-interp's `ContractCheck` handler can pick the
    // semantic + report the source file path on violations.
    module->contracts_semantic = static_cast<int>(contracts_semantic_);
    module->source_file_path = input_path_;
    ir::CpsInterpBackend backend;
    backend.set_symbol_table(&st);
    // `__cpplet_*` IO / filesystem intrinsics route through the host;
    // default impl talks to real stdio + `std::filesystem`.
    DefaultRuntimeHost runtime_host;
    backend.set_runtime_host(&runtime_host);
    backend.compile_module(*module);

    // Second wave: NTTP CallExpr fold (templates with computed args)
    // AND consteval enforcement (every consteval call must fold at
    // compile time). Both rewrite the AST; if anything changed,
    // re-instantiate + re-lower so the freshly canonicalisable
    // specialisations + folded bodies land in the Module.
    bool any_folded = semantics::fold_template_arg_constants_with_backend(
        *root, *module, backend, diagnostics_);
    any_folded = semantics::enforce_consteval_calls(
        *root, *module, backend, diagnostics_) || any_folded;
    if (any_folded) {
        instantiate_all(st, registry, diagnostics_, *root, max_instantiation_depth_);
        semantics::evaluate_if_constexpr(*root);
        resolve_auto_types_with_instances(st, *root, registry);
        resolve_overloads(st, registry, diagnostics_, *root);
        resolve_auto_types_with_instances(st, *root, registry);
        module = ir::lower_to_ir(*root, st, diagnostics_, registry);
        backend.compile_module(*module);
    }

    if (!module->entry) {
        std::fprintf(stderr, "cpplet: no main() entry point to execute\n");
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    // Compile-time checks — abort the run if any static_assert fails.
    ir::evaluate_static_asserts(*module, backend, diagnostics_);
    if (diagnostics_.has_errors()) {
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
    try {
        // ONE interpreter — `cps_interp` handles both compile-time
        // constexpr (`evaluate_expr` / `evaluate_to_string` above) and
        // runtime `--execute`. Source of truth (plan/concurrency.md, the
        // unified-interpreter property).
        ir::Value result = backend.evaluate(*module->entry, {});
        // Phase 4 lowering only supports int-returning mains. The
        // returned value is used as the process exit code (clamped
        // to 0-255). The program's own stdout is the only thing on
        // stdout — exit code is signalled via `$?` so tests can
        // assert stdout and exit independently.
        if (auto* i = std::get_if<std::int64_t>(&result.payload)) {
            diagnostics_.emit_to(std::cerr);
            return static_cast<int>(*i) & 0xff;
        }
        diagnostics_.emit_to(std::cerr);
        return 0;
    } catch (const std::exception& e) {
        // Empty `what()` is the marker the tree-interp uses to say
        // "terminating cleanly, the user-visible diagnostic was
        // already printed" — see C2 / P2900 P9 (`__cpplet_terminate`).
        // Skip the "cpplet:" line in that case.
        const char* what = e.what();
        if (what && *what) {
            std::fprintf(stderr, "cpplet: %s\n", what);
        }
        diagnostics_.emit_to(std::cerr);
        return 1;
    }
}
