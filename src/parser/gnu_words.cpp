#include "parser/gnu_words.h"

#include "diagnostics/diagnostics.h"
#include "parser/layout_attributes.h"
#include "parser/rule_helpers.h"

#include <algorithm>
#include <string>
#include <string_view>

using namespace rules;

namespace {

const Node* at(const std::vector<NodePtr>& tokens, std::size_t k) { return k < tokens.size() ? tokens[k].get() : nullptr; }

bool is_id(const Node* n) { return n && n->kind == NodeKind::TokenId; }

bool is_attribute_word(const Node* n) { return is_id(n) && (n->text == "__attribute__" || n->text == "__attribute"); }

// The index behind the bracket that closes the one at `k`.
std::size_t behind_group(const std::vector<NodePtr>& tokens, std::size_t k, PunctuatorId open, PunctuatorId close) {
    std::size_t depth = 0;
    for (std::size_t j = k; j < tokens.size(); ++j) {
        if (is_punct(tokens[j].get(), open)) ++depth;
        else if (is_punct(tokens[j].get(), close) && --depth == 0) return j + 1;
    }
    return k;
}

// `__aligned__` is `aligned`.
std::string_view without_underscores(std::string_view name) {
    return name.size() > 4 && name.substr(0, 2) == "__" && name.substr(name.size() - 2) == "__"
        ? name.substr(2, name.size() - 4) : name;
}

// Each name of the attribute in `[from, to)` that is GNU's or Clang's: bare in `__attribute__((…))`, behind `gnu::` or
// `using gnu:` in `[[…]]`.
template <class Use>
void for_each_gnu_name(const std::vector<NodePtr>& tokens, std::size_t from, std::size_t to, Use use) {
    const auto is_vendor = [](const Node* n) {
        return is_id(n) && (is_gnu_attribute_namespace(n->text) || n->text == "clang" || n->text == "_Clang");
    };
    bool bare = is_attribute_word(tokens[from].get());
    std::size_t depth = 0;
    for (std::size_t k = from; k < to; ++k) {
        const Node* n = tokens[k].get();
        if (is_punct(n, PunctuatorId::LeftParen) || is_punct(n, PunctuatorId::LeftBracket)) ++depth;
        else if (is_punct(n, PunctuatorId::RightParen) || is_punct(n, PunctuatorId::RightBracket)) --depth;
        else if (depth != 2) continue;
        else if (is_kw(n, KeywordId::Using)) {
            bare = is_vendor(at(tokens, k + 1));
            k += 2;
        } else if (is_id(n)) {
            if (is_punct(at(tokens, k + 1), PunctuatorId::ScopeResolution)) {
                if (is_vendor(n) && is_id(at(tokens, k + 2))) use(*tokens[k + 2]);
                k += 2;
            } else if (bare) {
                use(*n);
            }
        }
    }
}

// It changes what a declaration means or when something runs, and nothing reads it.
bool is_unsupported_attribute(std::string_view name) {
    constexpr std::string_view kNames[] = {"vector_size", "ext_vector_type", "mode", "scalar_storage_order", "constructor",
                                           "destructor", "cleanup", "init_priority", "ifunc", "weakref"};
    name = without_underscores(name);
    return std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames);
}

// `__attribute__((fallthrough));` is a statement.
bool says_something(const std::vector<NodePtr>& tokens, std::size_t from, std::size_t to) {
    bool yes = false;
    for_each_gnu_name(tokens, from, to, [&](const Node& name) {
        yes = yes || is_unmodelled_layout_attribute_name(name.text) || without_underscores(name.text) == "fallthrough";
    });
    return yes;
}

// `int* __restrict p`, `void f() const __restrict`, `P __restrict p`; not `int __restrict x`, which is an error. `before` is
// the word in front of it that stays.
bool is_restrict(const Node* n, const Node* before) {
    return is_id(n) && (n->text == "__restrict" || n->text == "__restrict__")
        && (is_id(before) || is_kw(before, KeywordId::Const) || is_kw(before, KeywordId::Volatile)
            || is_punct(before, PunctuatorId::Star) || is_punct(before, PunctuatorId::Amp) || is_punct(before, PunctuatorId::LogicalAnd)
            || is_punct(before, PunctuatorId::RightParen) || is_punct(before, PunctuatorId::Greater));
}

// It has no meaning ([dcl.stc]/1 before C++17), and g++ still takes it where a storage class can stand.
bool is_register(const std::vector<NodePtr>& tokens, std::size_t k) {
    const Node* next = at(tokens, k + 1);
    return is_kw(tokens[k].get(), KeywordId::Register) && next
        && (next->kind == NodeKind::TokenId || next->kind == NodeKind::TokenKw);
}

}  // namespace

std::size_t behind_gnu_attribute(const std::vector<NodePtr>& tokens, std::size_t k) {
    if (!is_attribute_word(at(tokens, k)) || !is_punct(at(tokens, k + 1), PunctuatorId::LeftParen)
        || !is_punct(at(tokens, k + 2), PunctuatorId::LeftParen)) return k;
    const std::size_t end = behind_group(tokens, k + 1, PunctuatorId::LeftParen, PunctuatorId::RightParen);
    return end == k + 1 ? k : end;
}

std::size_t behind_standard_attribute(const std::vector<NodePtr>& tokens, std::size_t k) {
    if (!is_punct(at(tokens, k), PunctuatorId::LeftBracket) || !is_punct(at(tokens, k + 1), PunctuatorId::LeftBracket)) return k;
    return behind_group(tokens, k, PunctuatorId::LeftBracket, PunctuatorId::RightBracket);
}

bool names_layout_attribute(const std::vector<NodePtr>& tokens, std::size_t from, std::size_t to) {
    bool yes = false;
    for_each_gnu_name(tokens, from, to, [&](const Node& name) { yes = yes || is_unmodelled_layout_attribute_name(name.text); });
    return yes;
}

void drop_words_without_meaning(std::vector<NodePtr>& tokens, Diagnostics* diagnostics) {
    const auto refuse = [&](const Node& name) {
        if (!diagnostics || !is_unsupported_attribute(name.text)) return;
        diagnostics->error(DiagnosticLocation{"", static_cast<std::uint32_t>(name.start_loc.line),
                                              static_cast<std::uint32_t>(name.start_loc.column)},
                           "the attribute '" + std::string(name.text) + "' is not supported");
    };
    std::size_t to = 0;
    for (std::size_t k = 0; k < tokens.size();) {
        if (!may_begin_attribute(*tokens[k])) {
            if (is_restrict(tokens[k].get(), to > 0 ? tokens[to - 1].get() : nullptr) || is_register(tokens, k)) {
                ++k;
                continue;
            }
        } else if (const std::size_t end = behind_gnu_attribute(tokens, k); end != k) {
            for_each_gnu_name(tokens, k, end, refuse);
            if (!says_something(tokens, k, end)) {
                k = end;
                continue;
            }
        } else if (const std::size_t closed = behind_standard_attribute(tokens, k); closed != k) {
            for_each_gnu_name(tokens, k, closed, refuse);
        }
        if (to != k) tokens[to] = std::move(tokens[k]);
        ++to;
        ++k;
    }
    tokens.resize(to);
}
