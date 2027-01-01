#include "parser/specifier_order.h"

#include "parser/rule_helpers.h"

#include <algorithm>

using namespace rules;

namespace {

bool is_movable_specifier(const Node* n) {
    if (!n || n->kind != NodeKind::TokenKw) return false;
    switch (n->keyword_id) {
        case KeywordId::Constexpr: case KeywordId::Consteval: case KeywordId::Constinit:
        case KeywordId::Static: case KeywordId::Extern: case KeywordId::Inline:
        case KeywordId::ThreadLocal: case KeywordId::Mutable: case KeywordId::Typedef:
        case KeywordId::Friend: case KeywordId::Virtual:
            return true;
        default:
            return false;
    }
}

bool is_class_or_enum_key(const Node* n) {
    return is_kw(n, KeywordId::Struct) || is_kw(n, KeywordId::Class)
        || is_kw(n, KeywordId::Union) || is_kw(n, KeywordId::Enum);
}

bool is_cv(const Node* n) { return is_kw(n, KeywordId::Const) || is_kw(n, KeywordId::Volatile); }

class Walk {
public:
    explicit Walk(const std::vector<NodePtr>& t) : t_(t) {}

    // Where the decl-specifier-seq starts that goes on with the specifier at
    // `k`; `k` itself when neither a type nor a cv-qualifier stands in front.
    std::size_t start_of_specifiers(std::size_t k) const {
        std::size_t j = k;
        std::size_t qualified = k;   // the start of the specifiers behind a named type
        bool type = false, cv = false;
        for (;;) {
            const Node* b = before(j);
            if (is_cv(b) || is_movable_specifier(b)) {
                cv = cv || is_cv(b);
                --j;
            } else if (is_type_keyword(b)) {
                type = true;
                --j;
            } else if (!type) {
                qualified = j;
                const std::size_t at = start_of_type(j);
                if (at == j) break;
                type = true;
                j = at;
            } else {
                break;
            }
        }
        if ((type || cv) && starts_declaration(j)) return j;
        // `requires C<T> const static int f();`: `C<T>` is no type of this declaration.
        return cv && qualified != k && starts_declaration(qualified) ? qualified : k;
    }

    static bool is_type_keyword(const Node* n) {
        return n && n->kind == NodeKind::TokenKw && is_type_kw(n->keyword_id);
    }

private:
    const Node* before(std::size_t i) const { return i > 0 ? t_[i - 1].get() : nullptr; }

    // Not behind `requires`, `&&`, `=`, …: `requires C<T> constexpr int f();`
    bool starts_declaration(std::size_t j) const {
        const Node* b = before(j);
        return !b || is_punct(b, PunctuatorId::Semicolon) || is_punct(b, PunctuatorId::LeftBrace)
            || is_punct(b, PunctuatorId::RightBrace) || is_punct(b, PunctuatorId::Colon)
            || is_punct(b, PunctuatorId::LeftParen) || is_punct(b, PunctuatorId::RightParen)
            || is_punct(b, PunctuatorId::RightBracket) || closes_list(b)
            || (b->kind == NodeKind::TokenStringLit && is_kw(before(j - 1), KeywordId::Extern));
    }

    // The opening bracket of the closing one before `j`.
    std::size_t open_of(std::size_t j, PunctuatorId open, PunctuatorId close) const {
        int depth = 0;
        for (std::size_t k = j; k-- > 0;) {
            if (is_punct(t_[k].get(), close)) ++depth;
            else if (is_punct(t_[k].get(), open) && --depth == 0) return k;
        }
        return j;
    }

