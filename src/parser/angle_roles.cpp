#include "parser/angle_roles.h"

#include "parser/rule_helpers.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace angle {

namespace {

using rules::is_kw;
using rules::is_punct;

constexpr std::size_t kNone = static_cast<std::size_t>(-1);

bool is_id(const Node* n) { return n && n->kind == NodeKind::TokenId; }

bool is_class_key(const Node* n) {
    return is_kw(n, KeywordId::Class) || is_kw(n, KeywordId::Struct)
        || is_kw(n, KeywordId::Union) || is_kw(n, KeywordId::Enum);
}

// A keyword that ends a decl-specifier-seq in front of a declarator-id.
bool is_type_keyword(const Node* n) {
    return n && n->kind == NodeKind::TokenKw
        && (rules::is_type_kw(n->keyword_id)
            || rules::is_type_modifier_kw(n->keyword_id)
            || n->keyword_id == KeywordId::Auto);
}

bool is_literal(const Node* n) {
    if (!n) return false;
    switch (n->kind) {
        case NodeKind::TokenIntLit: case NodeKind::TokenFloatLit:
        case NodeKind::TokenCharLit: case NodeKind::TokenStringLit:
            return true;
        default:
            return is_kw(n, KeywordId::This) || is_kw(n, KeywordId::True)
                || is_kw(n, KeywordId::False) || is_kw(n, KeywordId::Nullptr);
    }
}

class Marker {
public:
    explicit Marker(const std::vector<NodePtr>& tokens) : t_(tokens), n_(tokens.size()) {}

    void run() {
        if (!pair_brackets()) return;
        for (std::size_t i = 0; i < n_; ++i) {
            if (is_kw(at(i), KeywordId::Template)
                && is_punct(at(i + 1), PunctuatorId::Less)) {
                note_template_declaration(i);
            } else if (is_kw(at(i), KeywordId::Auto)) {
                note_abbreviated_template(i);
            } else if (is_kw(at(i), KeywordId::Using)) {
                note_using(i);
            }
        }
        for (std::size_t i = 0; i < n_; ++i) {
            if (!is_id(at(i))) continue;
            note_scope_name(i);
            if (!declared_by_template_.count(i) && declares_something_else(i))
                others_[at(i)->text].push_back(reach_of(i));
        }
        assign_roles();
    }

private:
    enum class Role { Unknown, Opener, Operator };

    // A declaration at `at`, and the tokens where a name may find it.
    struct Declared {
        std::size_t at, from, to;
        bool of_class = false;   // a member
        bool local = false;      // a parameter, a variable of a block: no name behind a `::` finds it
    };

    Node* at(std::size_t i) const { return i < n_ ? t_[i].get() : nullptr; }
    Node* before(std::size_t i, std::size_t k = 1) const {
        return i >= k ? t_[i - k].get() : nullptr;
    }

    // `match_[i]`: the partner of the bracket at i. `open_[i]`: the
    // innermost bracket around i. False on unbalanced input.
    bool pair_brackets() {
        match_.assign(n_, kNone);
        open_.assign(n_, kNone);
        std::vector<std::size_t> stack;
        for (std::size_t i = 0; i < n_; ++i) {
            const Node* n = at(i);
            open_[i] = stack.empty() ? kNone : stack.back();
            if (!n || n->kind != NodeKind::TokenPunct) continue;
            PunctuatorId opener = PunctuatorId::Invalid;
            switch (n->punct_id) {
                case PunctuatorId::LeftParen: case PunctuatorId::LeftBracket:
                case PunctuatorId::LeftBrace:
                    stack.push_back(i);
                    continue;
                case PunctuatorId::RightParen: opener = PunctuatorId::LeftParen; break;
                case PunctuatorId::RightBracket: opener = PunctuatorId::LeftBracket; break;
                case PunctuatorId::RightBrace: opener = PunctuatorId::LeftBrace; break;
                default: continue;
            }
            if (stack.empty() || !is_punct(at(stack.back()), opener)) return false;
            match_[i] = stack.back();
            match_[stack.back()] = i;
            stack.pop_back();
            open_[i] = stack.empty() ? kNone : stack.back();
        }
        return stack.empty();
    }

    bool is_open_bracket(std::size_t i) const {
        return match_[i] != kNone && match_[i] > i;
    }

    // `name` may be a template's; `where` is a token of its declaration.
    void note_template(std::string_view name, std::size_t where) {
        templates_.insert(name);
        std::size_t o = open_[where];
        template_scopes_[name].push_back(o);
        if (o != kNone && !is_namespace_brace(o)) member_templates_.insert(name);
        while (o != kNone && is_namespace_brace(o) && !is_named_namespace(o)) o = open_[o];
        if (o == kNone) file_templates_.insert(name);
    }

    // `namespace n {`, not `inline namespace n {`, `namespace {`, `extern "C" {`:
    // whose members the scope around it does not find.
    bool is_named_namespace(std::size_t o) const {
        std::size_t k = o;
        while (is_id(before(k)) || is_punct(before(k), PunctuatorId::ScopeResolution)) --k;
        return k < o && is_kw(before(k), KeywordId::Namespace)
            && !is_kw(before(k, 2), KeywordId::Inline);
    }

    bool is_namespace_brace(std::size_t o) const {
        if (!is_punct(at(o), PunctuatorId::LeftBrace)) return false;
        for (std::size_t k = o; k-- > 0;) {
            const Node* n = at(k);
            if (is_kw(n, KeywordId::Namespace)) return true;
            if (n->kind == NodeKind::TokenStringLit) return true;   // extern "C"
            if (is_punct(n, PunctuatorId::RightBracket)) k = match_[k];
            else if (!is_id(n) && !is_punct(n, PunctuatorId::ScopeResolution)
                     && !is_kw(n, KeywordId::Inline)) return false;
        }
        return false;
    }

    // The class-key of the class or enumeration whose braces open at `o`:
    // `struct [[a]] S : B<1> {`, not `S s{` or `template <class T> void f() {`.
    std::size_t class_key_of(std::size_t o) const {
        if (!is_punct(at(o), PunctuatorId::LeftBrace)) return kNone;
        int depth = 0;
        for (std::size_t k = o; k-- > 0;) {
            const Node* n = at(k);
            if (is_punct(n, PunctuatorId::Greater)) ++depth;
            else if (is_punct(n, PunctuatorId::RightShift)) depth += 2;
            else if (is_punct(n, PunctuatorId::Less)) --depth;
            if (is_class_key(n) && depth <= 0) return k;
            if (is_punct(n, PunctuatorId::Semicolon) || is_punct(n, PunctuatorId::Assign)) return kNone;
            if (match_[k] == kNone) continue;
            if (is_open_bracket(k) || is_punct(n, PunctuatorId::RightBrace)) return kNone;
            k = match_[k];
        }
        return kNone;
    }

    bool is_class_brace(std::size_t o) const { return class_key_of(o) != kNone; }

    // `struct S { constexpr S(int); };`: the name at `i` is a constructor's, which no lookup finds as a function.
    bool names_class_around(std::size_t i) const {
        const std::size_t key = open_[i] == kNone ? kNone : class_key_of(open_[i]);
        if (key == kNone) return false;
        const Node* name = at(after_attributes(key + 1));
        return is_id(name) && name->text == at(i)->text;
    }

    // Is a name declared in the braces at `o` a member of a class? An
    // enumerator belongs to what is around `enum { … }`.
    bool declares_members(std::size_t o) const {
        for (; o != kNone; o = open_[o]) {
            const std::size_t key = class_key_of(o);
            if (key == kNone) return false;
            if (!is_kw(at(key), KeywordId::Enum) && !is_kw(before(key), KeywordId::Enum)) return true;
        }
        return false;
    }

    void collect(std::size_t from, std::size_t to, std::size_t where) {
        for (std::size_t k = from; k < to; ++k)
            if (is_id(at(k)) && !is_qualified(k)) note_template(at(k)->text, where);
    }

    // `T::k`, `t.k`, `p->k`: a use, or a template its class declares too.
    bool is_qualified(std::size_t k) const {
        return is_punct(before(k), PunctuatorId::ScopeResolution)
            || is_punct(before(k), PunctuatorId::Dot)
            || is_punct(before(k), PunctuatorId::Arrow);
    }

