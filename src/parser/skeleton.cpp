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

// Conservative leaf canonicalisation at scope level. We re-use the
// existing leaf rules (name-ref, type-kw) by calling them directly
// — that preserves all their corner-case behaviour including multi-
// kw composition (`unsigned long long`). We do NOT call the
// composer-rule set (pointer-type, reference-type, qualified-name,
// qualified-type-const, template-id) here even though they'd
// further help: their cross-rule priority interactions are subtle
// and reordering them outside the dispatcher's priority-first
// algorithm produces incorrect AST shapes on inputs like
// `const volatile B*` (where pointer-type must fire BETWEEN two
// qualified-type-const folds, not before or after both).
//
// Net result: skeleton fires on `int main()` and `T foo()` shapes
// but NOT on `T* foo()` or `Ns::T foo()` shapes — those go through
// the rule engine.
struct LeafRules {
    RulePtr name_ref;
    RulePtr type_kw;
};

const LeafRules& leaf_rules() {
    static const LeafRules r {
        make_name_ref_rule(),
        make_type_keyword_rule(),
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

bool try_apply_at(const Rule& rule, Node& parent, std::size_t i) {
    RuleResult r = rule.apply(parent, i);
    if (!r.replacement) return false;
    parent.children[i] = std::move(r.replacement);
    parent.children.refresh_kind(i);
    if (r.consumed > 1) {
        parent.children.erase_tomb_range(i + 1, i + r.consumed);
    }
    (void)r.trailing;
    (void)r.trailing_extra;
    ++g_skel_canon;
    return true;
}

void compose_leaves_at_scope(Node& parent) {
    const auto& r = leaf_rules();
    // Single forward pass is enough: name-ref and type-kw are
    // leaf-conversion rules that don't enable retrospective matches.
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        if (!parent.children[i]) continue;
        // Try type-kw first (it may consume multiple keywords);
        // then name-ref (single-token).
        if (try_apply_at(*r.type_kw, parent, i)) continue;
        try_apply_at(*r.name_ref, parent, i);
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
            // var-decl, multi-decl, abbreviated-templates not yet
            // skeleton-extracted — fall through to rule engine.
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

// Walk all alive positions of `parent` left-to-right, trying to
// fold each. After a successful fold we DON'T re-check the produced
// node from i — the dispatcher's restart-zero machinery and the
// rule's own deferral logic mean re-matches at i are rare in
// decl-scope contexts. If we miss a re-match, the rule engine
// catches it on its next pass.
//
// `is_class_scope` selects whether to try ctor rules.
void walk_decl_scope(Node& parent, bool is_class_scope);

// After a successful match produces a node with a body that's a
// further decl-scope (NamespaceBody, ClassBody) — or TemplateDecl
// whose wrapped decl IS a class — recurse into that body.
void recurse_into_body(Node& produced) {
    if (produced.children.empty()) return;
    for (auto& child : produced.children) {
        if (!child) continue;
        switch (child->kind) {
            case NodeKind::NamespaceBody:
                walk_decl_scope(*child, /*is_class_scope=*/false);
                break;
            case NodeKind::ClassBody:
                walk_decl_scope(*child, /*is_class_scope=*/true);
                break;
            default:
                // Recurse one level deeper for wrappers like
                // NamespaceDecl > NamespaceBody, ClassDecl >
                // ClassBody, TemplateDecl > ClassDecl > ClassBody.
                recurse_into_body(*child);
                break;
        }
    }
}

// True when this position is the start of a fresh decl, i.e. the
// previous slot is a `;`, a complete declaration node, or doesn't
// exist (start-of-scope). Without this guard, the skeleton would
// fold every NameRef it encounters — including identifiers in the
// middle of `typename T::type declval()`, where `type` is part of a
// qualified return-type, not a fresh func name.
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
            return true;
        default:
            return false;
    }
}

void walk_decl_scope(Node& parent, bool is_class_scope) {
    compose_leaves_at_scope(parent);
    bool fresh = true;
    std::size_t i = 0;
    while (i < parent.children.size()) {
        auto& slot = parent.children[i];
        if (!slot) { ++i; continue; }
        ++g_skel_positions;
        if (fresh) {
            const bool matched = is_class_scope
                ? try_class_member_at(parent, i)
                : try_decl_at(parent, i);
            if (matched) {
                recurse_into_body(*parent.children[i]);
                // Produced decl is a terminator itself; stay fresh.
                fresh = true;
                ++i;
                continue;
            }
        }
        // Not folded — update fresh flag based on what THIS slot is.
        // A `;` or already-formed decl means the NEXT position is
        // fresh. Anything else means we're mid-decl.
        fresh = is_decl_terminator(parent.children[i].get());
        ++i;
    }
}

}  // namespace

void run_skeleton_pass(Node& root) {
    g_skel_matches = 0;
    g_skel_positions = 0;
    g_skel_canon = 0;
    walk_decl_scope(root, /*is_class_scope=*/false);
    if (const char* s = std::getenv("CPPLET_PARSER_STATS"); s && s[0] == '1') {
        std::fprintf(stderr,
                     "[skel-stats] matches=%zu positions_walked=%zu "
                     "leaves_canon=%zu\n",
                     g_skel_matches, g_skel_positions, g_skel_canon);
    }
}
