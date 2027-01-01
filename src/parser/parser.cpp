#include "parser/parser.h"

#include "parser/angle_roles.h"
#include "parser/gnu_words.h"
#include "parser/specifier_order.h"

#include "parser/angle_disambig.h"
#include "parser/driver.h"
#include "parser/pipeline.h"
#include "parser/rule.h"
#include "parser/rule_helpers.h"
#include "parser/rules/all.h"
#include "parser/skeleton.h"

#include <algorithm>
#include <unordered_map>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace {

// Pre-fold pass: walk the raw token stream once, build the nested
// `ParenGroup` / `BracketGroup` / `Block` / `ClassBody` containers in
// one O(N) sweep. Without this, the rule-engine fires
// `paren-group` / `bracket-group` / `block` rules during the
// fixpoint, which costs ~79% of all inner_iters in the parser
// dispatcher (dominated by per-position visits looking for `(`).
//
// Class-head detection (block → ClassBody) mirrors the original
// `block` rule's leftward walk. At pre-fold time the leftward
// context is purely raw tokens (no folded AttributeList /
// QualifiedName / TemplateId yet) — so the walkback only needs the
// raw-token cases (TokenKw class/struct/union, TokenId, raw
// `:` / `::` / `,` / `<>` / `...`). Folded variants are unreachable
// at this phase.
struct PrefoldFrame {
    std::vector<NodePtr> children;
    NodePtr opener;                          // null for root frame
    NodeKind close_kind = NodeKind::Block;   // intended group kind
    PunctuatorId expected_close = PunctuatorId::Invalid;
    // CB-194 — set when this Block-opening `{` is preceded by a
    // class-head (`struct/class/union [Name] [: Bases]`) or a
    // `namespace [Name]` silhouette. We can't promote `close_kind`
    // to `ClassBody` / `NamespaceBody` at open time (the post-fold
    // rule path expects raw `Block` from prefold), but we still
    // want to know at decl-scope contexts inside this frame whether
    // we're in a class/namespace body or a function-body block, so
    // that `Type Name (` declarator silhouettes can be marked as
    // unambiguous param-lists without false positives on direct-
    // init shapes like `S_long c(a);` at function-body scope.
    bool is_decl_body = false;
    // #484 — narrower than `is_decl_body`: set only for a class /
    // struct / union body, together with the class name as spelled in
    // the head. A constructor declarator has no return-type slot, so
    // the CB-194 `Type Name (` silhouette below can't see it; the
    // ctor-head silhouette matches `<ClassName> (` instead and needs
    // both facts to stay off namespace bodies and off member calls.
    bool is_class_body = false;
    std::string_view class_name;
    // #3058 — a linkage-specification body (`extern "C++" { … }`): a
    // declaration scope `is_decl_body` does not cover. Read only by the
    // expression-frame pin of an `operator` keyword, which must not
    // take `T& operator+(…);` there for a call.
    bool is_linkage_body = false;
    // #3058 review — a brace frame that is a COMPOUND STATEMENT (a
    // function / lambda body, a substatement), as opposed to a braced
    // initializer list: its opening is a statement start, so a free
    // operator's block-scope declaration may begin right after it.
    // Read only by `operator_kw_is_expression_pinned`.
    bool is_stmt_body = false;
};

// The live sibling before `sibs[k]`, its index in `k`; null at the start.
const Node* prefold_live_before(const std::vector<NodePtr>& sibs, std::size_t& k) {
    while (k-- > 0)
        if (sibs[k]) return sibs[k].get();
    return nullptr;
}

// #3058 review round 3 — does `sibs[at]` end a TRAILING RETURN TYPE
// (`auto f(S& s) -> S* {`, `[&]() -> int {`)? Walk back over type
// tokens (names, `::`, type / cv keywords, template arguments, a
// `*` / `&` tail, a `decltype(…)`) to a `->` at angle depth 0 whose left
// neighbour closes a function or lambda head: a `)`, a `]`, a
// qualifier keyword or a ref-qualifier. A member access `p->m {` is
// never an expression, so the `->` cannot be one.
bool ends_trailing_return_type(const std::vector<NodePtr>& sibs, std::size_t at) {
    int depth = 0;
    std::size_t k = at + 1;
    for (int budget = 48; budget-- > 0;) {
        const Node* t = prefold_live_before(sibs, k);
        if (!t) return false;
        if (t->kind == NodeKind::TokenPunct) {
            switch (t->punct_id) {
                case PunctuatorId::Arrow: {
                    if (depth != 0) return false;
                    const Node* u = prefold_live_before(sibs, k);
                    if (!u) return false;
                    if (u->kind == NodeKind::ParenGroup
                        || u->kind == NodeKind::BracketGroup) return true;
                    if (u->kind == NodeKind::TokenPunct)
                        return u->punct_id == PunctuatorId::Amp
                            || u->punct_id == PunctuatorId::LogicalAnd;
                    if (u->kind != NodeKind::TokenKw) return false;
                    switch (u->keyword_id) {
                        case KeywordId::Const: case KeywordId::Volatile:
                        case KeywordId::Noexcept: case KeywordId::Mutable:
                        case KeywordId::Constexpr: case KeywordId::Consteval:
                        case KeywordId::Static:
                            return true;
                        default:
                            return false;
                    }
                }
                case PunctuatorId::Greater: ++depth; continue;
                case PunctuatorId::RightShift: depth += 2; continue;
                case PunctuatorId::Less:
                    if (depth == 0) return false;
                    --depth;
                    continue;
                case PunctuatorId::ScopeResolution:
                case PunctuatorId::Star:
                case PunctuatorId::Amp:
                case PunctuatorId::LogicalAnd:
                    continue;
                default:
                    if (depth > 0) continue;
                    return false;
            }
        }
        if (t->kind == NodeKind::TokenId || t->kind == NodeKind::NameRef) continue;
        if (t->kind == NodeKind::TokenKw) {
            const KeywordId kw = t->keyword_id;
            if (depth > 0 || rules::is_type_kw(kw) || kw == KeywordId::Const
                || kw == KeywordId::Volatile || kw == KeywordId::Typename
                || kw == KeywordId::Decltype)
                continue;
            return false;
        }
        if (t->kind == NodeKind::ParenGroup) {
            if (depth > 0) continue;
            std::size_t j = k;
            const Node* u = prefold_live_before(sibs, j);
            if (u && u->kind == NodeKind::TokenKw
                && u->keyword_id == KeywordId::Decltype) continue;
            return false;
        }
        if (depth > 0) continue;
        return false;
    }
    return false;
}

// #3058 review — does a `{` pushed onto `outer` open a compound
// statement? Judged by its live left neighbour: a `)` (function,
// lambda, `if` / `while` / `for` / `switch` / `catch` header), a
// closed block, `;` or `:` (a label), a lambda introducer, a keyword,
// virt-specifier or ref-qualifier that ends a function head, a
// trailing return type, or a keyword that heads a substatement. A braced
// initializer follows a name, a type, `=`, `,`, `return` or an
// operator, none of which is in the list; the start of `outer`
// inherits `outer`'s own verdict.
bool brace_opens_statement_body(const PrefoldFrame& outer) {
    const Node* t = nullptr;
    std::size_t at = outer.children.size();
    while (at-- > 0)
        if (outer.children[at]) { t = outer.children[at].get(); break; }
    if (!t) return outer.is_stmt_body;
    if (t->kind == NodeKind::ParenGroup || t->kind == NodeKind::Block)
        return true;
    // #3058 review round 3 — a virt-specifier (`) override {`, `) final
    // {`), a ref-qualifier (`) & {`, `) && {`), and a trailing return
    // type (`-> S* {`) end a function head.
    if (t->kind == NodeKind::TokenId
        && (t->text == "override" || t->text == "final"))
        return true;
    if (t->kind == NodeKind::TokenPunct
        && (t->punct_id == PunctuatorId::Amp
            || t->punct_id == PunctuatorId::LogicalAnd)) {
        std::size_t j = at;
        const Node* u = prefold_live_before(outer.children, j);
        if (u && u->kind == NodeKind::ParenGroup) return true;
    }
    if (ends_trailing_return_type(outer.children, at)) return true;
    if (t->kind == NodeKind::BracketGroup) {
        // `[] { … }` — a lambda without a parameter list — but not an
        // array declarator's or a subscript's `]` (`int a[2]{…}`).
        const Node* u = nullptr;
        while (at-- > 0)
            if (outer.children[at]) { u = outer.children[at].get(); break; }
        return !u
            || !(u->kind == NodeKind::TokenId || u->kind == NodeKind::NameRef
                 || u->kind == NodeKind::BracketGroup
                 || u->kind == NodeKind::ParenGroup);
    }
    if (t->kind == NodeKind::TokenPunct)
        return t->punct_id == PunctuatorId::Semicolon
            || t->punct_id == PunctuatorId::Colon;
    if (t->kind == NodeKind::TokenKw) {
        switch (t->keyword_id) {
            case KeywordId::Else: case KeywordId::Do: case KeywordId::Try:
            case KeywordId::Const: case KeywordId::Volatile:
            case KeywordId::Mutable: case KeywordId::Noexcept:
            case KeywordId::Constexpr: case KeywordId::Consteval:
                return true;
            default:
                return false;
        }
    }
    return false;
}

// #3058 review — the frame an `operator` keyword stands in, as far as
// `operator_kw_is_expression_pinned` cares. `Decl`: a namespace,
// class or linkage body, where the expression-frame punctuators end a
// return type. `Expr`: a paren / bracket group, where no free
// operator can be declared. `Block` / `StmtBlock`: a brace frame — a
// braced initializer, or a compound statement whose opening is itself
// a statement start.
enum class OperatorKwFrame { Decl, Expr, Block, StmtBlock };

OperatorKwFrame operator_kw_frame(const PrefoldFrame& f) {
    if (f.opener == nullptr || f.is_decl_body || f.is_linkage_body)
        return OperatorKwFrame::Decl;
    if (f.close_kind != NodeKind::Block) return OperatorKwFrame::Expr;
    return f.is_stmt_body ? OperatorKwFrame::StmtBlock : OperatorKwFrame::Block;
}

// #3058 review — in a brace frame, `T* operator*(S, int);`,
// `S& operator<<(S&, S);` and `Box<int> operator-(S);` at the START of a
// statement are block-scope DECLARATIONS of a free operator: the `*`
// `&` `&&` `>` `>>` before the keyword ends a return type. True when
// the live siblings from the statement start (a label, or the head of
// a substatement) up to
// `sibs[punct]` (that punctuator) read as decl-specifiers — names, `::`, type / storage /
// cv keywords, template arguments — followed by a ptr-operator tail.
// Anything an expression has and a return type cannot (`=`,
// `return`, a literal outside `<…>`, a name after a `*`, an unmatched
// `<`) refuses, and so does an empty prefix (`*operator()(1) = 5;`).
bool operator_punct_ends_statement_return_type(
    const std::vector<NodePtr>& sibs, std::size_t punct, bool frame_start_is_stmt) {
    const Node* p = sibs[punct].get();
    int depth = 0;
    bool in_ptr_tail = true;
    switch (p->punct_id) {
        case PunctuatorId::Star:
        case PunctuatorId::Amp:
        case PunctuatorId::LogicalAnd:
            break;
        case PunctuatorId::Greater: depth = 1; in_ptr_tail = false; break;
        case PunctuatorId::RightShift: depth = 2; in_ptr_tail = false; break;
        default:
            return false;
    }
    bool saw_name = false;
    for (std::size_t j = punct; j-- > 0;) {
        const Node* t = sibs[j].get();
        if (!t) continue;
        if (t->kind == NodeKind::Block
            || (t->kind == NodeKind::TokenPunct
                && t->punct_id == PunctuatorId::Semicolon))
            return saw_name && depth == 0;
        if (t->kind == NodeKind::TokenPunct) {
            switch (t->punct_id) {
                case PunctuatorId::Star:
                case PunctuatorId::Amp:
                case PunctuatorId::LogicalAnd:
                    if (in_ptr_tail || depth > 0) continue;
                    return false;
                case PunctuatorId::Greater: ++depth; in_ptr_tail = false; continue;
                case PunctuatorId::RightShift: depth += 2; in_ptr_tail = false; continue;
                case PunctuatorId::Less:
                    if (depth == 0) return false;
                    --depth;
                    continue;
                case PunctuatorId::ScopeResolution: in_ptr_tail = false; continue;
                case PunctuatorId::Comma:
                    if (depth > 0) continue;
                    return false;
                case PunctuatorId::Colon:
                    // A label (`case 8:`, `done:`) ends the statement's
                    // left context; a conditional's `:` does not.
                    if (depth > 0) continue;
                    for (std::size_t q = j; q-- > 0;) {
                        const Node* u = sibs[q].get();
                        if (!u) continue;
                        if (u->kind == NodeKind::Block) break;
                        if (u->kind != NodeKind::TokenPunct) continue;
                        if (u->punct_id == PunctuatorId::Semicolon) break;
                        if (u->punct_id == PunctuatorId::Question) return false;
                    }
                    return saw_name;
                default:
                    if (depth > 0) continue;
                    return false;
            }
        }
        if (t->kind == NodeKind::TokenKw) {
            const KeywordId k = t->keyword_id;
            if (k == KeywordId::Const || k == KeywordId::Volatile) continue;
            if (rules::is_type_kw(k) || rules::is_declarator_specifier_kw(t)
                || k == KeywordId::Typename || k == KeywordId::Struct
                || k == KeywordId::Class || k == KeywordId::Union
                || k == KeywordId::Enum) {
                in_ptr_tail = false;
                saw_name = true;
                continue;
            }
            if (depth > 0 && !rules::is_kw(t, KeywordId::Return)) continue;
            // Review round 3 — `else` / `do` head a substatement.
            if (depth == 0 && (k == KeywordId::Else || k == KeywordId::Do))
                return saw_name;
            return false;
        }
        if (t->kind == NodeKind::TokenId || t->kind == NodeKind::NameRef) {
            in_ptr_tail = false;
            saw_name = true;
            continue;
        }
        if (depth > 0) continue;
        // Review round 3 — so does the header of an `if` / `while` /
        // `for` / `switch` (the #3122 `after_control_header` test of
        // builtin-functional-cast): `if (c) S& operator<<(S&, S);`.
        if (t->kind == NodeKind::ParenGroup) {
            std::size_t q = j;
            const Node* kw = prefold_live_before(sibs, q);
            if (rules::is_kw(kw, KeywordId::Constexpr))
                kw = prefold_live_before(sibs, q);
            if (rules::is_kw(kw, KeywordId::If) || rules::is_kw(kw, KeywordId::While)
                || rules::is_kw(kw, KeywordId::For)
                || rules::is_kw(kw, KeywordId::Switch))
                return saw_name;
        }
        return false;
    }
    return frame_start_is_stmt && saw_name && depth == 0;
}

// Walk leftward through `siblings` (already-accumulated children of
// the current frame) looking for a class-head context: a
// `class`/`struct`/`union` keyword reachable through transparent
// tokens (the class name, base-spec puncts, raw template-arg span).
// `enum` overrides class — `enum class Foo { … }` is an enum body,
// not a class body.
// True when `right`, the raw token right of `x` in a class-head walk, is
// a declarator-id: an identifier following a name or a template-id's
// closing `>`. Only the contextual `final` ([class.pre]/1) or a GNU /
// MS attribute may follow a class-head-name.
static bool elaborated_declarator_follows(const Node& x, const Node& right) {
    if (right.kind != NodeKind::TokenId || right.text == "final"
        || right.text == "__attribute__" || right.text == "__attribute"
        || right.text == "__declspec") {
        return false;
    }
    return x.kind == NodeKind::TokenId
        || (x.kind == NodeKind::TokenPunct
            && (x.punct_id == PunctuatorId::Greater
                || x.punct_id == PunctuatorId::RightShift));
}