    struct Head {
        std::size_t end = kNone;                      // behind its `>`
        std::unordered_set<std::string_view> names;   // no template among them
        std::vector<std::size_t> parameters;
    };

    // Does the `<` at `k` open a list, in a template-head or behind it? A
    // template is declared before it is named, a parameter and a member of
    // one are none (`M < 4`, `T::k < 3`). `sure`: only where the syntax says so.
    bool opens_list(std::size_t k, const Head& head, bool sure) const {
        const Node* name = before(k);
        if (!name) return false;
        if (name->kind == NodeKind::TokenKw) return !is_literal(name);
        if (!is_id(name)) return false;
        if (is_intrinsic(name) || is_kw(before(k, 2), KeywordId::Template)) return true;
        std::size_t root = k - 1;
        while (root >= 2 && is_punct(at(root - 1), PunctuatorId::ScopeResolution)
               && is_id(at(root - 2))) root -= 2;
        if (head.names.count(at(root)->text))
            return root != k - 1 && is_kw(before(root), KeywordId::Typename);
        return !sure && templates_.count(name->text) > 0;
    }

    Head read_head(std::size_t i, bool sure) {
        Head head;
        int depth = 1;
        bool in_default = false;
        for (std::size_t k = i + 2; k < n_; ++k) {
            const Node* x = at(k);
            if (match_[k] != kNone) {
                if (!is_open_bracket(k) || is_class_brace(k)) return head;
                k = match_[k];
            } else if (is_punct(x, PunctuatorId::Semicolon)) {
                return head;
            } else if (is_punct(x, PunctuatorId::Less)) {
                if (opens_list(k, head, sure)) ++depth;
            } else if (is_punct(x, PunctuatorId::Greater)
                       || is_punct(x, PunctuatorId::RightShift)) {
                depth -= is_punct(x, PunctuatorId::Greater) ? 1 : 2;
                if (depth <= 0) { head.end = k + 1; return head; }
            } else if (depth == 1 && is_punct(x, PunctuatorId::Assign)) {
                in_default = true;
            } else if (depth == 1 && is_punct(x, PunctuatorId::Comma)) {
                in_default = false;
            } else if (is_id(x)) {
                if (names_a_parameter(k)) {
                    head.parameters.push_back(k);
                    head.names.insert(x->text);
                } else if (names_a_template_parameter(k)) {
                    note_template(x->text, i);
                    types_.insert(x->text);
                } else if (depth == 1 && !in_default && ends_a_parameter(k)
                           && !starts_a_parameter(k) && !is_qualified(k)) {
                    head.names.insert(x->text);       // `std::size_t N`, `C<int> T`
                }
            }
        }
        return head;
    }

    bool ends_a_parameter(std::size_t k) const {
        const Node* next = at(k + 1);
        return is_punct(next, PunctuatorId::Comma) || is_punct(next, PunctuatorId::Greater)
            || is_punct(next, PunctuatorId::RightShift) || is_punct(next, PunctuatorId::Assign);
    }

    bool starts_a_parameter(std::size_t k) const {
        return is_punct(before(k), PunctuatorId::Comma) || is_punct(before(k), PunctuatorId::Less);
    }

    // `template <class> class TT`
    bool names_a_template_parameter(std::size_t k) const {
        const std::size_t key = is_punct(before(k), PunctuatorId::Ellipsis) ? 2 : 1;
        return (is_kw(before(k, key), KeywordId::Class) || is_kw(before(k, key), KeywordId::Typename))
            && is_punct(before(k, key + 1), PunctuatorId::Greater);
    }

    // `template < … > declaration`: every name that could be the one it
    // declares joins `templates_`. The set may only be too large: a name in
    // it that is no template costs a decision, a template that is missing
    // from it would be read as a variable. The exact declarator-id, where
    // the declaration shows it, does not count as a declaration of anything
    // else.
    void note_template_declaration(std::size_t i) {
        Head head = read_head(i, false);
        // A variable named like a template of another scope: `lim < N> int v;`
        if (head.end == kNone) head = read_head(i, true);
        std::size_t k = head.end;
        if (k == kNone) {
            for (k = i + 2; k < n_ && !is_punct(at(k), PunctuatorId::Semicolon); ++k)
                if (is_id(at(k))) note_template(at(k)->text, i);
            return;
        }
        template_parameters_.insert(head.parameters.begin(), head.parameters.end());
        bool constrained = false, alias = false;
        bool class_head = false;          // of a class whose name is not known
        std::size_t declarator = kNone;   // the last name outside `<…>`
        int depth = 0;
        for (; k < n_; ++k) {
            const Node* x = at(k);
            if (is_kw(x, KeywordId::Requires)) constrained = true;
            if (is_kw(x, KeywordId::Operator)) return;
            if (is_kw(x, KeywordId::Using)) alias = true;
            if (is_id(x)) {
                if (!is_qualified(k) && !head.names.count(x->text)) note_template(x->text, i);
                if (depth <= 0) declarator = k;
                continue;
            }
            if (is_class_key(x) && depth <= 0) {
                const std::size_t name = after_attributes(k + 1);
                class_head = true;
                if (is_id(at(name)) && (is_punct(at(name + 1), PunctuatorId::LeftBrace)
                                        || is_punct(at(name + 1), PunctuatorId::Semicolon)
                                        || is_punct(at(name + 1), PunctuatorId::Colon)
                                        || is_punct(at(name + 1), PunctuatorId::Comma)
                                        || is_punct(at(name + 1), PunctuatorId::Greater)
                                        || is_punct(at(name + 1), PunctuatorId::Assign)
                                        || is_id(at(name + 1)))) {
                    note_exact(name);
                    types_.insert(at(name)->text);
                    class_head = false;
                }
                continue;
            }
            if (is_punct(x, PunctuatorId::Less)) {
                if (opens_list(k, head, false)) ++depth;
                continue;
            }
            if (is_punct(x, PunctuatorId::Greater)) { --depth; continue; }
            if (is_punct(x, PunctuatorId::RightShift)) { depth -= 2; continue; }
            if (match_[k] != kNone) {
                if (!is_open_bracket(k)) return;
                const std::size_t close = match_[k];
                if (is_punct(x, PunctuatorId::LeftBrace)) {
                    // The body of a requires-expression, or the end.
                    if (!is_requires_body(k)) {
                        note_declarator(declarator, k, false, class_head);
                        return;
                    }
                    k = close;
                    continue;
                }
                const bool more = is_punct(at(close + 1), PunctuatorId::LeftParen)
                    || is_punct(at(close + 1), PunctuatorId::LeftBracket);
                const bool named = (is_id(before(k)) && !is_intrinsic(before(k)))
                    || is_punct(before(k), PunctuatorId::Greater);
                if (depth <= 0) note_declarator(declarator, k, alias, class_head);
                // The parameters: what follows declares nothing. `T (*f(T))[2]`
                // and `T (f)(T)` have the name inside their first group.
                if (is_punct(x, PunctuatorId::LeftParen) && !constrained && !more
                    && depth <= 0 && named) return;
                for (; k < close; ++k)                // `requires (M > 0)`: M is none
                    if (is_id(at(k)) && !is_qualified(k) && !head.names.count(at(k)->text))
                        note_template(at(k)->text, i);
                continue;
            }
            if (is_punct(x, PunctuatorId::Semicolon)
                || (is_punct(x, PunctuatorId::Assign) && depth <= 0)
                || (is_punct(x, PunctuatorId::Colon) && !constrained)) {
                note_declarator(declarator, k, alias, class_head);
                return;
            }
        }
    }

    void note_exact(std::size_t name) {
        if (declared_by_template_.insert(name).second && open_[name] != kNone)
            nested_templates_[at(name)->text].push_back(open_[name]);
    }

    void note_declarator(std::size_t name, std::size_t end, bool alias, bool class_head) {
        if (name == kNone || name + 1 != end
            || is_punct(before(name), PunctuatorId::ScopeResolution)) return;
        note_exact(name);
        if (alias || is_punct(at(end), PunctuatorId::Colon))
            types_.insert(at(name)->text);
        else if (!class_head)
            values_.insert(at(name)->text);
    }