    // The start of the named type, `decltype(…)` or class body that ends
    // before `j`; `j` when none does.
    std::size_t start_of_type(std::size_t j) const {
        const Node* b = before(j);
        if (is_punct(b, PunctuatorId::RightParen)) {
            const std::size_t o = open_of(j, PunctuatorId::LeftParen, PunctuatorId::RightParen);
            return is_kw(before(o), KeywordId::Decltype) ? o - 1 : j;
        }
        if (is_punct(b, PunctuatorId::RightBrace)) return start_of_class(j);
        std::size_t k = j;
        for (;;) {
            int depth = 0;
            do {                                   // `<…>`
                const Node* n = before(k);
                if (!n) return j;
                if (closes_list(n)) depth += is_punct(n, PunctuatorId::RightShift) ? 2 : 1;
                else if (opens_list(n)) --depth;
                else if (depth == 0) break;
                if (is_punct(n, PunctuatorId::Semicolon)) return j;
                --k;
            } while (depth > 0);
            if (!before(k) || before(k)->kind != NodeKind::TokenId) return j;
            --k;
            if (!is_punct(before(k), PunctuatorId::ScopeResolution)) break;
            --k;
            if (!before(k) || (before(k)->kind != NodeKind::TokenId && !closes_list(before(k))))
                break;                             // `::S`
        }
        if (is_kw(before(k), KeywordId::Typename) || is_class_or_enum_key(before(k))) --k;
        return k;
    }

    // `struct S : B<int> { … }`, `enum class E : int { … }`; not the body of
    // `struct S f() { … }`.
    std::size_t start_of_class(std::size_t j) const {
        std::size_t k = open_of(j, PunctuatorId::LeftBrace, PunctuatorId::RightBrace);
        while (k > 0) {
            const Node* n = before(k);
            if (is_class_or_enum_key(n)) {
                --k;
                return is_kw(before(k), KeywordId::Enum) ? k - 1 : k;
            }
            if (is_punct(n, PunctuatorId::RightParen)) {
                k = open_of(k, PunctuatorId::LeftParen, PunctuatorId::RightParen);
                if (!is_kw(before(k), KeywordId::Alignas)) return j;
                continue;
            }
            const bool head = n->kind == NodeKind::TokenId || is_type_keyword(n)
                || is_punct(n, PunctuatorId::ScopeResolution) || is_punct(n, PunctuatorId::Colon)
                || is_punct(n, PunctuatorId::Comma) || closes_list(n) || opens_list(n)
                || is_kw(n, KeywordId::Alignas) || is_kw(n, KeywordId::Virtual)
                || is_kw(n, KeywordId::Public) || is_kw(n, KeywordId::Private)
                || is_kw(n, KeywordId::Protected);
            if (!head) return j;
            --k;
        }
        return j;
    }

    const std::vector<NodePtr>& t_;
};

// `unsigned const long n;`, in a declaration or in any other type: the words of one type stand together behind its
// cv-qualifiers.
void join_type_words(std::vector<NodePtr>& tokens) {
    for (std::size_t first = 0; first < tokens.size(); ++first) {
        if (!Walk::is_type_keyword(tokens[first].get())) continue;
        std::size_t front = first, k = first + 1, last = first + 1;   // `last`: behind the last word of the type
        for (; k < tokens.size() && (is_cv(tokens[k].get()) || Walk::is_type_keyword(tokens[k].get())); ++k)
            if (!is_cv(tokens[k].get())) last = k + 1;
        for (std::size_t at = first + 1; at < last; ++at)
            if (is_cv(tokens[at].get())) {
                std::rotate(tokens.begin() + front, tokens.begin() + at, tokens.begin() + at + 1);
                ++front;
            }
        first = k - 1;
    }
}

// `register` has no meaning ([dcl.stc]/1 before C++17), and g++ still takes it where a storage class can stand.
void drop_register(std::vector<NodePtr>& tokens) {
    std::size_t to = 0;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        const Node* next = k + 1 < tokens.size() ? tokens[k + 1].get() : nullptr;
        if (is_kw(tokens[k].get(), KeywordId::Register) && next
            && (next->kind == NodeKind::TokenId || next->kind == NodeKind::TokenKw)) continue;
        if (to != k) tokens[to] = std::move(tokens[k]);
        ++to;
    }
    tokens.resize(to);
}

}  // namespace

void order_decl_specifiers(std::vector<NodePtr>& tokens) {
    drop_register(tokens);
    const Walk walk(tokens);
    for (std::size_t k = 1; k < tokens.size(); ++k) {
        if (!is_movable_specifier(tokens[k].get())) continue;
        const std::size_t to = walk.start_of_specifiers(k);
        if (to != k)
            std::rotate(tokens.begin() + to, tokens.begin() + k, tokens.begin() + k + 1);
    }
    join_type_words(tokens);
}