bool detect_class_head_raw(const std::vector<NodePtr>& siblings,
                           KeywordId& out_class_kw,
                           std::string_view* out_class_name = nullptr) {
    out_class_kw = KeywordId::Invalid;
    if (out_class_name) *out_class_name = {};
    bool found_class = false;
    KeywordId class_kw = KeywordId::Invalid;
    std::size_t kw_index = 0;
    std::size_t walked = 0;
    constexpr std::size_t kMaxLookback = 32;
    // #2920 — a `::template` skipped below must sit in a BASE clause: the
    // walk has to meet that clause's `:` before the class key. Without
    // one it is an elaborated type (`struct Outer<int>::template In<int>
    // gv{};`), and its braces are an initializer or a body, not a class.
    // So must the `decltype` of `struct S : decltype(f(0)) { … }` (#3300).
    bool base_clause_pending = false;
    // The token visited just before `x`, i.e. `x`'s right neighbour.
    const Node* right = nullptr;
    for (std::size_t scan = siblings.size(); scan > 0 && walked < kMaxLookback;) {
        --scan;
        const Node* x = siblings[scan].get();
        if (!x) continue;
        ++walked;
        const Node* right_of_x = right;
        right = x;
        // An identifier right after a name (or a template-id's `>`) is a
        // DECLARATOR-id: a class-head-name and a base-specifier are never
        // followed by one ([class.pre]/1 — only `final` may), so the class
        // key ahead is an elaborated type specifier (`struct ns::B gv{};`,
        // `struct B mk() { … }`) and the braces are an initializer or a
        // function body.
        if (!found_class && right_of_x
            && elaborated_declarator_follows(*x, *right_of_x)) {
            return false;
        }
        if (x->kind == NodeKind::TokenKw) {
            if (x->keyword_id == KeywordId::Enum) {
                return false;  // enum body — not a class body
            }
            if (x->keyword_id == KeywordId::Class
                || x->keyword_id == KeywordId::Struct
                || x->keyword_id == KeywordId::Union) {
                if (base_clause_pending) return false;
                if (!found_class) kw_index = scan;
                found_class = true;
                class_kw = x->keyword_id;
                continue;
            }
            if (x->keyword_id == KeywordId::Public
                || x->keyword_id == KeywordId::Private
                || x->keyword_id == KeywordId::Protected
                || x->keyword_id == KeywordId::Virtual
                || x->keyword_id == KeywordId::Alignas) {
                continue;
            }
            // #2920 — the `template` disambiguator of a base named
            // through a member template, `: Outer<T>::template AI<T>`
            // ([temp.names]/5): transparent only right after a `::`,
            // so a template head still ends the walk, and only if a
            // base clause's `:` follows (`base_clause_pending`).
            if (x->keyword_id == KeywordId::Template && scan > 0
                && siblings[scan - 1]
                && siblings[scan - 1]->kind == NodeKind::TokenPunct
                && siblings[scan - 1]->punct_id
                       == PunctuatorId::ScopeResolution) {
                base_clause_pending = true;
                continue;
            }
            if (x->keyword_id == KeywordId::Decltype && right_of_x && right_of_x->kind == NodeKind::ParenGroup) {
                base_clause_pending = true;
                continue;
            }
            break;
        }
        if (x->kind == NodeKind::TokenId
            || x->kind == NodeKind::ParenGroup
            || x->kind == NodeKind::BracketGroup) {
            // Names/identifiers + already-folded `alignas(N)` / `[[attr]]`
            // shapes from prior iterations of this very pre-fold (when
            // nested classes have prior siblings that already got
            // pre-folded). Transparent for class-head walkback.
            continue;
        }
        if (x->kind == NodeKind::TokenPunct) {
            const PunctuatorId pid = x->punct_id;
            if (pid == PunctuatorId::Colon) base_clause_pending = false;
            if (pid == PunctuatorId::Colon
                || pid == PunctuatorId::ScopeResolution
                || pid == PunctuatorId::Comma
                || pid == PunctuatorId::Ellipsis) {
                continue;
            }
            // Skip back over a matched `<…>` template-arg span (S5 of
            // #318). The raw-token overload of the shared matcher:
            // prefold has no alive/tombstone notion and no folded node
            // kinds, so it shares the depth arithmetic and nothing
            // else. An unclosed span falls through to `break` below —
            // the opposite of what the four rule-level walks do with
            // an unmatched `<`.
            if (pid == PunctuatorId::Greater
                || pid == PunctuatorId::RightShift) {
                const std::size_t back =
                    angle::skip_angle_span_back(siblings, scan);
                if (back != static_cast<std::size_t>(-1)) {
                    scan = back;
                    continue;
                }
            }
        }
        break;
    }
    if (found_class) out_class_kw = class_kw;
    // The class name is the first identifier to the RIGHT of the
    // nearest class keyword (`struct alignas(8) X : B` — the folded
    // `alignas(...)` ParenGroup is skipped, the base `B` comes after
    // `X` so the first hit is the name). Used by the ctor-head
    // silhouette in `close_frame` (#484).
    if (found_class && out_class_name) {
        for (std::size_t k = kw_index + 1; k < siblings.size(); ++k) {
            const Node* x = siblings[k].get();
            if (!x) continue;
            if (x->kind == NodeKind::TokenId) {
                if ((x->text == "__attribute__" || x->text == "__attribute")
                    && k + 1 < siblings.size() && siblings[k + 1]
                    && siblings[k + 1]->kind == NodeKind::ParenGroup) continue;
                *out_class_name = x->text;
                break;
            }
            if (x->kind == NodeKind::ParenGroup
                || x->kind == NodeKind::BracketGroup) continue;
            if (x->kind == NodeKind::TokenKw) continue;
            break;
        }
    }
    return found_class;
}

// `~ X` ends right before `sibs[at]`: the name a destructor's `()` follows.
bool follows_destructor_name(const std::vector<NodePtr>& sibs, std::size_t at) {
    bool name = false;
    while (at-- > 0) {
        const Node* t = sibs[at].get();
        if (!t) continue;
        if (name) return rules::is_punct(t, PunctuatorId::Tilde);
        if (t->kind != NodeKind::TokenId && t->kind != NodeKind::NameRef) return false;
        name = true;
    }
    return false;
}

// A QUALIFIED operator-function-id — `C::operator==`, `N::C::operator
// delete[]`, `B<T>::operator()` — i.e. the `operator` keyword's live
// left neighbour is a `::` that follows a name (or a template-id's
// closing `>`). A global `::operator new` is not qualified in this
// sense; `operator_kw_is_expression_pinned` judges that one by what
// precedes its `::`.
bool operator_kw_is_qualified(
    const std::vector<NodePtr>& sibs, std::size_t kw) {
    std::size_t k = kw;
    const Node* sep = nullptr;
    while (k-- > 0) {
        if (sibs[k]) { sep = sibs[k].get(); break; }
    }
    if (!sep || sep->kind != NodeKind::TokenPunct
        || sep->punct_id != PunctuatorId::ScopeResolution) return false;
    while (k-- > 0) {
        const Node* t = sibs[k].get();
        if (!t) continue;
        return t->kind == NodeKind::TokenId || t->kind == NodeKind::NameRef
            || (t->kind == NodeKind::TokenPunct
                && (t->punct_id == PunctuatorId::Greater
                    || t->punct_id == PunctuatorId::RightShift));
    }
    return false;
}

// #622 — `recv.operator@(args)` / `recv->operator@(args)` is a CALL,
// not an operator declarator: the two prefold silhouettes below both
// key on a nearby `operator` keyword, and a member spelling matches
// them exactly. The one thing a declarator can never have is a `.` /
// `->` immediately before the keyword, so test that. `sibs[kw]` is the
// `operator` keyword; walk back over tombstones to its live neighbour.
bool operator_kw_is_member_spelling(
    const std::vector<NodePtr>& sibs, std::size_t kw) {
    for (std::size_t k = kw; k-- > 0;) {
        const Node* s = sibs[k].get();
        if (!s) continue;
        return s->kind == NodeKind::TokenPunct
            && (s->punct_id == PunctuatorId::Dot
                 || s->punct_id == PunctuatorId::Arrow);
    }
    return false;
}

// #655 — the FREE-call spelling `operator+(a, b)`. Same idea one form
// over: an `operator` keyword immediately preceded by an expression
// anchor that can never open a declarator (`=` `,` `;` `==` `!=`
// `return` / `co_return`) is a callee, so its `(...)` holds ARGUMENTS
// and must not be marked as a param-list context. Anything else — a
// return type to the left, `::` qualification, `*` / `&` of a
// declarator — keeps the declarator reading. Mirrors the left-pin the
// operator-name rule applies when it spells the callee NameRef.
// #3058 — `frame`: outside a declaration scope (a function or lambda
// body, a paren / bracket group) the ptr-operator, angle, `~` and `:`
// punctuators pin it too (`rules::punct_pins_operator_call_in_
// expression_frame`) — except, in a brace frame, a `*` `&` `&&` `>`
// `>>` that ends the return type of a statement-initial declaration
// (`operator_punct_ends_statement_return_type`).
bool operator_kw_is_expression_pinned(
    const std::vector<NodePtr>& sibs, std::size_t kw, OperatorKwFrame frame) {
    const bool expr_frame = frame != OperatorKwFrame::Decl;
    for (std::size_t k = kw; k-- > 0;) {
        const Node* s = sibs[k].get();
        if (!s) continue;
        if (s->kind == NodeKind::TokenPunct) {
            if (rules::punct_pins_operator_call(s->punct_id)) return true;
            if (expr_frame
                && rules::punct_pins_operator_call_in_expression_frame(s->punct_id))
                return frame == OperatorKwFrame::Expr
                    || !operator_punct_ends_statement_return_type(
                        sibs, k, frame == OperatorKwFrame::StmtBlock);
            switch (s->punct_id) {
                case PunctuatorId::ScopeResolution:
                    // #2300 T7d-2b review r1 B2 — `::operator new(n)`:
                    // a GLOBAL qualifier is pinned by what precedes it,
                    // exactly as the bare keyword is; a `::` after a
                    // name (`C::operator==(`) is a qualified declarator
                    // and the walk below refuses it.
                    for (std::size_t j = k; j-- > 0;) {
                        const Node* t = sibs[j].get();
                        if (!t) continue;
                        if (t->kind == NodeKind::TokenId || t->kind == NodeKind::NameRef
                            || (t->kind == NodeKind::TokenPunct
                                && (t->punct_id == PunctuatorId::Greater
                                    || t->punct_id == PunctuatorId::RightShift)))
                            return false;
                        return operator_kw_is_expression_pinned(sibs, j + 1,
                                                                frame);
                    }
                    return true;
                default:
                    return false;
            }
        }
        if (s->kind == NodeKind::TokenKw) {
            // #2300 T7d-2b review r1 B2 — `else` / `do` head a
            // substatement, as does the closing paren of an `if` /
            // `while` / `for` / `switch` header (below).
            return s->keyword_id == KeywordId::Return
                || s->keyword_id == KeywordId::CoReturn
                || s->keyword_id == KeywordId::Else
                || s->keyword_id == KeywordId::Do;
        }
        // `for (…) { … } ::operator delete(p);`: the compound statement in
        // front of it has ended, as a `;` ends another one.
        if (s->kind == NodeKind::Block) return frame == OperatorKwFrame::StmtBlock;
        if (s->kind == NodeKind::ParenGroup) {
            const Node* kw = nullptr;
            std::size_t j = k;
            const auto before = [&]() -> const Node* {
                while (j-- > 0)
                    if (sibs[j]) return sibs[j].get();
                return nullptr;
            };
            kw = before();
            if (kw && kw->kind == NodeKind::TokenKw
                && (kw->keyword_id == KeywordId::Constexpr
                    || kw->keyword_id == KeywordId::Consteval))
                kw = before();
            if (kw && kw->kind == NodeKind::TokenKw
                && (kw->keyword_id == KeywordId::If || kw->keyword_id == KeywordId::While
                    || kw->keyword_id == KeywordId::For
                    || kw->keyword_id == KeywordId::Switch)) return true;
            // The type of a cast: `return (char*)::operator new(n);`.
            return operator_kw_is_expression_pinned(sibs, k, frame);
        }
        return false;
    }
    // The keyword opens its frame (`bump(operator+(a, a))`,
    // `{ operator+(a, b); }`): no declarator can START with
    // `operator` — a declaration always carries a return type (or a
    // qualifier) to its left, and a conversion operator never reaches
    // this scan (the walk from `(` breaks on its non-punct type
    // token). Expression.
    return true;
}

// #763 — does this `(` open a LAMBDA's declarator (its parameter
// list)? `sibs` are the live siblings already emitted into the parent
// frame; the `[…]` introducer closed earlier, so it is sitting there
// as a BracketGroup.
//
// close_frame's other silhouettes all key on a return-type slot
// (`Type Name (`), and a lambda has none — so its parameter parens
// were the ONE function declarator that reached the rules unmarked.
// Everything that keys on `is_pack` then read them as an expression:
// `arg-list` claimed the group, `binary-op` folded a default argument
// `= nullptr` into the param list, and pointer-type's CB-195
// reference-to-pointer arm (`T*& p`) — which fires only inside a
// marked ParenGroup — never ran. All three drop parameters silently
// (#723 and #728 patched two of the symptoms one decoder at a time).
//
// FALSE POSITIVES ARE THE EXPENSIVE DIRECTION here: marking an
// expression's parens blocks arg-list and strands the group as a
// Placeholder, whereas missing a lambda merely keeps today's
// behaviour. So the slot before the brackets is matched against an
// explicit list of things that can be SUBSCRIPTED (`v[i](args)`,
// `(*fp)[i](x)`, `new int[3](…)`); anything else — an operator, a
// statement keyword, or the start of the frame — reads as a lambda.
bool paren_opens_lambda_declarator(const std::vector<NodePtr>& sibs) {
    auto live_before = [&sibs](std::size_t from, std::size_t& out) -> const Node* {
        for (std::size_t z = from; z-- > 0;) {
            if (sibs[z]) { out = z; return sibs[z].get(); }
        }
        return nullptr;
    };
    std::size_t idx = 0;
    const Node* n = live_before(sibs.size(), idx);
    if (!n) return false;
    // A C++20 explicit template-parameter list (`[]<class T>(T* p)`)
    // sits between the introducer and the declarator and is still raw
    // tokens at prefold time — step back over the balanced `<…>`.
    if (n->kind == NodeKind::TokenPunct
        && n->punct_id == PunctuatorId::Greater) {
        int depth = 1;
        std::size_t z = idx;
        while (z-- > 0) {
            const Node* x = sibs[z].get();
            if (!x || x->kind != NodeKind::TokenPunct) continue;
            if (x->punct_id == PunctuatorId::Greater) ++depth;
            else if (x->punct_id == PunctuatorId::Less && --depth == 0) break;
        }
        if (depth != 0) return false;
        n = live_before(z, idx);
        if (!n) return false;
    }
    if (n->kind != NodeKind::BracketGroup) return false;
    // `[[attr]] (…)` — an attribute list nests one BracketGroup inside
    // another; a lambda introducer never does.
    if (n->children.size() == 1 && n->children[0]
        && n->children[0]->kind == NodeKind::BracketGroup) return false;
    std::size_t head_idx = 0;
    const Node* head = live_before(idx, head_idx);
    if (!head) return true;                  // introducer opens the frame
    // `auto [a, b](e);` / `const auto& [a, b](e);` — the identifier list of
    // a structured binding, and its parenthesised initializer (#2554).
    {
        std::size_t k = head_idx;
        const Node* t = head;
        if (rules::is_punct(t, PunctuatorId::Amp)
            || rules::is_punct(t, PunctuatorId::LogicalAnd)) t = live_before(k, k);
        while (rules::is_kw(t, KeywordId::Const)
               || rules::is_kw(t, KeywordId::Volatile)) t = live_before(k, k);
        if (rules::is_kw(t, KeywordId::Auto)) return false;
    }
    switch (head->kind) {
        // An operand before the brackets makes them a subscript, and
        // the trailing parens a call through the indexed value.
        case NodeKind::TokenId:
        case NodeKind::NameRef:
        case NodeKind::TokenIntLit:
        case NodeKind::TokenFloatLit:
        case NodeKind::TokenStringLit:
        case NodeKind::TokenCharLit:
        case NodeKind::ParenExpr:
        case NodeKind::BracketGroup:
        case NodeKind::InitList:
        case NodeKind::ClassBody:
            return false;
        // `for (…) [&](int (&x)[2]) { … }(a);`: no subscript is empty or begins with a lone `&` or `=`,
        // and none stands behind the head of a statement or `(void)`.
        case NodeKind::ParenGroup:
        case NodeKind::Block: {
            const auto& in = n->children;
            if (in.empty() || ((rules::is_punct(in[0].get(), PunctuatorId::Amp)
                                || rules::is_punct(in[0].get(), PunctuatorId::Assign))
                               && (in.size() == 1 || rules::is_punct(in[1].get(), PunctuatorId::Comma)))) return true;
            if (head->children.size() == 1 && rules::is_kw(head->children[0].get(), KeywordId::Void)) return true;
            const Node* const kw = head->kind == NodeKind::ParenGroup ? live_before(head_idx, head_idx) : nullptr;
            return rules::is_kw(kw, KeywordId::If) || rules::is_kw(kw, KeywordId::For)
                || rules::is_kw(kw, KeywordId::While) || rules::is_kw(kw, KeywordId::Constexpr);
        }
        case NodeKind::TokenKw: {
            // `operator[](…)` — the subscript operator's own name, in
            // BOTH its spellings: the declarator `int operator[](int)`
            // (already claimed by the CB-191 operator scan in
            // close_frame, which knows whether it is a declarator or
            // the `f.operator[](k)` call form) and the explicit member
            // call (#622), whose parens hold ARGUMENTS. Neither is a
            // lambda introducer.
            if (head->keyword_id == KeywordId::Operator
                || head->keyword_id == KeywordId::Delete) return false;
            // `this[i](…)`, and the array-new initialiser
            // `new int[n]()` — whose element type is a keyword, so the
            // `new` sits one slot further back. Every other keyword —
            // `return`, `co_return`, `case`, … — opens an expression,
            // where a lambda is exactly what follows.
            if (head->keyword_id == KeywordId::New
                || head->keyword_id == KeywordId::This) return false;
            std::size_t nidx = 0;
            const Node* before_head = live_before(head_idx, nidx);
            return !(before_head && before_head->kind == NodeKind::TokenKw
                     && before_head->keyword_id == KeywordId::New);
        }
        default:
            return true;
    }
}

