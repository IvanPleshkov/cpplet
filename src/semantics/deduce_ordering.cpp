// Types of expressions and deduction: which of two templates is more specialized (`partial_order`).
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"

namespace deduce_internal {
namespace {

// Extract the parameter-type list and the set of template-type-param
// names from a TemplateDecl wrapping a FuncDef / FuncDecl. Returns
// false when the shape is not what we expect (non-template, class
// template, malformed). On success, `out_param_types` points into
// the source AST (lifetime = the TemplateDecl's).
bool extract_function_template_shape(
    const Node& template_decl,
    std::vector<const Node*>& out_param_types,
    std::unordered_set<std::string_view>& out_param_names,
    bool* out_trailing_pack = nullptr) {
    if (template_decl.kind != NodeKind::TemplateDecl) return false;
    if (template_decl.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return false;
    const Node& wrapped = *wrapped_p;
    if (params.kind != NodeKind::TemplateParamList) return false;
    // FuncDef / FuncDecl: ParamList at children[2] (after return type
    // and name). CtorDef / CtorDecl: ParamList at children[1] (no
    // return-type slot). Supporting the ctor shape lets
    // `is_more_specialized` partial-order overlapping member-template
    // ctors (CB-143).
    std::size_t pl_idx = SIZE_MAX;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 3) pl_idx = 2;
    } else if (wrapped.kind == NodeKind::CtorDef
               || wrapped.kind == NodeKind::CtorDecl) {
        if (wrapped.children.size() >= 2) pl_idx = 1;
    } else {
        return false;
    }
    if (pl_idx == SIZE_MAX) return false;
    const Node& param_list = *wrapped.children[pl_idx];
    if (param_list.kind != NodeKind::ParamList) return false;

