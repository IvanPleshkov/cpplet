#include "parser/rules/all.h"
#include "parser/layout_attributes.h"
#include "parser/rule_helpers.h"

#include <deque>
#include <optional>
#include <string>
#include <string_view>

using namespace rules;

// ============================================================================
// Reusable detection logic
// ============================================================================
//
// PILOT (3/?): keyword-first rule. Shape differs from func-* — class
// declarations start with a `class`/`struct`/`union` keyword followed
// by an optional chain (attributes, name, `final`, base-spec, body,
// `;`). This tests whether extraction works for non-Type-first
// rules; the body uses index_alive_offset extensively but the same
// peek-and-build pattern as func-*.
//
// Pre-fold detects class-head context at lex time so ClassBody is
// already a ClassBody by the time this rule runs — no rename needed.
namespace class_decl_logic {

struct Match {
    NodePtr node;
    std::size_t consumed;
    // Non-null only for the class-specifier-with-declarator form
    // (`struct { int x; } s;`): the type name handed back to the
    // parent so the trailing init-declarator-list folds normally.
    // Keep this field in sync with the duck-typed re-declaration in
    // skeleton_decls.cpp.
    NodePtr trailing;
    // #1828: the declaration's leading `static` / `const` / ... moved out
    // of the parent (`take_leading_declarator_specifiers`), spliced back
    // IN FRONT of `trailing` so the declarators keep them.
    std::vector<NodePtr> trailing_lead;
};

// ---- Synthetic names for unnamed class-specifiers -------------------------
//
// `struct { int x; } s;` declares an unnamed type plus a variable of it.
// Every downstream phase keys a class by NAME (scope_builder registers a
// Declaration, lookup resolves the declarator's type through it, the
// lowerer keys layouts on it), so the type needs one. Mirrors
// lower_lambdas' `__lambda_N` closure naming: a reserved `__` prefix plus
// a monotonic per-parse sequence number.
//
// A sequence, not the class-key's line:column — a translation unit spans
// many files and locations repeat across them, so line:column is NOT
// collision-free. The counter is reset per parse by
// `reset_anon_class_names()` (called from `parse_tokens_spike`) so the
// spelling is stable for a given input, and it only advances on a
// COMMITTED match, never on a failed probe.
//
// Spelled HERE and nowhere else: the same string is used for the
// ClassDecl's name child and for the type NameRef handed to the
// declarator, so the two can never drift apart.
//
// `Node::text` is a non-owning string_view, so the generated names need
// storage that outlives the parse. A deque (never a vector) — element
// addresses must stay put, and a short string's characters live INSIDE
// the std::string object, so any reallocation would dangle every view.
// Never cleared: the AST outlives the parse, and the reset only rewinds
// the counter.
std::size_t g_anon_seq = 0;
std::deque<std::string>& anon_name_storage() {
    static std::deque<std::string> storage;
    return storage;
}

std::string_view next_anon_class_name() {
    auto& storage = anon_name_storage();
    storage.push_back("__anon_class_" + std::to_string(g_anon_seq++));
    return storage.back();
}

// #1738 — the same expansion-identity spelling as an empty unnamed
// enum's (rules/enum_decl.cpp): under `--program` a header's
// `struct { … } s;` names ONE class in every TU, two .cpp files' unnamed
// classes (or one header tag a macro configures differently) are two; a
// single-TU run keeps the per-parse `__anon_class_N`.
std::string_view anon_class_name(const Node& kw) {
    if (auto src = source_anon_tag_name("__anon_class_", kw); !src.empty()) {
        return src;
    }
    return next_anon_class_name();
}

namespace {

// True when `n` starts an init-declarator this rule can hand a type to:
// a plain identifier (`} s;`, `} a, b;`, `} f();`). Anything else after
// the body is either the `;` of a plain class definition or a shape we
// don't recognise, and the declarator path must not engage.
//
// Deliberately NOT the pointer/reference declarators (`} *p;`, `} &r;`):
// the type NameRef this rule hands back is inserted AFTER the skeleton's
// compose pass has run at that scope, and pointer-type / reference-type
// are excluded from the main rule fixpoint (spike_rules.cpp), so nothing
// would ever compose `__anon_class_0 *` into a PointerType. Accepting
// them would only trade "declaration stays unfolded" for "declaration
// folds into a stray BinaryOp `*`" — same failure, noisier tree.
// A pre-folded `s = { ... }` init-declarator: BinaryOp(Assign, NameRef,
// init). This shape appears at statement (Block) scope when the
// declarator carries a brace-/copy-initializer — the assignment rule
// eagerly folds `Name = Init` into a BinaryOp before this rule gets a
// turn, since expression-statement folding is live there but not at
// namespace/class scope. Mirrors enum-decl's identical #584 handling.
bool is_assign_declarator(const Node* n) {
    return n && n->kind == NodeKind::BinaryOp
        && n->punct_id == PunctuatorId::Assign
        && n->children.size() == 2
        && n->children[0]
        && n->children[0]->kind == NodeKind::NameRef
        && n->children[1];
}

// A pre-folded `s(a, b)` init-declarator: CallExpr(NameRef, ArgList).
// Block scope only in practice — `func-call` is registered far earlier
// than this rule (spike_rules.cpp) and fires inside a Block, so by the
// time class-decl gets a turn the paren-initialiser of
// `struct G { … } g(*this);` is already a CallExpr and the plain
// `starts_declarator` NameRef test misses it; the whole local class
// definition then falls out of the fixpoint unfolded (#1282). Mirrors
// the `=`-initialiser handling above.
//
// The EMPTY argument list is deliberately excluded: `struct G { … } g();`
// declares a FUNCTION returning `G` ([dcl.ambig.res]), not a variable, so
// accepting it here would trade an unfolded declaration for a wrong one.
bool is_call_declarator(const Node* n) {
    return n && n->kind == NodeKind::CallExpr
        && n->children.size() == 2
        && n->children[0]
        && n->children[0]->kind == NodeKind::NameRef
        && n->children[1]
        && n->children[1]->kind == NodeKind::ArgList
        && !n->children[1]->children.empty();
}

bool starts_declarator(const Node* n) {
    if (!n) return false;
    if (n->kind == NodeKind::NameRef || n->kind == NodeKind::TokenId) {
        return true;
    }
    return is_assign_declarator(n) || is_call_declarator(n);
}

// #2173 — the declarator a class-specifier hands its type to, read
// BEFORE the skeleton's compose pass at that scope (`try_match_
// before_compose`): nothing is folded yet, so besides an identifier a
// ptr-operator ([dcl.decl]/4: `*`, `&`, `&&`) starts one — the type
// NameRef spliced in front of it is then composed into a PointerType /
// ReferenceType by the same composers as a written `Q *p;`, which is
// exactly what the after-compose path above cannot offer.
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

std::optional<Match> try_match_impl(Node& p, std::size_t i,
                                    bool before_compose, bool* deferred);

std::optional<Match> try_match(Node& p, std::size_t i) {
    return try_match_impl(p, i, /*before_compose=*/false, nullptr);
}

// #2173 — the class-specifier-WITH-DECLARATOR form only, split before
// the skeleton's compose pass at ANY scope a class can be defined in
// (Root / NamespaceBody / ClassBody / Block). In a Block nothing else
// folds a declaration before the main fixpoint, where `class-decl`
// sits near the end of the priority list: `subscript-expr` ate
// `} qs[2];` as an expression, `unary-prefix` `} *p;`, and the whole
// declaration stayed loose tokens. Plain definitions / forward
// declarations are left to the existing paths (nullopt here).
std::optional<Match> try_match_before_compose(Node& p, std::size_t i) {
    return try_match_impl(p, i, /*before_compose=*/true, nullptr);
}

// The same split for a class with a base-clause, still raw tokens then: the
// declaration is rewritten in place into the two it stands for,
//     struct NAME : B<int> { … } ;   lead… NAME *p, q ;
// as enum-decl does for a raw enumerator value (#2777). True when it did.
bool defer_raw_bases_before_compose(Node& p, std::size_t i) {
    bool deferred = false;
    (void)try_match_impl(p, i, /*before_compose=*/true, &deferred);
    return deferred;
}

std::optional<Match> try_match_impl(Node& p, std::size_t i,
                                    bool before_compose, bool* deferred) {
    const Node* k = peek(p, i);
    if (!k || k->kind != NodeKind::TokenKw) return std::nullopt;
    if (k->keyword_id != KeywordId::Class
        && k->keyword_id != KeywordId::Struct
        && k->keyword_id != KeywordId::Union) return std::nullopt;

    std::size_t name_idx = SIZE_MAX;
    std::size_t body_idx = index_alive_offset(p, i, 1);
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    // Optional `[[ … ]]` attribute between the class-key and the
    // class name (`class [[deprecated]] Foo { … };`). Skip past
    // it; the attribute is discarded for parse-only support — except
    // that a GNU LAYOUT attribute is recorded (review N1: the class then
    // has no layout, never one that ignores the attribute).
    // #3007 — before the skeleton's compose pass the group is still raw
    // (`is_raw_attribute_group`); the before-compose split must step over
    // it too, or `struct [[a]] S { … } s, *p = &s;` reaches the main
    // fixpoint unsplit and its declarators are folded as expressions.
    bool layout_attribute = k->unmodelled_layout_attribute;
    while (body_idx != static_cast<std::size_t>(-1)
           && (p.children[body_idx]->kind == NodeKind::AttributeList
               || is_raw_attribute_group(p.children[body_idx].get()))) {
        if (attribute_list_has_unmodelled_layout(*p.children[body_idx])
            || raw_attribute_group_has_unmodelled_layout(
                   *p.children[body_idx]))
            layout_attribute = true;
        body_idx = index_alive_offset(p, body_idx, 1);
    }
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    // A `QualifiedName` head is the out-of-line definition of a
    // forward-declared NESTED class — `struct R::Ctx { … };` for a
    // `struct Ctx;` inside `R` ([class.nest]/3), or the same idiom
    // through a namespace (`struct ns::C { … };`). The qualified-name
    // rule (registered far earlier, spike_rules.cpp) has already
    // folded `R :: Ctx` by the time this rule runs, so without this
    // arm the whole declaration fell out of the fixpoint unfolded:
    // `QualifiedName`, `ClassBody`, `;` as three loose Root siblings,
    // the nested type stayed incomplete, and every member access
    // through it lowered to a Placeholder (#844).
    bool qualified_head = false;
    const Node* maybe_name = p.children[body_idx].get();
    if (maybe_name && (maybe_name->kind == NodeKind::NameRef
                        || maybe_name->kind == NodeKind::TemplateId
                        || maybe_name->kind == NodeKind::QualifiedName)) {
        qualified_head = maybe_name->kind == NodeKind::QualifiedName;
        name_idx = body_idx;
        body_idx = index_alive_offset(p, body_idx, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }

    // Forward declaration `class Foo;` — name followed directly by `;`,
    // no body. Never taken for a qualified head: `struct R::Ctx;` is not
    // a declaration ([dcl.type.elab]/1 — an elaborated-type-specifier
    // with a nested-name-specifier cannot introduce a name), so leaving
    // it unfolded keeps this rule one-sided about the shape it accepts.
    if (name_idx != SIZE_MAX && !qualified_head && !before_compose) {
        const Node* maybe_semi = p.children[body_idx].get();
        if (is_punct(maybe_semi, PunctuatorId::Semicolon)) {
            auto rep = fresh(NodeKind::ClassDecl, *k, *maybe_semi);
            rep->keyword_id = k->keyword_id;
            rep->children.push_back(std::move(p.children[name_idx]));
            return Match{std::move(rep), body_idx + 1 - i};
        }
    }

    bool class_is_final = false;
    if (name_idx != SIZE_MAX) {
        const Node* maybe_final = p.children[body_idx].get();
        if (maybe_final && maybe_final->kind == NodeKind::NameRef
            && maybe_final->text == "final") {
            class_is_final = true;
            body_idx = index_alive_offset(p, body_idx, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
        }
    }
    std::size_t base_idx = SIZE_MAX;
    const Node* maybe_base = p.children[body_idx].get();
    if (maybe_base && (maybe_base->kind == NodeKind::BaseSpec
                        || maybe_base->kind == NodeKind::BaseSpecList)) {
        base_idx = body_idx;
        body_idx = index_alive_offset(p, body_idx, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    const std::size_t raw_colon = body_idx;
    if (deferred) {
        if (!is_punct(maybe_base, PunctuatorId::Colon)) return std::nullopt;
        do {
            body_idx = index_alive_offset(p, body_idx, 1);
            if (body_idx == static_cast<std::size_t>(-1)
                || is_punct(p.children[body_idx].get(), PunctuatorId::Semicolon)) return std::nullopt;
        } while (p.children[body_idx]->kind != NodeKind::ClassBody);
    }
    const Node* b = p.children[body_idx].get();
    std::size_t specifier_end = body_idx;
    std::size_t s_idx = index_alive_offset(p, body_idx, 1);
    while (s_idx != SIZE_MAX && p.children[s_idx]->kind == NodeKind::AttributeList) {
        layout_attribute = layout_attribute
            || attribute_list_has_unmodelled_layout(*p.children[s_idx]);
        specifier_end = s_idx;
        s_idx = index_alive_offset(p, s_idx, 1);
    }
    // #1858 — the decl-specifier-seq goes on after the class-specifier
    // ([dcl.spec]/1: decl-specifiers come in any order), so
    // `struct S { … } const a{1}, b{1};` and `struct { … } static s;`
    // carry cv / storage keywords BETWEEN the body and the first
    // declarator. Step over that run; the declarator form below moves
    // it in front of the type name together with the leading run
    // (#1828), so the rest reads `const S a{1}, b{1};` and every
    // declarator keeps it.
    std::vector<std::size_t> post_specs;
    while (s_idx != SIZE_MAX
           && (is_declarator_specifier_kw(p.children[s_idx].get())
               || is_kw(p.children[s_idx].get(), KeywordId::Typedef))) {
        post_specs.push_back(s_idx);
        s_idx = index_alive_offset(p, s_idx, 1);
    }
    const Node* s = (s_idx == static_cast<std::size_t>(-1))
                      ? nullptr : p.children[s_idx].get();
    if (!b || b->kind != NodeKind::ClassBody) return std::nullopt;
    // The early specifier/declarator split must wait for GNU attributes
    // to normalize, not turn their identifier into a variable name.
    if (s && (s->kind == NodeKind::NameRef || s->kind == NodeKind::TokenId)
        && (s->text == "__attribute__" || s->text == "__attribute")) return std::nullopt;

    // [dcl.dcl] a class-specifier may itself be a decl-specifier-seq
    // followed by an init-declarator-list: `struct { int x; } s;`,
    // `struct S { … } a, b;`. Fold ONLY the class-specifier here and
    // hand the type name back to the parent as `trailing`, so the
    // remaining `Name s , b ;` is a plain `T decl-list ;` that
    // var-decl / multi-decl already know how to fold (#566).
    //
    // Only the plain-identifier class head takes this path — a
    // TemplateId head (`struct S<int> { … } s;`, an explicit
    // specialization with a declarator) would need the whole
    // template-id copied into the declarator's type slot, which this
    // shallow name copy can't express.
    const bool named_ok = name_idx == SIZE_MAX
                          || p.children[name_idx]->kind == NodeKind::NameRef;
    const bool plain_definition = is_punct(s, PunctuatorId::Semicolon);
    const bool declarator_form =
        !plain_definition && named_ok
        && (before_compose ? starts_declarator_before_compose(s)
                           : starts_declarator(s));
    if (!plain_definition && !declarator_form) return std::nullopt;
    if (before_compose && !declarator_form) return std::nullopt;
    // `struct S { … } const;` declares nothing with the `const`; keep the
    // pre-#1858 answer (no fold) rather than drop the keyword silently.
    if (!declarator_form && !post_specs.empty()) return std::nullopt;

    if (deferred) {
        const std::string_view name = name_idx != SIZE_MAX ? p.children[name_idx]->text
                                                           : anon_class_name(*k);
        auto type_name = fresh(NodeKind::NameRef, *k, *b);
        type_name->text = name;
        auto semi = fresh(NodeKind::TokenPunct, *b, *b);
        semi->punct_id = PunctuatorId::Semicolon;
        semi->text = ";";
        auto insert = [&](std::size_t at, NodePtr n) {
            p.children.insert(p.children.begin() + static_cast<std::ptrdiff_t>(at), std::move(n));
        };
        // Back to front: `at` and what lies before it keep their places.
        std::vector<NodePtr> lead = take_leading_declarator_specifiers(p, i);
        insert(post_specs.empty() ? specifier_end + 1 : post_specs.back() + 1, std::move(type_name));
        for (auto it = lead.rbegin(); it != lead.rend(); ++it) insert(specifier_end + 1, std::move(*it));
        insert(specifier_end + 1, std::move(semi));
        if (name_idx == SIZE_MAX) {
            auto head_name = fresh(NodeKind::NameRef, *k, *k);
            head_name->text = name;
            // `struct [[a]] NAME : B`: before the colon.
            insert(raw_colon, std::move(head_name));
        }
        *deferred = true;
        return std::nullopt;
    }

    if (declarator_form && is_assign_declarator(s)) {
        // Unfold the pre-folded `s = Init` back into raw `s`, `=`,
        // `Init` — var-decl / multi-decl fold `T a = 1, b = 2;` from
        // raw tokens only. Mutating past the consumed region ([i,
        // body_idx+1) here) is safe: commit only touches that range.
        Node* c = p.children[s_idx].get();
        NodePtr lhs = std::move(c->children[0]);
        NodePtr rhs = std::move(c->children[1]);
        auto eq = fresh(NodeKind::TokenPunct, *c, *c);
        eq->punct_id = PunctuatorId::Assign;
        p.children[s_idx] = std::move(lhs);
        p.children.refresh_kind(s_idx);
        if (s_idx + 2 < p.children.size()
            && !p.children[s_idx + 1] && !p.children[s_idx + 2]) {
            p.children[s_idx + 1] = std::move(eq);
            p.children.refresh_kind(s_idx + 1);
            p.children[s_idx + 2] = std::move(rhs);
            p.children.refresh_kind(s_idx + 2);
        } else {
            p.children.insert(p.children.begin()
                                  + static_cast<std::ptrdiff_t>(s_idx) + 1,
                              std::move(eq));
            p.children.insert(p.children.begin()
                                  + static_cast<std::ptrdiff_t>(s_idx) + 2,
                              std::move(rhs));
        }
    }

    if (declarator_form && is_call_declarator(s)) {
        // Unfold the pre-folded `g(args)` back into raw `g`,
        // `ParenGroup{ArgList}` — the shape var-decl's direct-init arm
        // reads (`Type Name ( a, b, … ) ;`). Same mutation contract as
        // the `=` arm: only slots past the consumed region
        // ([i, body_idx+1)) are touched.
        Node* c = p.children[s_idx].get();
        NodePtr callee = std::move(c->children[0]);
        NodePtr args = std::move(c->children[1]);
        auto group = fresh(NodeKind::ParenGroup, *c, *c);
        group->children.push_back(std::move(args));
        p.children[s_idx] = std::move(callee);
        p.children.refresh_kind(s_idx);
        if (s_idx + 1 < p.children.size() && !p.children[s_idx + 1]) {
            p.children[s_idx + 1] = std::move(group);
            p.children.refresh_kind(s_idx + 1);
        } else {
            p.children.insert(p.children.begin()
                                  + static_cast<std::ptrdiff_t>(s_idx) + 1,
                              std::move(group));
        }
    }

    // The class-specifier ends at the body in the declarator form; the
    // `;` belongs to the declaration that follows it.
    auto rep = fresh(NodeKind::ClassDecl, *k, declarator_form ? *b : *s);
    rep->keyword_id = k->keyword_id;
    rep->is_final = class_is_final;
    rep->has_alignment_spec = k->has_alignment_spec;   // #1911
    rep->unmodelled_layout_attribute = layout_attribute;
    NodePtr type_ref;
    if (declarator_form) {
        const std::string_view nm = (name_idx != SIZE_MAX)
                                      ? p.children[name_idx]->text
                                      : anon_class_name(*k);
        type_ref = fresh(NodeKind::NameRef, *k, *b);
        type_ref->text = nm;
        if (name_idx == SIZE_MAX) {
            auto synth = fresh(NodeKind::NameRef, *k, *b);
            synth->text = nm;
            rep->children.push_back(std::move(synth));
        }
    }
    if (name_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[name_idx]));
    }
    if (base_idx != SIZE_MAX) {
        rep->children.push_back(std::move(p.children[base_idx]));
    }
    // #785 — the class-head `alignas(…)` the alignas-spec rule hung on
    // the tag keyword: a `(TokenKw alignas (paren))` child right before
    // the body, read by the layout (`flatten_class_fields`).
    for (auto& c : p.children[i]->children) {
        if (c && c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Alignas) {
            rep->children.push_back(std::move(c));
        }
    }
    rep->children.push_back(std::move(p.children[body_idx]));  // ClassBody
    if (!post_specs.empty()) specifier_end = post_specs.back();
    const std::size_t consumed =
        (declarator_form ? specifier_end : s_idx) + 1 - i;
    std::vector<NodePtr> lead;
    if (declarator_form) lead = take_leading_declarator_specifiers(p, i);
    // #1858 — the specifiers after the body follow the leading ones. Their
    // slots lie inside the consumed window, so the commit tombstones them;
    // only the nodes move here.
    for (std::size_t idx : post_specs) lead.push_back(std::move(p.children[idx]));
    return Match{std::move(rep), consumed, std::move(type_ref),
                 std::move(lead)};
}

}  // namespace class_decl_logic

// ============================================================================
// Rule-engine wrapper
// ============================================================================
namespace {

class ClassDeclRule : public Rule {
public:
    std::string_view name() const override { return "class-decl"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Class
            || kid == KeywordId::Struct
            || kid == KeywordId::Union;
    }
    std::size_t lookforward() const override { return 32; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = class_decl_logic::try_match(p, i)) {
            return trailing_with_lead(m->consumed, std::move(m->node),
                                      std::move(m->trailing),
                                      std::move(m->trailing_lead));
        }
        return {};
    }
};

}  // namespace

RulePtr make_class_decl_rule() { return std::make_unique<ClassDeclRule>(); }

void reset_anon_class_names() { class_decl_logic::g_anon_seq = 0; }