// Close the top frame and merge into the parent frame as a group node.
KeywordId opens_statement_head(const std::vector<NodePtr>& sibs) {
    std::size_t k = sibs.size();
    while (k > 0 && !sibs[k - 1]) --k;
    const Node* n = k > 0 ? sibs[k - 1].get() : nullptr;
    if (n && n->kind == NodeKind::TokenKw)
        switch (n->keyword_id) {
            case KeywordId::For: case KeywordId::If: case KeywordId::While: case KeywordId::Switch:
                return n->keyword_id;
            case KeywordId::Constexpr: return KeywordId::If;
            default: break;
        }
    return KeywordId::Invalid;
}

// `for ([[maybe_unused]] int j = 0; …)`, `for (alignas(8) auto& x : v)`,
// `if (int a = f(); [[maybe_unused]] int b = a)`: an attribute-specifier-seq
// opening a declaration of a statement head (#2594). Nothing downstream
// reads one on a block variable (`alignas-spec` drops it from a plain local
// too), and every rule that takes a head matches the declaration at the
// start of its slot, so it goes before any of them looks. No expression
// begins with `[[` ([dcl.attr.grammar]/7) or `alignas`.
void drop_header_specifiers(std::vector<NodePtr>& cs) {
    std::size_t out = 0;
    bool slot_start = true;
    for (std::size_t k = 0; k < cs.size(); ++k) {
        const Node* c = cs[k].get();
        if (!c) continue;
        if (slot_start) {
            if (c->kind == NodeKind::BracketGroup && c->children.size() == 1
                && c->children[0]
                && c->children[0]->kind == NodeKind::BracketGroup) continue;
            if (rules::is_kw(c, KeywordId::Alignas) && k + 1 < cs.size()
                && cs[k + 1] && cs[k + 1]->kind == NodeKind::ParenGroup) {
                ++k;
                continue;
            }
        }
        slot_start = rules::is_punct(c, PunctuatorId::Semicolon);
        if (out != k) cs[out] = std::move(cs[k]);
        ++out;
    }
    cs.resize(out);
}

// Is there an `=` or a word before the first `k` of `sibs` that puts an expression behind it, `r = `, `return`? What
// `->` puts there is a return type; an `=` in `<…>` or behind `operator` is none.
bool stands_in_expression(const std::vector<NodePtr>& sibs, std::size_t k, bool otherwise) {
    int depth = 0;
    for (const Node* t = prefold_live_before(sibs, k); t && t->kind != NodeKind::Block; t = prefold_live_before(sibs, k)) {
        if (rules::is_punct(t, PunctuatorId::Semicolon)) break;
        if (rules::is_punct(t, PunctuatorId::Greater)) ++depth;
        else if (rules::is_punct(t, PunctuatorId::RightShift)) depth += 2;
        else if (rules::is_punct(t, PunctuatorId::Less) && depth > 0) --depth;
        else if (depth > 0) continue;
        else if (rules::is_punct(t, PunctuatorId::Arrow)) return false;
        else if (rules::is_kw(t, KeywordId::Requires) || rules::is_kw(t, KeywordId::Return)
                 || rules::is_kw(t, KeywordId::CoReturn)) return true;
        else if (rules::is_punct(t, PunctuatorId::Assign)) {
            std::size_t before = k;
            if (!rules::is_kw(prefold_live_before(sibs, before), KeywordId::Operator)) return true;
        }
    }
    return otherwise;
}

// Does the `{` after `sibs` open the body of a requires-expression, `requires {` or
// `requires (T a) {`? The body of `void f() requires (C) {` is a function's, and such a function is defined where
// declarations stand alone (`among_declarations`).
bool opens_requirement_body(const std::vector<NodePtr>& sibs, bool among_declarations) {
    std::size_t k = sibs.size();
    const Node* t = prefold_live_before(sibs, k);
    if (rules::is_kw(t, KeywordId::Requires)) return true;
    if (!t || t->kind != NodeKind::ParenGroup || !rules::is_kw(prefold_live_before(sibs, k), KeywordId::Requires))
        return false;
    t = prefold_live_before(sibs, k);
    if (!t || rules::is_kw(t, KeywordId::Requires) || rules::is_kw(t, KeywordId::Return)
        || rules::is_kw(t, KeywordId::CoReturn) || rules::is_kw(t, KeywordId::Case)) return true;
    if (t->kind != NodeKind::TokenPunct) return false;
    switch (t->punct_id) {
        // What a declarator may have before its clause: `f() &&`, `f() &`, `-> T*`, `-> V<T>`, `f(T...)...`.
        case PunctuatorId::Semicolon: case PunctuatorId::Ellipsis:
            return false;
        case PunctuatorId::Star: case PunctuatorId::Greater: case PunctuatorId::RightShift:
            return stands_in_expression(sibs, k, !rules::is_punct(t, PunctuatorId::Greater)
                                                     && !rules::is_punct(t, PunctuatorId::RightShift));
        case PunctuatorId::Amp: case PunctuatorId::LogicalAnd: {
            const std::size_t at = k;
            const Node* const left = prefold_live_before(sibs, k);
            const bool behind_function = among_declarations
                && (!left || left->kind == NodeKind::ParenGroup || rules::is_kw(left, KeywordId::Const)
                    || rules::is_kw(left, KeywordId::Volatile));
            return stands_in_expression(sibs, at, !behind_function);
        }
        default: return true;   // every other operator has an operand behind it
    }
}

// Is the `requires` that ends `sibs` behind the template parameters of a lambda, `[]<class T, class U> requires`?
bool ends_template_parameters_of_lambda(const std::vector<NodePtr>& sibs) {
    std::size_t k = sibs.size();
    const Node* t = prefold_live_before(sibs, k);   // `requires`
    for (int depth = 0; (t = prefold_live_before(sibs, k)) && !rules::is_punct(t, PunctuatorId::Semicolon);) {
        if (rules::is_punct(t, PunctuatorId::Greater)) ++depth;
        else if (rules::is_punct(t, PunctuatorId::RightShift)) depth += 2;
        else if (rules::is_punct(t, PunctuatorId::Less)) --depth;
        if (depth > 0) continue;
        const Node* const head = rules::is_punct(t, PunctuatorId::Less) ? prefold_live_before(sibs, k) : nullptr;
        return head && head->kind == NodeKind::BracketGroup;
    }
    return false;
}

bool is_type_keyword(const Node* n) {
    if (!n || n->kind != NodeKind::TokenKw) return n && n->kind == NodeKind::BuiltinType && n->keyword_id != KeywordId::Auto;
    switch (n->keyword_id) {
        case KeywordId::Void: case KeywordId::Bool: case KeywordId::Char: case KeywordId::Char8T: case KeywordId::Char16T:
        case KeywordId::Char32T: case KeywordId::WCharT: case KeywordId::Short: case KeywordId::Int: case KeywordId::Long:
        case KeywordId::Signed: case KeywordId::Unsigned: case KeywordId::Float: case KeywordId::Double: case KeywordId::Float16:
        case KeywordId::Float32: case KeywordId::Float64: case KeywordId::Float128: case KeywordId::BFloat16:
        case KeywordId::GnuFloat128: case KeywordId::Int128: return true;
        default: return false;
    }
}

bool is_ptr_operator(const Node* n) {
    return rules::is_punct(n, PunctuatorId::Star) || rules::is_punct(n, PunctuatorId::Amp) || rules::is_punct(n, PunctuatorId::LogicalAnd);
}

// What the tokens between two parentheses say about a list of parameters.
struct ListOfTypes {
    bool types = false;       // an element is a type and no expression: `int`, `const K&`, `int(int)`
    bool function = false;    // one has a list of types of its own: `int(int)`, `K* (*p)(int)`
    bool grouped = false;     // it has parentheses in it
    bool named = false;       // an element is `S(S)` or `S(p)`: a parameter or a value, only lookup can tell
    std::size_t elements = 0;
};

ListOfTypes read_as_types(const Node& group) {
    std::vector<const Node*> all;
    for (const auto& c : group.children)
        if (c) all.push_back(c.get());
    ListOfTypes out;
    const auto at = [&](std::size_t i) { return i < all.size() ? all[i] : nullptr; };
    const auto ends = [&](std::size_t i) { return i >= all.size() || rules::is_punct(all[i], PunctuatorId::Comma); };
    bool begins = true;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const Node* const c = all[i];
        if (begins) ++out.elements;
        if (rules::is_punct(c, PunctuatorId::Less)) {   // a comma in `V<int, char>` ends no element
            int open = 0;
            for (; i < all.size(); ++i) {
                open += rules::is_punct(all[i], PunctuatorId::Less) ? 1 : 0;
                open -= rules::is_punct(all[i], PunctuatorId::Greater) ? 1 : rules::is_punct(all[i], PunctuatorId::RightShift) ? 2 : 0;
                if (open <= 0) break;
            }
            if (i == all.size()) return {};
            begins = false;
            continue;
        }
        const bool grouped = c->kind == NodeKind::ParenGroup;
        out.grouped |= grouped;
        const Node* const next_one = begins && c->kind == NodeKind::TokenId ? at(i + 1) : nullptr;
        out.named |= next_one && next_one->kind == NodeKind::ParenGroup
            && (next_one->children.empty() || !is_ptr_operator(next_one->children[0].get()));
        if (begins && (rules::is_kw(c, KeywordId::Const) || rules::is_kw(c, KeywordId::Volatile))) out.types = true;
        if (i > 0 && is_ptr_operator(c) && ends(i + 1)) out.types = true;
        const Node* const before = i ? at(i - 1) : nullptr;
        // `int(int)`; `(*p)(int)` where nothing follows that a cast could have for its operand.
        if (grouped && before && (is_type_keyword(before) || (before->kind == NodeKind::ParenGroup && ends(i + 1)))) {
            const ListOfTypes inner = read_as_types(*c);
            if (inner.types) out.types = out.function = true;
        }
        if (begins && is_type_keyword(c)) {
            std::size_t next = i + 1;
            while (is_type_keyword(at(next))) ++next;
            const Node* const n = at(next);
            if (ends(next) || is_ptr_operator(n) || n->kind == NodeKind::TokenId || n->kind == NodeKind::BracketGroup
                || rules::is_punct(n, PunctuatorId::Ellipsis)) out.types = true;
        }
        begins = rules::is_punct(c, PunctuatorId::Comma);
    }
    return out;
}

// `int(int(int))`, `int(K&& (p), char)`, `F(int(int), int)`: is `group`, behind `siblings`, the parameter list of a
// function type? No cast of a value has two operands or a type for one. Said of a list with parentheses in it only:
// the rules read the others as they are.
bool is_list_of_grouped_parameters(const std::vector<NodePtr>& siblings, const Node& group) {
    std::size_t k = siblings.size();
    const auto left = [&]() -> const Node* {
        while (k-- > 0)
            if (siblings[k]) return siblings[k].get();
        return nullptr;
    };
    const Node* head = left();
    if (!head) return false;
    const bool named = head->kind == NodeKind::TokenId && head->text.substr(0, 2) != "__";
    while (is_ptr_operator(head)) head = left();
    if (!named && !is_type_keyword(head)) return false;
    const ListOfTypes list = read_as_types(group);
    return list.grouped && !list.named && (list.function || (!named && (list.types || list.elements > 1)));
}

// `f`, `C::f` or `C<T>::f` and nothing else.
bool holds_one_id(const Node& group) {
    bool name_next = true;
    int angles = 0;
    for (const NodePtr& c : group.children) {
        if (!c) continue;
        if (!name_next && rules::is_punct(c.get(), PunctuatorId::Less)) { ++angles; continue; }
        if (angles) {
            if (rules::is_punct(c.get(), PunctuatorId::Less)) ++angles;
            if (rules::is_punct(c.get(), PunctuatorId::Greater)) --angles;
            continue;
        }
        const bool name = c->kind == NodeKind::TokenId || c->kind == NodeKind::NameRef;
        if (name != name_next || (!name && !rules::is_punct(c.get(), PunctuatorId::ScopeResolution))) return false;
        name_next = !name_next;
    }
    return !name_next && !angles;
}

// ---- Is a `( … )` the argument list of a call? What stands before the callee tells: `return f(`,
// `x = f(`, `1 + f(`, `f(` at the start of a statement. A declarator has a type there. `f(a * b, c * d)`
// has no other proof: its commas are those of `f(T* b, U* d)`.

// Where the callee that ends at `end` begins, `n::f`, `this->f`, `f<int>`, `v[1]`, `(*p)`; `end` where
// none is read. `accessed`: a `.` or `->` is in it, so it is an expression.
std::size_t callee_begins(const std::vector<NodePtr>& sibs, std::size_t end, bool& accessed) {
    std::size_t begin = end, k = end;
    bool primary = false;
    while (const Node* t = prefold_live_before(sibs, k)) {
        if (t->kind == NodeKind::BracketGroup && !primary) {
            begin = k;
            continue;
        }
        if (rules::is_punct(t, PunctuatorId::Greater) && !primary) {
            int depth = 1;
            while (depth > 0 && (t = prefold_live_before(sibs, k))) {
                if (rules::is_punct(t, PunctuatorId::Greater)) ++depth;
                else if (rules::is_punct(t, PunctuatorId::RightShift)) depth += 2;
                else if (rules::is_punct(t, PunctuatorId::Less)) --depth;
                else if (rules::is_punct(t, PunctuatorId::Semicolon) || t->kind == NodeKind::Block) return end;
            }
            if (depth != 0) return end;
            continue;   // the name before the `<`
        }
        if (t->kind == NodeKind::TokenId || t->kind == NodeKind::NameRef || rules::is_kw(t, KeywordId::This)) {
            if (primary) return begin;
            primary = true;
            begin = k;
            continue;
        }
        if (t->kind == NodeKind::ParenGroup && !primary) {   // `(*p)`, but `T (*p)(T* a)`
            std::size_t before = k;
            const Node* const b = prefold_live_before(sibs, before);
            const bool name = b && (b->kind == NodeKind::TokenId || b->kind == NodeKind::NameRef
                                    || rules::is_punct(b, PunctuatorId::Greater) || rules::is_punct(b, PunctuatorId::Star)
                                    || rules::is_punct(b, PunctuatorId::Amp) || rules::is_punct(b, PunctuatorId::LogicalAnd));
            return name ? end : k;
        }
        if (!primary) return end;
        if (rules::is_punct(t, PunctuatorId::Dot)) {
            accessed = true;
            return k;
        }
        if (rules::is_punct(t, PunctuatorId::Arrow)) {   // `p->f(`, but `auto g() -> R(`
            std::size_t before = k;
            const Node* const b = prefold_live_before(sibs, before);
            if (!b || b->kind == NodeKind::ParenGroup) return end;
            accessed = true;
            return k;
        }
        if (rules::is_punct(t, PunctuatorId::ScopeResolution) || rules::is_kw(t, KeywordId::Template)) {
            begin = k;
            primary = false;
            continue;
        }
        return begin;
    }
    return begin;
}

bool parenthesis_holds_operand(const std::vector<PrefoldFrame>& stack, std::size_t f);

// Is the `,` at `comma` in the initializers of a constructor, `S() : a(1), b(`? In `int f(int), g(` it is not.
bool follows_member_initializer(const std::vector<NodePtr>& sibs, std::size_t comma) {
    int depth = 0;   // `: B<int>(1), b(`
    for (std::size_t k = comma; const Node* t = prefold_live_before(sibs, k);) {
        if (rules::is_punct(t, PunctuatorId::Greater)) ++depth;
        if (rules::is_punct(t, PunctuatorId::RightShift)) depth += 2;
        if (rules::is_punct(t, PunctuatorId::Less)) --depth;
        if (rules::is_punct(t, PunctuatorId::Colon)) {
            t = prefold_live_before(sibs, k);
            return t && (t->kind == NodeKind::ParenGroup || rules::is_kw(t, KeywordId::Noexcept));
        }
        if (rules::is_punct(t, PunctuatorId::Semicolon) || (t->kind == NodeKind::TokenKw && depth <= 0)) return false;
    }
    return false;
}