    // Each kind of parameter is deduced ([temp.deduct.partial]/2): `f(X<N>)` takes `f(X<0>)`,
    // and `f(C<T>)` takes `f(X<T>)`.
    collect_deducible_param_names(params, out_param_names, nullptr);
    for (const auto& pd : param_list.children) {
        if (pd->kind != NodeKind::ParamDecl) continue;
        if (pd->children.empty()) continue;
        out_param_types.push_back(pd->children[0].get());
        // A function parameter pack is flagged on the ParamDecl
        // (`ParamDecl pack`), NOT wrapped in a PackExpansion node —
        // the type slot of `R... r` is a bare `(NameRef R)`. The
        // flag is lost once we drop to the type list, so hoist the
        // trailing one out for the caller (#238).
        if (out_trailing_pack) *out_trailing_pack = pd->is_pack;
    }
    return true;
}

// Top-level `ReferenceType` of a parameter type, looking through a cv
// wrapper. Null when the type is not a reference.
const Node* top_level_reference(const Node* n) {
    while (n && n->kind == NodeKind::QualifiedType
           && !n->children.empty() && n->children[0]) {
        n = n->children[0].get();
    }
    return (n && n->kind == NodeKind::ReferenceType) ? n : nullptr;
}

// Is this `ReferenceType` node an rvalue reference? Reads the
// discriminator the way `lower_type.cpp` does — an UNSTAMPED node
// answers "no". That is the conservative direction here: the one new
// rejection below fires only when a node is positively stamped `&&`,
// so a builder that forgets to stamp can never turn a call that
// resolves today into an ambiguity.
bool ref_is_rvalue(const Node* ref) {
    return ref && ref->punct_id == PunctuatorId::LogicalAnd;
}

// Can pattern-set B's parameter patterns match arg-set A's parameter
// types? I.e., treating A's template params as opaque (they're not in
// B's deducible names), does deduce_pattern succeed at every position?
//
// Returns true iff every position matched. Mappings are discarded —
// this is a yes/no question, not a deduction-with-output.
//
// `func_partial_order` selects between the TWO different orderings
// this one routine serves, which are not the same rule:
//
//  * class partial specialisation (`patterns_more_specialized`) wants
//    a STRUCTURAL match — `X<T&>` and `X<T&&>` are unrelated patterns
//    and `deduce_pattern`'s strict mode is right to reject the pair on
//    its `punct_id`;
//  * function template partial ordering ([temp.deduct.partial], used
//    by `is_more_specialized`) explicitly removes a top-level
//    reference from both sides first (/5) and then decides the
//    reference forms with a one-sided rule (/9).
//
// Applying the structural rule to functions is what left `f(T&)` vs
// `f(T&&)` mutually non-absorbing: no unique most-specialised
// template, so the picker left the call unresolved and the IR's
// name-based fallback ran whichever instance happened to exist (#895).
//
// `positions` receives the answer for each parameter before the packs, also
// after the first that does not match, and for two packs that stand opposite.
bool patterns_match(const std::vector<const Node*>& a_param_types,
                    const std::vector<const Node*>& b_param_types,
                    const std::unordered_set<std::string_view>& b_type_params, const target::TargetInfo& ti,
                    bool a_trailing_pack = false,
                    bool b_trailing_pack = false,
                    bool func_partial_order = false,
                    bool one_sided_ref_strip = false,
                    bool pack_elements_ranked = false,
                    std::vector<bool>* positions = nullptr) {
    // A trailing pack absorbs any number of surplus positions, so the
    // two lists may legitimately differ in length (`f(T)` vs
    // `f(T, R...)`). Only the fixed prefixes have to line up; the
    // pack pattern is then matched against every position it swallows.
    // Requiring equal sizes here made every variadic-vs-non-variadic
    // pair mutually non-absorbing, so the picker found no unique
    // winner and left the call unresolved (#238).
    const bool a_pack = a_trailing_pack
        || (!a_param_types.empty()
            && a_param_types.back()->kind == NodeKind::PackExpansion);
    const bool b_pack = b_trailing_pack
        || (!b_param_types.empty()
            && b_param_types.back()->kind == NodeKind::PackExpansion);
    const std::size_t a_fixed = a_param_types.size() - (a_pack ? 1 : 0);
    const std::size_t b_fixed = b_param_types.size() - (b_pack ? 1 : 0);
    // With a pack, B's fixed prefix still needs a fixed A position each — a
    // pack expands to synthesized unique types, which no single
    // non-pack pattern can stand in for. Without one A's pack has nothing
    // to bind to, and the fixed arities must match exactly.
    const bool lengths_match = b_pack ? b_fixed <= a_fixed : !a_pack && a_fixed == b_fixed;
    if (!lengths_match && !positions) return false;
    SubstitutionMap throwaway_mapping;
    std::vector<NodePtr> throwaway_storage;
    // A NESTED trailing pack (`D<A, P<Bs...>>` against `D<A, P<A, A>>`)
    // absorbs the rest of its argument list ([temp.deduct.type]/9) —
    // `deduce_pattern`'s TemplateId / FunctionType pack arms do exactly
    // that, but only when handed a pack map to fill. Without one the
    // arm was skipped, the arity check refused `P<Bs...>` vs `P<A, A>`,
    // the pair came out mutually non-absorbing and a program with an
    // unambiguously best partial specialisation got the PRIMARY
    // (c6f1p r6). Shared across the fixed positions like
    // `throwaway_mapping`, so a pack named twice must bind the same
    // list both times (CB-223's consistency check).
    SubstitutionPackMap throwaway_packs;
    const auto position_matches = [&](std::size_t i) {
        // Pass `strict_partial_spec=true`: partial ordering per
        // [temp.func.order]/4 treats template params from A as
        // unique synthesized concrete types, and deduces B's
        // params against them. A repeat-pattern position (e.g.
        // `f(T,T)`) requires the same A-type at both slots; that
        // consistency check lives in the "already mapped" branch
        // and only fires when strict mode is on. Without it,
        // `mismatch(I1,I1,I2,I2)` vs `mismatch(I1,I1,I2,P)` came
        // out mutually-absorbing and the picker bailed.
        const Node* bp = b_param_types[i];
        const Node* ap = a_param_types[i];
        // Pack-vs-pack position (`Ts*...` vs `Ts...`, #355 partial
        // ordering): deduce_pattern has no PackExpansion-vs-
        // PackExpansion case, so both directions failed and the
        // picker reported no unique winner. Compare the per-element
        // patterns instead.
        if (bp->kind == NodeKind::PackExpansion
            && ap->kind == NodeKind::PackExpansion
            && !bp->children.empty() && bp->children[0]
            && !ap->children.empty() && ap->children[0]) {
            bp = bp->children[0].get();
            ap = ap->children[0].get();
        }
        if (func_partial_order) {
            // [temp.deduct.partial]/5 and /9. `bp` is P, the type from
            // the PARAMETER template; `ap` is A, the type from the
            // ARGUMENT template — and this call answers "is A's
            // template at least as specialized as B's".
            //
            // /9's conclusion is phrased about the reverse relation
            // ("the parameter type is not considered to be at least as
            // specialized as the argument type"), so the instance of
            // the rule that this call must honour is the transposed
            // one: P lvalue-reference, A not → answer `false` here.
            // That is the whole asymmetry that makes `f(T&)` beat
            // `f(T&&)` for an lvalue argument, and it is one-sided by
            // construction — the reverse comparison sees P = `T&&`,
            // A = `X&` and does NOT trigger, so exactly one of the two
            // directions survives and the picker gets its unique
            // winner.
            const Node* p_ref = top_level_reference(bp);
            const Node* a_ref = top_level_reference(ap);
            if (p_ref && a_ref
                && !ref_is_rvalue(p_ref) && ref_is_rvalue(a_ref)) {
                return false;
            }
            // /5 — replace a reference by the type referred to. Scoped
            // to positions where BOTH sides are references, which is
            // all /9 needs and the only shape #895 is about. The
            // unrestricted form the standard writes would also make
            // `f(T)` vs `f(T&&)` mutually absorbing (correctly:
            // clang calls that pair ambiguous), but cpplet resolves it
            // today and turning a working call into a Placeholder to
            // gain a diagnosis nobody asked for is the wrong trade.
            // Gap, not a regression — recorded in #895.
            //
            // /7 — and top-level cv is dropped from both: `const T&` takes the
            // array of `T (&)[N]`. /9's cv leg, `const T&` before `T&`, is
            // `more_cv_qualified_references`' answer once the two absorb each
            // other.
            auto uncv = [](const Node* n) {
                while (n && n->kind == NodeKind::QualifiedType
                       && !n->children.empty() && n->children[0]) {
                    n = n->children[0].get();
                }
                return n;
            };
            if (p_ref && a_ref) {
                if (p_ref->children.empty() || a_ref->children.empty()
                    || !p_ref->children[0] || !a_ref->children[0]) {
                    return false;
                }
                bp = uncv(p_ref->children[0].get());
                ap = uncv(a_ref->children[0].get());
            } else if (one_sided_ref_strip && (p_ref || a_ref)) {
                // #1612 — /5 and /7 at a REFERENCE-vs-VALUE position
                // (`bg(C&)` vs `bg(IL<E>)`): the reference is replaced
                // by its referent and top-level cv is dropped from both
                // sides, so the by-value class pattern is compared with
                // the bare `C` it is more specialised than. Only the
                // second tier of `is_more_specialized` asks for this —
                // see the note there.
                auto referent = [&](const Node* ref) -> const Node* {
                    if (ref->children.empty() || !ref->children[0])
                        return nullptr;
                    return uncv(ref->children[0].get());
                };
                bp = p_ref ? referent(p_ref) : uncv(bp);
                ap = a_ref ? referent(a_ref) : uncv(ap);
                if (!bp || !ap) return false;
            } else if (!p_ref && !a_ref) {
                bp = uncv(bp);
                ap = uncv(ap);
            }
        }
        return deduce_pattern(*bp, *ap,
                              b_type_params, throwaway_mapping,
                              throwaway_storage, ti,
                              /*arg_is_lvalue=*/false,
                              /*strict_partial_spec=*/true,
                              /*under_reference=*/false,
                              &throwaway_packs);
    };
    bool prefix_matches = true;
    for (std::size_t i = 0; i < a_fixed && i < b_fixed; ++i) {
        const bool matches = position_matches(i);
        if (positions) positions->push_back(matches);
        else if (!matches) return false;
        prefix_matches = prefix_matches && matches;
    }
    if (!b_pack && lengths_match && prefix_matches) return true;
    const bool opposite_packs = positions && a_pack && b_pack && a_fixed == b_fixed;
    if (!opposite_packs && (!lengths_match || !prefix_matches)) return false;
    // B's trailing pack pattern must match every A position it
    // swallows: A's surplus fixed params, plus A's own pack pattern
    // when it has one. Each swallowed position gets a FRESH mapping —
    // a pack binds a different type per element, so the strict
    // consistency check must not carry over between them.
    // The per-element pattern is the PackExpansion's child when the
    // type is wrapped (`Ts*...` in a template-arg list), or the type
    // node itself when pack-ness came from the ParamDecl flag.
    auto pack_element = [](const Node* n) -> const Node* {
        if (n->kind != NodeKind::PackExpansion) return n;
        if (n->children.empty() || !n->children[0]) return nullptr;
        return n->children[0].get();
    };
    // [temp.deduct.partial]/5: before the comparison, a reference
    // parameter is replaced by the type it refers to and top-level cv
    // is dropped. Applied here (and not to the fixed positions, whose
    // reference shapes line up pairwise and are compared structurally)
    // because a pack element is matched against positions that have no
    // reason to share its reference-ness — `A&&...` absorbing the
    // plain `int` of `f(int, A&&...)` is the common case.
    auto strip = [](const Node* n) {
        while (n && (n->kind == NodeKind::ReferenceType
                     || n->kind == NodeKind::QualifiedType)
               && !n->children.empty() && n->children[0]) {
            n = n->children[0].get();
        }
        return n;
    };
    const Node* b_elem_p = strip(pack_element(b_param_types.back()));
    if (!b_elem_p) return false;
    const Node& b_elem = *b_elem_p;
    auto elem_matches = [&](const Node* a_elem) {
        a_elem = strip(a_elem);
        if (!a_elem) return false;
        SubstitutionMap elem_mapping;
        std::vector<NodePtr> elem_storage;
        SubstitutionPackMap elem_packs;
        return deduce_pattern(b_elem, *a_elem, b_type_params,
                              elem_mapping, elem_storage, ti,
                              /*arg_is_lvalue=*/false,
                              /*strict_partial_spec=*/true,
                              /*under_reference=*/false, &elem_packs);
    };
    for (std::size_t i = b_fixed; i < a_fixed; ++i) {
        if (!elem_matches(a_param_types[i])) return false;
    }
    if (a_pack) {
        const Node* a_elem_p = pack_element(a_param_types.back());
        if (!a_elem_p) return false;
        // /9 for the elements of two packs: `f(const T&...)` before `f(T&&...)`.
        const Node* const p_ref = top_level_reference(pack_element(b_param_types.back()));
        const Node* const a_ref = top_level_reference(a_elem_p);
        if (pack_elements_ranked && p_ref && a_ref && !ref_is_rvalue(p_ref) && ref_is_rvalue(a_ref))
            return false;
        const bool matches = elem_matches(a_elem_p);
        if (opposite_packs && pack_elements_ranked) positions->push_back(matches);
        if (!matches) return false;
    }
    return prefix_matches;
}

// Does this function template's parameter list carry a pack anywhere
// but in its LAST position? Such a pack is a non-deduced context
// ([temp.deduct.type]/5.7) and the trim below cannot say which
// parameters "have arguments", so a list shaped like that keeps the
// whole-list comparison.
bool has_non_trailing_pack(const Node& template_decl) {
    const Node* w = template_wrapped_decl(template_decl);
    if (!w) return false;
    const std::size_t pl_idx =
        (w->kind == NodeKind::CtorDef || w->kind == NodeKind::CtorDecl)
            ? 1 : 2;
    if (w->children.size() <= pl_idx || !w->children[pl_idx]) return false;
    const Node& pl = *w->children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return false;
    std::size_t last = SIZE_MAX;
    for (std::size_t i = 0; i < pl.children.size(); ++i) {
        const Node* pd = pl.children[i].get();
        if (pd && pd->kind == NodeKind::ParamDecl && !pd->children.empty())
            last = i;
    }
    for (std::size_t i = 0; i < pl.children.size(); ++i) {
        if (i == last) continue;
        const Node* pd = pl.children[i].get();
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->children.empty())
            continue;
        if (pd->is_pack) return true;
        const Node* t = pd->children[0].get();
        if (t && t->kind == NodeKind::PackExpansion) return true;
    }
    return false;
}