    // `struct [[a]] S`, `struct alignas(8) S`, `struct __attribute__((a)) S`
    std::size_t after_attributes(std::size_t k) const {
        while (k < n_) {
            const bool word = is_kw(at(k), KeywordId::Alignas) || is_intrinsic(at(k));
            const std::size_t group = word ? k + 1 : k;
            if (group >= n_ || match_[group] == kNone || !is_open_bracket(group)
                || is_punct(at(group), PunctuatorId::LeftBrace)
                || (word && !is_punct(at(group), PunctuatorId::LeftParen))) break;
            k = match_[group] + 1;
        }
        return k;
    }

    static bool is_intrinsic(const Node* n) {
        return is_id(n) && n->text.size() > 2 && n->text.substr(0, 2) == "__";
    }

    // `class T`, `typename... Ts`, `int N` in a template-parameter-list.
    bool names_a_parameter(std::size_t k) const {
        if (!ends_a_parameter(k)) return false;
        const Node* prev = before(k);
        if (is_punct(prev, PunctuatorId::Ellipsis)) prev = before(k, 2);
        const Node* head = is_punct(before(k), PunctuatorId::Ellipsis) ? before(k, 3) : before(k, 2);
        if (is_punct(head, PunctuatorId::Greater)) return false;  // `template<class> class TT`
        return is_kw(prev, KeywordId::Class) || is_kw(prev, KeywordId::Typename)
            || is_type_keyword(prev);
    }

    // [dcl.fct]/22: `void f(auto x)` declares a template.
    void note_abbreviated_template(std::size_t i) {
        for (std::size_t o = open_[i]; o != kNone; o = open_[o]) {
            if (!is_punct(at(o), PunctuatorId::LeftParen)) return;
            if (is_id(before(o))) note_template(before(o)->text, o);
            // `void (f)(auto x)`
            if (is_punct(before(o), PunctuatorId::RightParen)) collect(match_[o - 1], o, o);
        }
    }

    // May the name at `i` be a declaration's, other than a template's?
    // Again too many is the safe side.
    bool declares_something_else(std::size_t i) const {
        const Node* prev = before(i);
        const Node* next = at(i + 1);
        if (!prev) return false;
        if (is_class_key(prev) || is_kw(prev, KeywordId::Typename)
            || is_kw(prev, KeywordId::Namespace) || is_kw(prev, KeywordId::Using))
            return !is_punct(next, PunctuatorId::Less)
                && !is_punct(next, PunctuatorId::ScopeResolution);
        if (!next) return false;
        if (next->kind == NodeKind::TokenPunct) {
            switch (next->punct_id) {
                case PunctuatorId::Assign: case PunctuatorId::Semicolon:
                case PunctuatorId::Comma: case PunctuatorId::RightParen:
                case PunctuatorId::LeftParen: case PunctuatorId::LeftBrace:
                case PunctuatorId::RightBrace: case PunctuatorId::LeftBracket:
                case PunctuatorId::RightBracket: case PunctuatorId::Colon:
                case PunctuatorId::Greater: case PunctuatorId::RightShift:
                    break;
                default:
                    return false;
            }
        } else if (!(is_id(next) && next->text == "__attribute__")
                   && !(is_kw(next, KeywordId::Asm))) {
            return false;
        }
        const bool calls = is_punct(next, PunctuatorId::LeftParen)
            || is_punct(next, PunctuatorId::LeftBrace);
        if (is_punct(next, PunctuatorId::LeftParen) && names_class_around(i)) return false;
        if (is_id(prev)) return true;
        // `const int constexpr x = 3;`: the specifiers stand in any order.
        if (is_type_keyword(prev) || is_kw(prev, KeywordId::Const)
            || is_kw(prev, KeywordId::Volatile) || is_kw(prev, KeywordId::Constexpr)
            || is_kw(prev, KeywordId::Constinit) || is_kw(prev, KeywordId::Static)
            || is_kw(prev, KeywordId::Extern) || is_kw(prev, KeywordId::Inline)
            || is_kw(prev, KeywordId::ThreadLocal) || is_kw(prev, KeywordId::Mutable)
            || is_kw(prev, KeywordId::Typedef)) return true;
        if (prev->kind != NodeKind::TokenPunct) return false;
        // `struct S { … } x{3};`, not `} f(3);`
        if (is_punct(prev, PunctuatorId::RightBrace))
            return !calls || is_class_brace(match_[i - 1]);
        switch (prev->punct_id) {
            case PunctuatorId::Greater: case PunctuatorId::RightShift:
            case PunctuatorId::Star: case PunctuatorId::Amp:
            case PunctuatorId::LogicalAnd: case PunctuatorId::Ellipsis:
            case PunctuatorId::RightParen: case PunctuatorId::RightBracket:
                return true;
            case PunctuatorId::Comma:
                return !stands_in_argument_list(i);
            case PunctuatorId::LeftParen: case PunctuatorId::LeftBracket:
            case PunctuatorId::LeftBrace:
                return !calls;
            default:
                return false;
        }
    }

    // `int a, b;` declares `b`, `X<a, b>` does not: no declarator list
    // reaches a `>` before an initializer or its end.
    bool stands_in_argument_list(std::size_t i) const {
        int depth = 0;
        for (std::size_t k = i + 1; k < n_; ++k) {
            const Node* x = at(k);
            if (is_id(x) || is_type_keyword(x) || is_kw(x, KeywordId::Const)) continue;
            if (match_[k] != kNone) {
                if (!is_open_bracket(k) || is_punct(x, PunctuatorId::LeftBrace)) return false;
                k = match_[k];
                continue;
            }
            if (is_punct(x, PunctuatorId::Less)) ++depth;
            else if (is_punct(x, PunctuatorId::Greater)) --depth;
            else if (is_punct(x, PunctuatorId::RightShift)) depth -= 2;
            else if (!is_punct(x, PunctuatorId::Comma) && !is_punct(x, PunctuatorId::Star)
                     && !is_punct(x, PunctuatorId::Amp) && !is_punct(x, PunctuatorId::LogicalAnd)
                     && !is_punct(x, PunctuatorId::ScopeResolution)
                     && !is_punct(x, PunctuatorId::Ellipsis)) return false;
            if (depth < 0) return true;
        }
        return false;
    }

    // ---- a name declared both ways -----------------------------------

    // Is the name at `i`, a member of `others_`, surely declared there as
    // something with block scope (`T x = 1;`, `const T& x)`, `auto [x, y]`)?
    bool surely_declares(std::size_t i) const {
        const Node* prev = before(i);
        if (is_punct(at(i + 1), PunctuatorId::Greater)
            || is_punct(at(i + 1), PunctuatorId::RightShift)) return false;
        if (is_id(prev) || is_type_keyword(prev)) return true;
        // `decltype(e) x = 1;`
        if (is_punct(prev, PunctuatorId::RightParen)
            && is_kw(before(match_[i - 1]), KeywordId::Decltype)) return true;
        const bool in_parens = open_[i] != kNone
            && is_punct(at(open_[i]), PunctuatorId::LeftParen);
        std::size_t k = i;
        while (is_punct(before(k), PunctuatorId::Amp) || is_punct(before(k), PunctuatorId::Star)
               || is_punct(before(k), PunctuatorId::LogicalAnd)
               || is_kw(before(k), KeywordId::Const) || is_kw(before(k), KeywordId::Volatile)
               || is_kw(before(k), KeywordId::Constexpr) || is_kw(before(k), KeywordId::Static)
               || is_kw(before(k), KeywordId::Extern) || is_kw(before(k), KeywordId::Inline)
               || is_kw(before(k), KeywordId::Constinit)
               || is_kw(before(k), KeywordId::ThreadLocal)) --k;
        // `struct S { … } x{3};`
        if (is_punct(before(k), PunctuatorId::RightBrace)) return is_class_brace(match_[k - 1]);
        if (k == i) return false;
        if (is_type_keyword(before(k))) return true;
        // `const T& x`
        return is_id(before(k)) && is_kw(before(k, 2), KeywordId::Const) && !in_parens;
    }