// Does an operand of an expression begin behind the siblings `[0, end)` of the frame `f`? The start of
// a statement counts where `statement` says so: a declaration begins there with its type.
bool operand_begins(const std::vector<PrefoldFrame>& stack, std::size_t f, std::size_t end, bool statement) {
    const PrefoldFrame& frame = stack[f];
    const std::vector<NodePtr>& sibs = frame.children;
    const bool declarations = frame.opener == nullptr || frame.is_decl_body || frame.is_linkage_body;
    std::size_t k = end;
    const Node* const t = prefold_live_before(sibs, k);
    if (!t) {
        if (declarations) return false;
        if (frame.close_kind == NodeKind::BracketGroup) return true;
        if (frame.close_kind == NodeKind::Block) return statement || !frame.is_stmt_body;
        return parenthesis_holds_operand(stack, f);
    }
    if (t->kind == NodeKind::TokenKw) {
        switch (t->keyword_id) {
            case KeywordId::Return: case KeywordId::CoReturn: case KeywordId::CoYield: case KeywordId::CoAwait:
            case KeywordId::Throw: case KeywordId::Case: case KeywordId::New: case KeywordId::Delete:
            case KeywordId::Sizeof:
                return true;
            case KeywordId::Else: case KeywordId::Do:
                return statement;
            default:
                return false;
        }
    }
    if (t->kind == NodeKind::Block) return statement && frame.is_stmt_body;
    if (t->kind == NodeKind::ParenGroup) {   // `if (c) f(`, `(int)f(`, but `decltype(x) f(`
        if (declarations) return false;
        const Node* const b = prefold_live_before(sibs, k);
        if (!b) return statement;
        if (b->kind == NodeKind::TokenPunct) return b->punct_id != PunctuatorId::Greater;
        if (rules::is_kw(b, KeywordId::Return)) return true;
        return statement && (rules::is_kw(b, KeywordId::If) || rules::is_kw(b, KeywordId::Constexpr)
            || rules::is_kw(b, KeywordId::While) || rules::is_kw(b, KeywordId::For) || rules::is_kw(b, KeywordId::Switch));
    }
    if (t->kind != NodeKind::TokenPunct) return false;
    switch (t->punct_id) {
        case PunctuatorId::Semicolon:
            return frame.close_kind == NodeKind::ParenGroup ? !declarations : statement && frame.is_stmt_body;
        case PunctuatorId::Assign: {   // not `using F = R(`, `class F = R(`
            const Node* b = prefold_live_before(sibs, k);
            if (rules::is_kw(b, KeywordId::Class) || rules::is_kw(b, KeywordId::Typename)) return false;
            if (b && b->kind == NodeKind::TokenId) b = prefold_live_before(sibs, k);
            return !(rules::is_kw(b, KeywordId::Using) || rules::is_kw(b, KeywordId::Class)
                     || rules::is_kw(b, KeywordId::Typename));
        }
        case PunctuatorId::Question: case PunctuatorId::Plus: case PunctuatorId::Minus:
        case PunctuatorId::Slash: case PunctuatorId::Percent: case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus: case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign: case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign: case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign: case PunctuatorId::RightShiftAssign: case PunctuatorId::Pipe:
        case PunctuatorId::Caret: case PunctuatorId::LeftShift: case PunctuatorId::Equal:
        case PunctuatorId::NotEqual: case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship: case PunctuatorId::LogicalNot: case PunctuatorId::LogicalOr:
        case PunctuatorId::LessOperator: case PunctuatorId::GreaterOperator: case PunctuatorId::RightShiftOperator:
            return true;
        case PunctuatorId::Star: case PunctuatorId::Amp: case PunctuatorId::LogicalAnd: {
            std::size_t left = k;
            const Node* const b = prefold_live_before(sibs, left);
            if (b && (b->kind == NodeKind::TokenIntLit || b->kind == NodeKind::TokenFloatLit
                      || b->kind == NodeKind::TokenCharLit || b->call_arguments)) return true;
            bool accessed = false;
            const std::size_t begin = callee_begins(sibs, k, accessed);
            // `return a * f(`; `*f(` at the start of a statement, but `T* f(`.
            return accessed || operand_begins(stack, f, begin, statement && begin == k);
        }
        case PunctuatorId::Comma: {
            if (declarations) return follows_member_initializer(sibs, k);
            if (frame.is_stmt_body) return false;
            int depth = 0;   // `g(W<int, R(T* a)>())`
            while (const Node* b = prefold_live_before(sibs, k)) {
                if (rules::is_punct(b, PunctuatorId::Greater)) ++depth;
                else if (rules::is_punct(b, PunctuatorId::RightShift)) depth += 2;
                else if (rules::is_punct(b, PunctuatorId::Less) && --depth < 0) return false;
            }
            return frame.close_kind != NodeKind::ParenGroup || parenthesis_holds_operand(stack, f);
        }
        case PunctuatorId::Colon: {
            if (!declarations) return true;
            const Node* const b = prefold_live_before(sibs, k);   // `S() : m(`, `int k : f(`, `c ? a : f(`
            return b && !rules::is_kw(b, KeywordId::Public) && !rules::is_kw(b, KeywordId::Protected)
                && !rules::is_kw(b, KeywordId::Private);
        }
        default:
            return false;
    }
}

// Is the parenthesis that is the open frame `f` one of an expression or of a call?
bool parenthesis_holds_operand(const std::vector<PrefoldFrame>& stack, std::size_t f) {
    if (f == 0) return false;
    const std::vector<NodePtr>& sibs = stack[f - 1].children;
    std::size_t k = sibs.size();
    const Node* const t = prefold_live_before(sibs, k);
    if (t && t->kind == NodeKind::TokenKw) {
        switch (t->keyword_id) {
            case KeywordId::If: case KeywordId::While: case KeywordId::Switch: case KeywordId::For:
            case KeywordId::Constexpr: case KeywordId::Noexcept: case KeywordId::StaticAssert:
            case KeywordId::Decltype: case KeywordId::Explicit:
                return true;
            default:
                break;
        }
    }
    bool accessed = false;
    const std::size_t begin = callee_begins(sibs, sibs.size(), accessed);
    return accessed || operand_begins(stack, f - 1, begin, true);
}

// The same for the group that was closed last, whose left siblings end `stack.back()`.
bool closes_call_arguments(const std::vector<PrefoldFrame>& stack) {
    const std::vector<NodePtr>& sibs = stack.back().children;
    bool accessed = false;
    const std::size_t begin = callee_begins(sibs, sibs.size(), accessed);
    return accessed || (begin != sibs.size() && operand_begins(stack, stack.size() - 1, begin, true));
}

// `f(a * b, c * d) + 1`: no parameters are followed by such an operator.
bool follows_an_operand(const Node* next) {
    if (!next || next->kind != NodeKind::TokenPunct) return false;
    switch (next->punct_id) {
        case PunctuatorId::Plus: case PunctuatorId::Minus: case PunctuatorId::Slash: case PunctuatorId::Percent:
        case PunctuatorId::Equal: case PunctuatorId::NotEqual: case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual: case PunctuatorId::Spaceship: case PunctuatorId::LogicalOr:
        case PunctuatorId::Pipe: case PunctuatorId::Caret: case PunctuatorId::Question: case PunctuatorId::Less: case PunctuatorId::LessOperator:
        case PunctuatorId::LeftShift: case PunctuatorId::Dot:
            return true;
        default:
            return false;
    }
}

// `f(a * V{1, 2})`, `(a * V{1, 2})`, `decltype(a * V{1, 2})`: no parameter has an initializer in braces, so only behind
// `if`, `while`, `switch` and `for` may a declaration stand, `if (T* p{f()})`. That declares a name: `int{3}` and
// `V<int>{3}` are values there too, and so is what another operator follows, `if (a * V{1, 2} == b)`.
bool multiplies_a_braced_value(const std::vector<NodePtr>& before, const Node& group) {
    std::size_t k = before.size();
    const Node* const callee = prefold_live_before(before, k);
    const bool condition = rules::is_kw(callee, KeywordId::If) || rules::is_kw(callee, KeywordId::While)
        || rules::is_kw(callee, KeywordId::Switch) || rules::is_kw(callee, KeywordId::For) || rules::is_kw(callee, KeywordId::Constexpr);
    std::vector<const Node*> live;
    for (const auto& c : group.children)
        if (c) live.push_back(c.get());
    // `if (T* p{f()}; p->n * int{2} > 3)`: the first part of the head is a statement of its own, and declares `p`.
    if (condition && !live.empty() && !rules::is_punct(live[0], PunctuatorId::Semicolon)
        && std::any_of(live.begin(), live.end(), [](const Node* c) { return rules::is_punct(c, PunctuatorId::Semicolon); }))
        return false;
    for (std::size_t at = 0; at < live.size(); ++at) {
        if (rules::is_punct(live[at], PunctuatorId::Assign)) return false;   // a default argument
        if (live[at]->kind != NodeKind::Block || at < 2) continue;
        std::size_t named = at - 1;
        const auto closed = [&](std::size_t k) {
            return rules::is_punct(live[k], PunctuatorId::Greater) ? 1 : rules::is_punct(live[k], PunctuatorId::RightShift) ? 2 : 0;
        };
        int open = closed(named);   // the `<` still to be found
        const bool with_arguments = open > 0;
        while (open > 0 && named > 0) {
            --named;
            open += rules::is_punct(live[named], PunctuatorId::Less) ? -1 : closed(named);
        }
        if (with_arguments && named > 0) --named;
        const Node& name = *live[named];
        bool qualified = false;   // `ns::V{1, 2}`: no name that a declaration in parentheses gives
        for (; named >= 2 && rules::is_punct(live[named - 1], PunctuatorId::ScopeResolution) && live[named - 2]->kind == NodeKind::TokenId; named -= 2)
            qualified = true;
        if (named < 2 || !rules::is_punct(live[named - 1], PunctuatorId::Star)) continue;
        if (name.kind == NodeKind::TokenKw ? rules::is_type_kw(name.keyword_id) : (with_arguments || qualified) && name.kind == NodeKind::TokenId)
            return true;
        if (name.kind != NodeKind::TokenId || with_arguments) continue;
        const Node* const after = at + 1 < live.size() ? live[at + 1] : nullptr;
        if (!condition || (after && !rules::is_punct(after, PunctuatorId::Semicolon) && !rules::is_punct(after, PunctuatorId::Comma))) return true;
    }
    return false;
}

// Is one entry of the list `in` a parameter that no expression can be: `int*& q`,
// `int (&)[2]`, `T (&&q)[2]`, `int`, `...`? Not `int(k)` or `int(&q)[2]`, which are
// conversions as well. An entry that begins with a name is left to lookup.
bool holds_a_parameter(const ChildList& in) {
    using rules::is_punct;
    std::vector<const Node*> live;
    for (const auto& c : in)
        if (c) live.push_back(c.get());
    const auto at = [&](std::size_t i) { return i < live.size() ? live[i] : nullptr; };
    const auto is_operator = [](const Node* n) {
        return is_punct(n, PunctuatorId::Star) || is_punct(n, PunctuatorId::Amp) || is_punct(n, PunctuatorId::LogicalAnd);
    };
    const auto is_cv = [](const Node* n) {
        return rules::is_kw(n, KeywordId::Const) || rules::is_kw(n, KeywordId::Volatile);
    };
    const auto is_type_word = [](const Node* n) {
        return n && n->kind == NodeKind::TokenKw && rules::is_type_kw(n->keyword_id)
            && n->keyword_id != KeywordId::Auto;       // `auto(x)` copies
    };
    for (std::size_t i = 0; i < live.size(); ++i) {
        const std::size_t begin = i;
        for (; is_cv(at(i)) || is_type_word(at(i)); ++i) {}
        const Node* const next = at(i);
        const bool ends = !next || is_punct(next, PunctuatorId::Comma);
        if (i == begin) {
            if (is_punct(next, PunctuatorId::Ellipsis)) return true;
            const Node* const group = at(i + 1);
            if (next && next->kind == NodeKind::TokenId && group && group->kind == NodeKind::ParenGroup
                && !group->children.empty() && is_punct(group->children[0].get(), PunctuatorId::LogicalAnd)) return true;
        } else if (i - begin > 1 || ends || is_operator(next) || is_punct(next, PunctuatorId::Ellipsis)
                   || next->kind == NodeKind::TokenId) {
            return true;
        } else if (next->kind == NodeKind::ParenGroup) {
            bool only_operators = !next->children.empty();
            for (const auto& c : next->children) only_operators = only_operators && (is_operator(c.get()) || is_cv(c.get()));
            if (only_operators || holds_a_parameter(next->children)) return true;
        }
        // The commas of template arguments part no entries.
        for (; at(i) && !is_punct(at(i), PunctuatorId::Comma); ++i)
            if (is_punct(at(i), PunctuatorId::Less)) return false;
    }
    return false;
}