// [temp.deduct.partial]/3.1 / [temp.func.order]/3.1 — in the context
// of a function CALL, the types used for partial ordering are those of
// the function parameters FOR WHICH THE CALL HAS ARGUMENTS. A trailing
// parameter left to its default argument, and a trailing pack that
// receives no argument, take no part. Trims `params` in place to the
// first `call_args` positions:
//  * no pack: drop every position past `call_args`;
//  * a trailing pack with `call_args <= fixed`: drop the surplus fixed
//    positions AND the pack, clear `variadic`, and report that the
//    template had an unused pack (/11's input);
//  * a trailing pack that receives arguments (`call_args > fixed`):
//    unchanged — the pack absorbs the surplus in `patterns_match`.
void trim_to_call_args(std::vector<const Node*>& params, bool& variadic,
                       bool& had_unused_pack, std::size_t call_args) {
    const bool pack = variadic
        || (!params.empty() && params.back()->kind == NodeKind::PackExpansion);
    if (!pack) {
        if (params.size() > call_args) params.resize(call_args);
        return;
    }
    const std::size_t fixed = params.size() - 1;
    if (call_args > fixed) return;
    params.resize(call_args);
    variadic = false;
    had_unused_pack = true;
}

// The non-type parameters `pattern` names, in order of appearance: is the
// declared type a placeholder?
void collect_nttp_placeholders(const Node& n, const Node& params,
                               std::unordered_set<std::string_view>& seen,
                               std::vector<bool>& out) {
    if (n.kind == NodeKind::NameRef) {
        for (const auto& p : params.children) {
            if (p && p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty()
                && ast_helpers::template_param_name(*p) == n.text && seen.insert(n.text).second) {
                out.push_back(semantics::nttp_identity_of_param(*p)
                              == semantics::NttpIdentity::TypedValue);
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_nttp_placeholders(*c, params, seen, out);
    }
}

enum class PartialOrder { AMore, BMore, Equivalent, Unordered };

// The reference of a parameter, or of each element of a pack.
const Node* parameter_reference(const Node* n) {
    const bool pack = n && n->kind == NodeKind::PackExpansion && !n->children.empty();
    return top_level_reference(pack ? n->children[0].get() : n);
}

// The cv-qualifiers of what `ref` refers to.
unsigned referent_quals(const Node* ref) {
    unsigned q = 0;
    for (const Node* n = ref->children.empty() ? nullptr : ref->children[0].get();
         n && n->kind == NodeKind::QualifiedType && !n->children.empty(); n = n->children[0].get())
        q |= n->keyword_id == KeywordId::Const ? 1u : 2u;
    return q;
}

// [temp.deduct.partial]/9, a parameter whose deduction succeeds both ways (`both_ways`): the
// less cv-qualified reference is not at least as specialized. Is one of `a` such a parameter?
bool loses_a_parameter(const std::vector<const Node*>& a, const std::vector<const Node*>& b,
                       const std::vector<bool>& both_ways) {
    for (std::size_t i = 0; i < both_ways.size(); ++i) {
        const Node* const ar = both_ways[i] ? parameter_reference(a[i]) : nullptr;
        const Node* const br = parameter_reference(b[i]);
        if (!ar || !br || ref_is_rvalue(ar) != ref_is_rvalue(br)) continue;
        const unsigned aq = referent_quals(ar), bq = referent_quals(br);
        if (aq != bq && (aq & ~bq) == 0) return true;
    }
    return false;
}

// [temp.deduct.partial]/9 for two lists that absorb each other: where both have a reference,
// the referent of `a` has more cv-qualifiers at some position and fewer at none. A trailing
// pack is one position.
bool more_cv_qualified_references(const std::vector<const Node*>& a, const std::vector<const Node*>& b) {
    bool more = false;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        const Node* const ar = parameter_reference(a[i]);
        const Node* const br = parameter_reference(b[i]);
        if (!ar || !br) continue;
        const unsigned aq = referent_quals(ar), bq = referent_quals(br);
        if ((bq & ~aq) != 0) return false;
        more = more || aq != bq;
    }
    return more;
}

PartialOrder partial_order(const Node& a, const Node& b,
                           std::size_t call_args, const target::TargetInfo& ti, bool conversion = false,
                           bool pack_elements_ranked = true, bool whole_function_type = false) {
    std::vector<const Node*> a_params, b_params;
    std::unordered_set<std::string_view> a_tp, b_tp;
    bool a_var = false, b_var = false;
    if (!extract_function_template_shape(a, a_params, a_tp, &a_var)) {
        return PartialOrder::Unordered;
    }
    if (!extract_function_template_shape(b, b_params, b_tp, &b_var)) {
        return PartialOrder::Unordered;
    }
    if (conversion) {
        const Node* aw = template_wrapped_decl(a);
        const Node* bw = template_wrapped_decl(b);
        if (!aw || !bw || aw->children.empty() || bw->children.empty()
            || !aw->children[0] || !bw->children[0]) return PartialOrder::Unordered;
        // [temp.deduct.partial]/3.2: conversion templates are ordered on
        // their conversion types, using the same partial-order deduction.
        a_params = {aw->children[0].get()};
        b_params = {bw->children[0].get()};
        a_var = b_var = false;
    }
    std::vector<NodePtr> expanded;
    for (std::vector<const Node*>* const params : {&a_params, &b_params}) {
        if (!whole_function_type) break;
        auto type = std::make_unique<Node>();
        type->kind = NodeKind::FunctionType;
        type->children.push_back(deep_copy(*params->front()));
        type->children.push_back(std::make_unique<Node>());
        type->children.back()->kind = NodeKind::ParamList;
        *params = {type.get()};
        expanded.push_back(std::move(type));
    }
    const auto expand = [&](std::vector<const Node*>& params, const std::unordered_set<std::string_view>& own) {
        for (const Node*& p : params) {
            if (!p || !pattern_holds_alias_template(*p)) continue;
            NodePtr type = deep_copy(*p);
            expand_pattern_aliases(type, own);
            p = type.get();
            expanded.push_back(std::move(type));
        }
    };
    expand(a_params, a_tp);
    expand(b_params, b_tp);
    // B2 (#1855 H3) — order on the parameters the call supplies
    // arguments for, not the whole list: `f(T&&, int = 0)` vs `f(T*)`
    // called as `f(p)` compares `(T&&)` with `(T*)`, and the defaulted
    // `int` no longer makes the pair unordered. SIZE_MAX = no call
    // (address-of [over.over], a deduction from a target type): the
    // whole list, as before. A non-trailing pack on either side keeps
    // the whole-list path too.
    bool a_unused_pack = false, b_unused_pack = false;
    bool trimmed = false;
    if (call_args != SIZE_MAX
        && !has_non_trailing_pack(a) && !has_non_trailing_pack(b)) {
        const std::size_t a_n = a_params.size(), b_n = b_params.size();
        trim_to_call_args(a_params, a_var, a_unused_pack, call_args);
        trim_to_call_args(b_params, b_var, b_unused_pack, call_args);
        trimmed = a_params.size() != a_n || b_params.size() != b_n;
    }
    // A pair the whole-list comparison already ORDERS keeps that answer:
    // the trim exists to order the pairs a defaulted tail or an unused
    // pack left unordered (H3), not to re-decide ones that resolved
    // before.
    if (trimmed) {
        const PartialOrder whole = partial_order(a, b, SIZE_MAX, ti, false, pack_elements_ranked);
        if (whole == PartialOrder::AMore || whole == PartialOrder::BMore) {
            return whole;
        }
    }
    // [temp.deduct.partial]/11 — when each template is at least as
    // specialized as the other, the one whose trailing pack received no
    // argument loses to one that has no trailing pack at all. Defaulted
    // parameters get NO such rule: `f(T*, int = 0)` vs `f(T*, long = 0)`
    // stays unordered (g++ / clang: ambiguous).
    auto both_absorb_verdict = [&]() {
        // Where the ranking before this one could not compare the elements of a pack, `f(const T&...)`
        // beside `f(T&...)` stays equivalent: the argument may prefer the second.
        if (pack_elements_ranked || (!a_var && !b_var)) {
            if (more_cv_qualified_references(a_params, b_params)) return PartialOrder::AMore;
            if (more_cv_qualified_references(b_params, a_params)) return PartialOrder::BMore;
        }
        if (b_unused_pack && !a_unused_pack && !a_var) {
            return PartialOrder::AMore;
        }
        if (a_unused_pack && !b_unused_pack && !b_var) {
            return PartialOrder::BMore;
        }
        auto parameters = [](const Node& decl) -> const Node* {
            const Node* w = template_wrapped_decl(decl);
            for (std::size_t i = 0; w && i < w->children.size(); ++i) {
                if (w->children[i] && w->children[i]->kind == NodeKind::ParamList)
                    return w->children[i].get();
            }
            return nullptr;
        };
        const Node* ap = parameters(a);
        const Node* bp = parameters(b);
        if (ap && bp && !conversion) {
            if (nttp_types_more_specialized(*a.children[0], *ap, *b.children[0], *bp))
                return PartialOrder::AMore;
            if (nttp_types_more_specialized(*b.children[0], *bp, *a.children[0], *ap))
                return PartialOrder::BMore;
        }
        return PartialOrder::Equivalent;
    };
    // NOTE: no arity guard — `patterns_match` handles differing
    // lengths itself so a trailing pack can absorb surplus params
    // (`f(T)` vs `f(T, R...)`, #238).
    //
    // A is strictly more specialised than B iff B can absorb A (B's
    // patterns match A's parameter types treated as opaque), but A
    // cannot absorb B.
    //
    // refbind S2 — [temp.deduct.partial]/5 and /7 at EVERY position:
    // a reference is replaced by its referent and top-level cv is
    // dropped, also where only ONE side is a reference
    // (`one_sided_ref_strip`); /9 still decides a position where both
    // were references. Before, the first tier applied /5 only where
    // both sides were references (the #895 trade) and a second tier the
    // full rule only when the first found no relation, so `g(U)` vs
    // `g(U&&)` came out ORDERED — `U` deduces from `U&&` but not the
    // other way round — and a call g++ rejects as ambiguous picked
    // `g(U&&)`. Under the full rule the two absorb each other: the pair
    // is EQUIVALENT (and so are `f(T)` / `f(T&)`, `f(T)` / `f(const
    // T&)`), and only the rank vectors or a /11 pack can still decide.
    std::vector<bool> positions_of_a, positions_of_b;
    const bool b_absorbs_a = patterns_match(a_params, b_params, b_tp, ti,
                                            a_var, b_var,
                                            /*func_partial_order=*/true,
                                            /*one_sided_ref_strip=*/true,
                                            pack_elements_ranked, &positions_of_a);
    const bool a_absorbs_b = patterns_match(b_params, a_params, a_tp, ti,
                                            b_var, a_var,
                                            /*func_partial_order=*/true,
                                            /*one_sided_ref_strip=*/true,
                                            pack_elements_ranked, &positions_of_b);
    if (b_absorbs_a && a_absorbs_b) return both_absorb_verdict();
    // `f(T&, T&)` beside `f(const T&, const U&)`: neither. The first loses its first
    // parameter by /9 although the second takes no `T, T`.
    std::vector<bool> both_ways(std::min(positions_of_a.size(), positions_of_b.size()));
    for (std::size_t i = 0; i < both_ways.size(); ++i) both_ways[i] = positions_of_a[i] && positions_of_b[i];
    if (b_absorbs_a && !loses_a_parameter(a_params, b_params, both_ways)) return PartialOrder::AMore;
    if (a_absorbs_b && !loses_a_parameter(b_params, a_params, both_ways)) return PartialOrder::BMore;
    return PartialOrder::Unordered;
}

}  // namespace
}  // namespace deduce_internal

