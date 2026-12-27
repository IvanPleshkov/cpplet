#include "parser/skeleton_internal.h"

#include "parser/rule_helpers.h"
#include "parser/rules/all.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

using namespace rules;

namespace skel {

namespace {

// ===========================================================================
// Leaf-conversion rule set
// ===========================================================================
//
// Held as Rule objects so we can call them inline at any tree depth
// without spinning up a TreeRewriter. All are `is_leaf_conversion()
// == true` per their definitions: each fires on a single child and
// produces a typed leaf, with no retroactive enablement of higher-
// priority rules.
//
// Skeleton's walk_recursive descends into every container —
// Root / NamespaceBody / ClassBody / Block / ParenGroup / BracketGroup
// / ArgList / ParamList / … — so leaves get canon'd anywhere a child
// slot might hold a raw TokenX. This subsumes the work the old
// LeafConversionPhase (a dedicated TreeRewriter pass) used to do.
//
// `type_kw` is treated specially in compose_leaves_at_scope: it
// composes multi-keyword type sequences (`unsigned long long`) into
// a single BuiltinType, so a `keyword_id` pre-filter inside the
// switch dispatches directly without paying for the regular
// per-rule virtual accepts_first_kind / keyword_id checks.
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

// ===========================================================================
// Type / name composer rule set
// ===========================================================================
//
// Selected because each has internal guards that make it safe to
// fire at any container level (the rule itself defers in expression
// contexts) AND the produced shape matches what downstream stages
// expect.
//
// Composers NOT included — those stay in the main rule fixpoint:
//   - template-id-typed: needs `func_call` (expression-only) to
//     fire first for shapes like `bool_constant<__is_void(T)>`.
//     The dispatcher's priority semantics interleave them; skeleton
//     can't reproduce that.
//   - qualified-name: removal breaks reflection-splice tests
//     (template-arg deduction depends on dispatcher-ordered qname
//     formation).
//
// `template-param-list`, `access-spec`, `operator-name` are
// included as "punctuator-clutter clearers": their fold removes
// surrounding `>` / `:` / `operator <op>` token sequences that
// would otherwise trip pointer-type / reference-type's prev-context
// guards.
struct ComposerRules {
    RulePtr attribute_list;
    RulePtr grouped_declarator;
    RulePtr constrained_auto;
    RulePtr qualified_type_const;
    RulePtr qualified_name;
    RulePtr global_qualifier;
    RulePtr template_disambiguator;
    RulePtr typename_prefix;
    RulePtr member_pointer_type;
    RulePtr array_type;
    RulePtr pointer_type;
    RulePtr reference_type;
    RulePtr template_id_typed;
    RulePtr template_param_list;
    RulePtr access_spec;
    RulePtr operator_name;
    RulePtr elaborated_type_spec;
    RulePtr pack_expansion;
    RulePtr func_type_template_arg;
    RulePtr func_pointer_return_type;
    RulePtr func_pointer_type;
    RulePtr member_func_pointer_type;
    RulePtr array_return_declarator;
    RulePtr abstract_array_ptr_template_arg;
    RulePtr decltype_expr;
};

const ComposerRules& composer_rules() {
    static const ComposerRules r {
        make_attribute_list_rule(true),
        make_grouped_declarator_rule(),
        make_constrained_auto_rule(),
        make_qualified_type_const_rule(),
        make_qualified_name_rule(),
        make_global_qualifier_rule(),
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
        make_elaborated_type_spec_rule(),
        make_pack_expansion_rule(),
        make_func_type_template_arg_composer_rule(),
        make_func_pointer_return_type_rule(),
        make_func_pointer_type_composer_rule(),
        make_member_func_pointer_type_composer_rule(),
        make_array_return_declarator_rule(),
        make_abstract_array_ptr_template_arg_rule(),
        make_decltype_expr_rule(/*pending_operand=*/true),
    };
    return r;
}

}  // anonymous namespace

// ===========================================================================
// Leaf canonicalisation
// ===========================================================================

void compose_leaves_at_scope(Node& parent) {
    const auto& r = leaf_rules();
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        if (!parent.children[i]) continue;
        const NodeKind k = parent.children[i]->kind;
        switch (k) {
            case NodeKind::TokenKw: {
                // Pre-narrow via keyword_id: 4 candidate rules
                // (type_kw / this_expr / bool_lit / nullptr_lit)
                // become one inlined dispatch instead of 4 virtual
                // accepts_first_keyword_id calls inside try_apply_at.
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

// ===========================================================================
// Type / name composer pass
// ===========================================================================

namespace {

// The composer rules that `try_apply_at`'s `accepts_*` pre-filter lets a child try, a bit
// for each, as tables: `accepts_*` are pure functions of their argument, and the sweeps
// below ask of every child again after every fire.
class ComposerFilter {
public:
    ComposerFilter(const Rule* const* rules, std::size_t n) : rules_(rules, rules + n) {
        for (std::size_t r = 0; r < n; ++r) {
            const Rule& rule = *rules[r];
            const std::uint64_t bit = std::uint64_t(1) << r;
            for (std::size_t k = 0; k < kNodeKindSlots; ++k) {
                const NodeKind kind = static_cast<NodeKind>(k);
                if (rule.accepts_first_kind(kind)) first_[k] |= bit;
                if (rule.accepts_parent_kind(kind)) parent_[k] |= bit;
            }
            for (std::size_t id = 0; id < kIds; ++id) {
                if (rule.accepts_first_keyword_id(static_cast<KeywordId>(id))) keyword_[id] |= bit;
                if (rule.accepts_first_punct_id(static_cast<PunctuatorId>(id))) punct_[id] |= bit;
            }
        }
    }

    std::uint64_t in(NodeKind parent) const { return parent_[static_cast<std::size_t>(parent)]; }
    std::uint64_t of(const Node& c) const {
        std::uint64_t rules = first_[static_cast<std::size_t>(c.kind)];
        if (c.kind == NodeKind::TokenKw) {
            const std::size_t id = static_cast<std::size_t>(c.keyword_id);
            rules &= id < kIds ? keyword_[id]
                               : asked([&](const Rule& r) { return r.accepts_first_keyword_id(c.keyword_id); });
        }
        if (c.kind == NodeKind::TokenPunct) {
            const std::size_t id = static_cast<std::size_t>(c.punct_id);
            rules &= id < kIds ? punct_[id]
                               : asked([&](const Rule& r) { return r.accepts_first_punct_id(c.punct_id); });
        }
        return rules;
    }

private:
    static constexpr std::size_t kIds = 128;
    template <class Accepts> std::uint64_t asked(const Accepts& accepts) const {
        std::uint64_t rules = 0;
        for (std::size_t r = 0; r < rules_.size(); ++r)
            if (accepts(*rules_[r])) rules |= std::uint64_t(1) << r;
        return rules;
    }
    std::vector<const Rule*> rules_;
    std::array<std::uint64_t, kNodeKindSlots> first_{}, parent_{};
    std::array<std::uint64_t, kIds> keyword_{}, punct_{};
};

}  // namespace

void compose_types_at_scope(Node& parent) {
    const auto& cr = composer_rules();
    // Order matches spike_rules() priority block: template-param-
    // list, access-spec, operator-name FIRST (they clear
    // surrounding punctuator clutter — `template < ... >`,
    // `protected :`, `operator <op>` — that would otherwise block
    // pointer-type / reference-type's prev/name context guards).
    // Then the priority-ordered composer chain.
    const Rule* rules[] = {
        cr.attribute_list.get(),
        cr.template_param_list.get(),
        cr.access_spec.get(),
        cr.operator_name.get(),
        // `elaborated-type-spec` is another clutter clearer — strips
        // the redundant `(class|struct|union)` prefix on type-position
        // uses (`struct Tag x;` → `Tag x;`). Refuses to fire on
        // definition / forward-decl shapes (`{`, `;`, `:`, BaseSpec,
        // `final`) so class_decl_logic's territory stays intact. Only
        // fires in Root / NamespaceBody / Block / ClassBody — the
        // ParamList case is left to the main fixpoint since ParamList
        // doesn't exist yet during the skeleton pass.
        cr.elaborated_type_spec.get(),
        // `decltype ( … )` is a type whatever its operand: ahead of every
        // composer that wraps one (#2547).
        cr.decltype_expr.get(),
        // `constrained-auto` folds `Concept auto` into one type node
        // BEFORE the cv / ptr / ref composers run — all three key on
        // a type-shaped LEFT sibling, and an unfolded `C auto const&`
        // presents a bare NameRef there, so reference-type bails and
        // the parameter list never composes (#539). The restart-zero
        // loop covers the qualified / template-id spellings of the
        // concept name: `ns::C auto` and `C<int> auto` defer here on
        // the first sweep and fold once qualified-name /
        // template-id-typed have run.
        cr.constrained_auto.get(),
        cr.qualified_type_const.get(),
        cr.template_disambiguator.get(),
        cr.typename_prefix.get(),
        cr.qualified_name.get(),
        // `global-qualifier` strips a leading `::` so the cv / ptr /
        // ref composers see a bare type where the source wrote
        // `const ::S&` (#721). This is the rule's ONLY registration:
        // those composers run here and nowhere else, so a `::` still
        // in their way at the end of this pass is never cleared in
        // time for them. Placed after `qualified-name` so a separator
        // `::` folds with its head first; the restart-zero loop then
        // re-runs `qualified-type-const` over the stripped shape.
        cr.global_qualifier.get(),
        // CB-183.b — pack-expansion BEFORE template-id-typed so
        // `Base<Args...>` inside a class body folds during compose.
        // Without it, `Args ...` stays as separate siblings,
        // template-id-typed bails on the `...` TokenPunct, and
        // pointer-type misses its chance to claim
        // `Base<Args...>* p_;` as a member-pointer var-decl.
        cr.pack_expansion.get(),
        // #661 — a FUNCTION-TYPE template argument (`fn<int(int)>`,
        // `function<R(A...)>`) has to fold here, before
        // template-id-typed, or the TemplateId never commits during
        // the skeleton: its arg-shape loop sees `[BuiltinType,
        // ParenGroup]` — two nodes in one arg slot — and bails. The
        // main fixpoint then folds it far too late: qualified-type-
        // const / reference-type / pointer-type are EXCLUDED from that
        // fixpoint (they only ever run here), so by the time the
        // TemplateId exists nothing is left to attach the `const` or
        // claim the `&`, and `const fn<int(int)>& f` loses the whole
        // parameter. Sits after pack-expansion so `fn<R(A...)>` has
        // its `A ...` folded into the PackExpansion the param-paren
        // check needs.
        cr.func_type_template_arg.get(),
        // #1395 — the POINTER-to-function spelling of the same
        // argument (`S<int(*)(int)>`, `S<int(C::*)(int)>`) needs the
        // identical treatment for the identical reason: its arg slot
        // holds THREE nodes (`[BuiltinType, ParenGroup{*},
        // ParenGroup{params}]`), template-id-typed's arg-shape loop
        // bails, and the TemplateId never commits during the
        // skeleton — so `pointer-type` / `reference-type` /
        // `qualified-type-const`, which run HERE and nowhere else,
        // have nothing to attach their `*` / `&` / `const` to. The
        // main fixpoint then read `S<int(*)(int)>& s` as
        // `[…, >, UnaryOp(&, s)]` (unary-prefix sees a `>`, not an
        // Expr, to the left) and the whole declaration
        // `int g(S<int(*)(int)>& s) { … }` stayed loose tokens: the
        // overload was never declared at all. The legacy ABSTRACT
        // (name-less) composers key
        // on `(*)` / `(Cls::*)`, which is not a well-formed
        // expression in ANY context (`is_abstract_fn_ptr_declarator`,
        // func_pointer.cpp), so no expression reading competes for
        // the shape. The grouped composer now handles raw named and
        // abstract forms first, checking declaration boundaries and
        // expression controls before building a type. Legacy composers
        // and fixpoint rules retain shapes it cannot yet decide.
        cr.grouped_declarator.get(),
        cr.func_pointer_return_type.get(),
        cr.func_pointer_type.get(),
        cr.member_func_pointer_type.get(),
        // #1846 — `S<T(&)[N]>` / `S<int(*)[3]>`: the abstract pointer /
        // reference-to-array argument, before template-id-typed for the
        // #1395 reason above (func_pointer.cpp).
        cr.abstract_array_ptr_template_arg.get(),
        cr.template_id_typed.get(),
        // #1694 — `T (&f(params))[N]` / `T (*f(params))[N]`: a function
        // returning a reference / pointer to array. After the head type
        // is whole (qualified-type-const, template-id-typed above), and
        // before the expression rules of the main fixpoint fuse the
        // declarator group — see the rule (func_pointer.cpp).
        cr.array_return_declarator.get(),
        cr.member_pointer_type.get(),
        cr.pointer_type.get(),
        cr.reference_type.get(),
        cr.array_type.get(),
    };
    // Priority-first restart: after ANY fire, restart from rule 0.
    // Mirrors the rule-engine dispatcher's restart-zero semantics.
    // Load-bearing — restart-skip optimisations break composer
    // ordering on `const ref-type` and similar nested type
    // expressions (the inner type forms, then qualified-type-const
    // needs to wrap it BEFORE reference-type grabs the bare type).
    //
    // #1695 — every sweep starts on a DENSE child list. A firing (and
    // the leaf pass before us: `unsigned long` → one BuiltinType)
    // leaves tombstones, and some composers walk RAW indices —
    // `template_param_list_logic::try_match` reads `peek(p, k)` slot by
    // slot and declines on a dead one. In the main fixpoint that is a
    // one-pass delay (the step compacts, the rule retries); HERE it is
    // final: pointer-type / reference-type are skeleton-only, so when
    // `template<class T, unsigned long N> T* f(…)` keeps its `>` unfolded
    // through this loop, pointer-type sees `>` to its left, declines,
    // and nothing ever attaches the `*` again — the whole function
    // template stays loose tokens. The restart already rescans from
    // rule 0 after every fire, so compacting there costs no more than
    // the rescan does. There is no index to invalidate: every
    // committed fire is complete when `try_apply_at` returns.
    //
    // Only at the DECLARATION containers — Root / NamespaceBody /
    // ClassBody, the ones `walk_recursive` compacts before the decl
    // fold anyway, so their end state is unchanged and only the
    // composers in between see a dense list. A nested container
    // (ParenGroup, Block, …) keeps its tombstones until the main
    // fixpoint's step compaction, as before: compacting a parameter
    // ParenGroup here lets the skeleton's func-def fold claim
    // `(Args...)` with a bare PackExpansion child instead of the
    // `ParamDecl pack` param-list builds (std/functional's
    // `R operator()(Args...)`).
    const bool decl_container = parent.kind == NodeKind::Root
        || parent.kind == NodeKind::NamespaceBody
        || parent.kind == NodeKind::ClassBody;
    constexpr std::size_t n_rules = sizeof(rules) / sizeof(rules[0]);
    static_assert(n_rules <= 64, "a bit for each rule in ComposerFilter");
    static const ComposerFilter filter(rules, n_rules);
    const std::uint64_t in_parent = filter.in(parent.kind);
    struct Candidate {
        std::size_t at;
        std::uint64_t rules;
    };
    std::vector<Candidate> candidates;   // in the order of the children
    // A `;` ends a declaration, and no composer looks behind one: what fires in a stretch between two
    // of them changes no answer in another, so only that stretch is asked again. Asking the whole
    // container again was quadratic in its length, a fifth of the time of a program with <iostream>.
    ChildList& children = parent.children;
    const auto end_of_stretch = [&](std::size_t from) {
        while (from < children.size()
               && !(children[from] && children[from]->kind == NodeKind::TokenPunct
                    && children[from]->punct_id == PunctuatorId::Semicolon)) ++from;
        return std::min(from + 1, children.size());
    };
    std::size_t begin = 0;   // of the stretch; in a declaration container everything before it is dense
    std::size_t from = 0;    // where its children still stand
    while (from < children.size()) {
        std::size_t end = end_of_stretch(from);
        std::size_t live_end = end;
        bool restart;
        do {
            restart = false;
            live_end = end;
            if (decl_container) live_end = children.pack_range(begin, from, end);
            else begin = from;
            from = begin;
            candidates.clear();
            std::uint64_t any = 0;
            for (std::size_t i = begin; i < live_end; ++i) {
                const Node* c = children[i].get();
                const std::uint64_t rules_of_child = c ? filter.of(*c) & in_parent : 0;
                if (rules_of_child != 0) candidates.push_back({i, rules_of_child});
                any |= rules_of_child;
            }
            for (std::size_t r = 0; r < n_rules && !restart; ++r) {
                const std::uint64_t bit = std::uint64_t(1) << r;
                if (!(any & bit)) continue;
                for (const Candidate& c : candidates) {
                    if (!(c.rules & bit)) continue;
                    const std::size_t before = children.size();
                    if (!apply_and_commit_at(*rules[r], parent, c.at)) continue;
                    // A trailing node may have been inserted, and the `;` may be gone.
                    end = std::max(end + (children.size() - before), end_of_stretch(begin));
                    restart = true;
                    break;
                }
            }
        } while (restart);
        begin = live_end;
        from = end;
    }
    if (decl_container && children.tombstones() != 0) children.compact();
}

}  // namespace skel