void close_frame(std::vector<PrefoldFrame>& stack, const Node& closer,
                 const Node* next) {
    PrefoldFrame top = std::move(stack.back());
    stack.pop_back();
    NodeKind kind = top.close_kind;
    KeywordId class_kw = KeywordId::Invalid;
    std::string_view class_name;
    if (kind == NodeKind::Block) {
        if (detect_class_head_raw(stack.back().children, class_kw, &class_name)) {
            kind = NodeKind::ClassBody;
        }
    }
    auto group = rules::fresh(kind, *top.opener, closer);
    if (kind == NodeKind::ClassBody) {
        group->keyword_id = class_kw;
        group->text = class_name;   // what a constructor is called
    }
    if (kind == NodeKind::Block) group->paren_decl_ambiguous = opens_requirement_body(
        stack.back().children, stack.back().opener == nullptr || stack.back().is_decl_body);
    if (kind == NodeKind::ParenGroup) {
        group->keyword_id = opens_statement_head(stack.back().children);
        if (group->keyword_id != KeywordId::Invalid) drop_header_specifiers(top.children);
    }
    for (auto& c : top.children) group->children.push_back(std::move(c));
    // Left-context disambiguation for ParenGroup: when the `(` was
    // immediately preceded by a function-declarator shape
    // (`OperatorName`, `Type Name`, or `operator (...)` empty paren
    // pair), mark the resulting ParenGroup with `is_pack` so
    // downstream rules (fold-expr / param-list / etc.) treat it as
    // a function param-list context. Without this hint, the
    // ParenGroup is indistinguishable from an expression-paren and
    // ambiguous shapes like `(A&&...)` (unnamed rvalue-ref pack)
    // get claimed by `fold-expr` as a logical-AND fold. CB-104.
    if (kind == NodeKind::ParenGroup) {
        const auto& sibs = stack.back().children;
        const Node* prev = nullptr;
        for (std::size_t k = sibs.size(); k-- > 0;) {
            if (sibs[k]) { prev = sibs[k].get(); break; }
        }
        bool decl_context = false;
        if (prev) {
            // A handler introduces parameter declarations, never expressions.
            if (prev->kind == NodeKind::TokenKw
                && prev->keyword_id == KeywordId::Catch) decl_context = true;
            // A requires-expression owns a parameter list, and its body follows it:
            // `requires (C<T> && ...);` is a nested requirement. A preceding
            // marked function/lambda signature instead makes this a
            // trailing requires-clause's parenthesized constraint, and so do the
            // template parameters of a lambda without `()`.
            if (prev->kind == NodeKind::TokenKw
                && prev->keyword_id == KeywordId::Requires
                && rules::is_punct(next, PunctuatorId::LeftBrace)
                && !ends_template_parameters_of_lambda(sibs)) {
                decl_context = true;
                bool skipped = false;
                for (std::size_t k = sibs.size(); k-- > 0;) {
                    const Node* b = sibs[k].get();
                    if (!b) continue;
                    if (!skipped) { skipped = true; continue; }
                    if (b->kind == NodeKind::ParenGroup && b->is_pack) {
                        decl_context = false;
                        break;
                    }
                    // A destructor's `()` is not marked: `~X()` alone may be
                    // a complement. Before `requires` it is a declarator.
                    if (b->kind == NodeKind::ParenGroup && b->children.empty()
                        && follows_destructor_name(sibs, k)) {
                        decl_context = false;
                        break;
                    }
                    // A requires-clause may follow a template-head before
                    // the function signature has appeared at all.
                    if (rules::is_kw(b, KeywordId::Template)) {
                        std::size_t next = k + 1;
                        while (next < sibs.size() && !sibs[next]) ++next;
                        if (next < sibs.size()
                            && rules::is_punct(sibs[next].get(), PunctuatorId::Less)) {
                            decl_context = false;
                            break;
                        }
                    }
                    if (b->kind == NodeKind::Block || b->kind == NodeKind::ClassBody
                        || rules::is_punct(b, PunctuatorId::Assign)
                        || rules::is_punct(b, PunctuatorId::Semicolon)
                        || rules::is_punct(b, PunctuatorId::Comma)
                        || rules::is_punct(b, PunctuatorId::Question)
                        || rules::is_punct(b, PunctuatorId::Colon)
                        || rules::is_kw(b, KeywordId::Return)
                        || rules::is_kw(b, KeywordId::CoReturn)
                        || rules::is_kw(b, KeywordId::Requires)) break;
                }
            }
            // Pre-formation: at prefold time the children list is
            // still raw tokens / pre-folded groups. Spot the
            // function-declarator shapes the parser canonicalises
            // later. `operator()(params)` becomes
            // `[TokenKw operator, ParenGroup_empty, ParenGroup_params]`
            // — the empty pair was closed by an earlier
            // close_frame call, so when we now close the params
            // ParenGroup the immediate left sibling is the
            // empty ParenGroup and the one before is the
            // `operator` keyword. Without this hint, the
            // resulting ParenGroup is indistinguishable from
            // `(args && ...)` in expression context and
            // fold-expr's logical-AND fold claims the group.
            if (prev->kind == NodeKind::ParenGroup
                && prev->children.empty()) {
                const Node* pre_prev = nullptr;
                std::size_t pre_prev_k = 0;
                if (sibs.size() >= 2) {
                    for (std::size_t k = sibs.size() - 1; k-- > 0;) {
                        if (sibs[k]) {
                            pre_prev = sibs[k].get(); pre_prev_k = k; break;
                        }
                    }
                }
                // Wave d08 — the same [dcl.meaning]/1 exception the
                // CB-191 scan below makes: outside a declaration scope
                // a QUALIFIED `B::operator()(x)` is a call (a derived
                // call operator extending its base's), so its parens
                // hold arguments.
                const bool in_decl_scope = stack.back().opener == nullptr
                    || stack.back().is_decl_body;
                // #1794 — an operator-function-id named in EXPRESSION
                // position (`return operator()(1);`, `{ operator()(x); }`)
                // is a callee, so its second group holds arguments: the
                // same left pin the CB-191 scan below applies.
                if (pre_prev
                    && pre_prev->kind == NodeKind::TokenKw
                    && pre_prev->keyword_id == KeywordId::Operator
                    && !operator_kw_is_member_spelling(sibs, pre_prev_k)
                    && !operator_kw_is_expression_pinned(
                        sibs, pre_prev_k, operator_kw_frame(stack.back()))
                    && (in_decl_scope
                        || !operator_kw_is_qualified(sibs, pre_prev_k))) {
                    decl_context = true;
                }
            }
            // CB-191 — overloaded-operator declarator shapes like
            // `operator==(T, T) = default;` parse, at prefold time,
            // with the operator name still split as raw tokens:
            // `TokenKw operator` followed by punctuator token(s)
            // (`==`, `<`, `<=`, `>=`, `+`, etc.). The `operator_name`
            // rule fuses them into a single `OperatorName` later —
            // but prefold-time `(` closing runs BEFORE rules, so
            // we still see the raw shape here. Walk backwards
            // through the recent puncts; if we find a `TokenKw
            // operator` keyword within 3 slots, this `(` opens the
            // params of an overloaded-operator declarator and
            // must be a decl context. Without this, `(T, T)` falls
            // into the bare-NameRef-as-type guard in `param-list`
            // (no prior named slot, no default-init `=` inside the
            // parens) and the rule bails — args fold as
            // `ParenExpr(CommaExpr(T, T))` and the FuncDecl never
            // forms.
            if (!decl_context && sibs.size() >= 2) {
                const std::size_t kWindow = 3;
                std::size_t scanned = 0;
                // A qualified declarator-id cannot be declared in a
                // function body or inside parentheses ([dcl.meaning]/1
                // — a qualified name is declared only at namespace or
                // class scope), so there `Y::operator delete(p, n)`,
                // `bool b = Y::operator==(a)` and `a.Y::operator==(a)`
                // are CALLS and their parens hold arguments.
                const bool in_decl_scope = stack.back().opener == nullptr
                    || stack.back().is_decl_body;
                for (std::size_t k = sibs.size() - 1;
                     k-- > 0 && scanned < kWindow; ) {
                    const Node* s = sibs[k].get();
                    if (!s) continue;
                    ++scanned;
                    if (s->kind == NodeKind::TokenKw
                        && s->keyword_id == KeywordId::Operator) {
                        if (!operator_kw_is_member_spelling(sibs, k)
                            && !operator_kw_is_expression_pinned(
                                sibs, k, operator_kw_frame(stack.back()))
                            && (in_decl_scope
                                || !operator_kw_is_qualified(sibs, k))) {
                            decl_context = true;
                        }
                        break;
                    }
                    // The array forms `operator new[]` / `operator
                    // delete[]` put a KEYWORD between `operator` and
                    // the `[]` group that is `prev` (skipped above):
                    // [operator, delete, BracketGroup{}]. Walk over
                    // it, or `(void*, std::size_t)` — two unnamed
                    // parameters — folds as a comma expression and the
                    // member silently vanishes (wave d08). The
                    // non-array `operator delete (` already has the
                    // keyword as `prev`.
                    if (s->kind == NodeKind::TokenKw
                        && (s->keyword_id == KeywordId::New
                            || s->keyword_id == KeywordId::Delete)) continue;
                    // Stop if we hit something that clearly isn't
                    // the operator-name fusion (e.g. semicolon or
                    // a folded decl) — keeps the scan tight.
                    if (s->kind != NodeKind::TokenPunct) break;
                }
            }
            // CB-194 — `Type Name (` function-declarator silhouette
            // at decl scope (ClassBody / NamespaceBody / Root) is an
            // unambiguous param-list context. Marking the
            // ParenGroup as `is_pack` makes the `binary-op` rule
            // defer `=` so a `Type Name (T*, mem_order = …)` param
            // list folds before binary-op claims the
            // `memory_order = memory_order_seq_cst` default-init
            // and strands the rest. Required to make the canonical
            // `atomic<T*>::store` / `exchange` / `compare_exchange_*`
            // shapes parse — primary `atomic<T>` happens to work
            // because the first param's bare-NameRef-T triggers a
            // different param-list code path that defers binary-op.
            // Restricted to decl-scope parents so expression-level
            // `f(...)` calls and `T x(arg)` direct-init shapes stay
            // unaffected — param-list still bails on non-type first
            // params, so a misclassified ParenGroup falls through
            // to the right reading.
            if (!decl_context && prev && sibs.size() >= 2) {
                const Node* pre_prev = nullptr;
                // Walk back over `*` / `&` / `&&` (raw pointer /
                // ref puncts) so that a `T*` / `T*&` return-type
                // silhouette like `T* exchange(...)` or `T*&
                // get(...)` still resolves to the base type-shape
                // (`T`) at pre_prev. Without this hop, the raw
                // `*` punctuator at prefold time fails
                // is_type_shape and the CB-194 silhouette doesn't
                // fire on pointer-returning methods.
                auto is_ptr_ref_punct = [](const Node* n) {
                    if (!n || n->kind != NodeKind::TokenPunct) return false;
                    return n->punct_id == PunctuatorId::Star
                        || n->punct_id == PunctuatorId::Amp
                        || n->punct_id == PunctuatorId::LogicalAnd;
                };
                std::size_t pre_prev_idx = 0;
                bool have_pre_prev = false;
                bool hopped_ptr_ref = false;
                for (std::size_t k = sibs.size() - 1; k-- > 0;) {
                    if (!sibs[k]) continue;
                    if (is_ptr_ref_punct(sibs[k].get())) {
                        hopped_ptr_ref = true;
                        continue;
                    }
                    pre_prev = sibs[k].get();
                    pre_prev_idx = k;
                    have_pre_prev = true;
                    break;
                }
                // #318 — a TEMPLATE-ID return type (`duration<Rep,
                // Period> abs(d)`) is still raw here, so the slot
                // before the declarator name is the closing `>` of its
                // argument list, which fails `is_type_shape` and hides
                // the CB-194 silhouette. Skip back over the matched
                // span (shared matcher, S5) and test the template NAME
                // instead. Without this the ParenGroup isn't marked as
                // a param list, and the `<`-disambiguation downstream
                // reads a by-value `Tmpl<A, B> name` parameter as a
                // pair of comparison arguments (#228).
                //
                // Only when the `>` is the IMMEDIATE left neighbour of
                // the declarator name. If we hopped a `*` / `&` / `&&`
                // to get here the shape is ambiguous with an
                // expression: `Cls<T> && __is_empty(T)` in a concept
                // body hops the `&&`, lands on the `>` of `Cls<T>`,
                // and would be mis-marked as a param list — turning
                // the intrinsic call into a ParamList and dropping the
                // whole ConceptDecl.
                //
                // A parameter list with a default argument (a top-level
                // `=`) is marked too — those are exactly the shapes
                // CB-194 was written for. A #318 policy used to hold
                // them back; unmarked, `W<int> load(E = b)` read as the
                // parenthesised assignment `(E = b)` and the whole
                // declaration was lost (#2881).
                if (have_pre_prev && !hopped_ptr_ref && pre_prev
                    && pre_prev->kind == NodeKind::TokenPunct
                    && (pre_prev->punct_id == PunctuatorId::Greater
                         || pre_prev->punct_id == PunctuatorId::RightShift)) {
                    const std::size_t lt =
                        angle::skip_angle_span_back(sibs, pre_prev_idx);
                    pre_prev = nullptr;
                    if (lt != static_cast<std::size_t>(-1)) {
                        for (std::size_t k = lt; k-- > 0;) {
                            if (!sibs[k]) continue;
                            pre_prev = sibs[k].get();
                            break;
                        }
                    }
                }
                // At prefold time, identifiers are still raw
                // TokenId (NameRef-fold runs later) and builtin-type
                // keywords are still TokenKw (the BuiltinType fold
                // also runs later). Accept those raw shapes alongside
                // the post-fold ones so the `Type Name (` silhouette
                // is caught here.
                auto is_type_shape = [](const Node* n) {
                    if (!n) return false;
                    switch (n->kind) {
                        case NodeKind::BuiltinType:
                        case NodeKind::NameRef:
                        case NodeKind::QualifiedName:
                        case NodeKind::PointerType:
                        case NodeKind::ReferenceType:
                        case NodeKind::TemplateId:
                        case NodeKind::TokenId:
                            return true;
                        case NodeKind::TokenKw:
                            switch (n->keyword_id) {
                                case KeywordId::Void:
                                case KeywordId::Bool:
                                case KeywordId::Char:
                                case KeywordId::Char8T:
                                case KeywordId::Char16T:
                                case KeywordId::Char32T:
                                case KeywordId::WCharT:
                                case KeywordId::Short:
                                case KeywordId::Int:
                                case KeywordId::Long:
                                case KeywordId::Signed:
                                case KeywordId::Unsigned:
                                case KeywordId::Float:
                                case KeywordId::Double:
                                case KeywordId::Float16:
                                case KeywordId::Float32:
                                case KeywordId::Float64:
                                case KeywordId::Float128:
                                case KeywordId::BFloat16:
                                case KeywordId::GnuFloat128:
                                case KeywordId::Int128:
                                case KeywordId::Auto:
                                    return true;
                                default: return false;
                            }
                        default: return false;
                    }
                };
                // w60 — the return type in front of the qualified
                // name is still RAW here, so the slot before the
                // first qualifier component is the LAST token of
                // that type, not a type shape, whenever the type is
                // a pointer / reference (`C* L::f(`, `const C& L::f(`,
                // `C*& L::g(`) or a template-id (`B<int> L::f(`).
                // CB-194 above hops the same `*` / `&` / `&&` for
                // the unqualified `T* f(` head; this is that hop
                // for the out-of-line head, plus the S5 angle skip
                // (#318). Unmarked, a `C*& out` parameter folds as
                // the expression `C * &out` (pointer-type's `T*&`
                // fold is fenced to `is_pack` groups, CB-195), the
                // definition never forms and its body is DROPPED
                // silently — `Lowerer::select_il_ctor` was
                // body-less in the whole-program dump (#1938).
                //
                // Hopping widens the head to shapes an expression
                // can also wear (`concept K = A<T> && N::f(T);`,
                // `int y = a * N::f(x);`), so a hopped head must be
                // PRECEDED by what can precede a declaration's
                // decl-specifiers: nothing, `;`, the `:` of an
                // access label (`public:` — never a `?:` / bit-field
                // / label `:`), a Block (the previous definition's body),
                // an attribute `[[…]]`, a decl-specifier / type
                // keyword, or the `>` closing a `template<…>` head.
                // `=` / an operator / a name refuse — the reading
                // stays what it was before.
                auto live_before = [&](std::size_t from,
                                       std::size_t& out) -> const Node* {
                    for (std::size_t q = from; q-- > 0;) {
                        if (sibs[q]) { out = q; return sibs[q].get(); }
                    }
                    return nullptr;
                };
                auto guarded_return_type_head =
                    [&](std::size_t bi) -> bool {
                    std::size_t k = bi, k2 = 0;
                    const Node* h = sibs[k].get();
                    bool widened = false;
                    // `*` / `&` / `&&`, and an east cv-qualifier
                    // (`C const* L::f(`, `C* const& L::g(`).
                    auto is_hop = [&](const Node* n) {
                        return is_ptr_ref_punct(n)
                            || (n && n->kind == NodeKind::TokenKw
                                && (n->keyword_id == KeywordId::Const
                                    || n->keyword_id
                                           == KeywordId::Volatile));
                    };
                    auto is_close_angle = [](const Node* n) {
                        return n && n->kind == NodeKind::TokenPunct
                            && (n->punct_id == PunctuatorId::Greater
                                || n->punct_id
                                    == PunctuatorId::RightShift);
                    };
                    auto is_name = [](const Node* n) {
                        return n && (n->kind == NodeKind::TokenId
                                     || n->kind == NodeKind::NameRef);
                    };
                    while (h && is_hop(h)) {
                        const bool star = rules::is_punct(h, PunctuatorId::Star);
                        widened = true;
                        h = live_before(k, k2); k = k2;
                        // `int P::* m(T)`: the class before `::*` is no part of the type.
                        while (star && rules::is_punct(h, PunctuatorId::ScopeResolution)) {
                            const Node* part = live_before(k, k2);
                            std::size_t at = k2;
                            if (is_close_angle(part)) {
                                at = angle::skip_angle_span_back(sibs, k2);
                                if (at == static_cast<std::size_t>(-1)) return false;
                                part = live_before(at, k2);
                                at = k2;
                            }
                            if (!is_name(part)) return false;
                            h = live_before(at, k2); k = k2;
                        }
                    }
                    if (is_close_angle(h)) {
                        const std::size_t lt =
                            angle::skip_angle_span_back(sibs, k);
                        if (lt == static_cast<std::size_t>(-1))
                            return false;
                        h = live_before(lt, k2); k = k2;
                        if (!is_name(h)) return false;
                        widened = true;
                    }
                    // `decltype(T() + 1) f(T, int);`: no operand of an
                    // expression stands before a name.
                    const bool computed = h && h->kind == NodeKind::ParenGroup
                        && rules::is_kw(live_before(k, k2), KeywordId::Decltype);
                    if (computed) k = k2;
                    if (!computed && (!widened || !is_type_shape(h))) return false;
                    // Walk back over the rest of a qualified type
                    // (`std::vector<int>*`, `a::B<X>::C&`).
                    const Node* pre = live_before(k, k2);
                    while (pre && pre->kind == NodeKind::TokenPunct
                           && pre->punct_id
                               == PunctuatorId::ScopeResolution) {
                        k = k2;
                        pre = live_before(k, k2);
                        if (is_close_angle(pre)) {
                            const std::size_t lt =
                                angle::skip_angle_span_back(sibs, k2);
                            if (lt == static_cast<std::size_t>(-1))
                                return false;
                            k = lt;
                            pre = live_before(k, k2);
                        }
                        if (!is_name(pre)) break;
                        k = k2;
                        pre = live_before(k, k2);
                    }
                    if (!pre) return true;
                    switch (pre->kind) {
                        case NodeKind::Block:
                        case NodeKind::BracketGroup:
                            return true;
                        case NodeKind::TokenKw: {
                            // `template S* pk<S>(S*);` — an explicit
                            // instantiation; `x.template f<…>` is not.
                            if (pre->keyword_id == KeywordId::Template) {
                                std::size_t k3 = 0;
                                const Node* t = live_before(k2, k3);
                                return !rules::is_punct(t, PunctuatorId::Dot)
                                    && !rules::is_punct(t, PunctuatorId::Arrow)
                                    && !rules::is_punct(
                                           t, PunctuatorId::ScopeResolution);
                            }
                            return pre->keyword_id >= KeywordId::Void
                                && pre->keyword_id
                                       <= KeywordId::Explicit;
                        }
                        case NodeKind::TokenPunct:
                            if (pre->punct_id == PunctuatorId::Semicolon)
                                return true;
                            // A `:` starts a declaration ONLY as an
                            // access label's (`public:`). A conditional
                            // operator's `:` (`int y = c ? 1 : b *
                            // N::g(x);`), a bit-field width's, a
                            // label's, a mem-initializer list's and a
                            // range-for's `:` are followed by an
                            // EXPRESSION — the head stays unhopped.
                            if (pre->punct_id == PunctuatorId::Colon) {
                                std::size_t k3 = 0;
                                const Node* t = live_before(k2, k3);
                                return t && t->kind == NodeKind::TokenKw
                                    && (t->keyword_id == KeywordId::Public
                                        || t->keyword_id
                                               == KeywordId::Private
                                        || t->keyword_id
                                               == KeywordId::Protected);
                            }
                            if (is_close_angle(pre)) {
                                const std::size_t lt =
                                    angle::skip_angle_span_back(sibs,
                                                                k2);
                                if (lt == static_cast<std::size_t>(-1))
                                    return false;
                                std::size_t k3 = 0;
                                const Node* t = live_before(lt, k3);
                                return t && t->kind == NodeKind::TokenKw
                                    && t->keyword_id
                                           == KeywordId::Template;
                            }
                            return false;
                        default:
                            return false;
                    }
                };
                // Only fire at unambiguous decl-scope parents.
                // The root frame (file-scope) and any frame opened
                // by a `{` that we detected as class-head or
                // namespace-head silhouette qualify. Function-body
                // Blocks (close_kind=Block, is_decl_body=false) do
                // NOT — at function-body scope `S_long c(a);` is
                // direct-init, not a function declarator, and
                // marking the ParenGroup is_pack=true would block
                // both arg-list and param-list from claiming it
                // (param-list still bails on its non-type first
                // child, but arg-list refuses to engage when
                // is_pack is set), stranding the ParenGroup
                // unfolded and triggering a Placeholder downstream.
                const PrefoldFrame& parent = stack.back();
                const bool decl_parent =
                    parent.opener == nullptr        // root frame
                    || parent.is_decl_body;          // class / namespace body
                const bool prev_is_name =
                    prev->kind == NodeKind::NameRef
                    || prev->kind == NodeKind::TokenId;
                // #2154 — a HOPPED head (`T&& f(`, `T* f(`) is also
                // an expression shape: `value = di && __is_integral(S);`
                // in a class body hops the `&&` onto `di`, and the
                // intrinsic's operand became a ParamList (the member
                // was dropped). What can precede a return type's head
                // is never an expression operator, so an operator
                // there refuses the hopped reading; anything else (a
                // boundary, a specifier, `::`, a name) keeps it.
                bool hopped_head_in_expression = false;
                if (hopped_ptr_ref && have_pre_prev && pre_prev
                    && pre_prev == sibs[pre_prev_idx].get()) {
                    for (std::size_t k = pre_prev_idx; k-- > 0;) {
                        const Node* b = sibs[k].get();
                        if (!b) continue;
                        if (b->kind == NodeKind::TokenPunct) {
                            if (b->punct_id == PunctuatorId::Colon) {
                                const Node* access = k > 0 ? sibs[k - 1].get() : nullptr;
                                hopped_head_in_expression = !(access
                                    && access->kind == NodeKind::TokenKw
                                    && (access->keyword_id == KeywordId::Public
                                        || access->keyword_id == KeywordId::Protected
                                        || access->keyword_id == KeywordId::Private));
                            }
                            switch (b->punct_id) {
                                case PunctuatorId::Assign:
                                case PunctuatorId::LogicalAnd:
                                case PunctuatorId::LogicalOr:
                                case PunctuatorId::LogicalNot:
                                case PunctuatorId::Question:
                                case PunctuatorId::Equal:
                                case PunctuatorId::NotEqual:
                                case PunctuatorId::LessOperator:
                                case PunctuatorId::GreaterOperator:
                                case PunctuatorId::RightShiftOperator:
                                case PunctuatorId::Less:
                                case PunctuatorId::LessEqual:
                                case PunctuatorId::GreaterEqual:
                                case PunctuatorId::Plus:
                                case PunctuatorId::Minus:
                                case PunctuatorId::Slash:
                                case PunctuatorId::Percent:
                                case PunctuatorId::Pipe:
                                case PunctuatorId::Caret:
                                    hopped_head_in_expression = true;
                                    break;
                                default:
                                    break;
                            }
                        }
                        break;
                    }
                }
                if (decl_parent && prev_is_name
                    && is_type_shape(pre_prev)
                    && !hopped_head_in_expression) {
                    decl_context = true;
                }
                // `int h(int*& q), g(int, ...);` in a block. A type trait takes types too.
                if (parent.is_stmt_body && prev_is_name && !hopped_head_in_expression
                    && (is_type_shape(pre_prev)
                        || (rules::is_punct(pre_prev, PunctuatorId::Comma) && prev->text.rfind("__", 0) != 0))
                    && holds_a_parameter(group->children))
                    decl_context = true;
                // w60 — a template-id return type BEHIND a `*` / `&`
                // (`B<int>* f(`, `const V<T>& g(`) is refused above
                // (the angle skip runs only for an immediate `>`,
                // because an unguarded hop reads `Cls<T> && f(T)` in a
                // concept body as a declarator). The guarded head
                // reads it, a default argument included (#2881).
                if (!decl_context && decl_parent && prev_is_name) {
                    std::size_t pk = 0, bk = 0;
                    bool have_pk = false;
                    for (std::size_t z = sibs.size(); z-- > 0;) {
                        if (sibs[z] && sibs[z].get() == prev) {
                            pk = z; have_pk = true; break;
                        }
                    }
                    if (have_pk && live_before(pk, bk)
                        && guarded_return_type_head(bk)) {
                        decl_context = true;
                    }
                }
                // #3254 — a declarator-id that is a TEMPLATE-ID: the
                // explicit specialisation / instantiation / friend head
                // `S* pk<S>(`, `int M::m<S>(`, `V<S> tk<S>(`. The slot
                // before the `(` is the `>` of its argument list; what
                // precedes the (qualified) name must be a return type,
                // read as for a plain name above. No call wears this
                // head: two operands never stand side by side.
                if (!decl_context && decl_parent
                    && (rules::is_punct(prev, PunctuatorId::Greater)
                        || rules::is_punct(prev, PunctuatorId::RightShift))) {
                    std::size_t z = 0, q = 0;
                    for (z = sibs.size(); z-- > 0;) if (sibs[z]) break;
                    const Node* b = prev;
                    bool named = false, first = true;
                    for (q = z;;) {
                        if (rules::is_punct(b, PunctuatorId::Greater)
                            || rules::is_punct(b, PunctuatorId::RightShift)) {
                            const std::size_t lt =
                                angle::skip_angle_span_back(sibs, q);
                            if (lt == static_cast<std::size_t>(-1)) break;
                            b = live_before(lt, q);
                        }
                        // `bool operator==<S>(S, S)`, `operator()<S>(S)`.
                        for (int n = 0; n < 3 && b && first
                             && (b->kind == NodeKind::TokenPunct
                                 || b->kind == NodeKind::BracketGroup
                                 || b->kind == NodeKind::ParenGroup); ++n) {
                            z = q; b = live_before(z, q);
                        }
                        if (!b || (b->kind != NodeKind::TokenId
                                   && b->kind != NodeKind::NameRef
                                   && !(first && rules::is_kw(
                                            b, KeywordId::Operator)))) break;
                        first = false;
                        z = q; b = live_before(z, q);
                        if (!rules::is_punct(b, PunctuatorId::ScopeResolution)) {
                            named = true;
                            break;
                        }
                        z = q; b = live_before(z, q);
                    }
                    if (named && b
                        && (is_type_shape(b) || guarded_return_type_head(q))) {
                        decl_context = true;
                    }
                }
                // #988 rework 2 — the OUT-OF-LINE member declarator
                // head: `Type C::m(`, `Type C<X>::m(`, and the
                // return-type-less ctor / dtor spellings `C::C(` /
                // `C::~C(`. CB-194 above tests only the IMMEDIATE left
                // neighbour of the declarator name, which for these is
                // the `::`, so the parameter list stayed unmarked; with
                // an all-unnamed qualified parameter list
                // (`int C::m(ns::T, ns::U) { … }`) `param-list` then
                // refused the fold and the definition lost its body.
                // A call can never wear this head at decl scope: for
                // `int x = ns::f(a, b);` the walk lands on `=`, which
                // is neither a type shape nor the class name.
                if (!decl_context && decl_parent && prev_is_name) {
                    std::size_t pi = 0;
                    bool have_pi = false;
                    for (std::size_t z = sibs.size(); z-- > 0;) {
                        if (sibs[z] && sibs[z].get() == prev) {
                            pi = z; have_pi = true; break;
                        }
                    }
                    auto live_before = [&](std::size_t from,
                                           std::size_t& out) -> const Node* {
                        for (std::size_t q = from; q-- > 0;) {
                            if (sibs[q]) { out = q; return sibs[q].get(); }
                        }
                        return nullptr;
                    };
                    if (have_pi) {
                        std::size_t z = pi, q = 0;
                        const Node* b = live_before(z, q);
                        // `C::~C(` — the dtor's `~` sits between the
                        // `::` and the name.
                        if (b && b->kind == NodeKind::TokenPunct
                            && b->punct_id == PunctuatorId::Tilde) {
                            z = q; b = live_before(z, q);
                        }
                        int hops = 0;
                        const Node* first_comp = nullptr;
                        while (b && b->kind == NodeKind::TokenPunct
                               && b->punct_id
                                   == PunctuatorId::ScopeResolution) {
                            z = q; b = live_before(z, q);
                            // A template-id component (`C<X>::m`) is
                            // still raw here: skip its `< … >` span.
                            if (b && b->kind == NodeKind::TokenPunct
                                && (b->punct_id == PunctuatorId::Greater
                                     || b->punct_id
                                         == PunctuatorId::RightShift)) {
                                const std::size_t lt =
                                    angle::skip_angle_span_back(sibs, q);
                                if (lt == static_cast<std::size_t>(-1)) {
                                    b = nullptr; break;
                                }
                                z = lt; b = live_before(z, q);
                            }
                            if (!b || (b->kind != NodeKind::TokenId
                                        && b->kind != NodeKind::NameRef)) {
                                b = nullptr; break;
                            }
                            first_comp = b;
                            ++hops;
                            z = q; b = live_before(z, q);
                        }
                        if (hops > 0
                            && (is_type_shape(b)
                                || (first_comp
                                    && first_comp->text == prev->text)
                                || (b && guarded_return_type_head(q)))) {
                            decl_context = true;
                        }
                    }
                }
                // #1191 — the DEDUCTION-GUIDE head. A guide's
                // declarator name follows the template head
                // DIRECTLY (`template<class T> W(const T&) ->
                // W<T>;`), so the slot before the name is the
                // closing `>` of the TEMPLATE PARAMETER LIST, not a
                // return type: CB-194 above tests `is_type_shape`
                // on it and cannot fire, so the parameter clause
                // stayed unmarked and `param-list` refused the
                // single-unnamed shape `(const T&)` as a possible
                // C-style cast — the whole guide then stranded as
                // loose Root siblings. Reuse the same S5 angle
                // matcher; what separates a guide head from a call
                // through a template-id (`template<class T> int v =
                // f<int>(1);`) is that the `<` it lands on must be
                // preceded by the `template` KEYWORD itself. The
                // member-template constructor head
                // (`template<class U> C(U);` in a ClassBody) wears
                // the same silhouette and is a parameter clause too.
                if (!decl_context && decl_parent && prev_is_name) {
                    auto live_before2 = [&](std::size_t from,
                                            std::size_t& out) -> const Node* {
                        for (std::size_t q = from; q-- > 0;) {
                            if (sibs[q]) { out = q; return sibs[q].get(); }
                        }
                        return nullptr;
                    };
                    std::size_t pi = 0;
                    bool have_pi = false;
                    for (std::size_t z = sibs.size(); z-- > 0;) {
                        if (sibs[z] && sibs[z].get() == prev) {
                            pi = z; have_pi = true; break;
                        }
                    }
                    std::size_t q = 0;
                    const Node* gt = have_pi ? live_before2(pi, q) : nullptr;
                    if (gt && gt->kind == NodeKind::TokenPunct
                        && (gt->punct_id == PunctuatorId::Greater
                             || gt->punct_id == PunctuatorId::RightShift)) {
                        const std::size_t lt =
                            angle::skip_angle_span_back(sibs, q);
                        if (lt != static_cast<std::size_t>(-1)) {
                            std::size_t q2 = 0;
                            const Node* head = live_before2(lt, q2);
                            if (head && head->kind == NodeKind::TokenKw
                                && head->keyword_id == KeywordId::Template) {
                                decl_context = true;
                            }
                        }
                    }
                }
                // #988 — the same silhouette one declarator level in:
                // `Type ( *Name ) (params)` / `Type ( C::*Name )
                // (params)` — a function-pointer or pointer-to-member
                // typedef/declaration. CB-194 above anchors on a bare
                // declarator NAME to the left of the `(`; here the name
                // sits inside a POINTER-DECLARATOR paren pair, so
                // `prev` is a ParenGroup and the silhouette was missed
                // — the params group stayed unmarked and `param-list`'s
                // unnamed-type guards (no prior named slot, no default
                // `=`) refused the fold, so the whole typedef never
                // formed. An expression call of a parenthesised
                // pointer (`(*fp)(1, 2)`) is excluded three ways: it
                // needs no type-shape sibling before the pointer
                // parens, it lives in a function-body Block (not a
                // decl parent), and the pointer parens must end in a
                // plain identifier.
                auto is_ptr_declarator_paren = [](const Node* n) {
                    if (!n || n->kind != NodeKind::ParenGroup) return false;
                    // The `*` must be in DECLARATOR position: either the
                    // first thing inside the parens (`(*fp)`) or right
                    // after a `::` (`(C::*mp)`). Accepting a `*` found
                    // anywhere made `(a * b)` and `(*pb)` — both ordinary
                    // expressions — look like declarators, so an
                    // immediately-invoked call at decl scope
                    // (`int gv = mk(*pb)(c);`) lost its whole
                    // initialiser. The declarator NAME must still be the
                    // last thing inside the parens, which also keeps
                    // `(*this)` and `(x)` out.
                    bool star_in_declarator_pos = false;
                    const Node* prev_live = nullptr;
                    const Node* last = nullptr;
                    bool first = true;
                    for (const auto& c : n->children) {
                        if (!c) continue;
                        if (c->kind == NodeKind::TokenPunct
                            && c->punct_id == PunctuatorId::Star
                            && (first
                                || (prev_live
                                    && prev_live->kind == NodeKind::TokenPunct
                                    && prev_live->punct_id
                                        == PunctuatorId::ScopeResolution))) {
                            star_in_declarator_pos = true;
                        }
                        prev_live = c.get();
                        last = c.get();
                        first = false;
                    }
                    if (!star_in_declarator_pos || !last) return false;
                    return last->kind == NodeKind::TokenId
                        || last->kind == NodeKind::NameRef;
                };
                // `(*fp)` and `(*pb)` are the SAME shape, so the paren
                // pair alone can never decide: `int gv = mk(*pb)(c);`
                // is a call of a call. What separates them is the type
                // slot: a BUILTIN type keyword can never be a callee,
                // so `int (*fp)(T)` is settled. An identifier head
                // (`Fn (*fp)(int)`) is deliberately NOT accepted — a
                // "declaration boundary" scan to its left mis-read a
                // ternary (`int gv = flag ? alt : mk(*pb)(c);` puts a
                // `:` right before the type slot), and for an
                // identifier head the marking is inert anyway: the head
                // has folded to a CallExpr by then, so those spellings
                // fail on both binaries for an unrelated, pre-existing
                // reason.
                auto is_builtin_type_kw = [&](const Node* n) {
                    if (!n) return false;
                    if (n->kind == NodeKind::BuiltinType) return true;
                    return n->kind == NodeKind::TokenKw && is_type_shape(n);
                };
                if (!decl_context && decl_parent
                    && is_ptr_declarator_paren(prev)
                    && is_builtin_type_kw(pre_prev)) {
                    decl_context = true;
                }
            }
            // #1694 — a FUNCTION declarator nested inside a
            // parenthesised pointer / reference declarator: `int
            // (&ret(int (&a)[3]))[3]`, `int (*pa(int n))[3]`, `int
            // (*pick(int))(int)` ([dcl.decl]: noptr-declarator `(
            // ptr-declarator )` whose inner declarator carries its own
            // parameters-and-qualifiers). This group is the NAME's
            // parameter clause, but it closes one frame down — inside
            // the declarator parens — so every silhouette above, which
            // anchors on a decl-scope frame, misses it: the clause
            // stayed an expression paren and `int (&a)[3]` folded to
            // the subscript of a functional cast. The shape proves
            // itself from both frames: the enclosing paren holds
            // nothing but ptr-operators and one identifier before us
            // (`& ret`, `* * f`), and that paren opens right after a
            // BUILTIN type keyword at decl scope. The builtin-keyword
            // head is #988's guard for the same reason: a type keyword
            // can never be a callee, so `int (&f(x))` is settled while
            // an identifier head (`Fn (*g(a))`) could still be a call
            // of a call in an initializer.
            if (!decl_context && stack.size() >= 2
                && stack.back().close_kind == NodeKind::ParenGroup
                && stack.back().opener) {
                const auto& inner = stack.back().children;
                std::size_t n_ops = 0;
                std::size_t n_names = 0;
                bool shape_ok = !inner.empty();
                for (const auto& c : inner) {
                    if (!c) continue;
                    if (n_names == 0 && c->kind == NodeKind::TokenPunct
                        && (c->punct_id == PunctuatorId::Star
                            || c->punct_id == PunctuatorId::Amp
                            || c->punct_id == PunctuatorId::LogicalAnd)) {
                        ++n_ops;
                        continue;
                    }
                    if (n_ops > 0 && n_names == 0
                        && c->kind == NodeKind::TokenId) {
                        ++n_names;
                        continue;
                    }
                    shape_ok = false;
                    break;
                }
                const PrefoldFrame& outer = stack[stack.size() - 2];
                const bool outer_decl_scope =
                    outer.opener == nullptr || outer.is_decl_body;
                const Node* head = nullptr;
                for (std::size_t k = outer.children.size(); k-- > 0;) {
                    if (outer.children[k]) {
                        head = outer.children[k].get();
                        break;
                    }
                }
                const bool head_is_builtin =
                    head
                    && (head->kind == NodeKind::BuiltinType
                        || (head->kind == NodeKind::TokenKw
                            && rules::is_type_kw(head->keyword_id)));
                if (shape_ok && n_ops > 0 && n_names == 1
                    && outer_decl_scope && head_is_builtin) {
                    decl_context = true;
                }
            }
            // #484 — CONSTRUCTOR head `ClassName (` inside a class
            // body. CB-194 above anchors on the return-type slot, and
            // a constructor has none, so its param ParenGroup stayed
            // unmarked: `<`-disambiguation then read a by-value
            // `Tmpl<A, B> p` parameter as the comparison pair
            // `(P < T, T > p)` and no CtorDef ever formed (the same
            // parameter type in an ordinary member function, which
            // does have a return-type slot, parses fine).
            //
            // Kept deliberately narrow: the identifier must equal the
            // enclosing class's name AND sit at a member-declaration
            // boundary (body start, `;`, a previously folded member
            // body, an access-specifier `public:`, or a decl keyword
            // like `explicit` / `constexpr`). In particular a
            // mem-init `: n(x)` is NOT a boundary — its `:` is
            // preceded by the ctor's `)`, not by an access keyword —
            // so mem-init parens stay expression context.
            if (!decl_context && stack.back().is_class_body
                && !stack.back().class_name.empty()
                && (prev->kind == NodeKind::TokenId
                     || prev->kind == NodeKind::NameRef)
                && prev->text == stack.back().class_name) {
                const auto& sibs2 = stack.back().children;
                const Node* before = nullptr;
                std::size_t before_idx = 0;
                for (std::size_t k = sibs2.size(); k-- > 0;) {
                    if (!sibs2[k]) continue;
                    if (sibs2[k].get() == prev) {
                        for (std::size_t z = k; z-- > 0;) {
                            if (!sibs2[z]) continue;
                            before = sibs2[z].get();
                            before_idx = z;
                            break;
                        }
                    }
                    break;
                }
                auto is_member_boundary = [&](const Node* n) {
                    if (!n) return true;  // first member in the body
                    switch (n->kind) {
                        case NodeKind::Block:
                        case NodeKind::ClassBody:
                            return true;   // previous member's body
                        case NodeKind::TokenPunct:
                            if (n->punct_id == PunctuatorId::Semicolon) {
                                return true;
                            }
                            if (n->punct_id != PunctuatorId::Colon) {
                                return false;
                            }
                            {   // `public:` / `private:` / `protected:`
                                const Node* acc = nullptr;
                                for (std::size_t z = before_idx; z-- > 0;) {
                                    if (!sibs2[z]) continue;
                                    acc = sibs2[z].get();
                                    break;
                                }
                                return acc
                                    && acc->kind == NodeKind::TokenKw
                                    && (acc->keyword_id == KeywordId::Public
                                        || acc->keyword_id == KeywordId::Private
                                        || acc->keyword_id
                                            == KeywordId::Protected);
                            }
                        case NodeKind::TokenKw:
                            return n->keyword_id == KeywordId::Explicit
                                || n->keyword_id == KeywordId::Constexpr
                                || n->keyword_id == KeywordId::Consteval
                                || n->keyword_id == KeywordId::Inline;
                        case NodeKind::ParenExpr:
                        case NodeKind::ParenGroup:   // `explicit(c)`
                            for (std::size_t z = before_idx; z-- > 0;) {
                                if (sibs2[z]) return rules::is_kw(sibs2[z].get(), KeywordId::Explicit);
                            }
                            return false;
                        default:
                            return false;
                    }
                };
                // Behind a template head, with or without its requires-clause
                // (`template<class... U> requires (…) S(U...) {}`): the
                // member starts at `template`, and what follows the `)`
                // continues a constructor.
                auto ends_template_head = [&](const Node* n) {
                    if (!n || (n->kind == NodeKind::TokenPunct
                               && n->punct_id != PunctuatorId::Greater
                               && n->punct_id != PunctuatorId::RightShift)) return false;
                    if (!next || !(rules::is_punct(next, PunctuatorId::LeftBrace)
                                   || rules::is_punct(next, PunctuatorId::Colon)
                                   || rules::is_punct(next, PunctuatorId::Semicolon)
                                   || rules::is_punct(next, PunctuatorId::Assign)
                                   || rules::is_kw(next, KeywordId::Noexcept)
                                   || rules::is_kw(next, KeywordId::Requires)
                                   || rules::is_kw(next, KeywordId::Try))) return false;
                    for (std::size_t z = before_idx + 1; z-- > 0;) {
                        const Node* x = sibs2[z].get();
                        if (!x) continue;
                        if (rules::is_punct(x, PunctuatorId::Semicolon)
                            || x->kind == NodeKind::ClassBody) return false;
                        if (rules::is_kw(x, KeywordId::Template)) return true;
                    }
                    return false;
                };
                if (is_member_boundary(before) || ends_template_head(before))
                    decl_context = true;
            }
            // #763 — a LAMBDA's declarator parens. Unlike the
            // silhouettes above this one needs no decl-scope gate: the
            // `[…]` introducer to the left already proves the parens
            // are a parameter list wherever they appear.
            if (!decl_context && paren_opens_lambda_declarator(sibs)) {
                decl_context = true;
            }
            // The parameter parens of an ABSTRACT function declarator:
            // the group to the left is exactly `(*)`, `(&)`, `(&&)` or
            // `(… :: *)` — none of which is an expression in any
            // context, so the parens after it are a parameter list
            // wherever they appear (a type-id, a template argument, a
            // cast, a parameter). Unmarked, `param-list` refused the
            // single-unnamed `(int, ...)` as a possible cast operand
            // and `func-pointer-type` then read only the group's first
            // child: `int (*)(int, ...)` became `int (*)(int)` — the
            // named `int (*f)(int, ...)` at namespace scope was always
            // marked (a block-scope one was not, see below).
            //
            // Only a list that ENDS in the C-style `, ...` is marked:
            // that is the one shape the unmarked reading loses, and
            // marking every abstract declarator's parens would also
            // re-route `R(*)(A...)` from the `PackExpansion` parameter
            // the named declarator builds to `param-list`'s pack slot
            // — two shapes for one type.
            auto punct = [](const Node* n, PunctuatorId id) {
                return n && n->kind == NodeKind::TokenPunct
                    && n->punct_id == id;
            };
            std::vector<const Node*> own;
            for (const auto& c : group->children) {
                if (c) own.push_back(c.get());
            }
            const bool ends_in_c_ellipsis = own.size() >= 3
                && punct(own.back(), PunctuatorId::Ellipsis)
                && punct(own[own.size() - 2], PunctuatorId::Comma);
            if (!decl_context && ends_in_c_ellipsis
                && prev->kind == NodeKind::ParenGroup) {
                std::vector<const Node*> in;
                for (const auto& c : prev->children) {
                    if (c) in.push_back(c.get());
                }
                // A NAMED declarator `(*fp)` / `(&rf)` / `(C::*pm)`:
                // the same reading — at block scope no decl-scope
                // silhouette marks it, and a call through `(*fp)`
                // never has an argument list ending in `, ...`.
                if (in.size() >= 2 && in.back()->kind == NodeKind::TokenId) {
                    in.pop_back();
                }
                if (in.size() == 1
                    && (punct(in[0], PunctuatorId::Star)
                        || punct(in[0], PunctuatorId::Amp)
                        || punct(in[0], PunctuatorId::LogicalAnd))) {
                    decl_context = true;
                } else if (in.size() >= 3
                           && punct(in.back(), PunctuatorId::Star)
                           && punct(in[in.size() - 2],
                                    PunctuatorId::ScopeResolution)) {
                    decl_context = true;
                }
            }
        }
        // A guide has no return type before its name. At declaration
        // scope its trailing arrow supplies that proof, even without a
        // template head. An initializer's call retains expression parens.
        if (!decl_context && prev
            && (prev->kind == NodeKind::TokenId || prev->kind == NodeKind::NameRef)
            && (stack.back().opener == nullptr || stack.back().is_decl_body)
            && rules::is_punct(next, PunctuatorId::Arrow)) {
            bool initializer = false;
            for (std::size_t j = sibs.size(); j-- > 0;) {
                const Node* left = sibs[j].get();
                if (!left) continue;
                // `template<class C, class L = less<int>> requires (N<C>) S(C, L = L()) -> S<C>;`: that `=` is a default's.
                if (rules::is_punct(left, PunctuatorId::Greater) || rules::is_punct(left, PunctuatorId::RightShift)) {
                    const std::size_t open = angle::skip_angle_span_back(sibs, j);
                    if (open != static_cast<std::size_t>(-1)) j = open;
                    continue;
                }
                if (rules::is_punct(left, PunctuatorId::Semicolon)
                    || left->kind == NodeKind::ClassBody || left->kind == NodeKind::Block)
                    break;
                if (rules::is_punct(left, PunctuatorId::Assign)) {
                    initializer = true;
                    break;
                }
            }
            if (!initializer) decl_context = true;
        }
        if (!decl_context && is_list_of_grouped_parameters(sibs, *group)) decl_context = true;
        // `T (f)(T a)`: what another list follows is the declarator-id in parentheses.
        if (decl_context && rules::is_punct(next, PunctuatorId::LeftParen) && holds_one_id(*group))
            decl_context = false;
        // `T x((a, b), 1);`: a parameter begins with its type.
        for (const auto& c : group->children) {
            if (!c) continue;
            if (c->kind == NodeKind::ParenGroup) decl_context = false;
            break;
        }
        if (decl_context) {
            group->is_pack = true;
            // A body follows, so what is declared is a function: no element is a value.
            if (rules::is_punct(next, PunctuatorId::LeftBrace)) group->int_value = 1;
        }
        else group->call_arguments = follows_an_operand(next) || closes_call_arguments(stack)
            || multiplies_a_braced_value(stack.back().children, *group);
        // #2699 — an UNMARKED group right after `<decl-specifier>
        // <identifier>` (`T n(`, `int g(`, `A* g(`, `V<int> v(`) is the
        // [dcl.ambig.res] shape: at block scope no silhouette above
        // marks it, so only lookup can tell `int g(A = A{}, B = B{});`
        // (a function declaration) from `T n(a = 1, b);` (an object
        // direct-initialised with a comma expression). Record it so
        // `param-list` keeps the declaration reading there; every
        // other left context (`=`, `(`, `return`, an operator, a
        // statement start) is an expression position.
        if (!decl_context && prev
            && (prev->kind == NodeKind::TokenId
                || prev->kind == NodeKind::NameRef)) {
            const Node* before = nullptr;
            bool seen_prev = false;
            for (std::size_t k = sibs.size(); k-- > 0;) {
                if (!sibs[k]) continue;
                if (!seen_prev) { seen_prev = true; continue; }
                before = sibs[k].get();
                break;
            }
            bool spec = false;
            if (before) {
                switch (before->kind) {
                    case NodeKind::TokenId:
                    case NodeKind::NameRef:
                    case NodeKind::QualifiedName:
                    case NodeKind::TemplateId:
                    case NodeKind::BuiltinType:
                    case NodeKind::PointerType:
                    case NodeKind::ReferenceType:
                        spec = true;
                        break;
                    case NodeKind::TokenPunct:
                        spec = before->punct_id == PunctuatorId::Star
                            || before->punct_id == PunctuatorId::Amp
                            || before->punct_id == PunctuatorId::LogicalAnd
                            || before->punct_id == PunctuatorId::Greater;
                        break;
                    case NodeKind::TokenKw:
                        switch (before->keyword_id) {
                            case KeywordId::Void: case KeywordId::Bool:
                            case KeywordId::Char: case KeywordId::Char8T:
                            case KeywordId::Char16T: case KeywordId::Char32T:
                            case KeywordId::WCharT: case KeywordId::Short:
                            case KeywordId::Int: case KeywordId::Long:
                            case KeywordId::Signed: case KeywordId::Unsigned:
                            case KeywordId::Float: case KeywordId::Double:
                            case KeywordId::Int128:
                            case KeywordId::Auto: case KeywordId::Const:
                            case KeywordId::Volatile:
                                spec = true;
                                break;
                            default:
                                break;
                        }
                        break;
                    default:
                        break;
                }
            }
            if (spec) group->paren_decl_ambiguous = true;
        }
    }
    stack.back().children.push_back(std::move(group));
}