bool nttp_types_more_specialized(const Node& a_params, const Node& a_pattern,
                                 const Node& b_params, const Node& b_pattern) {
    std::vector<bool> a, b;
    std::unordered_set<std::string_view> a_seen, b_seen;
    collect_nttp_placeholders(a_pattern, a_params, a_seen, a);
    collect_nttp_placeholders(b_pattern, b_params, b_seen, b);
    if (a.size() != b.size()) return false;
    bool more = false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] && !b[i]) return false;
        more = more || (b[i] && !a[i]);
    }
    return more;
}

bool is_more_specialized(const Node& a, const Node& b,
                         const target::TargetInfo& ti, std::size_t call_args,
                         bool pack_elements_ranked) {
    return partial_order(a, b, call_args, ti, false, pack_elements_ranked) == PartialOrder::AMore;
}

bool partial_order_equivalent(const Node& a, const Node& b,
                              const target::TargetInfo& ti,
                              std::size_t call_args) {
    return partial_order(a, b, call_args, ti) == PartialOrder::Equivalent;
}

bool constraints_may_order(const Node& a, const Node& b) {
    std::vector<const Node*> a_params, b_params;
    std::unordered_set<std::string_view> a_names, b_names;
    if (!extract_function_template_shape(a, a_params, a_names, nullptr)
        || !extract_function_template_shape(b, b_params, b_names, nullptr)) return true;
    return a_params.size() == b_params.size() && a.children[0]->children.size() == b.children[0]->children.size();
}