    // `enum { x }`, `auto [x, y]`, `int (x)`: the declaration at `d` stands in
    // brackets of its own, and those directly in the block at `block`.
    bool declared_inside_brackets(std::size_t d, std::size_t block) const {
        const std::size_t o = open_[d];
        if (o == kNone || open_[o] != block) return false;
        if (is_punct(at(o), PunctuatorId::LeftBrace)) {
            if (!is_punct(before(d), PunctuatorId::LeftBrace)
                && !is_punct(before(d), PunctuatorId::Comma)) return false;
            std::size_t k = o;     // `enum E : unsigned long {`, not `enum class`
            while (is_id(before(k)) || is_type_keyword(before(k))
                   || is_punct(before(k), PunctuatorId::Colon)
                   || is_punct(before(k), PunctuatorId::ScopeResolution)) --k;
            return is_kw(before(k), KeywordId::Enum);
        }
        std::size_t k = o;
        while (is_punct(before(k), PunctuatorId::Amp) || is_punct(before(k), PunctuatorId::Star)
               || is_punct(before(k), PunctuatorId::LogicalAnd)) --k;
        if (is_punct(at(o), PunctuatorId::LeftBracket))
            return is_kw(before(k), KeywordId::Auto);
        return is_punct(at(o), PunctuatorId::LeftParen) && d + 1 == match_[o]
            && is_type_keyword(before(k));
    }

    // `int a = 1, x = 2;`: a declarator that is not the first. `f(), x(2);`
    // declares nothing.
    bool declares_in_list(std::size_t d) const {
        std::size_t k = d;
        while (is_punct(before(k), PunctuatorId::Star) || is_punct(before(k), PunctuatorId::Amp)
               || is_punct(before(k), PunctuatorId::LogicalAnd)) --k;
        if (!is_punct(before(k), PunctuatorId::Comma)) return false;
        while (k > 0) {
            const Node* n = at(k - 1);
            if (is_punct(n, PunctuatorId::Semicolon) || is_punct(n, PunctuatorId::RightBrace)) {
                // The braces of `int a{1}, x{2};` belong to the statement.
                if (is_punct(n, PunctuatorId::RightBrace) && is_class_brace(match_[k - 1]))
                    return true;
                if (is_punct(n, PunctuatorId::Semicolon)
                    || !is_punct(at(k), PunctuatorId::Comma)) break;
            }
            if (match_[k - 1] != kNone) {
                if (is_open_bracket(k - 1)) break;
                k = match_[k - 1];
            } else {
                --k;
            }
        }
        while (is_kw(at(k), KeywordId::Static) || is_kw(at(k), KeywordId::Const)
               || is_kw(at(k), KeywordId::Constexpr)) ++k;
        return is_type_keyword(at(k)) || (is_id(at(k)) && is_id(at(k + 1)));
    }

    enum class BraceKind {
        Function,    // the body after `name ( … )`
        Statement,   // a compound statement, a lambda's body, a braced list, a body
                     // behind a trailing return type or a requires-clause
        Other,       // of a class, an enumeration, a namespace, or not known
    };
    struct Brace {
        BraceKind kind = BraceKind::Other;
        std::size_t group = kNone;   // the parentheses in front of it
    };

    Brace brace_at(std::size_t o) const {
        std::size_t head = o;
        while (head > 0 && (is_kw(at(head - 1), KeywordId::Const)
                            || is_kw(at(head - 1), KeywordId::Noexcept)
                            || is_kw(at(head - 1), KeywordId::Mutable))) --head;
        Brace b;
        if (is_punct(before(head), PunctuatorId::RightParen)) {
            b.group = match_[head - 1];
            const Node* intro = before(b.group);
            if (is_kw(intro, KeywordId::If) || is_kw(intro, KeywordId::For)
                || is_kw(intro, KeywordId::While) || is_kw(intro, KeywordId::Switch)
                || is_kw(intro, KeywordId::Constexpr) || is_kw(intro, KeywordId::Catch)
                || is_kw(intro, KeywordId::Requires)
                || is_punct(intro, PunctuatorId::RightBracket)) {   // a lambda
                b.kind = BraceKind::Statement;
            } else if ((is_id(intro) && !is_intrinsic(intro))
                       || is_kw(before(b.group, 2), KeywordId::Operator)
                       || is_kw(before(b.group, 3), KeywordId::Operator)) {
                b.kind = BraceKind::Function;
            }
            return b;
        }
        const Node* intro = before(o);
        if (is_punct(intro, PunctuatorId::Semicolon)
            || is_punct(intro, PunctuatorId::LeftBrace)
            || is_punct(intro, PunctuatorId::RightBrace)
            || is_kw(intro, KeywordId::Else) || is_kw(intro, KeywordId::Do)
            || is_kw(intro, KeywordId::Try)
            || is_punct(intro, PunctuatorId::Colon)
            || (is_punct(intro, PunctuatorId::RightBracket)      // not `[[a]] {`
                && !is_punct(before(o, 2), PunctuatorId::RightBracket))
            // the braces of an initializer list
            || is_punct(intro, PunctuatorId::Assign)
            || is_punct(intro, PunctuatorId::Comma)
            || is_punct(intro, PunctuatorId::LeftParen)
            || is_kw(intro, KeywordId::Return)
            // `int x{`, `S<int>{`, `int{`, and `auto f() -> int {`
            || ((is_id(intro) || is_type_keyword(intro) || is_kw(intro, KeywordId::True)
                 || is_kw(intro, KeywordId::False) || is_punct(intro, PunctuatorId::Greater)
                 || is_punct(intro, PunctuatorId::RightShift))
                && !is_class_brace(o) && !is_namespace_brace(o))) b.kind = BraceKind::Statement;
        return b;
    }

    // Where can a name find the declaration at `d`? A parameter in its
    // function or template, a local variable in the rest of its block, anything else
    // from its scope's start to the end of the file: a class is a base, a
    // namespace is nominated by a using-directive. Too far is the safe side.
    Declared reach_of(std::size_t d) const {
        if (template_parameters_.count(d)) return {d, d, end_of_declaration(d + 1), false, true};
        std::size_t o = open_[d];
        while (o != kNone && is_punct(at(o), PunctuatorId::LeftBracket)) o = open_[o];  // auto [x, y]
        if (o == kNone) return {d, d, n_};
        if (is_punct(at(o), PunctuatorId::LeftBrace)) {
            if (brace_at(o).kind == BraceKind::Other) return {d, o, n_, declares_members(o)};
            return {d, d, match_[o], false, true};
        }
        // `int (*x)[2]`, `int (x)`: a declarator in parentheses, declared
        // where those stand.
        std::size_t k = d;
        while (is_punct(before(k), PunctuatorId::Amp) || is_punct(before(k), PunctuatorId::Star)
               || is_punct(before(k), PunctuatorId::LogicalAnd)
               || is_kw(before(k), KeywordId::Const)) --k;
        if (k == 0 || k - 1 == o || is_punct(before(k), PunctuatorId::ScopeResolution)) {
            Declared outer = reach_of(o);
            outer.at = d;
            return outer;
        }
        return {d, o, end_of_declaration(match_[o] + 1), false, true};
    }

    // The end of the body or of the statement whose tokens go on at `k`.
    std::size_t end_of_declaration(std::size_t k) const {
        for (; k < n_; ++k) {
            const Node* x = at(k);
            if (is_punct(x, PunctuatorId::Semicolon)) {
                if (!is_kw(at(k + 1), KeywordId::Else)) break;
            } else if (match_[k] != kNone) {
                if (!is_open_bracket(k)) break;
                const std::size_t open = k;
                k = match_[k];
                if (!is_punct(x, PunctuatorId::LeftBrace) || is_requires_body(open)) continue;
                // `: a{1} {`, `} else {`, `} catch (`
                const Node* next = at(k + 1);
                if (next && !is_kw(next, KeywordId::Else) && !is_kw(next, KeywordId::Catch)
                    && (next->kind != NodeKind::TokenPunct
                        || is_punct(next, PunctuatorId::Semicolon)
                        || is_punct(next, PunctuatorId::RightBrace))) break;
            }
        }
        return k;
    }

    // `requires { … }`, `requires (T x) { … }`
    bool is_requires_body(std::size_t brace) const {
        if (is_punct(before(brace), PunctuatorId::RightParen)) brace = match_[brace - 1];
        return is_kw(before(brace), KeywordId::Requires);
    }

