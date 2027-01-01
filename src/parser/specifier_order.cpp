#include "parser/specifier_order.h"

#include "parser/gnu_words.h"
#include "parser/rule_helpers.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <string_view>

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

    // `start_of_specifiers` of the attribute in `[k, end)`: `int __attribute__((a)) x`; not behind a class body or behind a
    // declarator (`f(int a, b __attribute__((a)) = 3)`).
    std::size_t start_of_specifiers_before_attribute(std::size_t k, std::size_t end) const {
        const Node* b = before(k);
        const Node* next = end < t_.size() ? t_[end].get() : nullptr;
        if (is_punct(b, PunctuatorId::RightBrace)) return k;
        const bool word = is_type_keyword(b) || is_cv(b) || is_movable_specifier(b);
        const bool declares = next
            && (next->kind == NodeKind::TokenId || next->kind == NodeKind::TokenKw || is_ptr_operator(next)
                || is_punct(next, PunctuatorId::ScopeResolution));
        if (!word && !declares) return k;
        const std::size_t to = start_of_specifiers(k);
        for (std::size_t j = to; j < k; ++j)
            if (is_punct(t_[j].get(), PunctuatorId::LeftBrace)) return k;   // a class body
        return to;
    }

    // Behind the declarator whose last ptr-operator the attribute in `[k, end)` follows; `k` when it follows none.
    std::size_t behind_declarator(std::size_t k, std::size_t end) const {
        if (!is_ptr_operator(before(k))) return k;
        std::size_t j = end;
        if (j >= t_.size() || t_[j]->kind != NodeKind::TokenId) return k;
        ++j;
        while (j < t_.size() && is_punct(t_[j].get(), PunctuatorId::LeftBracket)) {
            const std::size_t close = behind(j, PunctuatorId::LeftBracket, PunctuatorId::RightBracket);
            if (close == j) return k;
            j = close;
        }
        return j;
    }

    // Behind a name or an array bound.
    bool ends_declarator(std::size_t k) const {
        const Node* b = before(k);
        return b && (b->kind == NodeKind::TokenId
                     || (is_punct(b, PunctuatorId::RightBracket) && !is_punct(before(k - 1), PunctuatorId::RightBracket)));
    }

    // Where the declaration starts whose first declarator ends before `k`; `k` when it is not the first, or when a class
    // body is its type.
    std::size_t start_of_declaration(std::size_t k) const {
        std::size_t j = k;
        while (is_punct(before(j), PunctuatorId::RightBracket)) {
            const std::size_t o = open_of(j, PunctuatorId::LeftBracket, PunctuatorId::RightBracket);
            if (o == j) return k;
            j = o;
        }
        std::size_t name = start_of_type(j);
        if (name == j || !before(name)) return k;
        while (is_ptr_operator(before(name)) || (is_cv(before(name)) && name > 1 && is_ptr_operator(before(name - 1)))) --name;
        if (is_punct(before(name), PunctuatorId::RightBrace)) return k;
        const std::size_t to = start_of_specifiers(name);
        for (std::size_t i = to; i < name; ++i)
            if (is_punct(t_[i].get(), PunctuatorId::LeftBrace)) return k;
        return to == name ? k : to;
    }

    // No other declarator follows the one that the initializer at `k` belongs to.
    bool is_last_declarator(std::size_t k) const {
        for (int depth = 0; k < t_.size(); ++k) {
            const Node* n = t_[k].get();
            if (is_punct(n, PunctuatorId::LeftParen) || is_punct(n, PunctuatorId::LeftBracket) || is_punct(n, PunctuatorId::LeftBrace)
                || opens_list(n)) ++depth;
            else if (is_punct(n, PunctuatorId::RightParen) || is_punct(n, PunctuatorId::RightBracket)
                     || is_punct(n, PunctuatorId::RightBrace)) {
                if (--depth < 0) return true;
            } else if (closes_list(n)) depth -= is_punct(n, PunctuatorId::RightShift) ? 2 : 1;
            else if (depth == 0 && is_punct(n, PunctuatorId::Semicolon)) return true;
            else if (depth == 0 && is_punct(n, PunctuatorId::Comma)) return false;
        }
        return true;
    }

    // The index behind the parenthesis that closes the one at `k`, or `k`.
    std::size_t behind_parentheses(std::size_t k) const { return behind(k, PunctuatorId::LeftParen, PunctuatorId::RightParen); }