bool conversion_template_more_specialized(const Node& a, const Node& b,
                                           const target::TargetInfo& ti, bool whole_function_type) {
    return partial_order(a, b, SIZE_MAX, ti, true, true, whole_function_type) == PartialOrder::AMore;
}

// Is a parameter of `a` alone, `U` in `<T*, U>`, where `b` has a type that is not deduced,
// `<T*, decltype(sizeof(T))>`, `<T*, typename T::t>`? No such type is `U` for every `U`.
static bool names_any_type_for_a_computed_one(const std::vector<const Node*>& a_args,
                                              const std::unordered_set<std::string_view>& a_type_params,
                                              const std::vector<const Node*>& b_args) {
    for (std::size_t i = 0; i < a_args.size() && i < b_args.size(); ++i) {
        const Node *const a = a_args[i], *const b = b_args[i];
        if (!a || !b || a->kind == NodeKind::PackExpansion || b->kind == NodeKind::PackExpansion) return false;
        if (a->kind == NodeKind::NameRef && a_type_params.count(a->text)
            && (b->kind == NodeKind::DecltypeExpr || b->kind == NodeKind::QualifiedName)) return true;
    }
    return false;
}

bool patterns_more_specialized(
    const std::vector<const Node*>& a_args,
    const std::unordered_set<std::string_view>& a_type_params,
    const std::vector<const Node*>& b_args,
    const std::unordered_set<std::string_view>& b_type_params, const target::TargetInfo& ti) {
    // No arity guard: `patterns_match` refuses unequal lists itself
    // unless a trailing pack absorbs the surplus, and that is exactly
    // the case the guard used to lose — `Q<A, B, Bs...>` vs
    // `Q<A, Bs...>` (3 vs 2 written arguments) came out unordered and
    // the pair's query got the primary.
    const bool b_absorbs_a = !names_any_type_for_a_computed_one(a_args, a_type_params, b_args)
        && patterns_match(a_args, b_args, b_type_params, ti);
    const bool a_absorbs_b = !names_any_type_for_a_computed_one(b_args, b_type_params, a_args)
        && patterns_match(b_args, a_args, a_type_params, ti);
    return b_absorbs_a && !a_absorbs_b;
}

bool patterns_equivalent(
    const std::vector<const Node*>& a_args,
    const std::unordered_set<std::string_view>& a_type_params,
    const std::vector<const Node*>& b_args,
    const std::unordered_set<std::string_view>& b_type_params, const target::TargetInfo& ti) {
    return !names_any_type_for_a_computed_one(a_args, a_type_params, b_args)
        && !names_any_type_for_a_computed_one(b_args, b_type_params, a_args)
        && patterns_match(a_args, b_args, b_type_params, ti)
        && patterns_match(b_args, a_args, a_type_params, ti);
}