// The name of a type or the keyword of one, `P`, `n::P`, `P<int>`, `const P`, `struct P`,
// without the cv-qualifiers and the class-key; empty for another content.
std::vector<NodePtr*> named_type_in_parentheses(Node& group) {
    std::vector<NodePtr*> words;
    for (auto& c : group.children)
        if (c) words.push_back(&c);
    const auto is_cv = [](const NodePtr* n) {
        return rules::is_kw(n->get(), KeywordId::Const) || rules::is_kw(n->get(), KeywordId::Volatile);
    };
    while (!words.empty() && is_cv(words.front())) words.erase(words.begin());
    while (!words.empty() && is_cv(words.back())) words.pop_back();
    if (words.size() > 1)
        for (const KeywordId key : {KeywordId::Struct, KeywordId::Class, KeywordId::Union, KeywordId::Enum})
            if (rules::is_kw(words.front()->get(), key)) {
                words.erase(words.begin());
                break;
            }
    const auto at = [&](std::size_t i) { return i < words.size() ? words[i]->get() : nullptr; };
    if (words.size() == 1 && at(0)->kind == NodeKind::TokenKw && rules::is_type_kw(at(0)->keyword_id)
        && at(0)->keyword_id != KeywordId::Auto && at(0)->keyword_id != KeywordId::Void) return words;
    std::size_t i = rules::is_kw(at(0), KeywordId::Typename) ? 1 : 0;
    if (rules::is_punct(at(i), PunctuatorId::ScopeResolution)) ++i;
    while (at(i) && at(i)->kind == NodeKind::TokenId && rules::is_punct(at(i + 1), PunctuatorId::ScopeResolution)) i += 2;
    if (!at(i) || at(i)->kind != NodeKind::TokenId) return {};
    ++i;
    const Node* const last = words.back()->get();
    if (rules::is_punct(at(i), PunctuatorId::Less)
        && (rules::is_punct(last, PunctuatorId::Greater) || rules::is_punct(last, PunctuatorId::RightShift))) return words;
    return at(i) ? std::vector<NodePtr*>{} : words;
}

