#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `::name` — strip a LEADING global-scope qualifier and hand the name
// through verbatim. Same treatment `typename-prefix` gives the
// `typename` disambiguator and `global-new-prefix` gives `::new`: the
// qualifier only constrains LOOKUP, and cpplet resolves names
// structurally, so the token has no representation downstream. Without
// this rule the `::` survives as a raw `TokenPunct` sibling, every
// composer that keys on a type-shaped left neighbour bails, and the
// whole declaration falls apart — `const ::S& r = s;` lost its
// declarator entirely and `r` was reported undeclared (#721).
//
// The TOKEN has no representation downstream, but the QUALIFIER does
// (#1242): the surviving name is stamped `is_global_qualified`, and
// the sites that turn a name into a `LookupRequest` re-root it at the
// global scope through `apply_global_qualifier` (lookup.h) — the
// resolver's NameRef and QualifiedName arms, `resolve_callee`
// (overload_calls.cpp, which also withholds ADL: [basic.lookup.argdep]/1
// excludes qualified names) and lowering's bare-name fallback
// (bind_callsites.cpp). `bind_capture_types.cpp`'s two closure-body
// rewriters read the same flag to leave a `::name` alone instead of
// routing it through the captured `__this` / the enclosing class.
// Before that, `::X` was indistinguishable from `X` and a member `X`
// shadowing a global `X` won where the source asked for the global
// one.
//
// The whole job is telling a LEADING `::` apart from a
// nested-name-specifier SEPARATOR (`A::b`), which `qualified-name`
// owns. Per the grammar the left operand of a separator can only be an
// identifier, a template-id, `decltype(…)`, or a reflection splice —
// never a keyword, never an operator punctuator. So the test is a
// negative one on the left neighbour, which also covers the states
// where that operand has not folded yet (a raw `TokenId`, an unclosed
// `<…>`'s `>`, `decltype`'s still-raw `ParenGroup`).
bool is_nested_name_head(const Node* prev) {
    if (!prev) return false;  // start of the container — nothing to qualify
    switch (prev->kind) {
        // Folded heads.
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
        case NodeKind::SpliceExpr:
        case NodeKind::DecltypeExpr:
        // Unfolded heads: a leaf identifier the leaf pass has not
        // canonicalised yet. The decltype operand group is checked at the
        // call site with its preceding keyword. A `BracketGroup` can
        // only be a subscript or an attribute,
        // neither of which may head a nested-name-specifier — it is
        // listed for symmetry with the closing-punctuator cases below,
        // where the cost of standing down is only a missed strip.
        case NodeKind::TokenId:
        case NodeKind::BracketGroup:
            return true;
        case NodeKind::TokenPunct:
            // An unfolded template-argument list's closer. `A<B>::C`
            // reaches this rule as `[NameRef, <, NameRef, >, ::, …]`
            // whenever `template-id-typed` has not run yet; treating
            // that `::` as a global qualifier would silently drop the
            // `A<B>` head.
            // Likewise `:]` — a reflection splicer at the head of a
            // nested-name-specifier (`[: ^^ns :]::Foo`). `splice-expr`
            // is registered well after this rule, so the head is still
            // a raw `[: … :]` token run when the `::` is first seen.
            return prev->punct_id == PunctuatorId::Greater
                || prev->punct_id == PunctuatorId::RightShift
                || prev->punct_id == PunctuatorId::RightSplice
                || prev->punct_id == PunctuatorId::ScopeResolution;
        default:
            return false;
    }
}

class GlobalQualifierRule : public Rule {
public:
    std::string_view name() const override { return "global-qualifier"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TokenPunct;
    }
    bool accepts_first_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::ScopeResolution;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* sep = peek(p, i);
        if (!is_punct(sep, PunctuatorId::ScopeResolution)) return {};
        const Node* rhs = peek(p, i, 1);
        // Only the name shapes `qualified-name` itself produces or
        // consumes. `::new` has its own rule (`global-new-prefix`),
        // and `:: *` is a pointer-to-member declarator that
        // `member-pointer-type` claims from the head side.
        if (!rhs
            || (rhs->kind != NodeKind::NameRef
                && rhs->kind != NodeKind::QualifiedName
                && rhs->kind != NodeKind::TemplateId)) {
            return {};
        }
        const Node* before = peek(p, i, -1);
        if (is_nested_name_head(before)) return {};
        // Only decltype's operand group can head a nested-name-specifier.
        // Other groups include C-style cast types: `(int)::f()` must
        // retain the global lookup stamp on its operand.
        if (before && before->kind == NodeKind::ParenGroup
            && is_kw(peek(p, i, -2), KeywordId::Decltype)) return {};

        // Replace the 2-slot `[::, name]` window with just the name,
        // STAMPED with the qualifier the window carried (#1242): the
        // token has no representation downstream, but "this name was
        // spelled `::name`" has to survive, or a member / local of the
        // same name wins the lookup the source explicitly sent to the
        // global namespace.
        const std::size_t sep_idx = index_alive_offset(p, i, 0);
        const std::size_t name_idx = index_alive_offset(p, i, 1);
        auto name_owned = std::move(p.children[name_idx]);
        name_owned->is_global_qualified = true;
        return {name_idx - sep_idx + 1, std::move(name_owned)};
    }
};

}  // namespace

RulePtr make_global_qualifier_rule() {
    return std::make_unique<GlobalQualifierRule>();
}