    // Is a variable of this name declared in a block around `i`, or as a
    // parameter of the function `i` stands in, before it, or as a member of the
    // class that function is defined in? Walks out no further: past those stand
    // the bases of the class and namespaces with using-directives.
    bool hidden_by_local(std::size_t i) const {
        const auto it = others_.find(at(i)->text);
        if (it == others_.end()) return false;
        const auto declared_in = [&](std::size_t bracket, bool block) {
            auto d = std::lower_bound(it->second.begin(), it->second.end(), bracket,
                                      [](const Declared& e, std::size_t b) { return e.at < b; });
            for (; d != it->second.end() && d->at < i; ++d) {
                if (block && declared_inside_brackets(d->at, bracket)) return true;
                if (open_[d->at] != bracket) continue;
                if (block && declares_in_list(d->at)) return true;
                // Outside a block `int count(int);` may be one of several
                // functions, a template among them.
                if (surely_declares(d->at)
                    && (block || !is_punct(at(d->at + 1), PunctuatorId::LeftParen))) return true;
            }
            return false;
        };
        for (std::size_t o = open_[i]; o != kNone; o = open_[o]) {
            if (!is_punct(at(o), PunctuatorId::LeftBrace)) {
                // `for (int x = 0; x < y; …)`
                if (declared_in(o, false)) return true;
                continue;
            }
            if (names_again(o, i)) return false;
            const Brace brace = brace_at(o);
            const std::size_t group = brace.group;
            const bool inside_function = brace.kind == BraceKind::Statement;
            if (declared_in(o, brace.kind != BraceKind::Other)) return true;
            if (group != kNone && declared_in(group, false)) return true;
            if (brace.kind == BraceKind::Function) return hidden_by_own_member(open_[o], i);
            if (!inside_function) return false;
        }
        return false;
    }

    // Has the class whose braces open at `o` a data member of the name at `i`?
    // The body of a member function finds one declared further down as well.
    bool hidden_by_own_member(std::size_t o, std::size_t i) const {
        if (o == kNone || !is_class_brace(o) || names_again(o, match_[o])) return false;
        const auto& declared = others_.find(at(i)->text)->second;
        return std::any_of(declared.begin(), declared.end(), [&](const Declared& d) {
            return open_[d.at] == o
                && (declares_in_list(d.at)
                    || (surely_declares(d.at)
                        && !is_punct(at(d.at + 1), PunctuatorId::LeftParen)));
        });
    }

    // Is the unqualified name at `i` a variable of the file, and every
    // template of the name a member of some namespace, `int count = 3;` beside
    // `std::count`? A using-directive for that one would make it ambiguous.
    bool names_variable_of_the_file(std::size_t i) const {
        const std::string_view name = at(i)->text;
        const auto it = others_.find(name);
        if (it == others_.end() || file_templates_.count(name)
            || member_templates_.count(name)) return false;
        for (std::size_t o = open_[i]; o != kNone; o = open_[o]) {
            if (is_namespace_brace(o)) return false;
            if (names_again(o, i)) return false;
        }
        return std::any_of(it->second.begin(), it->second.end(), [&](const Declared& d) {
            if (d.at >= i) return false;
            if (declared_inside_brackets(d.at, kNone)) return true;
            return open_[d.at] == kNone
                && (declares_in_list(d.at)
                    || (surely_declares(d.at)
                        && !is_punct(at(d.at + 1), PunctuatorId::LeftParen)));
        });
    }

    // `game::count < 8 && y > (2)` beside `std::count`: is the name at `i`, behind a `::`, a variable or an
    // enumerator of the scope in front of it? Which scope `game` names takes lookup, so every scope of that name
    // has to declare such a variable itself, and none a template so called: `b::detail` may have the
    // `count` of a using-declaration or of a base class where `a::detail` has a variable.
    // What a namespace or a class declares itself hides what its using-directives and its bases bring.
    bool names_variable_of_its_scope(std::size_t i) const {
        const std::string_view name = at(i)->text;
        const auto it = others_.find(name);
        if (it == others_.end() || !is_punct(before(i), PunctuatorId::ScopeResolution)) return false;
        const auto variable = [&](const Declared& d) {
            return d.at < i && (declares_in_list(d.at)
                                || (surely_declares(d.at) && !is_punct(at(d.at + 1), PunctuatorId::LeftParen)));
        };
        const Node* scope = before(i, 2);
        if (!is_id(scope)) {   // `::count`
            return !is_punct(scope, PunctuatorId::Greater) && !is_punct(scope, PunctuatorId::RightShift)
                && !is_punct(scope, PunctuatorId::RightParen) && !file_templates_.count(name)
                && std::any_of(it->second.begin(), it->second.end(), [&](const Declared& d) {
                       return open_[d.at] == kNone && variable(d);
                   });
        }
        std::vector<std::string> open = scopes_in_front_of(i);   // those without the variable so far
        if (open.empty()) return false;
        bool has_template = false;
        if (const auto known = template_scopes_.find(name); known != template_scopes_.end())
            for (const std::size_t o : known->second)
                each_scope(o, [&](const std::string& path) {
                    has_template = has_template || std::find(open.begin(), open.end(), path) != open.end();
                });
        if (has_template) return false;
        const auto declared_in = [&](std::size_t o) {
            each_scope(o, [&](const std::string& path) {
                open.erase(std::remove(open.begin(), open.end(), path), open.end());
            });
        };
        for (const Declared& d : it->second) {
            const std::size_t o = open_[d.at];
            if (o == kNone || d.at >= i) continue;
            if (is_enumeration(o)) {
                declared_in(o);
                if (declared_inside_brackets(d.at, open_[o])) declared_in(open_[o]);
            } else if (variable(d)) {
                declared_in(o);
            }
        }
        return open.empty();
    }

    // `n::a<I> + 1` beside an `int a` of some class: is the name at `i`, behind a `::`, a template that every
    // scope of the name in front of it declares, and none of them anything else so called?
    bool names_template_of_its_scope(std::size_t i) const {
        const auto declared = nested_templates_.find(at(i)->text);
        if (declared == nested_templates_.end() || !is_punct(before(i), PunctuatorId::ScopeResolution)
            || !is_id(before(i, 2))) return false;
        const std::vector<std::string> scopes = scopes_in_front_of(i);
        if (scopes.empty()) return false;
        std::vector<std::string> open = scopes;   // those without the template so far
        for (const std::size_t o : declared->second)
            each_scope(o, [&](const std::string& path) { open.erase(std::remove(open.begin(), open.end(), path), open.end()); });
        if (!open.empty()) return false;
        const auto it = others_.find(at(i)->text);
        if (it == others_.end()) return true;
        bool other = false;
        const auto declares_other = [&](const std::string& path) {
            other = other || std::find(scopes.begin(), scopes.end(), path) != scopes.end();
        };
        for (const Declared& d : it->second) {
            if (d.local || open_[d.at] == kNone) continue;
            each_scope(open_[d.at], declares_other);
            if (is_enumeration(open_[d.at])) each_scope(open_[open_[d.at]], declares_other);
            if (other) return false;
        }
        return true;
    }

    bool is_enumeration(std::size_t o) const {
        const std::size_t key = class_key_of(o);
        return key != kNone && (is_kw(at(key), KeywordId::Enum) || is_kw(before(key), KeywordId::Enum));
    }

    // The scopes that have what is declared in the braces at `o` among their members.
    template <class F> void each_scope(std::size_t o, const F& f) const {
        for (; o != kNone; o = open_[o]) {
            if (!name_of_scope(o).empty()) f(path_of_scope(o));
            if (!is_namespace_brace(o) || is_named_namespace(o)) return;
        }
    }

    // The paths of all scopes that the name in front of the `::` at `i - 1` may mean; none where it may be a type
    // declared with `using`, or a template parameter.
    std::vector<std::string> scopes_in_front_of(std::size_t i) const {
        std::vector<std::string_view> names{before(i, 2)->text};
        for (std::size_t s = 0; s < names.size(); ++s) {
            const auto named = others_.find(names[s]);
            if (named == others_.end()) continue;
            for (const Declared& d : named->second) {
                if (is_kw(before(d.at), KeywordId::Namespace)) {   // `namespace g = game;`
                    std::size_t k = d.at + 1;
                    while (k < n_ && !is_punct(at(k), PunctuatorId::Semicolon)) ++k;
                    if (is_id(before(k)) && std::find(names.begin(), names.end(), before(k)->text) == names.end())
                        names.push_back(before(k)->text);
                } else if (names_a_type(d.at) || (template_parameters_.count(d.at) && d.from <= i && i <= d.to)) {
                    return {};                                     // of whatever that type is
                }
            }
        }
        std::vector<std::string> paths;
        for (const std::string_view n : names)
            if (const auto known = named_scopes().find(n); known != scopes_.end())
                for (const std::size_t o : known->second) paths.push_back(path_of_scope(o));
        return paths;
    }

