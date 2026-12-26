#include "parser/skeleton_internal.h"

#include "parser/rule_helpers.h"
#include "parser/rules/all.h"

#include <optional>

using namespace rules;

// ===========================================================================
// Forward declarations of extracted *_logic::try_match functions
// ===========================================================================
//
// Each rule file defines its detection logic in a namespace alongside
// its Rule subclass — skeleton calls into `*_logic::try_match` directly
// to share the same shape-recognition code without going through the
// rule-engine dispatcher. Re-declared here so we don't pull in the
// heavy aggregate `parser/rules/all.h` worth of class definitions.
namespace func_def_logic           { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace func_decl_logic          { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
// class_decl_logic's Match carries a `trailing` slot: the class-specifier-
// with-declarator form (`struct { int x; } s;`) folds only the class and
// hands the type name back for the declarator (#566). Keep this layout
// identical to the definition in rules/class_decl.cpp.
namespace class_decl_logic         { struct Match { NodePtr node; std::size_t consumed; NodePtr trailing; std::vector<NodePtr> trailing_lead; }; std::optional<Match> try_match(Node& p, std::size_t i); std::optional<Match> try_match_before_compose(Node& p, std::size_t i); bool defer_raw_bases_before_compose(Node& p, std::size_t i); }
namespace ctor_def_logic           { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace ctor_decl_logic          { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace namespace_decl_logic     { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
namespace linkage_spec_logic       { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }
// enum_decl_logic's Match carries a `trailing` slot for the
// enum-specifier-with-declarator form (#584), same design as
// class_decl_logic (#566). Keep the layout identical to the definition
// in rules/enum_decl.cpp.
namespace enum_decl_logic          { struct Match { NodePtr node; std::size_t consumed; NodePtr trailing; std::vector<NodePtr> trailing_lead; }; std::optional<Match> try_match(Node& p, std::size_t i); std::optional<Match> try_match_before_compose(Node& p, std::size_t i); bool defer_raw_body_before_compose(Node& p, std::size_t i); }
namespace template_param_list_logic {
    struct Match { NodePtr node; std::size_t consumed; NodePtr trailing; };
    std::optional<Match> try_match(Node& p, std::size_t i);
}
namespace template_decl_logic      { struct Match { NodePtr node; std::size_t consumed; }; std::optional<Match> try_match(Node& p, std::size_t i); }

namespace skel {

namespace {

// ===========================================================================
// Keyword-led decl rules
// ===========================================================================
//
// These rules fire on a leading TokenKw (using/typedef/concept/
// static_assert). Held as Rule objects + dispatched via try_apply_at
// in try_decl_at's TokenKw switch — saves us extracting their full
// *_logic functions while still giving the skeleton coverage.
struct KwDeclRules {
    RulePtr using_alias;
    RulePtr using_directive;
    RulePtr typedef_decl;
    RulePtr concept_decl;
    RulePtr static_assert_decl;
    RulePtr contract_assert_stmt;
};

const KwDeclRules& kw_decl_rules() {
    static const KwDeclRules r {
        make_using_alias_rule(),
        make_using_directive_rule(),
        make_typedef_decl_rule(),
        make_concept_decl_rule(),
        make_static_assert_decl_rule(),
        make_contract_assert_stmt_rule(),
    };
    return r;
}

// ===========================================================================
// Type-led decl rules
// ===========================================================================
//
// Fire when leading slot is a Type (BuiltinType / NameRef-as-type /
// PointerType / …). Tried AFTER func-def / func-decl extracted
// logic in try_decl_at, since the func shapes are more specific
// (require a ParenGroup after the name).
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

}  // anonymous namespace

// ===========================================================================
// Decl-shape dispatch
// ===========================================================================

// Dispatch to the right shape recogniser based on the leading
// token's kind and (for keywords) keyword_id. Returns true if a
// match was committed; false if no skeleton-recognised shape
// applies at this position.
//
// Order of attempts matters when two shapes share a leading token
// (e.g. both func-def and func-decl start with a Type). Most-
// specific first: func-def has a Block at the end, func-decl has
// a `;`, so we try func-def first — its try_match returns nullopt
// for the decl shape.
// #2173 — split every class- / enum-specifier that carries a declarator
// (`struct Q { … } qs[2], *p;`, `enum E { A } es[2];`) into the
// specifier and a type name in front of the declarators, at every scope
// a class can be defined in, BEFORE this scope's compose pass. Two
// reasons, one rule:
//   * a Block has no skeleton decl pass, and in the main fixpoint
//     `class-decl` / `enum-decl` rank far below the expression rules —
//     `subscript-expr` folded `qs[2]`, `unary-prefix` `*p`, the
//     specifier then saw no identifier after its `}` and the whole local
//     declaration stayed loose tokens ("use of undeclared identifier");
//   * at ANY scope a ptr-operator declarator (`} *p;`, `} &r = x;`) needs
//     the type name present while pointer-type / reference-type run, and
//     those run only in the compose pass (spike_rules.cpp
//     `skeleton_only`) — the decl pass below comes too late for them.
// After the split the scope holds `ClassDecl, Q, <declarators> ;`, the
// same shape the written `struct Q { … }; Q qs[2], *p;` produces, and
// the existing var-decl / multi-decl / typedef-decl fold it. A shape the
// before-compose matcher cannot read (a template-id or qualified head)
// answers nullopt and keeps today's path.
void split_specifiers_with_declarators(Node& parent) {
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        const Node* c = parent.children[i].get();
        if (!c || c->kind != NodeKind::TokenKw) continue;
        const bool class_key = c->keyword_id == KeywordId::Class
            || c->keyword_id == KeywordId::Struct
            || c->keyword_id == KeywordId::Union;
        if (class_key) {
            // `enum class E { … }` / `enum struct E { … }` — the key
            // belongs to the enum-specifier, never a class head.
            const Node* prev = (i > 0) ? peek(parent, i, -1) : nullptr;
            if (is_kw(prev, KeywordId::Enum)) continue;
            if (auto m = class_decl_logic::try_match_before_compose(parent, i)) {
                const std::size_t consumed = m->consumed;
                NodePtr trailing = std::move(m->trailing);
                std::vector<NodePtr> lead = std::move(m->trailing_lead);
                commit_match(parent, i, *m, "class_decl_logic");
                commit_trailing_seq(parent, i, consumed, std::move(lead),
                                    std::move(trailing));
            } else {
                class_decl_logic::defer_raw_bases_before_compose(parent, i);
            }
        } else if (c->keyword_id == KeywordId::Enum) {
            if (auto m = enum_decl_logic::try_match_before_compose(parent, i)) {
                const std::size_t consumed = m->consumed;
                NodePtr trailing = std::move(m->trailing);
                std::vector<NodePtr> lead = std::move(m->trailing_lead);
                commit_match(parent, i, *m, "enum_decl_logic");
                commit_trailing_seq(parent, i, consumed, std::move(lead),
                                    std::move(trailing));
            } else {
                // #2777 — an enumerator value still raw: rewrite into
                // `enum NAME { … } ; NAME <declarators> ;` in place.
                enum_decl_logic::defer_raw_body_before_compose(parent, i);
            }
        }
    }
}

bool try_decl_at(Node& parent, std::size_t i) {
    const Node* first = parent.children[i].get();
    if (!first) return false;

    switch (first->kind) {
        case NodeKind::TokenKw: {
            switch (first->keyword_id) {
                case KeywordId::Namespace:
                case KeywordId::Inline:  // `inline namespace …`
                    if (auto m = namespace_decl_logic::try_match(parent, i)) {
                        commit_match(parent, i, *m, "namespace_decl_logic");
                        return true;
                    }
                    return false;
                case KeywordId::Class:
                case KeywordId::Struct:
                case KeywordId::Union:
                    if (auto m = class_decl_logic::try_match(parent, i)) {
                        const std::size_t consumed = m->consumed;
                        NodePtr trailing = std::move(m->trailing);
                        std::vector<NodePtr> lead =
                            std::move(m->trailing_lead);
                        commit_match(parent, i, *m, "class_decl_logic");
                        // `struct { … } s;` — the type name goes back
                        // into the scope so the walk's next position
                        // sees a plain `T decl-list ;` (#566).
                        commit_trailing_seq(parent, i, consumed,
                                            std::move(lead),
                                            std::move(trailing));
                        return true;
                    }
                    return false;
                case KeywordId::Enum:
                    if (auto m = enum_decl_logic::try_match(parent, i)) {
                        const std::size_t consumed = m->consumed;
                        NodePtr trailing = std::move(m->trailing);
                        std::vector<NodePtr> lead =
                            std::move(m->trailing_lead);
                        commit_match(parent, i, *m, "enum_decl_logic");
                        // `enum { … } e;` — the type name goes back into
                        // the scope so the walk's next position sees a
                        // plain `T decl-list ;` (#584).
                        commit_trailing_seq(parent, i, consumed,
                                            std::move(lead),
                                            std::move(trailing));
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
                    return try_apply_at(*kw_decl_rules().typedef_decl, parent, i);
                }
                case KeywordId::Concept: {
                    return try_apply_at(*kw_decl_rules().concept_decl, parent, i);
                }
                case KeywordId::StaticAssert: {
                    return try_apply_at(*kw_decl_rules().static_assert_decl, parent, i);
                }
                case KeywordId::ContractAssert: {
                    return try_apply_at(*kw_decl_rules().contract_assert_stmt, parent, i);
                }
                case KeywordId::Extern:
                    // Only the braced `extern "C" { ... }` shape folds
                    // here; the unbraced `extern "C" decl;` / `extern
                    // "C" ret f() {...}` forms are plain decl-modifier
                    // prefixes, handled by decl-modifier in the main
                    // fixpoint (#589).
                    if (auto m = linkage_spec_logic::try_match(parent, i)) {
                        commit_match(parent, i, *m, "linkage_spec_logic");
                        return true;
                    }
                    return false;
                case KeywordId::Template: {
                    // Two-phase: fold TemplateParamList first, then
                    // try to fold the wrapped decl recursively, then
                    // wrap the pair into TemplateDecl.
                    auto pl_m = template_param_list_logic::try_match(parent, i);
                    if (!pl_m) return false;
                    // template_param_list_logic returns a Match WITHOUT
                    // a `trailing` token for the simple case (no `>>`
                    // split). We commit it like a normal match —
                    // `trailing` only matters if a nested template-id
                    // consumes it.
                    parent.children[i] = std::move(pl_m->node);
                    parent.children.refresh_kind(i);
                    if (pl_m->consumed > 1) {
                        parent.children.erase_tomb_range(i + 1, i + pl_m->consumed);
                    }
                    ++g_matches;
                    trace_logic_fire("template_param_list_logic", parent, i,
                                      parent.children[i].get());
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
                    // Now wrap [TemplateParamList, decl] into TemplateDecl.
                    if (auto td_m = template_decl_logic::try_match(parent, i)) {
                        commit_match(parent, i, *td_m, "template_decl_logic");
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
                commit_match(parent, i, *m, "func_def_logic");
                return true;
            }
            if (auto m = func_decl_logic::try_match(parent, i)) {
                commit_match(parent, i, *m, "func_decl_logic");
                return true;
            }
            // Var-decl shapes: `T x ;`, `T x = expr ;`, `T x{init};`.
            // Common in std headers (member fields, namespace
            // constants, alias-typedef-style declarations).
            const auto& tld = type_led_decl_rules();
            if (try_apply_at(*tld.var_decl, parent, i)) return true;
            // Multi-decl: `T a, b, c;`, `constexpr T a = 1, b = 2;`.
            if (try_apply_at(*tld.multi_decl, parent, i)) return true;
            return false;
        }
        default:
            return false;
    }
}

bool try_class_member_at(Node& parent, std::size_t i) {
    const Node* first = parent.children[i].get();
    if (!first) return false;

    // Ctor shapes share NameRef-leading prefix with func-def's
    // `MyType foo()` shape, but ctor's `at_member_decl_start` left-
    // context guard disambiguates them. ctor_def_logic accepts both
    // NameRef and QualifiedName (in-class vs out-of-line).
    if (first->kind == NodeKind::NameRef) {
        if (auto m = ctor_def_logic::try_match(parent, i)) {
            commit_match(parent, i, *m, "ctor_def_logic");
            return true;
        }
        if (auto m = ctor_decl_logic::try_match(parent, i)) {
            commit_match(parent, i, *m, "ctor_decl_logic");
            return true;
        }
    }
    return try_decl_at(parent, i);
}

}  // namespace skel