private:
    static bool is_ptr_operator(const Node* n) {
        return is_punct(n, PunctuatorId::Star) || is_punct(n, PunctuatorId::Amp) || is_punct(n, PunctuatorId::LogicalAnd);
    }

    std::size_t behind(std::size_t k, PunctuatorId open, PunctuatorId close) const {
        if (k >= t_.size() || !is_punct(t_[k].get(), open)) return k;
        int depth = 0;
        for (std::size_t j = k; j < t_.size(); ++j) {
            if (is_punct(t_[j].get(), open)) ++depth;
            else if (is_punct(t_[j].get(), close) && --depth == 0) return j + 1;
        }
        return k;
    }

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

NodePtr token_like(const Node& like, NodeKind kind, PunctuatorId punct, std::string_view text) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->punct_id = punct;
    n->text = text;
    n->start_loc = like.start_loc;
    n->end_loc = like.end_loc;
    return n;
}

// The attributes of the layout and the `alignas` of a declaration. In front of the declaration every rule reads them:
// one between the words of the specifiers goes there, and so does one behind the declarator when it is the only one. Of
// several declarators each has its own: there `alignas(x)` is written `__attribute__((alignas(x)))`, which the rules read
// in that place.
void order_attributes(std::vector<NodePtr>& tokens) {
    const Walk walk(tokens);
    const auto move = [&](std::size_t from, std::size_t end, std::size_t to) {
        if (to < from) std::rotate(tokens.begin() + to, tokens.begin() + from, tokens.begin() + end);
        else std::rotate(tokens.begin() + from, tokens.begin() + end, tokens.begin() + to);
    };
    for (std::size_t k = 1; k < tokens.size(); ++k) {
        const bool is_alignas = is_kw(tokens[k].get(), KeywordId::Alignas);
        if (!is_alignas && !may_begin_attribute(*tokens[k])) continue;
        std::size_t end = is_alignas ? walk.behind_parentheses(k + 1) : behind_gnu_attribute(tokens, k);
        const bool is_standard = !is_alignas && end == k;
        if (is_standard) end = behind_standard_attribute(tokens, k);
        if (end == k || (is_alignas && end == k + 1)) continue;
        if (!is_alignas && !names_layout_attribute(tokens, k, end)) {
            k = end - 1;
            continue;
        }
        if (!is_alignas && !is_standard) {   // (`int [[gnu::aligned(8)]] x`: of the type, and g++ ignores it)
            if (const std::size_t to = walk.start_of_specifiers_before_attribute(k, end); to != k) {
                move(k, end, to);
                k = end - 1;
                continue;
            }
            // `int* __attribute__((aligned(8))) p`: of `p`, as one behind it.
            if (const std::size_t to = walk.behind_declarator(k, end); to != k) {
                move(k, end, to);
                --k;
                continue;
            }
        }
        if (!walk.ends_declarator(k)) {
            k = end - 1;
            continue;
        }
        const std::size_t to = walk.start_of_declaration(k);
        if (to != k && walk.is_last_declarator(end)) {
            move(k, end, to);
        } else if (is_alignas) {
            const Node& like = *tokens[k];
            std::vector<NodePtr> open;
            open.push_back(token_like(like, NodeKind::TokenId, {}, "__attribute__"));
            for (int i = 0; i < 2; ++i) open.push_back(token_like(like, NodeKind::TokenPunct, PunctuatorId::LeftParen, "("));
            for (int i = 0; i < 2; ++i)
                tokens.insert(tokens.begin() + end, token_like(like, NodeKind::TokenPunct, PunctuatorId::RightParen, ")"));
            tokens.insert(tokens.begin() + k, std::make_move_iterator(open.begin()), std::make_move_iterator(open.end()));
            k += open.size() + (end - k) + 1;
            continue;
        }
        k = end - 1;
    }
}

// `[[gnu::aligned(8)]] typedef int A;`: `typedef` is the first word that the rules expect.
void put_typedef_first(std::vector<NodePtr>& tokens) {
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        if (!may_begin_attribute(*tokens[k])) continue;
        std::size_t end = behind_gnu_attribute(tokens, k);
        if (end == k) end = behind_standard_attribute(tokens, k);
        if (end == k) continue;
        if (end < tokens.size() && is_kw(tokens[end].get(), KeywordId::Typedef) && names_layout_attribute(tokens, k, end))
            std::rotate(tokens.begin() + k, tokens.begin() + end, tokens.begin() + end + 1);
        else
            k = end - 1;
    }
}

}  // namespace

void order_decl_specifiers(std::vector<NodePtr>& tokens) {
    order_attributes(tokens);
    const Walk walk(tokens);
    for (std::size_t k = 1; k < tokens.size(); ++k) {
        if (!is_movable_specifier(tokens[k].get())) continue;
        const std::size_t to = walk.start_of_specifiers(k);
        if (to != k)
            std::rotate(tokens.begin() + to, tokens.begin() + k, tokens.begin() + k + 1);
    }
    join_type_words(tokens);
    put_typedef_first(tokens);
}