    // The braces of every namespace, class and enumeration, by its last name.
    const std::unordered_map<std::string_view, std::vector<std::size_t>>& named_scopes() const {
        if (scopes_.empty())
            for (std::size_t o = 0; o < n_; ++o)
                if (is_open_bracket(o) && is_punct(at(o), PunctuatorId::LeftBrace))
                    if (const std::string_view name = name_of_scope(o); !name.empty()) scopes_[name].push_back(o);
        return scopes_;
    }

    // `a::detail` for the braces at `o`: the same for each part of a namespace. A class has
    // one definition, and its specializations have others: its braces tell them apart.
    std::string path_of_scope(std::size_t o) const {
        if (!is_namespace_brace(o)) return "{" + std::to_string(o);
        std::string path;
        for (; o != kNone; o = open_[o]) {
            std::string part;
            for (std::size_t k = o; is_id(before(k)) || is_punct(before(k), PunctuatorId::ScopeResolution); --k)
                if (is_id(before(k))) part = std::string(before(k)->text) + "::" + part;
            path = part + path;
        }
        return path;
    }

    // `using S = …;`, `typedef … S;`: is the name declared at `d` another one of some type?
    bool names_a_type(std::size_t d) const {
        if (is_kw(before(d), KeywordId::Using)) return true;
        for (std::size_t k = d; k-- > 0;) {
            const Node* n = at(k);
            if (is_kw(n, KeywordId::Typedef)) return true;
            if (is_punct(n, PunctuatorId::Semicolon) || is_open_bracket(k)) return false;
            if (match_[k] != kNone) k = match_[k];
        }
        return false;
    }

    // The last name of the namespace, the class or the enumeration whose braces open at `o`; empty for none.
    std::string_view name_of_scope(std::size_t o) const {
        const std::size_t key = class_key_of(o);
        if (key == kNone)
            return is_namespace_brace(o) && is_id(before(o)) ? before(o)->text : std::string_view{};
        std::size_t k = after_attributes(key + 1);
        while (is_id(at(k)) && is_punct(at(k + 1), PunctuatorId::ScopeResolution)) k += 2;
        return is_id(at(k)) ? at(k)->text : std::string_view{};
    }

    // Does a using-declaration in the block at `o` bring the name at `i`
    // back, `{ using ::f; f<int>(1); }`? It may name the template.
    bool names_again(std::size_t o, std::size_t i) const {
        for (std::size_t k = o + 1; k < i; ++k) {
            if (is_open_bracket(k)) {
                if (match_[k] > i) return false;
                k = match_[k];
            } else if (is_kw(at(k), KeywordId::Using)) {
                for (; k < i && !is_punct(at(k), PunctuatorId::Semicolon); ++k)
                    if (is_id(at(k)) && at(k)->text == at(i)->text
                        && is_punct(before(k), PunctuatorId::ScopeResolution)) return true;
            }
        }
        return false;
    }

    // Is the name at `i` declared as something else than a template before
    // it or in a class around it? A program that uses a template without its
    // header, in a template nothing instantiates, may still declare a
    // variable of that name further down.
    bool something_else_declared(std::size_t i) const {
        const auto it = others_.find(at(i)->text);
        if (it == others_.end()) return false;
        if (it->second.front().at < i) return true;
        return something_else_found(i);
    }

    // The same of the declarations that lookup from `i` can find: a
    // parameter `f` of another function hides no template `f`, and a member
    // of a class is found from inside a class only.
    bool something_else_found(std::size_t i) const {
        const auto it = others_.find(at(i)->text);
        if (it == others_.end()) return false;
        bool in_class = false;
        const bool qualified = is_punct(before(i), PunctuatorId::ScopeResolution);
        for (const Declared& d : it->second) {
            if (i < d.from || d.to < i || (qualified && d.local) || in_a_namespace_apart(d, i)) continue;
            if (!d.of_class) return true;
            in_class = true;
        }
        return in_class && may_name_class_member(i);
    }

    // Is the plain name at `i` a template that a class around it declares? A member of the class hides those of its
    // bases and what is outside. Whatever may declare the name between the two leaves it open.
    bool names_template_of_own_class(std::size_t i) const {
        const auto declared = nested_templates_.find(at(i)->text);
        if (declared == nested_templates_.end() || is_punct(before(i), PunctuatorId::ScopeResolution)) return false;
        const std::vector<Declared>& others = others_.find(at(i)->text)->second;
        const auto other_in = [&](std::size_t bracket) {
            return std::any_of(others.begin(), others.end(), [&](const Declared& d) { return open_[d.at] == bracket; });
        };
        for (std::size_t o = open_[i]; o != kNone; o = open_[o]) {
            if (other_in(o)) return false;
            if (!is_punct(at(o), PunctuatorId::LeftBrace)) continue;
            if (names_again(o, i)) return false;
            const std::size_t key = class_key_of(o);
            if (key == kNone) {
                if (is_namespace_brace(o)) return false;
                const std::size_t group = brace_at(o).group;
                if (group != kNone && other_in(group)) return false;
                continue;
            }
            if (std::find(declared->second.begin(), declared->second.end(), o) != declared->second.end()) return true;
            for (std::size_t k = key; k < o; ++k)
                if (is_punct(at(k), PunctuatorId::Colon)) return false;   // a base may have the name
        }
        return false;
    }

    // `namespace detail { int table[8]; }`: the plain name `table` at `i` finds that variable from
    // inside of `detail`, in the definition of `detail::f`, and behind a using-directive or a
    // using-declaration only.
    bool in_a_namespace_apart(const Declared& d, std::size_t i) const {
        const std::size_t o = d.of_class ? kNone : open_[d.at];
        if (o == kNone || !is_namespace_brace(o) || !is_named_namespace(o)
            || is_punct(before(i), PunctuatorId::ScopeResolution)) return false;
        const std::string_view name = at(o - 1)->text;
        if (used_namespaces_.count(name)) return false;
        for (std::size_t p = i; p != kNone; p = open_[p]) {
            const std::size_t around = open_[p];
            if (around != kNone && !is_namespace_brace(around) && !is_class_brace(around)) continue;
            // The declaration that `i` stands in: `namespace detail {`, `int detail::f(int a = …) {`, `bool detail::S::flag = …`.
            for (std::size_t k = p; k-- > 0;) {
                // `detail::S::S() : a{1}, b{2} {`
                if (is_punct(at(k), PunctuatorId::Semicolon) || is_open_bracket(k)
                    || (is_punct(at(k), PunctuatorId::RightBrace) && !is_punct(at(k + 1), PunctuatorId::Comma)
                        && !is_punct(at(k + 1), PunctuatorId::LeftBrace))) break;
                if (match_[k] != kNone) k = match_[k];
                else if (is_id(at(k)) && at(k)->text == name) return false;
            }
        }
        return true;
    }

    // The names in `using namespace a::b;` and `using a::b::x;`.
    void note_using(std::size_t i) {
        for (++i; i < n_ && !is_punct(at(i), PunctuatorId::Semicolon) && !is_punct(at(i), PunctuatorId::Assign); ++i)
            if (is_id(at(i))) used_namespaces_.insert(at(i)->text);
    }

    // Which names stand in front of a `::`: `namespace n {`, `namespace m = n;`,
    // `struct S`, `using S = …`, `template <class S>`.
    void note_scope_name(std::size_t i) {
        std::size_t k = i;
        while (is_punct(before(k), PunctuatorId::ScopeResolution) && is_id(before(k, 2))) k -= 2;
        if (is_kw(before(k), KeywordId::Namespace)) namespaces_.insert(at(i)->text);
        else if (is_punct(at(i + 1), PunctuatorId::ScopeResolution)) return;   // `struct n::S {`
        else if (is_class_key(before(i)) || is_kw(before(i), KeywordId::Typename)
                 || (is_kw(before(i), KeywordId::Using) && is_punct(at(i + 1), PunctuatorId::Assign)))
            classes_.insert(at(i)->text);
    }

