#include "parser/rules/all.h"
#include "parser/layout_attributes.h"
#include "parser/rule_helpers.h"

#include <deque>
#include <optional>
#include <string>
#include <string_view>

using namespace rules;

// `[enum, [class]?, [NameRef]?, Block, ;]` → EnumDecl.
//
// [dcl.dcl] also allows the enum-specifier to head a declaration with an
// init-declarator-list (`enum { RED, BLUE } e = RED;`, `typedef enum
// { … } memory_order;`). For that form the rule folds ONLY the
// enum-specifier and hands the type name back via `Match::trailing`, so
// the parent is left holding `EnumDecl, NameRef T, <declarators> ;` — a
// plain `T decl-list ;` that var-decl / typedef-decl already fold. The
// same design as class-decl's #566; this is its enum counterpart (#584).
namespace enum_decl_logic {

// Keep this layout in sync with the duck-typed re-declaration in
// skeleton_decls.cpp.
// `trailing_lead`: #1828 -- see class_decl_logic::Match.
struct Match { NodePtr node; std::size_t consumed; NodePtr trailing;
               std::vector<NodePtr> trailing_lead; };

// Synthetic names for unnamed enum-specifiers that carry a declarator —
// the same per-parse sequence + stable-storage scheme as class-decl's
// `__anon_class_N` (see the rationale there): a deque, never a vector,
// because `Node::text` is a non-owning view into these strings.
namespace {
std::size_t g_anon_enum_seq = 0;
std::deque<std::string>& anon_enum_name_storage() {
    static std::deque<std::string> storage;
    return storage;
}
std::string_view next_anon_enum_name() {
    auto& storage = anon_enum_name_storage();
    storage.push_back(std::string(kAnonEnumPrefix) + std::to_string(g_anon_enum_seq++));
    return storage.back();
}

// #1648 — the TYPE IDENTITY of an unnamed enumeration. An unnamed enum is
// a distinct type ([dcl.enum]/1) and its enumerators have that type
// ([dcl.enum]/5), so `auto y = K`, `decltype(K)`, `g(K)` deduction,
// `sizeof(K)` under an enum-base and `X<decltype(K)>` as a template
// argument all need something to NAME it by. Every unnamed
// enum-specifier with a body gets one here, at the one spelling site
// that already minted the declarator form's name (#584), so the name
// child is on the node every later phase reads: scope-builder files it
// as an ordinary enum type, every instance copy carries it, and the
// canonical speller spells it as any other enum (qualified by its
// enclosing class / namespace, `S<int>::__enum_K`).
//
// The spelling is the FIRST ENUMERATOR's: [dcl.enum]/11 makes it
// (with the underlying type) the enum's denotation for linkage purposes, which is what keeps it a
// function of the declaration alone — the same in every instance copy
// and in every TU of a `--program` (`enum { A }` and `enum { B }` get
// two names; two TUs' `enum { A }` at namespace scope name one entity
// for linkage). No collision is possible inside one scope: a second
// unnamed enum with the same first enumerator would redeclare it. The
// reserved `__` prefix keeps it out of the user's name space. Only an
// enum with NO enumerator has nothing to name it by and falls back to
// the per-parse sequence.
std::string_view unnamed_enum_name(const Node& body, const Node& kw) {
    for (const auto& c : body.children) {
        const Node* nm = nullptr;
        if (c && c->kind == NodeKind::NameRef) {
            nm = c.get();
        } else if (c && c->kind == NodeKind::BinaryOp
                   && c->punct_id == PunctuatorId::Assign
                   && !c->children.empty() && c->children[0]
                   && c->children[0]->kind == NodeKind::NameRef) {
            nm = c->children[0].get();
        }
        if (!nm || nm->text.empty()) continue;
        auto& storage = anon_enum_name_storage();
        storage.push_back(std::string(kUnnamedEnumPrefix) + std::string(nm->text));
        return storage.back();
    }
    // #1738 — under `--program` the fallback is the definition's identity
    // (a hash of its EXPANDED token text), never the per-parse counter: the counter restarts in every TU, so two .cpp
    // files' first empty enums were one type, and a TU-ordinal spelling
    // is wrong the other way — an empty enum written in a HEADER is one
    // declaration in every TU (inside `struct S { enum : char {} m; };`
    // it is part of S's ODR definition). A single-TU run has no identity
    // and keeps the `__anon_enum_N` every golden pins.
    if (auto src = source_anon_tag_name(kAnonEnumPrefix, kw); !src.empty()) {
        return src;
    }
    return next_anon_enum_name();
}

// A pre-folded `two = Y` init-declarator: BinaryOp(Assign, NameRef,
// init). This shape appears when the enum body carries enumerator
// VALUES (`enum { X = 5 } two = Y;`) — the raw `=` tokens inside the
// body make the SKELETON pass decline, so the fold happens later in
// the rule fixpoint, by which time binary-op has already claimed the
// declarator pair. try_match unfolds it back into the raw
// `two`, `=`, `Y` run that var-decl / multi-decl fold.
bool is_assign_declarator(const Node* n) {
    return n && n->kind == NodeKind::BinaryOp
        && n->punct_id == PunctuatorId::Assign
        && n->children.size() == 2
        && n->children[0]
        && n->children[0]->kind == NodeKind::NameRef
        && n->children[1];
}

// True when `n` starts an init-declarator this rule can hand a type to
// (mirrors class-decl's gate: identifiers only — `} *p;` stays
// unfolded for the same compose-pass reason).
bool starts_declarator(const Node* n) {
    if (!n) return false;
    if (n->kind == NodeKind::NameRef || n->kind == NodeKind::TokenId) {
        return true;
    }
    return is_assign_declarator(n);
}

// #2173 — class-decl's twin (rules/class_decl.cpp
// `starts_declarator_before_compose`): read before the skeleton's
// compose pass, a ptr-operator also starts a declarator.
bool starts_declarator_before_compose(const Node* n) {
    if (!n) return false;
    if (n->kind == NodeKind::NameRef || n->kind == NodeKind::TokenId) {
        return true;
    }
    return is_paren_group_declarator(n)
        || is_punct(n, PunctuatorId::Star)
        || is_punct(n, PunctuatorId::Amp)
        || is_punct(n, PunctuatorId::LogicalAnd);
}
}  // namespace

namespace {
// One enumerator of an enum body, [dcl.enum]/1:
//   enumerator-definition: enumerator | enumerator = constant-expression
//   enumerator:            identifier attribute-specifier-seq(opt)
// Accepted shapes, starting at `j` (a non-comma child):
//   NameRef                                  — the common plain form
//   BinaryOp(=, NameRef, init)               — binary-op folded `A = 1`
//   NameRef AttributeList+ [= init]          — #1741: the attribute
//     sits between the name and the `=`, so binary-op never pairs them
//     and the `=` / init stay separate children. The init must already
//     be ONE node (every other expression rule has finished with it);
//     more than one node before the next `,` means "not folded yet" —
//     decline and let the fixpoint come back.
// `end` is the index one past the enumerator; `value` the init's index
// in the third shape (SIZE_MAX otherwise).
struct EnumeratorShape { std::size_t end = 0; std::size_t value = SIZE_MAX; };

bool scan_enumerator(const ChildList& bc, std::size_t j, EnumeratorShape& out) {
    const Node* c = bc[j].get();
    if (!c) return false;
    if (c->kind == NodeKind::BinaryOp
        && c->punct_id == PunctuatorId::Assign
        && c->children.size() == 2
        && c->children[0]
        && c->children[0]->kind == NodeKind::NameRef
        && c->children[1]) {
        out.end = j + 1;
        return true;
    }
    if (c->kind != NodeKind::NameRef) return false;
    std::size_t k = j + 1;
    while (k < bc.size() && bc[k] && bc[k]->kind == NodeKind::AttributeList) {
        ++k;
    }
    auto at_boundary = [&](std::size_t x) {
        return x >= bc.size() || is_punct(bc[x].get(), PunctuatorId::Comma);
    };
    if (at_boundary(k)) { out.end = k; return true; }
    if (k == j + 1) return false;            // no attribute: not our shape
    if (!is_punct(bc[k].get(), PunctuatorId::Assign)) return false;
    const std::size_t v = k + 1;
    if (v >= bc.size() || !bc[v] || !is_expr_kind(bc[v]->kind)) return false;
    if (!at_boundary(v + 1)) return false;
    out.end = v + 1;
    out.value = v;
    return true;
}
}  // namespace

std::optional<Match> try_match_impl(Node& p, std::size_t i,
                                    bool before_compose,
                                    bool* deferred);

std::optional<Match> try_match(Node& p, std::size_t i) {
    return try_match_impl(p, i, /*before_compose=*/false, nullptr);
}

// #2173 — the enum-specifier-WITH-DECLARATOR form only, split before the
// skeleton's compose pass at every scope (see class_decl_logic::
// try_match_before_compose for why a Block needs it).
std::optional<Match> try_match_before_compose(Node& p, std::size_t i) {
    return try_match_impl(p, i, /*before_compose=*/true, nullptr);
}

// #2777 — the same split for a body the before-compose matcher cannot
// fold YET: an enumerator value is still raw tokens (`enum { K = 1 }
// be, *pbe;` — binary-op has not paired `K = 1`, and an initializer can
// be any constant-expression, which only the main fixpoint folds). The
// specifier is not folded here; the declaration is rewritten IN PLACE
// into the two declarations it stands for,
//     enum NAME { K = 1 } ;   lead... NAME be, *pbe ;
// so the type name is in front of the declarators while the composers
// run (the #2173 reason), and the definition folds later as a plain
// `enum NAME { … };`. Left whole, the main fixpoint's comma-expr /
// unary-prefix claimed `be, *pbe` long before enum-decl could see a
// folded body, and neither the enumerators nor the variables were
// declared. For an unnamed enum NAME is the one `unnamed_enum_name`
// would mint at the fold, inserted into the head so the later fold and
// the declarators share it. Returns true when it rewrote `p`.
bool defer_raw_body_before_compose(Node& p, std::size_t i) {
    bool deferred = false;
    (void)try_match_impl(p, i, /*before_compose=*/true, &deferred);
    return deferred;
}

std::optional<Match> try_match_impl(Node& p, std::size_t i,
                                    bool before_compose,
                                    bool* deferred) {
    const Node* k = peek(p, i);
    if (!is_kw(k, KeywordId::Enum)) return std::nullopt;
    // Refuse `using enum Name;` — that's a using-enum-declaration
    // owned by `using-directive`, not a fresh enum forward decl.
    // The enum-key here is part of the using-clause's grammar.
    if (i > 0 && is_kw(peek(p, i, -1), KeywordId::Using)) {
        return std::nullopt;
    }

    // #2830 — step the head over tombstones. Before the skeleton's
    // compose pass a multi-keyword enum-base (`: unsigned char`) has
    // just been merged by type-kw into ONE BuiltinType that leaves a
    // tombstone behind it, so a raw `++cur` read that dead slot as the
    // missing body and the before-compose split declined; the
    // declarators (`e1 = EC::B, e2`) were then folded as a comma
    // expression before the main fixpoint's enum-decl could hand them
    // the type.
    auto next_alive = [&p](std::size_t c) {
        ++c;
        while (c < p.children.size() && !p.children[c]) ++c;
        return c;
    };
    std::size_t cur = next_alive(i);
    bool scoped = false;
    if (is_kw(peek(p, cur), KeywordId::Class)
        || is_kw(peek(p, cur), KeywordId::Struct)) {
        scoped = true;
        cur = next_alive(cur);
    }
    // [dcl.enum]/1 — `enum-key attribute-specifier-seq(opt)
    // enum-head-name(opt)`: `enum [[maybe_unused]] E { A };`. The
    // attributes are dropped, as class-decl drops a class-head's; left
    // in place they stopped the match, and the enumerators were never
    // declared (#2885). The prefold `[[…]]` group is an AttributeList
    // only once the main fixpoint folded it; the skeleton's
    // before-compose split sees it raw (`is_raw_attribute_group`) and
    // must step over it too (#3007) — declining there let the main
    // fixpoint fold the declarators of `enum [[a]] E { X } e, *p;` as a
    // comma expression before enum-decl could hand them the type.
    // A GNU `packed` among them is kept (`gnu_packed_enum`): it changes
    // the type an enumeration with no fixed underlying type is stored in.
    bool packed = false;
    while (peek(p, cur)
           && (peek(p, cur)->kind == NodeKind::AttributeList
               || is_raw_attribute_group(peek(p, cur)))) {
        packed = packed || attribute_list_has_packed(*peek(p, cur))
            || raw_attribute_group_has_packed(*peek(p, cur));
        cur = next_alive(cur);
    }
    const std::size_t head_name_pos = cur;
    std::size_t name_idx = SIZE_MAX;
    const Node* maybe_name = peek(p, cur);
    // #2239 — `enum class C::E : int { … };`: the out-of-line definition
    // of a member enum ([dcl.enum]/4, opaque-declared in `C`). Only a
    // namespace-scope DEFINITION can carry a qualified name; the scope
    // builder files it in the qualifier's class.
    const bool qualified_name =
        maybe_name && maybe_name->kind == NodeKind::QualifiedName
        && (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody);
    if (maybe_name && (maybe_name->kind == NodeKind::NameRef || qualified_name)) {
        name_idx = cur;
        cur = next_alive(cur);
    }
    std::size_t under_idx = SIZE_MAX;
    if (is_punct(peek(p, cur), PunctuatorId::Colon)) {
        cur = next_alive(cur);
        if (is_kw(peek(p, cur), KeywordId::Typename)) cur = next_alive(cur);
        const Node* under = peek(p, cur);
        if (!under || !is_type_kind(under->kind)) return std::nullopt;
        under_idx = cur;
        cur = next_alive(cur);
    }
    // Forward-declaration form: no body, just `;`.
    if (is_punct(peek(p, cur), PunctuatorId::Semicolon)) {
        if (before_compose) return std::nullopt;
        if (name_idx == SIZE_MAX || qualified_name) return std::nullopt;
        auto rep = fresh(NodeKind::EnumDecl, *k, *peek(p, cur));
        if (scoped) rep->keyword_id = KeywordId::Class;
        rep->children.push_back(std::move(p.children[name_idx]));
        if (under_idx != SIZE_MAX) {
            rep->int_value = 1;   // has an enum-base (ast.h EnumDecl)
            rep->children.push_back(std::move(p.children[under_idx]));
        }
        return Match{std::move(rep), cur + 1 - i, nullptr, {}};
    }
    const Node* body = peek(p, cur);
    if (!body || body->kind != NodeKind::Block) return std::nullopt;
    std::size_t term_idx = cur + 1;
    // Wave d10 F5 — GNU attributes after the body of a plain definition
    // (`enum E { A } __attribute__((packed));`, folded or still raw)
    // appertain to the enumeration as the head's do. Read as a
    // declarator they handed `E __attribute__((packed)) ;` back as
    // loose tokens and the `packed` was lost. A declarator after them
    // keeps today's path.
    {
        std::size_t t = term_idx;
        bool tail_packed = false;
        for (;;) {
            const Node* a = peek(p, t);
            if (a && a->kind == NodeKind::AttributeList && !a->text.empty()) {
                tail_packed = tail_packed || attribute_list_has_packed(*a);
                t = next_alive(t);
                continue;
            }
            if (a && (a->kind == NodeKind::TokenId || a->kind == NodeKind::NameRef)
                && (a->text == "__attribute__" || a->text == "__attribute")) {
                const std::size_t g_idx = next_alive(t);
                const Node* g = peek(p, g_idx);
                if (g && g->kind == NodeKind::ParenGroup
                    && g->children.size() == 1 && g->children[0]
                    && g->children[0]->kind == NodeKind::ParenGroup) {
                    tail_packed = tail_packed
                        || attribute_run_has_gnu_packed(
                               g->children[0]->children, /*bare_is_gnu=*/true);
                    t = next_alive(g_idx);
                    continue;
                }
            }
            break;
        }
        if (t != term_idx && is_punct(peek(p, t), PunctuatorId::Semicolon)) {
            term_idx = t;
            packed = packed || tail_packed;
        }
    }
    // #3118 — the decl-specifier-seq goes on after the enum-specifier
    // ([dcl.spec]/1), as after a class-specifier (#1858, class_decl.cpp):
    // `enum E { A } const e1 = A;`, `enum class F { X } static f = F::X;`.
    // Step over that run; the declarator form below moves it behind the
    // type name with the leading run, so the rest reads `const E e1 = A;`.
    std::vector<std::size_t> post_specs;
    {
        std::size_t t = term_idx;
        if (t < p.children.size() && !p.children[t]) t = next_alive(t);
        while (is_declarator_specifier_kw(peek(p, t))
               || is_kw(peek(p, t), KeywordId::Typedef)) {
            post_specs.push_back(t);
            t = next_alive(t);
        }
        if (!post_specs.empty()) term_idx = t;
    }
    const Node* term = peek(p, term_idx);
    const bool plain_definition = is_punct(term, PunctuatorId::Semicolon)
        && post_specs.empty();
    // #584 — enum-specifier with a declarator: fold the specifier only
    // and hand the type name back as `trailing` (see the file header).
    const bool declarator_form =
        !plain_definition && !qualified_name
        && (before_compose ? starts_declarator_before_compose(term)
                           : starts_declarator(term));
    if (!declarator_form && (before_compose || !plain_definition)) {
        return std::nullopt;
    }
    // The declarator run must reach a `;` among this parent's
    // children — otherwise decline and leave everything unfolded.
    std::size_t decl_end = SIZE_MAX;
    if (declarator_form) {
        for (std::size_t j = cur + 1; j < p.children.size(); ++j) {
            const Node* c = p.children[j].get();
            if (!c) continue;
            if (is_punct(c, PunctuatorId::Semicolon)) {
                decl_end = j;
                break;
            }
            // A nested body/definition means we ran off the
            // declaration — bail rather than claim across it. Except
            // (#2830) a declarator's BRACED initializer, which follows
            // `=` (`qa[2] = {Q, R}`) or the declarator itself (`q{R}`,
            // `qa[2]{Q, R}`): a body never sits there.
            if (c->kind == NodeKind::Block) {
                const Node* before = peek_prev_alive(p, j);
                const bool braced_init = before
                    && (is_punct(before, PunctuatorId::Assign)
                        || before->kind == NodeKind::NameRef
                        || before->kind == NodeKind::TokenId
                        || before->kind == NodeKind::BracketGroup);
                if (!braced_init) return std::nullopt;
            }
            if (c->kind == NodeKind::ClassBody) return std::nullopt;
        }
        if (decl_end == SIZE_MAX) return std::nullopt;
    }

    // Dry-run body validation before any moves.
    auto& bc_ref = p.children[cur]->children;
    bool body_folded = true;
    for (std::size_t jj = 0; jj < bc_ref.size();) {
        const Node* c = bc_ref[jj].get();
        if (!c) return std::nullopt;
        if (is_punct(c, PunctuatorId::Comma)) { ++jj; continue; }
        EnumeratorShape sh;
        if (!scan_enumerator(bc_ref, jj, sh)) { body_folded = false; break; }
        jj = sh.end;
    }
    if (deferred) {
        // #2777 — see defer_raw_body_before_compose. Only a body that
        // does NOT fold yet takes this path (a folded one is
        // try_match_before_compose's), and only a declarator form; an
        // unnamed scoped enum is ill-formed and keeps today's path.
        if (body_folded || !before_compose || !declarator_form
            || (scoped && name_idx == SIZE_MAX)) {
            return std::nullopt;
        }
        const Node& body_n = *p.children[cur];
        const std::string_view name =
            name_idx != SIZE_MAX ? p.children[name_idx]->text
                                 : unnamed_enum_name(body_n, *k);
        auto semi = fresh(NodeKind::TokenPunct, body_n, body_n);
        semi->punct_id = PunctuatorId::Semicolon;
        semi->text = ";";
        auto tn = fresh(NodeKind::NameRef, body_n, body_n);
        tn->text = name;
        NodePtr head_name;
        if (name_idx == SIZE_MAX) {
            head_name = fresh(NodeKind::NameRef, *k, *k);
            head_name->text = name;
        }
        // Leading `typedef` / `static` / … belong to the declarators
        // (#1828 / #2749): they move behind the new `;`. They are
        // tombstoned, so every index at or after `i` stays put.
        std::vector<NodePtr> lead = take_leading_declarator_specifiers(p, i);
        std::size_t pos = cur + 1;
        auto put = [&](NodePtr n) {
            p.children.insert(p.children.begin()
                                  + static_cast<std::ptrdiff_t>(pos),
                              std::move(n));
            ++pos;
        };
        put(std::move(semi));
        for (auto& l : lead) put(std::move(l));
        // #3118 — the specifiers after the body stay where they are,
        // so the type name goes after them: `static F f1 = …;`.
        if (!post_specs.empty()) {
            pos = post_specs.back() + 1 + (pos - (cur + 1));
        }
        put(std::move(tn));
        if (head_name) {
            p.children.insert(p.children.begin()
                                  + static_cast<std::ptrdiff_t>(head_name_pos),
                              std::move(head_name));
        }
        *deferred = true;
        return std::nullopt;
    }
    if (!body_folded) return std::nullopt;

    auto rep = fresh(NodeKind::EnumDecl, *k,
                      plain_definition ? *term : *body);
    if (scoped) rep->keyword_id = KeywordId::Class;
    rep->gnu_packed_enum = packed;
    std::string_view enum_name;
    if (name_idx != SIZE_MAX) {
        enum_name = p.children[name_idx]->text;
        rep->children.push_back(std::move(p.children[name_idx]));
    } else {
        // Unnamed head — mint the enum's identity (#1648, see
        // `unnamed_enum_name`). With a declarator the declarator's
        // type slot names it too: ONE site feeds both the EnumDecl's
        // name child and the trailing type NameRef, so the two can
        // never drift (#584).
        enum_name = unnamed_enum_name(*p.children[cur], *k);
        auto nm = fresh(NodeKind::NameRef, *k, *k);
        nm->text = enum_name;
        rep->children.push_back(std::move(nm));
    }
    if (under_idx != SIZE_MAX) {
        rep->int_value = 1;   // has an enum-base (ast.h EnumDecl)
        rep->children.push_back(std::move(p.children[under_idx]));
    }

    auto& bc = p.children[cur]->children;
    std::size_t j = 0;
    while (j < bc.size()) {
        if (is_punct(bc[j].get(), PunctuatorId::Comma)) { ++j; continue; }
        EnumeratorShape sh;
        scan_enumerator(bc, j, sh);   // validated by the dry run above
        const Node* c = bc[j].get();
        NodePtr enumerator;
        if (c->kind == NodeKind::NameRef && sh.value == SIZE_MAX) {
            enumerator = fresh(NodeKind::Enumerator, *c, *c);
            enumerator->children.push_back(std::move(bc[j]));
        } else if (c->kind == NodeKind::NameRef) {
            enumerator = fresh(NodeKind::Enumerator, *c, *bc[sh.value]);
            enumerator->children.push_back(std::move(bc[j]));
            enumerator->children.push_back(std::move(bc[sh.value]));
        } else {
            enumerator = fresh(NodeKind::Enumerator,
                                *c->children[0], *c->children[1]);
            enumerator->children.push_back(std::move(bc[j]->children[0]));
            enumerator->children.push_back(std::move(bc[j]->children[1]));
        }
        // The enumerator's attribute-specifier-seq (and the `=`) are
        // dropped: no enumerator attribute changes what the program
        // means (`[[deprecated]]` / `[[maybe_unused]]` only steer
        // diagnostics), the same policy as a statement's attributes.
        j = sh.end;
        rep->children.push_back(std::move(enumerator));
        if (j < bc.size() && is_punct(bc[j].get(), PunctuatorId::Comma)) {
            ++j;
        }
    }

    if (declarator_form) {
        // Unfold any pre-folded `two = Y` assign-declarators in the
        // run back into raw `two`, `=`, `Y` — var-decl / multi-decl
        // fold `T a = 1, b = 2;` from raw tokens only. Mutating the
        // parent past the consumed region is safe: commit only
        // touches [i, i+consumed).
        for (std::size_t j = cur + 1; j < decl_end; ++j) {
            Node* c = p.children[j].get();
            if (!is_assign_declarator(c)) continue;
            NodePtr lhs = std::move(c->children[0]);
            NodePtr rhs = std::move(c->children[1]);
            auto eq = fresh(NodeKind::TokenPunct, *c, *c);
            eq->punct_id = PunctuatorId::Assign;
            p.children[j] = std::move(lhs);
            p.children.refresh_kind(j);
            // binary-op's own fold left its two consumed slots as
            // tombstones right after the node — put `=` and the init
            // back INTO them, restoring the exact pre-fold layout.
            // Leaving the tombstones in the middle of the run makes
            // var-decl decline on the next pass, and binary-op then
            // just re-claims the pair.
            if (j + 2 < p.children.size()
                && !p.children[j + 1] && !p.children[j + 2]) {
                p.children[j + 1] = std::move(eq);
                p.children.refresh_kind(j + 1);
                p.children[j + 2] = std::move(rhs);
                p.children.refresh_kind(j + 2);
                j += 2;
            } else {
                p.children.insert(p.children.begin()
                                      + static_cast<std::ptrdiff_t>(j) + 1,
                                  std::move(eq));
                p.children.insert(p.children.begin()
                                      + static_cast<std::ptrdiff_t>(j) + 2,
                                  std::move(rhs));
                decl_end += 2;
                j += 2;
            }
        }
        // Consume through the body only; the declarator list and its
        // `;` stay in the parent, prefixed by the type name we hand
        // back — var-decl / multi-decl / typedef-decl fold the rest.
        auto tn = fresh(NodeKind::NameRef, *body, *body);
        tn->text = enum_name;
        std::vector<NodePtr> lead = take_leading_declarator_specifiers(p, i);
        // #3118 — the specifiers after the body follow the leading ones;
        // their slots lie inside the consumed window, so the commit
        // tombstones them and only the nodes move here.
        const std::size_t spec_end =
            post_specs.empty() ? cur : post_specs.back();
        for (std::size_t idx : post_specs) {
            lead.push_back(std::move(p.children[idx]));
        }
        return Match{std::move(rep), spec_end + 1 - i, std::move(tn),
                     std::move(lead)};
    }
    return Match{std::move(rep), term_idx + 1 - i, nullptr, {}};
}

}  // namespace enum_decl_logic

void reset_anon_enum_names() {
    enum_decl_logic::g_anon_enum_seq = 0;
}

namespace {

class EnumDeclRule : public Rule {
public:
    std::string_view name() const override { return "enum-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Enum; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            // Local enum (`int main() { enum E { … }; }`). Mirrors
            // `class-decl`'s Block allowance. CB-95.
            || k == NodeKind::Block;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = enum_decl_logic::try_match(p, i)) {
            // Declarator form (#584): the type name rides back as
            // `trailing`, spliced right after the folded EnumDecl.
            return trailing_with_lead(m->consumed, std::move(m->node),
                                      std::move(m->trailing),
                                      std::move(m->trailing_lead));
        }
        return {};
    }
};

}  // namespace

RulePtr make_enum_decl_rule() { return std::make_unique<EnumDeclRule>(); }
