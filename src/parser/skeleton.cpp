#include "parser/skeleton.h"

#include "parser/rule.h"
#include "parser/rule_helpers.h"
#include "parser/rules/all.h"

#include <cstdio>
#include <cstdlib>
#include <optional>

// Forward declarations of extracted *_logic::try_match functions.
// Each rule file defines its detection logic in a namespace; we
// re-declare here without pulling in a heavy aggregate header.
namespace func_def_logic           { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace func_decl_logic          { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace class_decl_logic         { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace ctor_def_logic           { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace ctor_decl_logic          { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace namespace_decl_logic     { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace enum_decl_logic          { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace template_param_list_logic {
    struct Match { NodePtr node; std::size_t consumed; NodePtr trailing; };
    std::optional<Match> try_match(Node& p, std::size_t i);
}
namespace template_decl_logic      { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }

using namespace rules;

namespace {

std::size_t g_skel_matches = 0;
std::size_t g_skel_positions = 0;
std::size_t g_skel_canon = 0;

// Leaf-conversion rules — held as Rule objects so we can call them
// inline at any tree depth without a separate TreeRewriter instance.
// All are `is_leaf_conversion() == true` per their definitions: each
// fires on a single child and produces a single typed leaf, with no
// retroactive enablement of higher-priority rules.
//
// Skeleton walks recursively (see walk_recursive) and canonicalises
// leaves at every container level — Root, NamespaceBody, ClassBody,
// Block, ParenGroup, BracketGroup, ArgList, ParamList, … — anywhere
// a child slot might hold a raw TokenX. This subsumes what the
// (now-removed) LeafConversionPhase used to do via a dedicated
// TreeRewriter, but does it as part of skeleton's single tree pass
// instead of as a separate phase.
//
// `type_kw` is treated specially: it composes multi-keyword type
// sequences (`unsigned long long`) into a single BuiltinType, so it
// must run BEFORE the per-token wrappers (name_ref doesn't apply to
// TokenKw, but type_kw can chain forward — it consumes ≥1 keyword).
struct LeafRules {
    RulePtr name_ref;
    RulePtr type_kw;
    RulePtr int_lit;
    RulePtr float_lit;
    RulePtr string_lit;
    RulePtr char_lit;
    RulePtr bool_lit;
    RulePtr nullptr_lit;
    RulePtr this_expr;
};

const LeafRules& leaf_rules() {
    static const LeafRules r {
        make_name_ref_rule(),
        make_type_keyword_rule(),
        make_int_literal_rule(),
        make_float_literal_rule(),
        make_string_literal_rule(),
        make_char_literal_rule(),
        make_bool_literal_rule(),
        make_nullptr_literal_rule(),
        make_this_expr_rule(),
    };
    return r;
}

// Phase B composers — type/name composition rules called by
// skeleton at every container level. Each was selected because
// either (a) the input punctuators are unambiguous (`::`, `<>`)
// or (b) the rule has internal guards that make it safe to fire
// in any context.
//
// template-id-typed was TRIED here and reverted: even with the
// trailing-token handling in try_apply_at, pre-folding TemplateIds
// in skeleton produced 22 tree-interp test runtime failures (e.g.
// `remove_reference_t<int>` alias-template deduction breaks when
// the TemplateId folds in a different order than the rule
// engine's restart-zero dispatch produces). Semantics relies on
// AST shape invariants that hybrid's eager fold disrupts.
// template-id-typed left in the main fixpoint (spike_rules) where
// the dispatcher's priority semantics produce the AST shape
// semantics is tested against.
struct ComposerRules {
    RulePtr qualified_type_const;
    RulePtr qualified_name;
    RulePtr template_disambiguator;
    RulePtr typename_prefix;
    RulePtr member_pointer_type;
    RulePtr array_type;
    RulePtr pointer_type;
    RulePtr reference_type;
    RulePtr template_id_typed;
    // template-param-list folded as composer-pass: clearing the
    // `template < ... >` punctuators at this scope level lets
    // pointer-type / reference-type fire on subsequent positions
    // without their `prev is binary punct (>)` guard blocking.
    RulePtr template_param_list;
    // access-spec folded as composer-pass: clearing `public:` /
    // `private:` / `protected:` punctuator sequences lets pointer-
    // type fire on class members like `T* p;` without bailing on
    // the prev `:` (which has op_precedence > 0 for ternary).
    RulePtr access_spec;
    // operator-name folds `operator <op>` → OperatorName. Without
    // it in skeleton, pointer-type can't match `V* operator->()`
    // shapes (the name slot is raw TokenKw rather than OperatorName).
    RulePtr operator_name;
};

const ComposerRules& composer_rules() {
    static const ComposerRules r {
        make_qualified_type_const_rule(),
        make_qualified_name_rule(),
        make_template_disambiguator_rule(),
        make_typename_prefix_rule(),
        make_member_pointer_type_rule(),
        make_array_type_rule(),
        make_pointer_type_rule(),
        make_reference_type_rule(),
        make_template_id_typed_rule(),
        make_template_param_list_rule(),
        make_access_spec_rule(),
        make_operator_name_rule(),
    };
    return r;
}


// Extra decl-shape rules dispatched on keyword leads. These are all
// short, keyword-led rules that work on canonical leaves and don't
// depend on complex composer interactions: they fire OR they fail
// cleanly. We hold them as Rule objects and call apply() directly
// at the right position — saves us the *_logic::try_match
// extraction overhead while still giving the skeleton more decl
// shapes to recognise.
struct KwDeclRules {
    RulePtr using_alias;
    RulePtr using_directive;
    RulePtr typedef_decl;
    RulePtr concept_decl;
    RulePtr static_assert_decl;
};

const KwDeclRules& kw_decl_rules() {
    static const KwDeclRules r {
        make_using_alias_rule(),
        make_using_directive_rule(),
        make_typedef_decl_rule(),
        make_concept_decl_rule(),
        make_static_assert_decl_rule(),
    };
    return r;
}

// Type-led decl-shape rules — fire when leading slot is a Type
// (BuiltinType / NameRef-as-type / PointerType / …). Tried AFTER
// func-def / func-decl extracted logic in try_decl_at.
struct TypeLedDeclRules {
    RulePtr var_decl;
    RulePtr multi_decl;
};

const TypeLedDeclRules& type_led_decl_rules() {
    static const TypeLedDeclRules r {
        make_var_decl_rule(),
        make_multi_decl_rule(),
    };
    return r;
}

bool try_apply_at(const Rule& rule, Node& parent, std::size_t i) {
    // Fast-path filter: skip virtual apply() if the rule's
    // accepts_first_kind / keyword_id / punct_id say "no". Mirrors
    // the dispatcher's kind-mask short-circuit (driver.cpp's
    // RuleDispatch::kind_accept) but without the precomputed
    // bitmaps — we call the virtuals directly. Even with the
    // virtual-call cost, this saves ~10x per failed match
    // because rule.apply() does more work than these accepts_*
    // queries.
    const Node* c = parent.children[i].get();
    if (!c) return false;
    if (!rule.accepts_first_kind(c->kind)) return false;
    if (c->kind == NodeKind::TokenKw
        && !rule.accepts_first_keyword_id(c->keyword_id)) return false;
    if (c->kind == NodeKind::TokenPunct
        && !rule.accepts_first_punct_id(c->punct_id)) return false;
    if (!rule.accepts_parent_kind(parent.kind)) return false;
    RuleResult r = rule.apply(parent, i);
    if (!r.replacement) return false;
    parent.children[i] = std::move(r.replacement);
    parent.children.refresh_kind(i);
    if (r.consumed > 1) {
        parent.children.erase_tomb_range(i + 1, i + r.consumed);
    }
    // Trailing handling mirrors what TreeRewriter does inside the
    // dispatcher (see driver.cpp ~line 600). template-id-typed
    // splits a `>>` digraph into the closing `>` (consumed) plus a
    // trailing `>` that must be returned to the parent so an outer
    // template-id can close on it. Without this insertion, nested
    // template-ids like `bool_constant<is_v<X, Y>>` lose the outer
    // close and the outer `<` survives as a TokenPunct.
    const bool had_trailing = static_cast<bool>(r.trailing);
    if (r.trailing) {
        if (r.consumed >= 2 && i + 1 < parent.children.size()
            && !parent.children[i + 1]) {
            // Reuse the first tombstone slot we just opened.
            parent.children[i + 1] = std::move(r.trailing);
            parent.children.refresh_kind(i + 1);
        } else {
            parent.children.insert(parent.children.begin() + i + 1,
                                    std::move(r.trailing));
        }
    }
    if (!r.trailing_extra.empty()) {
        std::size_t insert_pos = i + (had_trailing ? 2 : 1);
        for (auto& extra : r.trailing_extra) {
            if (!extra) continue;
            parent.children.insert(parent.children.begin() + insert_pos,
                                    std::move(extra));
            ++insert_pos;
        }
    }
    ++g_skel_canon;
    return true;
}

// Run composer rules at this container level to a fixpoint.
// Order: template-disambiguator strips the `template` keyword in
// `T::template X<args>` first (must run BEFORE qualified-name,
// since qname needs uninterrupted NameRef::NameRef chains).
// Then qualified-name folds chains.
void compose_types_at_scope(Node& parent) {
    // Order matches spike_rules() priority block: qualified-type-
    // const first, then disambiguators, qualified-name,
    // template-id-typed, member-pointer / pointer / reference /
    // array. Same priority order as the rule-engine dispatcher.
    const auto& cr = composer_rules();
    const Rule* rules[] = {
        // template-param-list, access-spec, operator-name fire
        // FIRST to clear the surrounding punctuator clutter that
        // would otherwise block pointer/reference type's prev/name
        // context guards.
        cr.template_param_list.get(),
        cr.access_spec.get(),
        cr.operator_name.get(),
        cr.qualified_type_const.get(),
        cr.template_disambiguator.get(),
        cr.typename_prefix.get(),
        cr.qualified_name.get(),
        cr.template_id_typed.get(),
        cr.member_pointer_type.get(),
        cr.pointer_type.get(),
        cr.reference_type.get(),
        cr.array_type.get(),
    };
    // Priority-first restart: after ANY fire, restart from rule 0.
    // Mirrors the rule-engine dispatcher's restart-zero semantics.
    // Load-bearing — restart-skip optimisations break composer
    // ordering on `const ref-type` and similar nested type
    // expressions.
    bool restart;
    do {
        restart = false;
        for (const Rule* rule : rules) {
            for (std::size_t i = 0; i < parent.children.size(); ++i) {
                if (!parent.children[i]) continue;
                if (try_apply_at(*rule, parent, i)) {
                    restart = true;
                    break;
                }
            }
            if (restart) break;
        }
    } while (restart);
}

// Canonicalise leaves in one forward pass at this container level.
// Each candidate kind (TokenKw / TokenId / TokenIntLit / …) is
// matched against the relevant rule; the first match commits. Order
// is irrelevant *between* literal categories (they're mutually
// exclusive on TokenX kind), but type_kw must come before name_ref
// — it can consume multiple keywords.
void compose_leaves_at_scope(Node& parent) {
    const auto& r = leaf_rules();
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        if (!parent.children[i]) continue;
        const NodeKind k = parent.children[i]->kind;
        switch (k) {
            case NodeKind::TokenKw: {
                // Pre-narrow to the relevant leaf rule via keyword_id —
                // saves 3-4 virtual accepts_first_kind/keyword_id
                // calls per TokenKw child. Equivalent to what
                // try_apply_at would discover with its pre-filter.
                const auto kwid = parent.children[i]->keyword_id;
                if (is_type_kw(kwid)) {
                    try_apply_at(*r.type_kw, parent, i);
                } else if (kwid == KeywordId::This) {
                    try_apply_at(*r.this_expr, parent, i);
                } else if (kwid == KeywordId::True
                            || kwid == KeywordId::False) {
                    try_apply_at(*r.bool_lit, parent, i);
                } else if (kwid == KeywordId::Nullptr) {
                    try_apply_at(*r.nullptr_lit, parent, i);
                }
                break;
            }
            case NodeKind::TokenId:
                try_apply_at(*r.name_ref, parent, i);
                break;
            case NodeKind::TokenIntLit:
                try_apply_at(*r.int_lit, parent, i);
                break;
            case NodeKind::TokenFloatLit:
                try_apply_at(*r.float_lit, parent, i);
                break;
            case NodeKind::TokenStringLit:
                try_apply_at(*r.string_lit, parent, i);
                break;
            case NodeKind::TokenCharLit:
                try_apply_at(*r.char_lit, parent, i);
                break;
            default:
                break;
        }
    }
}

// Commit a successful match into `parent.children`. The match has
// moved the consumed children out of `parent` already; we place the
// produced node at `i`, tombstone the rest of the consumed range,
// and refresh the kind shadow.
template <class M>
void commit_match(Node& parent, std::size_t i, M& m) {
    parent.children[i] = std::move(m.node);
    parent.children.refresh_kind(i);
    if (m.consumed > 1) {
        parent.children.erase_tomb_range(i + 1, i + m.consumed);
    }
    ++g_skel_matches;
}

// Dispatch to the right *_logic::try_match based on the leading
// token's kind and (for keywords) keyword_id. Returns true if a
// match was committed; false if no skeleton-recognised shape
// applies at this position (caller advances by 1).
//
// Order of attempts matters when two shapes share a leading token
// (e.g., both func-def and func-decl start with a Type). Most-
// specific first: func-def has a Block at the end, func-decl has
// a `;`, so we try func-def first — it returns nullopt for the
// decl shape.
bool try_decl_at(Node& parent, std::size_t i) {
    const Node* first = parent.children[i].get();
    if (!first) return false;

    switch (first->kind) {
        case NodeKind::TokenKw: {
            switch (first->keyword_id) {
                case KeywordId::Namespace:
                case KeywordId::Inline:  // `inline namespace …`
                    if (auto m = namespace_decl_logic::try_match(parent, i)) {
                        commit_match(parent, i, *m);
                        return true;
                    }
                    return false;
                case KeywordId::Class:
                case KeywordId::Struct:
                case KeywordId::Union:
                    if (auto m = class_decl_logic::try_match(parent, i)) {
                        commit_match(parent, i, *m);
                        return true;
                    }
                    return false;
                case KeywordId::Enum:
                    if (auto m = enum_decl_logic::try_match(parent, i)) {
                        commit_match(parent, i, *m);
                        return true;
                    }
                    return false;
                case KeywordId::Using: {
                    // Try alias (`using X = T;`) first — higher
                    // priority in spike_rules. Fall through to
                    // directive (`using X;`, `using namespace X;`,
                    // `using enum X;`).
                    const auto& kwr = kw_decl_rules();
                    if (try_apply_at(*kwr.using_alias, parent, i)) return true;
                    if (try_apply_at(*kwr.using_directive, parent, i)) return true;
                    return false;
                }
                case KeywordId::Typedef: {
                    const auto& kwr = kw_decl_rules();
                    return try_apply_at(*kwr.typedef_decl, parent, i);
                }
                case KeywordId::Concept: {
                    const auto& kwr = kw_decl_rules();
                    return try_apply_at(*kwr.concept_decl, parent, i);
                }
                case KeywordId::StaticAssert: {
                    const auto& kwr = kw_decl_rules();
                    return try_apply_at(*kwr.static_assert_decl, parent, i);
                }
                case KeywordId::Template: {
                    // Two-phase: fold TemplateParamList first, then
                    // try to fold the wrapped decl recursively, then
                    // wrap the pair into TemplateDecl.
                    auto pl_m = template_param_list_logic::try_match(parent, i);
                    if (!pl_m) return false;
                    // template_param_list_logic returns a Match WITHOUT
                    // a `trailing` token for the simple case
                    // (no `>>` split). We commit it like a normal
                    // match — `trailing` would matter only if a
                    // nested template-id consumes it.
                    parent.children[i] = std::move(pl_m->node);
                    parent.children.refresh_kind(i);
                    if (pl_m->consumed > 1) {
                        parent.children.erase_tomb_range(i + 1, i + pl_m->consumed);
                    }
                    ++g_skel_matches;
                    if (pl_m->trailing) {
                        // Unhandled corner — leave for rule engine.
                        return true;
                    }
                    // Recurse: fold the wrapped decl at next alive
                    // position. try_decl_at will look there for
                    // class/func/etc.
                    std::size_t j = index_alive_offset(parent, i, 1);
                    if (j != static_cast<std::size_t>(-1)) {
                        try_decl_at(parent, j);
                    }
                    // Now wrap [TemplateParamList, decl] into
                    // TemplateDecl.
                    if (auto td_m = template_decl_logic::try_match(parent, i)) {
                        commit_match(parent, i, *td_m);
                    }
                    return true;
                }
                default:
                    return false;
            }
        }
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::TemplateId:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        // NameRef-as-type also lands here (e.g. `MyType foo();`).
        // is_type_kind() in the rule's try_match validates this.
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            if (auto m = func_def_logic::try_match(parent, i)) {
                commit_match(parent, i, *m);
                return true;
            }
            if (auto m = func_decl_logic::try_match(parent, i)) {
                commit_match(parent, i, *m);
                return true;
            }
            // Var-decl shapes: `T x ;`, `T x = expr ;`, `T x{init};`
            // etc. Common in std headers (member fields, namespace
            // constants, alias-typedef-style declarations). Skeleton
            // dispatches to the Rule object — its accepts_parent_kind
            // already filters to Root/NamespaceBody/Block/ClassBody.
            const auto& tld = type_led_decl_rules();
            if (try_apply_at(*tld.var_decl, parent, i)) return true;
            // Multi-decl: `T a, b, c;`, `constexpr T a = 1, b = 2;`.
            // Fires when a `,` separator appears in a decl-shaped slot.
            if (try_apply_at(*tld.multi_decl, parent, i)) return true;
            return false;
        }
        default:
            return false;
    }
}

// Same as try_decl_at, but at ClassBody scope where ctor-* rules
// also apply.
bool try_class_member_at(Node& parent, std::size_t i) {
    const Node* first = parent.children[i].get();
    if (!first) return false;

    // Ctor shapes share NameRef-leading prefix with func-def's
    // `MyType foo()` shape, but ctor's `at_member_decl_start` left-
    // context guard disambiguates them. ctor_def_logic accepts both
    // NameRef and QualifiedName (in-class vs out-of-line).
    if (first->kind == NodeKind::NameRef) {
        if (auto m = ctor_def_logic::try_match(parent, i)) {
            commit_match(parent, i, *m);
            return true;
        }
        if (auto m = ctor_decl_logic::try_match(parent, i)) {
            commit_match(parent, i, *m);
            return true;
        }
    }
    return try_decl_at(parent, i);
}

// Forward declaration — the recursive walker.
void walk_recursive(Node& parent);

// True when this position is the start of a fresh decl, i.e. the
// previous slot is a `;`, a complete declaration node, or doesn't
// exist (start-of-scope). Without this guard, the skeleton would
// fold every NameRef it encounters — including identifiers in the
// middle of `typename T::type declval()`, where `type` is part of a
// qualified return-type, not a fresh func name.
//
// Note on decl-modifier keywords (static/inline/constexpr/…): they
// sit BEFORE a decl and conceptually should preserve fresh-ness for
// the next slot. We tried marking them fresh-preserving but broke
// `namespace v1::inline v2 {…}` (C++20 nested-inline form) where
// `inline` is a marker inside a qualified namespace path, not a
// modifier on the next decl. Conservative answer: leave modifier
// kws as NOT preserving fresh-ness; main rule fixpoint handles
// `static T x;` etc. via its decl-modifier rule on whatever the
// outer dispatch produced.
bool is_decl_terminator(const Node* c) {
    if (!c) return true;
    if (c->kind == NodeKind::TokenPunct
        && c->punct_id == PunctuatorId::Semicolon) return true;
    switch (c->kind) {
        case NodeKind::NamespaceDecl:
        case NodeKind::ClassDecl:
        case NodeKind::EnumDecl:
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
        case NodeKind::CtorDecl:
        case NodeKind::CtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::TemplateDecl:
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl:
        case NodeKind::UsingDirective:
        case NodeKind::ConceptDecl:
        case NodeKind::StaticAssertDecl:
        case NodeKind::AccessSpec:
        case NodeKind::VarDecl:
        case NodeKind::DeclModifierList:
            return true;
        default:
            return false;
    }
}

// Walk decl-scope semantics at THIS level (children already
// recursed into and canonicalised). Iterate L→R trying to fold a
// decl at every "fresh" position (start-of-decl). The produced
// decl's body containers were already walked during recursion —
// no need to walk_recursive into them again from here.
void walk_decl_scope_impl(Node& parent, bool is_class_scope) {
    bool fresh = true;
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        auto& slot = parent.children[i];
        if (!slot) continue;
        ++g_skel_positions;
        if (fresh) {
            const bool matched = is_class_scope
                ? try_class_member_at(parent, i)
                : try_decl_at(parent, i);
            if (matched) {
                // The decl-folding rule moved raw tokens into the
                // new decl's children. Those children weren't part
                // of `parent` during the bottom-up recursion, so
                // canon them now.
                walk_recursive(*parent.children[i]);
                fresh = true;
                continue;
            }
        }
        // Not folded — update fresh flag.
        fresh = is_decl_terminator(parent.children[i].get());
    }
}

// Recursive walker: visits every node in the tree, canonicalises
// leaves at every container level, and runs decl-folding at decl-
// scope (Root, NamespaceBody, ClassBody). This is the single
// skeleton entry-point — previously split across walk_decl_scope +
// recurse_into_body (which only recursed into NamespaceBody /
// ClassBody) + a separate LeafConversionPhase TreeRewriter for
// literals in non-decl containers.
//
// **Bottom-up walk order** matches the rule-engine dispatcher
// (see driver.cpp ~line 798): recurse into ALL children FIRST,
// then run composers + decl-folding at THIS level. This matters
// because guards in composer rules (notably pointer-type's
// "prev is ParenGroup{single BuiltinType}" cast-defer) inspect
// the CHILDREN of sibling nodes. Top-down ordering would see
// raw TokenKw inside a ParenGroup before it's canonicalised to
// BuiltinType, and the guard wouldn't match, causing pointer-
// type to fire incorrectly in `(double) n * y` style casts.
void walk_recursive(Node& parent) {
    if (parent.children.empty()) return;

    // Step 1: recurse into ALL children first (bottom-up).
    // After this returns, every descendant of `parent` has
    // already been canonicalised + decl-folded as appropriate.
    // Siblings at THIS level can now inspect their neighbours'
    // canonical kinds when composers fire below.
    for (auto& c : parent.children) {
        if (c) walk_recursive(*c);
    }

    // Step 2: canon leaves at this container level.
    compose_leaves_at_scope(parent);
    // Step 3: compose types at every container. Earlier we gated
    // this to "type-context containers" only as an optimisation,
    // but that misses legitimate composer cases inside Block /
    // ArgList — e.g. `sizeof(vector<int>)`, `is_same_v<T, U>` in
    // a static_assert, template-args in a function call. To
    // remove composers from the main fixpoint (which is where
    // the real wall-clock win comes from), skeleton must fold
    // composers EVERYWHERE so main fixpoint never has to. The
    // composer rules' internal guards keep them from mis-firing
    // in expression contexts.
    compose_types_at_scope(parent);

    // Step 4: at decl-scope, fold decls. Block is NOT included —
    // the `T x(y)` shape inside function bodies is ambiguous (var-
    // decl with paren-init vs func-decl with type-param), and
    // skeleton's try_decl_at can't reproduce the dispatcher's
    // priority-first resolution. Block-scope decls stay in main
    // fixpoint where the ambiguity machinery handles them.
    const bool is_decl_scope =
        parent.kind == NodeKind::Root
        || parent.kind == NodeKind::NamespaceBody;
    const bool is_class_scope = parent.kind == NodeKind::ClassBody;
    if (is_decl_scope || is_class_scope) {
        // Composer pass tombstoned consumed slots — some downstream
        // rules (using_directive, …) use raw indexing instead of
        // alive-offset peeks and trip on tombstones. Compact before
        // walk_decl_scope_impl so the rules see contiguous children.
        parent.children.compact();
        walk_decl_scope_impl(parent, is_class_scope);
    }
}

}  // namespace

void run_skeleton_pass(Node& root) {
    g_skel_matches = 0;
    g_skel_positions = 0;
    g_skel_canon = 0;
    walk_recursive(root);
    if (const char* s = std::getenv("CPPLET_PARSER_STATS"); s && s[0] == '1') {
        std::fprintf(stderr,
                     "[skeleton-stats] matches=%zu positions_walked=%zu "
                     "leaves_canon=%zu\n",
                     g_skel_matches, g_skel_positions, g_skel_canon);
    }
}