    // Is the name at `i` the last one of `typename M::template apply<int>`, or of `M::template apply<int>` in a place where
    // the first word may be missing ([temp.res.general]/4)? What else is named `apply` says nothing about it.
    bool is_named_by_a_dependent_class(std::size_t i) const {
        if (is_kw(before(i), KeywordId::Template)) return true;
        std::size_t k = i;
        while (true) {
            if (is_kw(before(k), KeywordId::Template)) --k;
            if (!is_punct(before(k), PunctuatorId::ScopeResolution)) break;
            --k;
            for (int depth = 0; k > 0;) {   // `X<T>::`
                const Node* n = before(k);
                depth += is_punct(n, PunctuatorId::Greater) ? 1 : is_punct(n, PunctuatorId::RightShift) ? 2 : 0;
                if (depth <= 0) break;
                depth -= is_punct(n, PunctuatorId::Less);
                --k;
            }
            if (is_id(before(k))) --k;
        }
        return k != i && is_kw(before(k), KeywordId::Typename);
    }

    bool is_namespace_name(const Node* n) const {
        return is_id(n) && namespaces_.count(n->text) && !classes_.count(n->text);
    }

    // Could lookup find a member of a class for the name at `i`? Not for
    // `std::f` ([namespace.qual]), and for a plain `f` in a class or in what
    // defines a member of one, `int S::g() { … }`, only.
    bool may_name_class_member(std::size_t i) const {
        if (is_punct(before(i), PunctuatorId::ScopeResolution))
            return !is_namespace_name(before(i, 2));
        std::size_t p = i;
        for (std::size_t o = open_[i]; o != kNone && !is_namespace_brace(o); o = open_[o]) {
            if (declares_members(o)) return true;
            p = o;
        }
        for (std::size_t k = p; k-- > 0;) {
            const Node* n = at(k);
            if (is_punct(n, PunctuatorId::Semicolon)) return false;
            if (match_[k] != kNone) {
                if (is_open_bracket(k)) return false;
                // `S::S() : a{1}, b{2} {`
                if (is_punct(n, PunctuatorId::RightBrace) && !is_punct(at(k + 1), PunctuatorId::Comma)
                    && !is_punct(at(k + 1), PunctuatorId::LeftBrace)) return false;
                k = match_[k];
            } else if (is_punct(n, PunctuatorId::ScopeResolution)
                       && (is_id(before(k)) ? !is_namespace_name(before(k))   // `S<T>::g`
                                            : is_punct(before(k), PunctuatorId::Greater)
                                              || is_punct(before(k), PunctuatorId::RightShift))) {
                return true;
            }
        }
        return false;
    }

    // Does a declaration in a class, a namespace or the file start with the
    // name at `i`? No expression stands there: `array<T, 2> a;` names a
    // template, whether or not the file includes its header.
    bool starts_member_declaration(std::size_t i) const {
        const std::size_t o = open_[i];
        if (o != kNone && !is_namespace_brace(o) && !is_class_brace(o)) return false;
        const Node* prev = before(i);
        if (!prev || o == i - 1) return true;
        if (prev->kind == NodeKind::TokenKw)
            return is_kw(prev, KeywordId::Static) || is_kw(prev, KeywordId::Const)
                || is_kw(prev, KeywordId::Constexpr) || is_kw(prev, KeywordId::Inline)
                || is_kw(prev, KeywordId::Mutable) || is_kw(prev, KeywordId::Friend);
        return is_punct(prev, PunctuatorId::Semicolon)
            || is_punct(prev, PunctuatorId::RightBrace)
            || (is_punct(prev, PunctuatorId::Colon)
                && (is_kw(before(i, 2), KeywordId::Public)
                    || is_kw(before(i, 2), KeywordId::Private)
                    || is_kw(before(i, 2), KeywordId::Protected)));
    }

    // [temp.names]/3: `T::k < 3` compares when `T` is a template parameter, for
    // a template would be `T::template k<3>`, except where only a type can
    // stand. Is the operand at `i`, the last name of `T::k`, no such place?
    bool compares_member_of_parameter(std::size_t i) const {
        std::size_t root = i;
        while (root >= 2 && is_punct(at(root - 1), PunctuatorId::ScopeResolution)
               && is_id(at(root - 2))) root -= 2;
        if (root == i) return false;
        const auto declared = others_.find(at(root)->text);
        if (declared == others_.end()
            || std::none_of(declared->second.begin(), declared->second.end(), [&](const Declared& d) {
                   return template_parameters_.count(d.at) && d.from < i && i < d.to;
               })) return false;
        const Node* prev = before(root);
        if (is_punct(prev, PunctuatorId::Assign)) {         // not `using U =`, `class U =`
            const Node* key = before(root, 3);
            return is_id(before(root, 2)) && !is_kw(key, KeywordId::Using)
                && !is_kw(key, KeywordId::Typename) && !is_class_key(key);
        }
        return is_kw(prev, KeywordId::Return) || is_punct(prev, PunctuatorId::LogicalAnd)
            || is_punct(prev, PunctuatorId::LogicalOr) || is_punct(prev, PunctuatorId::LogicalNot);
    }

    // Would the list that the `<` at `i` opens stand in front of a `::`?
    bool qualifies(std::size_t i) const {
        int depth = 1;
        for (std::size_t k = i + 1; k < n_; ++k) {
            const Node* x = at(k);
            if (match_[k] != kNone) {
                if (!is_open_bracket(k)) return false;
                k = match_[k];
                continue;
            }
            if (is_punct(x, PunctuatorId::Semicolon)) return false;
            if (is_punct(x, PunctuatorId::Less)) ++depth;
            else if (is_punct(x, PunctuatorId::Greater)) --depth;
            else if (is_punct(x, PunctuatorId::RightShift)) depth -= 2;
            if (depth <= 0) return is_punct(at(k + 1), PunctuatorId::ScopeResolution);
        }
        return false;
    }

    // Does any class of the file have a member `name` that is no template?
    bool something_else_in_a_class(std::string_view name) const {
        const auto it = others_.find(name);
        return it != others_.end()
            && std::any_of(it->second.begin(), it->second.end(), [&](const Declared& d) {
                   return open_[d.at] != kNone && d.from < d.at && d.to == n_;
               });
    }

    // Is the `[` at `open`, with a `<` at `less` behind its `]`, no subscript
    // but the start of a lambda: `if (c) []<class T>(T) {}`, `(void)[x]<int N>`?
    bool introduces_lambda(std::size_t open, std::size_t less) const {
        const Node* inner = at(open + 1);
        if (open + 1 == match_[open]) return true;
        if (open + 2 == match_[open] && (is_punct(inner, PunctuatorId::Amp)
                                         || is_punct(inner, PunctuatorId::Assign))) return true;
        const Node* first = at(less + 1);
        const Node* second = at(less + 2);
        if (is_kw(first, KeywordId::Class) || is_kw(first, KeywordId::Typename)
            || is_kw(first, KeywordId::Template) || is_kw(first, KeywordId::Auto)
            || is_punct(first, PunctuatorId::Greater)) return true;
        if (is_id(first) && is_id(second)) return true;    // `<C T>`
        if (is_type_keyword(first) && !is_punct(second, PunctuatorId::LeftParen)
            && !is_punct(second, PunctuatorId::LeftBrace)) return true;
        // The `)` of a statement's header.
        if (!is_punct(before(open), PunctuatorId::RightParen)) return false;
        const std::size_t group = match_[open - 1];
        return is_kw(before(group), KeywordId::If) || is_kw(before(group), KeywordId::For)
            || is_kw(before(group), KeywordId::While) || is_kw(before(group), KeywordId::Switch)
            || (is_kw(before(group), KeywordId::Constexpr)
                && is_kw(before(group, 2), KeywordId::If));
    }

    // ---- the roles -----------------------------------------------------