// GNU: `(P){40, 2}` where an operand begins is the object `P{40, 2}`. Asked at the `{`.
void read_compound_literal(PrefoldFrame& frame) {
    auto& sibs = frame.children;
    if (sibs.empty() || !sibs.back() || sibs.back()->kind != NodeKind::ParenGroup) return;
    const Node* before = nullptr;
    const Node* second = nullptr;
    for (std::size_t k = sibs.size() - 1; k-- > 0 && !second;) {
        if (!sibs[k]) continue;
        (before ? second : before) = sibs[k].get();
    }
    if (!before) {
        if (!frame.opener || frame.is_decl_body || frame.is_stmt_body) return;
    } else if (before->kind == NodeKind::TokenKw) {
        if (before->keyword_id != KeywordId::Return && before->keyword_id != KeywordId::CoReturn
            && before->keyword_id != KeywordId::CoYield) return;
    } else {
        // `S& operator=(P) {` is a function.
        static constexpr PunctuatorId introducers[] = {
            PunctuatorId::Comma, PunctuatorId::Equal, PunctuatorId::NotEqual, PunctuatorId::Plus,
            PunctuatorId::Minus, PunctuatorId::Slash, PunctuatorId::LeftShift, PunctuatorId::Question,
            PunctuatorId::Colon, PunctuatorId::LogicalAnd, PunctuatorId::LogicalOr,
        };
        if (before->kind != NodeKind::TokenPunct || rules::is_kw(second, KeywordId::Operator)
            || (!rules::is_assign_punct(before->punct_id)
                && std::find(std::begin(introducers), std::end(introducers), before->punct_id) == std::end(introducers)))
            return;
        // `requires A && (B) {` stands in front of a body.
        if (before->punct_id == PunctuatorId::LogicalAnd || before->punct_id == PunctuatorId::LogicalOr)
            for (std::size_t k = sibs.size() - 1; k-- > 0;) {
                if (!sibs[k]) continue;
                if (rules::is_kw(sibs[k].get(), KeywordId::Requires)) return;
                if (rules::is_punct(sibs[k].get(), PunctuatorId::Semicolon) || sibs[k]->kind == NodeKind::Block) break;
            }
    }
    NodePtr group = std::move(sibs.back());
    const std::vector<NodePtr*> words = named_type_in_parentheses(*group);
    if (words.empty()) {
        sibs.back() = std::move(group);
        return;
    }
    sibs.pop_back();
    for (NodePtr* const w : words) sibs.push_back(std::move(*w));
}