    Role role_of_less(std::size_t i) const {
        const Node* head = before(i);
        const Node* left = before(i, 2);
        if (!head || is_kw(left, KeywordId::Operator)) return Role::Unknown;
        if (is_kw(head, KeywordId::Template) || is_kw(head, KeywordId::StaticCast)
            || is_kw(head, KeywordId::DynamicCast) || is_kw(head, KeywordId::ConstCast)
            || is_kw(head, KeywordId::ReinterpretCast)) return Role::Opener;
        if (is_literal(head)) return Role::Operator;
        if (is_id(head)) {
            if (is_kw(left, KeywordId::Template)) return Role::Opener;
            // [basic.lookup.elab]: `struct B<1> b;` finds no variable `B`.
            if (is_kw(left, KeywordId::Struct) || is_kw(left, KeywordId::Class)
                || is_kw(left, KeywordId::Union)) return Role::Opener;
            if (left && left->kind == NodeKind::TokenStringLit) return Role::Unknown;
            if (compares_member_of_parameter(i - 1)) return Role::Operator;
            const bool other = something_else_declared(i - 1);
            // After `.` and `->` only a member counts: `s.size < 2`. Not so
            // behind the `->` of a trailing return type, a deduction guide
            // or a compound requirement: `auto f() -> X<2>`.
            const Node* object = before(i, 3);
            const bool member = is_punct(left, PunctuatorId::Dot)
                || (is_punct(left, PunctuatorId::Arrow)
                    && (is_id(object) || is_kw(object, KeywordId::This)));
            const bool maybe_member = member || is_punct(left, PunctuatorId::Arrow);
            const bool tmpl = (member ? member_templates_ : templates_).count(head->text) > 0;
            // [basic.lookup.qual]: `d.Base<char>::f()` finds the class template.
            if (member && !tmpl && templates_.count(head->text) && qualifies(i))
                return Role::Unknown;
            if (other && !tmpl)
                return starts_member_declaration(i - 1) ? Role::Unknown : Role::Operator;
            // The class of a dependent object may be declared further down.
            if (maybe_member && something_else_in_a_class(head->text)) return Role::Unknown;
            if (tmpl && !something_else_found(i - 1)) return Role::Opener;
            if (tmpl && !maybe_member
                && (names_template_of_own_class(i - 1) || names_template_of_its_scope(i - 1))) return Role::Opener;
            if (tmpl && other && !maybe_member
                && !is_punct(left, PunctuatorId::ScopeResolution)
                && (hidden_by_local(i - 1) || names_variable_of_the_file(i - 1)))
                return Role::Operator;
            if (tmpl && other && names_variable_of_its_scope(i - 1)) return Role::Operator;
            return Role::Unknown;
        }
        if (head->kind != NodeKind::TokenPunct) return Role::Unknown;
        switch (head->punct_id) {
            case PunctuatorId::RightParen:
            case PunctuatorId::RightBracket: {
                // `operator()<`, `operator[]<`; `[]<class T>(T) {}`.
                const std::size_t open = match_[i - 1];
                const Node* callee = before(open);
                if (is_kw(callee, KeywordId::Operator)) return Role::Unknown;
                if (is_punct(head, PunctuatorId::RightParen)) return Role::Operator;
                if (introduces_lambda(open, i)) return Role::Opener;
                if (is_id(callee) || is_literal(callee)
                    || is_punct(callee, PunctuatorId::RightParen)
                    || is_punct(callee, PunctuatorId::RightBracket)
                    || is_punct(callee, PunctuatorId::Ellipsis)) return Role::Operator;
                return callee == nullptr || is_kw(callee, KeywordId::Return)
                        || (callee->kind == NodeKind::TokenPunct
                            && !is_punct(callee, PunctuatorId::RightBrace)
                            && !is_punct(callee, PunctuatorId::Greater)
                            && !is_punct(callee, PunctuatorId::RightShift))
                    ? Role::Opener : Role::Unknown;
            }
            case PunctuatorId::Greater: case PunctuatorId::RightShift:
                return head->is_pack ? Role::Operator : Role::Unknown;
            case PunctuatorId::PlusPlus: case PunctuatorId::MinusMinus:
            case PunctuatorId::RightBrace: case PunctuatorId::Ellipsis:
                return Role::Operator;
            default:
                return Role::Unknown;
        }
    }

    // The `<`s of one bracket group that wait for a `>`.
    struct Level {
        std::vector<std::size_t> open;   // of roles Opener and Unknown
        bool unsure = false;   // an undecided `<` may have taken a `>`
    };

    void assign_roles() {
        std::vector<Level> levels(1);
        for (std::size_t i = 0; i < n_; ++i) {
            Node* x = at(i);
            if (!x || x->kind != NodeKind::TokenPunct) continue;
            Level& level = levels.back();
            if (match_[i] != kNone) {
                if (is_open_bracket(i)) levels.emplace_back();
                else {
                    levels.pop_back();
                    if (is_punct(x, PunctuatorId::RightBrace) && ends_declaration(i))
                        levels.back() = Level{};
                }
                continue;
            }
            switch (x->punct_id) {
                case PunctuatorId::Semicolon:
                    level = Level{};
                    break;
                case PunctuatorId::Less: {
                    if (is_kw(before(i), KeywordId::Operator)) break;
                    const Role r = role_of_less(i);
                    if (r == Role::Operator) {
                        x->punct_id = PunctuatorId::LessOperator;
                        break;
                    }
                    x->is_pack = r == Role::Opener;
                    // (also when `max` of `std::max<int>` is a member elsewhere: if the `<` opens a list, it is one of a value)
                    const Node* head = before(i);
                    x->names_value_template = is_id(head) && values_.count(head->text) && !types_.count(head->text)
                        && !is_named_by_a_dependent_class(i - 1);
                    level.open.push_back(i);
                    break;
                }
                case PunctuatorId::Greater:
                    if (!is_kw(before(i), KeywordId::Operator)) close(level, *x, 1);
                    break;
                case PunctuatorId::RightShift:
                    if (!is_kw(before(i), KeywordId::Operator)) close(level, *x, 2);
                    break;
                default:
                    break;
            }
        }
    }

    // [temp.names]/4: the first `>` that is not nested closes the list, and
    // so does the first half of a `>>`.
    void close(Level& level, Node& x, int halves) {
        for (int k = 0; k < halves; ++k) {
            if (level.open.empty()) {
                if (level.unsure) return;
                if (k == 1) x.int_value = rules::kSecondHalfCompares;
                else x.punct_id = halves == 2 ? PunctuatorId::RightShiftOperator
                                              : PunctuatorId::GreaterOperator;
                return;
            }
            const bool opener = at(level.open.back())->is_pack;
            const bool head = is_kw(before(level.open.back()), KeywordId::Template);
            level.open.pop_back();
            if (!opener) {
                level.unsure = true;
                return;
            }
            if (k == 0) {
                x.is_pack = true;
                if (head && halves == 1) x.int_value = rules::kClosesHead;
            } else {
                x.int_value = head ? rules::kSecondHalfClosesHead : rules::kSecondHalfCloses;
            }
        }
    }

    // `}` of a function or namespace body: what follows starts anew.
    bool ends_declaration(std::size_t i) const {
        const Node* next = at(i + 1);
        if (!next || (next->kind != NodeKind::TokenKw && next->kind != NodeKind::TokenId
                      && !is_punct(next, PunctuatorId::RightBrace))) return false;
        for (std::size_t k = match_[i] + 1; k < i; ++k) {
            if (is_open_bracket(k)) k = match_[k];
            else if (is_punct(at(k), PunctuatorId::Semicolon)) return true;
        }
        return false;
    }

    const std::vector<NodePtr>& t_;
    std::size_t n_;
    std::vector<std::size_t> match_, open_;
    std::unordered_set<std::string_view> templates_, member_templates_;
    // Names of templates that the file's scope finds without a qualifier.
    std::unordered_set<std::string_view> file_templates_;
    // Names of variable templates, function templates and concepts; of class and alias templates.
    std::unordered_set<std::string_view> values_, types_;
    std::unordered_set<std::size_t> declared_by_template_, template_parameters_;
    // The brackets where the templates of a name are declared, those of the file left out.
    std::unordered_map<std::string_view, std::vector<std::size_t>> nested_templates_;
    // The brackets, or `kNone`, around every declaration that may be a template's: too many is the safe side.
    std::unordered_map<std::string_view, std::vector<std::size_t>> template_scopes_;
    mutable std::unordered_map<std::string_view, std::vector<std::size_t>> scopes_;   // see `named_scopes`
    std::unordered_set<std::string_view> namespaces_, classes_;   // see `note_scope_name`
    std::unordered_set<std::string_view> used_namespaces_;   // see `note_using`
    std::unordered_map<std::string_view, std::vector<Declared>> others_;
};

}  // namespace

void mark_angle_roles(const std::vector<NodePtr>& tokens) { Marker(tokens).run(); }

}  // namespace angle