void prefold_groups(Node& root) {
    std::vector<PrefoldFrame> stack;
    stack.emplace_back();  // root frame, opener = null
    auto& original = root.children;
    const std::size_t n_input = original.size();
    for (std::size_t i = 0; i < n_input; ++i) {
        NodePtr cur = std::move(original[i]);
        Node* nd = cur.get();
        if (nd && nd->kind == NodeKind::TokenPunct) {
            const PunctuatorId pid = nd->punct_id;
            if (pid == PunctuatorId::LeftParen) {
                PrefoldFrame f;
                f.opener = std::move(cur);
                f.close_kind = NodeKind::ParenGroup;
                f.expected_close = PunctuatorId::RightParen;
                stack.push_back(std::move(f));
                continue;
            }
            if (pid == PunctuatorId::LeftBracket) {
                PrefoldFrame f;
                f.opener = std::move(cur);
                f.close_kind = NodeKind::BracketGroup;
                f.expected_close = PunctuatorId::RightBracket;
                stack.push_back(std::move(f));
                continue;
            }
            if (pid == PunctuatorId::LeftBrace) {
                read_compound_literal(stack.back());
                PrefoldFrame f;
                f.opener = std::move(cur);
                f.close_kind = NodeKind::Block;
                f.expected_close = PunctuatorId::RightBrace;
                // CB-194 — detect class-head / namespace-head
                // silhouette so contained ParenGroups can know
                // they're at decl scope vs function-body scope.
                {
                    KeywordId dummy = KeywordId::Invalid;
                    std::string_view cls_name;
                    const auto& outer = stack.back().children;
                    {
                        const Node* lit = nullptr;
                        const Node* ext = nullptr;
                        for (std::size_t k = outer.size(); k-- > 0;) {
                            if (!outer[k]) continue;
                            if (!lit) { lit = outer[k].get(); continue; }
                            ext = outer[k].get();
                            break;
                        }
                        f.is_linkage_body = lit && lit->kind == NodeKind::TokenStringLit
                            && ext && ext->kind == NodeKind::TokenKw
                            && ext->keyword_id == KeywordId::Extern;
                    }
                    if (detect_class_head_raw(stack.back().children, dummy,
                                              &cls_name)) {
                        f.is_decl_body = true;
                        f.is_class_body = true;
                        f.class_name = cls_name;
                    } else {
                        // Walk left over transparent tokens looking
                        // for a `namespace` keyword. Identifiers /
                        // `::` puncts (qualified namespace name)
                        // and a single optional `inline` are
                        // transparent; anything else stops the walk.
                        const auto& sibs = stack.back().children;
                        std::size_t walked = 0;
                        constexpr std::size_t kMaxLookback = 16;
                        for (std::size_t scan = sibs.size();
                             scan > 0 && walked < kMaxLookback;) {
                            --scan;
                            const Node* x = sibs[scan].get();
                            if (!x) continue;
                            ++walked;
                            if (x->kind == NodeKind::TokenKw) {
                                if (x->keyword_id == KeywordId::Namespace) {
                                    f.is_decl_body = true;
                                    break;
                                }
                                if (x->keyword_id == KeywordId::Inline) {
                                    continue;
                                }
                                break;
                            }
                            if (x->kind == NodeKind::TokenId || x->kind == NodeKind::BracketGroup || x->kind == NodeKind::AttributeList) continue;
                            if (x->kind == NodeKind::TokenPunct
                                && x->punct_id == PunctuatorId::ScopeResolution) {
                                continue;
                            }
                            break;
                        }
                    }
                }
                if (!f.is_decl_body && !f.is_linkage_body)
                    f.is_stmt_body = brace_opens_statement_body(stack.back());
                stack.push_back(std::move(f));
                continue;
            }
            if (stack.size() > 1 && pid == stack.back().expected_close) {
                close_frame(stack, *nd, i + 1 < n_input ? original[i + 1].get() : nullptr);
                continue;
            }
        }
        stack.back().children.push_back(std::move(cur));
    }
    // Unmatched openers: if any frames remain beyond the root, fold
    // them in best-effort order. Each open frame becomes a flat
    // sequence (opener + its accumulated children) in the parent.
    while (stack.size() > 1) {
        PrefoldFrame top = std::move(stack.back());
        stack.pop_back();
        stack.back().children.push_back(std::move(top.opener));
        for (auto& c : top.children) stack.back().children.push_back(std::move(c));
    }
    // Reset root.children, then move the root frame's collected
    // children in. ChildList has an `operator=(vector<NodePtr>&&)`
    // that recomputes shadow state from scratch.
    root.children.clear();
    root.children = std::move(stack.front().children);
}

// ============================================================================
// Phase implementations
// ============================================================================
//
// Each phase wraps one of the three things `parse_tokens_spike` did
// inline before: pre-fold, the optional skeleton walk, and the
// rule-engine fixpoint. They live in this anonymous namespace because
// `parse_tokens_spike` is their only consumer right now; if a second
// caller appears (e.g. a test harness wanting to inspect intermediate
// AST state), they can be promoted to pipeline.cpp.

class PreFoldPhase : public Phase {
public:
    std::string_view name() const override { return "pre-fold"; }
    void run(Node& root) override { prefold_groups(root); }
};

// Wraps `run_skeleton_pass` from skeleton.h. The skeleton is the
// default and only path — there is no gate. See
// `plan/parser/hybrid-parser.md` for the pipeline contract.
class SkeletonPhase : public Phase {
public:
    std::string_view name() const override { return "skeleton"; }
    void run(Node& root) override { run_skeleton_pass(root); }
};

// Owns a `TreeRewriter` over its rule set and runs it to fixpoint.
// Exposed via `rewriter()` so the caller can fish out per-pass
// counters for diagnostics (parse-stats env reporting). The
// long-term direction is to move stats into the phase itself, but
// for the initial refactor we keep stats at the call site.
class RuleFixpointPhase : public Phase {
public:
    explicit RuleFixpointPhase(std::vector<RulePtr> rules,
                                std::string_view phase_name = "rule-fixpoint")
        : rewriter_(std::move(rules)), name_(phase_name) {}

    std::string_view name() const override { return name_; }
    void run(Node& root) override { rewriter_.run(root); }

    TreeRewriter& rewriter() { return rewriter_; }
    void set_step_trace(std::FILE* f) { rewriter_.set_step_trace(f); }

private:
    TreeRewriter rewriter_;
    std::string_view name_;
};

// The rule set the main fixpoint runs. Normally that is all of
// `spike_rules()`; with `ParserOptions::only_rules` set (#322) it is
// the named subset, in the registry's priority order — dropping every
// other rule is what lets the probe attribute a rewrite to ONE rule.
// Names that match nothing are dropped here; `tools/rule-probe.cpp`
// rejects them against `spike_rule_names()` before parsing, so a typo
// never silently degrades into "ran with no rules at all".
std::vector<RulePtr> select_rules(const std::vector<std::string>& only) {
    std::vector<RulePtr> rules = spike_rules();
    if (only.empty()) return rules;
    std::vector<RulePtr> kept;
    for (auto& r : rules) {
        if (std::find(only.begin(), only.end(), std::string(r->name()))
            != only.end()) {
            kept.push_back(std::move(r));
        }
    }
    return kept;
}

// #298 — bound the input's `(`/`[`/`{` nesting BEFORE anything walks it.
// Every consumer of the pre-folded tree recurses on the native stack
// (skeleton's `walk_recursive`, the rule fixpoint's post-order descent,
// `print_ast`, and every semantics/IR pass downstream), so a group
// nested past the machine's stack depth is a guaranteed SIGSEGV with no
// diagnostic. Checking the flat token stream first means we bail while
// the tree is still flat — nothing deep is ever built, so even the
// recursive `~Node` chain stays shallow.
//
// Mirrors `prefold_groups`' own bookkeeping: only a closer matching the
// innermost opener pops, so unbalanced input can only over-count, never
// under-count. `tok.location` of the offending opener is reported.
bool nesting_exceeds_limit(const std::vector<Token>& tokens,
                           SourceLocation& out_loc) {
    std::vector<PunctuatorId> expected;  // closers, innermost last
    for (const Token& tok : tokens) {
        if (tok.kind != TokenKind::Punctuator) continue;
        PunctuatorId close = PunctuatorId::Invalid;
        const auto pid = std::get<PunctuatorId>(tok.payload);
        switch (pid) {
            case PunctuatorId::LeftParen:   close = PunctuatorId::RightParen; break;
            case PunctuatorId::LeftBracket: close = PunctuatorId::RightBracket; break;
            case PunctuatorId::LeftBrace:   close = PunctuatorId::RightBrace; break;
            default: break;
        }
        if (close != PunctuatorId::Invalid) {
            expected.push_back(close);
            if (expected.size() > kMaxParseDepth) {
                out_loc = tok.location;
                return true;
            }
            continue;
        }
        if (!expected.empty() && pid == expected.back()) {
            expected.pop_back();
        }
    }
    return false;
}

// Render the one fatal the parser can produce. No-op when the caller
// passed no Diagnostics sink (tests / ad-hoc callers).
void report_too_deep(const ParserOptions& opts,
                     const SourceLocation& loc,
                     const char* what) {
    if (!opts.diagnostics) return;
    opts.diagnostics->fatal(
        DiagnosticLocation{opts.input_path,
                           static_cast<std::uint32_t>(loc.line),
                           static_cast<std::uint32_t>(loc.column)},
        std::string(what) + " nesting is deeper than "
            + std::to_string(kMaxParseDepth)
            + " levels; the front end would overflow its stack");
}

// #316 — the rule fixpoint burned its whole pass budget with the last
// pass still changing the tree. No-op without a Diagnostics sink.
void report_no_convergence(const ParserOptions& opts,
                           const SourceLocation& loc,
                           std::size_t max_passes) {
    if (!opts.diagnostics) return;
    opts.diagnostics->fatal(
        DiagnosticLocation{opts.input_path,
                           static_cast<std::uint32_t>(loc.line),
                           static_cast<std::uint32_t>(loc.column)},
        "the parser's rule fixpoint did not converge after "
            + std::to_string(max_passes)
            + " passes (--max-parse-passes); refusing to continue with a"
              " partially reduced AST");
}

}  // namespace

// #1738 — per-parse side table: the head-keyword LEAF of an unnamed
// class/enum → its expansion identity (see ParserOptions::
// anon_tag_identity). Keyed by the leaf's address: the rules consume the
// original leaf (`peek(p, i)`), never a copy, and the recorded location
// is re-checked on lookup so a recycled address can never match.
namespace {
struct AnonTagIdentity {
    std::string identity;
    SourceLocation loc;
    std::string_view name;  // minted once, on the first lookup
};
std::unordered_map<const Node*, AnonTagIdentity>& anon_tag_identities() {
    static std::unordered_map<const Node*, AnonTagIdentity> table;
    return table;
}
// Stable storage — `Node::text` is a non-owning view (a deque: element
// addresses never move). Never cleared, like the counters' storage.
std::deque<std::string>& anon_tag_name_storage() {
    static std::deque<std::string> storage;
    return storage;
}
void reset_anon_tag_identities() {
    anon_tag_identities().clear();
}
void note_anon_tag_identity(const Node* leaf, const std::string& identity) {
    anon_tag_identities()[leaf] =
        AnonTagIdentity{identity, leaf->start_loc, {}};
}
}  // namespace

std::string_view source_anon_tag_name(std::string_view prefix,
                                      const Node& kw) {
    auto& table = anon_tag_identities();
    const auto it = table.find(&kw);
    if (it == table.end()) return {};
    const SourceLocation& at = it->second.loc;
    if (kw.kind != NodeKind::TokenKw || at.offset != kw.start_loc.offset
        || at.line != kw.start_loc.line
        || at.column != kw.start_loc.column) {
        return {};
    }
    if (it->second.name.empty()) {
        std::string nm(prefix);
        nm += 'h';
        nm += it->second.identity;
        auto& storage = anon_tag_name_storage();
        storage.push_back(std::move(nm));
        it->second.name = storage.back();
    }
    return it->second.name;
}

NodePtr parse_tokens_spike(const std::vector<Token>& tokens,
                            ParserOptions opts) {
    // Per-parse rule state (see parser/rules/all.h) — reset up front so a
    // synthetic name depends only on the input, not on process history.
    reset_anon_class_names();
    reset_anon_enum_names();
    auto root = std::make_unique<Node>();
    root->kind = NodeKind::Root;
    if (!tokens.empty()) {
        root->start_loc = tokens.front().location;
        root->end_loc = tokens.back().location;
    }
    reset_anon_tag_identities();
    std::vector<NodePtr> leaves;
    leaves.reserve(tokens.size());
    for (std::size_t ti = 0; ti < tokens.size(); ++ti) {
        const Token& tok = tokens[ti];
        if (tok.kind == TokenKind::EndOfFile) continue;
        leaves.push_back(wrap_token_as_node(tok));
        if (opts.anon_tag_identity != nullptr) {
            const auto it = opts.anon_tag_identity->find(ti);
            if (it != opts.anon_tag_identity->end()) {
                note_anon_tag_identity(leaves.back().get(), it->second);
            }
        }
    }
    drop_words_without_meaning(leaves, opts.diagnostics);
    angle::mark_angle_roles(leaves);
    order_decl_specifiers(leaves);
    for (auto& leaf : leaves) root->children.push_back(std::move(leaf));

    // #298 — refuse over-nested input up front and hand back the flat
    // token tree. The caller must check `has_fatal()`; see ParserOptions.
    if (SourceLocation deep_at; nesting_exceeds_limit(tokens, deep_at)) {
        report_too_deep(opts, deep_at, "input");
        return root;
    }

    // Parser pipeline. Three phases:
    //
    //   1. PreFoldPhase     — paren/bracket/block grouping (O(N) sweep)
    //   2. SkeletonPhase    — recursive walker that canonicalises leaves,
    //                         composes types, and folds unambiguous decl
    //                         shapes (namespace, class, func, var, etc.)
    //   3. RuleFixpointPhase — main rule-engine fixpoint over the
    //                         remaining rules (expression-level,
    //                         ambiguity resolvers, decl wrappers).
    //
    // The skeleton+fixpoint split is structural: skeleton handles the
    // parts of C++ that are syntactically unambiguous (declaration
    // structure, type composition), the rule engine handles the
    // genuinely ambiguous parts that need deferred resolution (cast-
    // vs-call `(T)*x`, template-id-vs-comparison `a<b,c>(d)`, etc.).
    //
    // The borrow-only raw pointer to the rule-fixpoint phase lets
    // the post-run stats block reach its TreeRewriter. Pipeline
    // owns the unique_ptr lifetime.
    //
    // `opts.skip_skeleton` / `opts.only_rules` (#322) subset the
    // pipeline for the per-rule probe. Both are off for every
    // production caller, so the assembled pipeline below is the same
    // three phases it always was.
    Pipeline pipeline;
    pipeline.add(std::make_unique<PreFoldPhase>());
    if (!opts.skip_skeleton) pipeline.add(std::make_unique<SkeletonPhase>());
    auto rfp = std::make_unique<RuleFixpointPhase>(
        select_rules(opts.only_rules), "main-fixpoint");
    rfp->set_step_trace(opts.step_trace);
    rfp->rewriter().set_fire_trace(opts.fire_trace);
    if (opts.max_parse_passes) rfp->rewriter().set_max_passes(opts.max_parse_passes);
    RuleFixpointPhase* rfp_ptr = rfp.get();
    pipeline.add(std::move(rfp));
    pipeline.run(*root);

    TreeRewriter& rewriter = rfp_ptr->rewriter();
    // #298 — the other way to get a too-deep tree: left-associative
    // chains (`a[0][0][0]…`, `1+1+1…`) fold into a spine as deep as the
    // chain is long, out of flat input the pre-parse check can't see.
    // `TreeRewriter` stops descending at `kMaxParseDepth` instead of
    // running off the stack; surface that as the same fatal so the
    // caller stops before any downstream pass walks the spine.
    if (rewriter.depth_exceeded()) {
        report_too_deep(opts, rewriter.depth_location(), "expression");
    }
    // #316 — the rule fixpoint ran out of passes while still rewriting.
    // The tree is partially reduced, so this is the same kind of "stop
    // now" as the depth fatal: reported at the same sink, checked by
    // the same `has_fatal()` gate in every caller.
    if (rewriter.passes_exhausted()) {
        report_no_convergence(opts, root->start_loc, rewriter.max_passes());
    }
    if (const char* s = std::getenv("CPPLET_PARSER_STATS"); s && s[0] == '1') {
        std::fprintf(stderr,
                     "[parser-stats] passes=%zu apps=%zu apply_calls=%zu "
                     "kind_skips=%zu inner_iters=%zu outer_passes=%zu\n",
                     rewriter.pass_count, rewriter.total_applications,
                     rewriter.apply_calls, rewriter.kind_skips,
                     rewriter.inner_iters, rewriter.outer_passes);
        if (s[1] == '2' || (s[0] == '2')) {
            const auto rules = spike_rules();
            const std::size_t total_apply = rewriter.apply_calls;
            const std::size_t total_iters = rewriter.inner_iters;
            auto dump = [&](const char* title,
                            std::vector<std::pair<std::size_t, std::size_t>> idx) {
                std::sort(idx.rbegin(), idx.rend());
                std::fprintf(stderr, "%s\n", title);
                std::fprintf(stderr,
                  "  %-32s %12s %12s %12s %7s %7s\n",
                  "rule", "iters", "apply", "fire", "fail%", "apply%");
                for (std::size_t n = 0; n < idx.size() && n < 20; ++n) {
                    if (idx[n].first == 0) break;
                    const auto ri = idx[n].second;
                    const auto it = rewriter.per_rule_iters[ri];
                    const auto ap = rewriter.per_rule_apply_calls[ri];
                    const auto fr = rewriter.per_rule_firings[ri];
                    const double fail_pct =
                        ap ? 100.0 * double(ap - fr) / double(ap) : 0.0;
                    const double apply_pct =
                        total_apply ? 100.0 * double(ap) / double(total_apply)
                                    : 0.0;
                    std::fprintf(stderr,
                                 "  %-32.*s %12zu %12zu %12zu %6.1f%% %6.1f%%\n",
                                 (int)rules[ri]->name().size(),
                                 rules[ri]->name().data(),
                                 it, ap, fr, fail_pct, apply_pct);
                }
            };
            // Build three sorted views over the same per-rule arrays.
            std::vector<std::pair<std::size_t, std::size_t>> by_iters;
            std::vector<std::pair<std::size_t, std::size_t>> by_fail;
            std::vector<std::pair<std::size_t, std::size_t>> by_apply;
            for (std::size_t i = 0; i < rewriter.per_rule_iters.size(); ++i) {
                by_iters.emplace_back(rewriter.per_rule_iters[i], i);
                const auto ap = rewriter.per_rule_apply_calls[i];
                const auto fr = rewriter.per_rule_firings[i];
                by_fail.emplace_back(ap > fr ? ap - fr : 0, i);
                by_apply.emplace_back(ap, i);
            }
            dump("[per-rule top by FAILED apply_calls — memoizable waste]",
                 by_fail);
            dump("[per-rule top by total apply_calls]", by_apply);
            dump("[per-rule top by inner_iters]", by_iters);
            std::fprintf(stderr,
                         "[totals] apply=%zu iters=%zu fire=%zu\n",
                         total_apply, total_iters,
                         rewriter.total_applications);
        }
    }
    return root;
}
