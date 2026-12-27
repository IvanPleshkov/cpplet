#include "semantics/deduce.h"
#include "semantics/bind_capture_types.h"

#include "semantics/adl.h"
#include "semantics/aggregate.h"
#include "semantics/canonical_name.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/builtin_operand_conversion.h"
#include "semantics/fold_constants.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/constraint.h"
#include "semantics/default_args.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/key_id.h"
#include "semantics/lookup.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/lower_coroutines.h"
#include "semantics/lower_lambdas.h"
#include "semantics/resolve_auto.h"
#include "semantics/resolver.h"
#include "semantics/scope_builder.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace {

// A concrete type copied from an outer specialization can have the same
// spelling as an inner template parameter. Its declaration identity wins
// over the spelling-based set used for unbound parameter patterns.
bool deducible_parameter_name(const Node& n,
        const std::unordered_set<std::string_view>& names) {
    return n.kind == NodeKind::NameRef && names.count(n.text)
        && (!n.resolved_decl || n.resolved_decl->kind == DeclKind::TemplateParam);
}

// #2031 — the ArgList of the member call whose callee `infer_type`'s
// MemberAccess arm is typing RIGHT NOW (set by the CallExpr arm for the
// duration of that one nested call, cleared for everything it reaches
// deeper). The arm has only the callee; without the arguments its
// by-cv pick answered the FIRST same-cv overload (`o.h("x")` with
// `S1 h(int); S2 h(S2);` typed as S1). With them, a set of several
// same-cv candidates is ranked by the one ranker instead.
thread_local const Node* t_member_call_args = nullptr;

void read_to_class(NodePtr& type, SymbolTable& st, const InstanceRegistry* registry);

// Defined beside `infer_operand_type`.
NodePtr answer_operand_decltype_leaf(const Node& t, SymbolTable& st, const Scope* scope,
                                     const InstanceRegistry* registry, int depth = 0);

// w118 (#2136) — the innermost open `UnevaluatedOperandScope`
// (deduce.h): the `decltype` operand `infer_type` is typing, if any.
thread_local const UnevaluatedOperandScope* t_unevaluated_operand = nullptr;

// w118 r4 (#2136) — set by `unevaluated_member_operator_type` for the
// member call it synthesises (`(a).operator@(b)`): the MemberAccess arm
// then ranks even a LONE member and answers nothing when no member is
// viable, instead of its single-candidate guess — the operator's
// candidate set is decided, not guessed ([over.match.oper]/3).
thread_local const Node* t_operator_member_call = nullptr;

// #2076 — the out-slot `member_access_field_decl` hands the MemberAccess
// arm of `infer_type` for ONE access: the arm writes the DATA MEMBER its
// class lookup found, so the receiver readers of overload.cpp
// (`expr_object_cv`, `receiver_value_category`) learn the cv / reference
// / `mutable` facts of an access whose member NameRef the resolver never
// pinned (`n.children` — a data member is not a call, nothing pins it)
// from the SAME lookup the access's type comes from, not a second one.
// Consumed on entry like `t_member_call_args`, so nothing nested sees it.
thread_local const Declaration** t_member_field_out = nullptr;

// #2868 — the `decltype` specifiers being answered right now, innermost
// first (one frame per open answer, on its stack): `infer_decltype_type`'s
// own operand node, and the WRITTEN return type of a function whose
// declared `decltype` return type `infer_type` answers through a copy.
struct DecltypeInProgress {
    const Node* node;
    const DecltypeInProgress* outer;
};
thread_local const DecltypeInProgress* t_decltype_in_progress = nullptr;
struct DecltypeInProgressScope {
    DecltypeInProgress frame;
    explicit DecltypeInProgressScope(const Node& n)
        : frame{&n, t_decltype_in_progress} {
        t_decltype_in_progress = &frame;
    }
    ~DecltypeInProgressScope() { t_decltype_in_progress = frame.outer; }
    DecltypeInProgressScope(const DecltypeInProgressScope&) = delete;
    DecltypeInProgressScope& operator=(const DecltypeInProgressScope&) = delete;
};

// Forwarding-reference deduction needs each argument's value category
// ([temp.deduct.call]/3: an lvalue argument makes `T&&` deduce `T = U&`).
// It reads `value_category::is_lvalue_expr_shape` DIRECTLY, as does
// overload.cpp's reference-binding tie-break — the two used to keep
// copies that drifted (#347), then kept identical one-line `is_lvalue_arg`
// wrappers over the shared predicate until #1052 D1 deleted both. See
// value_category.h for the rules and for why resolve_auto.cpp's
// narrower `decltype(auto)` classifier stays separate.

NodePtr make_builtin(KeywordId kw, const Node& loc_src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BuiltinType;
    n->keyword_id = kw;
    n->start_loc = loc_src.start_loc;
    n->end_loc = loc_src.end_loc;
    return n;
}

// `decltype(sizeof(...))` — the canonical underlying type of
// `std::size_t` (`<cstddef>` defines `using size_t =
// decltype(sizeof(0));`), the target's `size_type` (T2).
bool is_sizeof_decltype(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        && !n.children.empty() && n.children[0]
        && (n.children[0]->kind == NodeKind::SizeofExpr
            || n.children[0]->kind == NodeKind::SizeofType);
}

// The target's `size_t` spelled as a BuiltinType (T2, #2300: the
// `size_type` kind, `unsigned long` on LP64, `unsigned int` on ILP32) —
// the ONE node `size_t_type_node` builds, which overload.cpp's
// `size_t_builtin_node` builds too, so the two layers agree on what a
// `size_t`-typed expression converts like.
NodePtr make_size_t_builtin(const Node& loc_src, const target::TargetInfo& ti) {
    return semantics::size_t_type_node(loc_src,
                                       ti);
}

// #1049 A3 — the AS-REGISTERED receiver-key speller IS the engine.
//
// `infer_type`'s MemberAccess receiver lookup has to reproduce the
// several key shapes a class-template instance may be filed under
// (#405 — they differ by registration path and era). That used to be
// six copy-pasted lambdas, then ONE 240-line `spell_instance_key`
// that mirrored canonical_name.cpp's recursion leg for leg and drifted
// from it anyway: an 8-case BuiltinType switch that keyed `unsigned
// long` as `int`, no ArrayType leg, no `decltype`, no NTTP constant
// fold. It is now a six-line wrapper on `canonical::spell` under the
// `as_registered()` preset, and the knobs are that contract's data:
//
//   InstanceKeyStyle::full_head / full_args -> Contract::Path
//        Leaf     = both false (leaf everywhere)
//        LeafHead = full_head false, full_args true (only the key's
//                   OWN head truncates — `Pos::Head`)
//        Full     = both true
//   InstanceKeyStyle::strip_defaults        -> Contract::Defaults::Strip
//   allow_owner_prefix (#946)               -> `pos_takes_owner_prefix`
//        (off at `Pos::PathRest`), narrowed to a REAL class/enum decl
//        by `Contract::prefix_real_class_only`, which the preset sets:
//        an alias the peel cannot resolve (dependent, or a chase that
//        bottoms out) still reaches the prefix leg and must keep the
//        bare name the registry filed (the cb105 contract)
//   allow_ns_prefix (#989)                  -> `pos_takes_ns_prefix`
//        (`Pos::Arg` only)
//
// The entry position is `Pos::Head`: the node handed in IS the key's
// own head, which is exactly what the old `in_head = true` default
// meant, and what makes `Path::LeafHead` truncate the outer head while
// `Holder<std::vector<int>>` keeps its inner one whole.
//
// LANDMINE (#405 / a09d620): the CONTRACT, not the code, is what must
// not move — these keys match the as-registered spelling VERBATIM.
// (Its alias half, `Alias::PeelNone`, was retired 2026-09-05: an
// instance's alias resolves since C-1a/C-2, so the key spells the
// alias TARGET, which is what `materialize_one` files too.) Change
// the contract by changing the preset in canonical_name.cpp, never by
// re-hand-rolling a walk here.
using KeyPath = canonical::Contract::Path;

bool spell_instance_key(const Node& n, KeyPath path, bool strip_defaults,
                        std::string& out, const target::TargetInfo& ti) {
    return canonical::spell(n, canonical::as_registered(ti, path, strip_defaults),
                            out, canonical::Pos::Head);
}

// Extract a NameRef's owning declaration, used by infer_type when the
// expression is a variable / parameter / field reference.
const Declaration* lookup_name_decl(const Node& name_ref,
                                     SymbolTable& st,
                                     const Scope* scope) {
    if (name_ref.kind != NodeKind::NameRef) return nullptr;
    // The object `v<int>` of a variable template: no lookup from here finds a
    // name spelled so, `n::v<int>` lost its qualifier with the fold.
    if (name_ref.resolved_decl && name_ref.resolved_decl->kind == DeclKind::Variable
        && !name_ref.text.empty() && name_ref.text.back() == '>') return name_ref.resolved_decl;
    LookupRequest req;
    req.path = {name_ref.text};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    req.tu = name_ref.tu_index;
    // `[&] { return noexcept(x.m()); }`: the lambda has no capture of `x`.
    req.unevaluated_operand = t_unevaluated_operand != nullptr;
    apply_global_qualifier(st, name_ref, req);
    // #2612 — [basic.scope.pdecl]/1: the TYPE of `x` in `int r = x;
    // long x = 2;` is the outer `x`'s, not the later local's. The same
    // point-of-declaration predicate the resolver's phase-1 pin asks
    // (lookup.h `lookup_declared_before`), so the binding and the type
    // inferred for it agree; an unstamped node (tu_order 0) is plain
    // `lookup`.
    LookupResult res = lookup_declared_before(st, req, name_ref.tu_order);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    if (res.candidates.size() != 1)
        return single_ordinary_function(res.candidates, name_ref, st.target_info());
    return res.candidates.front();
}

}  // namespace

// Substitute written alias arguments into the target. Defaults use the
// shared filler, concrete packs use substitute(), and a deduction
// pattern's single pack passthrough retains its expansion shape.
static NodePtr expand_over_template_params(const Node& pattern,
                                           const Declaration& alias_decl,
                                           const Node& written) {
    if (pattern.kind != NodeKind::TemplateId
        || pattern.children.size() < 2 || !pattern.children[1]) {
        return nullptr;
    }
    const Node* tdn = alias_decl.template_decl_node;
    if (!tdn || tdn->kind != NodeKind::TemplateDecl
        || tdn->children.empty() || !tdn->children[0]
        || tdn->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node& params = *tdn->children[0];
    const Node& args = *pattern.children[1];
    // name → replacement (whole pattern-arg node). Pack params map
    // the PackExpansion arg wholesale.
    SubstitutionMap repl;
    SubstitutionPackMap packs;
    std::string_view pattern_pack;   // the pack given an expansion, and its arguments
    std::vector<const Node*> pattern_elements;
    std::vector<NodePtr> owned_defaults;
    std::size_t ai = 0;
    for (const auto& pp : params.children) {
        if (!pp) continue;
        const Node* name_node = nullptr;
        if (pp->kind == NodeKind::TemplateTypeParam
            && !pp->children.empty()) {
            name_node = pp->children[0].get();
        } else if (pp->kind == NodeKind::TemplateNonTypeParam
                   && pp->children.size() >= 2) {
            name_node = pp->children[1].get();
        }
        if (!name_node || name_node->kind != NodeKind::NameRef) {
            return nullptr;
        }
        if (pp->is_pack) {
            bool dependent_pack = false;
            for (std::size_t k = ai; k < args.children.size(); ++k) {
                if (args.children[k] && args.children[k]->kind == NodeKind::PackExpansion)
                    dependent_pack = true;
            }
            if (dependent_pack) {
                // `is<H, I...>`: an expansion among the arguments stays
                // one. Concrete arguments use the shared pack
                // substitution engine, including an empty pack.
                pattern_pack = name_node->text;
                for (std::size_t k = ai; k < args.children.size(); ++k)
                    if (args.children[k]) pattern_elements.push_back(args.children[k].get());
            } else {
                auto& bound = packs[name_node->text];
                for (std::size_t k = ai; k < args.children.size(); ++k)
                    bound.push_back(args.children[k].get());
            }
            ai = args.children.size();
            break;
        }
        if (ai < args.children.size()) {
            repl[name_node->text] = args.children[ai].get();
            ++ai;
        } else {
            const Node* dflt = ast_helpers::template_param_default(*pp);
            if (!dflt || !alias_decl.owning_scope) return nullptr;
            NodePtr filled = fill_default_arg(*dflt, repl, nullptr, pattern,
                                              target_of(*alias_decl.owning_scope));
            if (!filled) return nullptr;
            repl[name_node->text] = filled.get();
            owned_defaults.push_back(std::move(filled));
        }
    }
    if (ai < args.children.size()) return nullptr;
    if (!packs.empty()) {
        if (!alias_decl.owning_scope) return nullptr;
        NodePtr target = deep_copy(written);
        std::function<void(Node&)> mark = [&](Node& n) {
            if (n.kind == NodeKind::NameRef && (repl.count(n.text) || packs.count(n.text)))
                n.is_dependent = true;
            for (auto& c : n.children) if (c) mark(*c);
        };
        mark(*target);
        SubstitutionResult sub = substitute(*target, repl, packs,
                                            target_of(*alias_decl.owning_scope));
        return sub.ok ? std::move(sub.tree) : nullptr;
    }
    if (repl.empty() && pattern_pack.empty()) return nullptr;
    // Copy the alias target replacing referenced param names. `P...` over the
    // pack is `P` with each argument, and an argument that is an expansion
    // gives an expansion again. The pack named otherwise has to be another pack.
    const auto is_expansion = [](const Node& n) {   // `P...`, the parameter `P...` of a function type
        return (n.kind == NodeKind::PackExpansion || (n.kind == NodeKind::ParamDecl && n.is_pack))
            && !n.children.empty() && n.children[0];
    };
    const std::function<bool(const Node&)> names_pack = [&](const Node& n) {
        if (n.kind == NodeKind::NameRef) return n.text == pattern_pack;
        return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && !is_expansion(*c) && names_pack(*c);
        });
    };
    bool readable = true;
    const Node* element = nullptr;   // what the pack stands for inside `P`
    std::function<NodePtr(const Node&)> copy_subst =
        [&](const Node& n) -> NodePtr {
        if (n.kind == NodeKind::NameRef) {
            auto it = repl.find(n.text);
            if (it != repl.end() && it->second) {
                return deep_copy(*it->second);
            }
            if (!pattern_pack.empty() && n.text == pattern_pack) {
                const Node* const only = pattern_elements.size() == 1 && !pattern_elements[0]->children.empty()
                    ? pattern_elements[0]->children[0].get() : nullptr;
                if (element) return deep_copy(*element);
                if (only && only->kind == NodeKind::NameRef) return deep_copy(*only);
                readable = false;
            }
        }
        auto out = std::make_unique<Node>();
        out->kind = n.kind;
        out->start_loc = n.start_loc;
        out->end_loc = n.end_loc;
        out->keyword_id = n.keyword_id;
        out->punct_id = n.punct_id;
        out->text = n.text;
        out->int_value = n.int_value;
        out->type_modifiers = n.type_modifiers;
        out->is_pack = n.is_pack;
        out->resolved_decl = n.resolved_decl;
        for (const auto& c : n.children) {
            if (!c) { out->children.push_back(nullptr); continue; }
            if (!pattern_pack.empty() && is_expansion(*c) && names_pack(*c->children[0])) {
                const Node* const outer = element;
                for (const Node* given : pattern_elements) {
                    const bool again = is_expansion(*given);
                    element = again ? given->children[0].get() : given;
                    NodePtr one = copy_subst(*c->children[0]);
                    if (again || c->kind == NodeKind::ParamDecl) {
                        NodePtr whole = deep_copy(*c);
                        whole->is_pack = again && c->is_pack;
                        whole->children[0] = std::move(one);
                        one = std::move(whole);
                    }
                    out->children.push_back(std::move(one));
                }
                element = outer;
                continue;
            }
            out->children.push_back(copy_subst(*c));
        }
        return out;
    };
    NodePtr target = copy_subst(written);
    return readable ? std::move(target) : nullptr;
}

NodePtr expand_alias_template_pattern(const Node& pattern,
                                      const Declaration& alias_decl) {
    const Node* ad = alias_decl.ast_node;
    if (!ad || ad->kind != NodeKind::UsingAliasDecl
        || ad->children.size() < 2 || !ad->children[1]) {
        return nullptr;
    }
    return expand_over_template_params(pattern, alias_decl, *ad->children[1]);
}

// Declared in deduce.h.
const Declaration* alias_template_head_decl(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0]) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName && !head.children.empty()
               && head.children.back()) {
        d = head.resolved_decl ? head.resolved_decl
                               : head.children.back()->resolved_decl;
    }
    if (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl
        && d->template_decl_node) {
        return d;
    }
    return nullptr;
}

namespace {

// w59-r5 (#1515) — what a NAMED referent (a NameRef, a QualifiedName,
// or a TemplateId's head) is, read off its resolved declaration — the
// QualifiedName's own stamp, else its leaf's. `Alias` sets `*next` to
// the alias target (a non-template `using` / `typedef`); a class or
// enum is `NonReference`; everything else — unresolved, a template
// parameter, an alias template named without arguments — is Unknown.
enum class NamedReferent { NonReference, Alias, Unknown };

NamedReferent classify_named_referent(const Node& n, const Node** next) {
    const Declaration* d = n.resolved_decl;
    if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) {
        d = n.children.back()->resolved_decl;
    }
    if (!d || !d->ast_node) return NamedReferent::Unknown;
    const Node* decl = d->ast_node;
    if (decl->kind == NodeKind::TemplateDecl) {
        decl = template_wrapped_decl(*decl);
        if (!decl) return NamedReferent::Unknown;
    }
    if (decl->kind == NodeKind::ClassDecl
        || decl->kind == NodeKind::EnumDecl) {
        return NamedReferent::NonReference;
    }
    if (d->template_decl_node) return NamedReferent::Unknown;
    const Node* tgt = ast_helpers::alias_target_of(*decl);
    if (!tgt) return NamedReferent::Unknown;
    *next = tgt;
    return NamedReferent::Alias;
}

}  // namespace

// w59-r3/r4 (#1515) — THE reference-parameter classifier: what a
// parameter declared `X&&` IS after alias expansion and reference
// collapsing ([dcl.ref]/6: `&` + anything -> `&`, `&&` + `&&` -> `&&`).
// Alias templates ([temp.alias]/2: `Id<T>`, `LRef<T>`) and non-template
// aliases (`using OR = O&;`) in the referent are transparent, so
// `LRef<T>&&` with `using LRef = X&` is `T&` (an LVALUE reference) and
// `RRef<T>&&` with `using RRef = X&&` is `T&&`. The collapsed rvalue
// reference is a FORWARDING reference, [temp.deduct.call]/3, when its
// referent is a cv-unqualified template parameter of the template being
// deduced (`type_param_names` holds exactly that template's own
// parameters, so a member template's `T&&` over an ENCLOSING class's
// parameter is not one); `*fwd_param` then names that parameter's
// NameRef (possibly a node of `storage`). A shape the walk cannot read
// (an unstamped ReferenceType, a hop limit) answers Unknown — never
// "rvalue", so no caller refuses on a guess.
ReferenceParamKind classify_reference_param(
        const Node& p,
        const std::unordered_set<std::string_view>& type_param_names,
        std::vector<NodePtr>& storage, const Node** fwd_param) {
    if (fwd_param) *fwd_param = nullptr;
    if (p.kind != NodeKind::ReferenceType || p.children.empty()
        || !p.children[0]) {
        return ReferenceParamKind::NotReference;
    }
    if (p.punct_id == PunctuatorId::Amp) return ReferenceParamKind::LValue;
    if (p.punct_id != PunctuatorId::LogicalAnd) {
        return ReferenceParamKind::Unknown;
    }
    const Node* inner = p.children[0].get();
    bool cv = false;
    for (int hop = 0; inner && hop < 16; ++hop) {
        if (inner->kind == NodeKind::QualifiedType) {
            // cv on a referent; dropped if the referent is a reference
            // ([dcl.ref]/1), otherwise it makes `const T&&` non-forwarding.
            if (inner->children.empty() || !inner->children[0]) break;
            cv = true;
            inner = inner->children[0].get();
            continue;
        }
        if (inner->kind == NodeKind::ReferenceType) {
            if (inner->punct_id == PunctuatorId::Amp) {
                return ReferenceParamKind::LValue;
            }
            if (inner->punct_id != PunctuatorId::LogicalAnd
                || inner->children.empty() || !inner->children[0]) {
                return ReferenceParamKind::Unknown;
            }
            cv = false;  // `X&& &&`: the referent is X's own
            inner = inner->children[0].get();
            continue;
        }
        if (inner->kind == NodeKind::NameRef
            || inner->kind == NodeKind::QualifiedName) {
            if (deducible_parameter_name(*inner, type_param_names)) {
                if (cv) return ReferenceParamKind::RValue;
                if (fwd_param) *fwd_param = inner;
                return ReferenceParamKind::Forwarding;
            }
            // w59-r5: a qualified name (`N::LR`, `C::LR`) walks through
            // its resolved LEAF's declaration exactly as a plain name
            // does. RValue only when the declaration PROVES a
            // non-reference type (a class / enum); an alias is walked;
            // anything unresolved or dependent answers Unknown.
            switch (classify_named_referent(*inner, &inner)) {
                case NamedReferent::NonReference:
                    return ReferenceParamKind::RValue;
                case NamedReferent::Alias:
                    continue;
                case NamedReferent::Unknown:
                    return ReferenceParamKind::Unknown;
            }
            return ReferenceParamKind::Unknown;
        }
        if (inner->kind == NodeKind::TemplateId) {
            const Declaration* ad = alias_template_head_decl(*inner);
            if (!ad) {
                // A class template's specialisation is a class type;
                // an unresolved / dependent head proves nothing.
                const Node* head = inner->children.empty()
                                       ? nullptr : inner->children[0].get();
                const Node* ignored = nullptr;
                return (head
                        && classify_named_referent(*head, &ignored)
                               == NamedReferent::NonReference)
                           ? ReferenceParamKind::RValue
                           : ReferenceParamKind::Unknown;
            }
            NodePtr ex = expand_alias_template_pattern(*inner, *ad);
            if (!ex) return ReferenceParamKind::Unknown;
            inner = ex.get();
            storage.push_back(std::move(ex));
            continue;
        }
        // The type shapes that are never references.
        if (inner->kind == NodeKind::BuiltinType
            || inner->kind == NodeKind::PointerType
            || inner->kind == NodeKind::MemberPointerType
            || inner->kind == NodeKind::ArrayType
            || inner->kind == NodeKind::FunctionType) {
            return ReferenceParamKind::RValue;
        }
        // decltype(...), a pack, anything else: not proven.
        return ReferenceParamKind::Unknown;
    }
    return ReferenceParamKind::Unknown;
}

namespace {

// Bounded to a small step count to defend against malformed AST
// cycles. Template-aliases (`template<T> using foo = bar<T>;`) are
// expanded elsewhere via `scan_for_requests`; they're skipped here.
const Node* unwrap_alias_step(const Node* n) {
    if (!n) return n;
    if (n->kind != NodeKind::NameRef
        && n->kind != NodeKind::QualifiedName) return n;
    const Declaration* d = n->resolved_decl;
    if (!d || !d->ast_node) return n;
    const Node& decl = *d->ast_node;
    // `using X = Y;` — target type is children[1] (after the name).
    if (decl.kind == NodeKind::UsingAliasDecl) {
        if (decl.children.size() < 2) return n;
        const Node* target = decl.children[1].get();
        return target ? target : n;
    }
    // `typedef Y X;` — target type is children[0] (before the name).
    // Peeling classic typedefs (not just C++11 `using` aliases) lets a
    // typedef'd concrete param resolve to its underlying type during
    // deduction — needed so a `size_t`-typedef parameter matches an
    // `unsigned long` argument (CB-143).
    if (decl.kind == NodeKind::TypedefDecl) {
        if (decl.children.empty()) return n;
        const Node* target = decl.children[0].get();
        return target ? target : n;
    }
    return n;
}

const Node* unwrap_alias(const Node* n) {
    for (int i = 0; i < 8 && n; ++i) {
        const Node* next = unwrap_alias_step(n);
        if (next == n) return n;
        n = next;
    }
    return n;
}

// Normalise an operand's type for the [expr.arith.conv] ladder in
// `infer_type`: peel `using` / `typedef` chains, then resolve the one
// shape an alias chain can bottom out in that is NOT itself a type
// node — `decltype(sizeof …)`, which is how <cstddef> spells `size_t`
// (`using size_t = decltype(sizeof(0));`).
//
// #864: without the second step the ladder's `rank_of` saw a
// `DecltypeExpr`, answered -1, and `infer_type` returned NULL for
// every arithmetic expression built out of a `size_t` — so `i + 1`
// was untyped, `rank_args_vec` rejected `operator[](size_type)` as
// incompatible, `resolve_operator` never pinned `v[i + 1]`, and the
// enclosing `std::move(v[i + 1])` had no argument type to deduce
// from, lowering to `Placeholder "call target unresolved"`. The bare
// `v[i]` form dodged all of it because a NameRef arg ranks by name
// equality against the parameter without ever entering the ladder.
// `conversion_rank`'s own alias peel (overload.cpp
// `alias_target_type`) already answers `unsigned long` for this
// shape; this is the same verdict on the inference side.
void peel_arith_operand_type(NodePtr& t, const Node& loc_src, const target::TargetInfo& ti) {
    if (!t) return;
    // #1041 — the usual arithmetic conversions act on PRVALUES: the
    // lvalue-to-rvalue conversion ([conv.lval]/2) drops the reference
    // and the TOP-LEVEL cv-qualifiers before [expr.arith.conv] runs,
    // so `const std::size_t k` is an `unsigned long` operand. Without
    // this peel `arith_operand_kind` saw a `QualifiedType` / `ReferenceType`
    // node, answered -1, and the whole BinaryOp came back UNTYPED —
    // `v[i + k]` then ranked identically against both `operator[]`
    // overloads, `resolve_operator` pinned neither, and the enclosing
    // `std::min(x, v[i + k])` had no second argument type to deduce
    // from and lowered to `Placeholder "call target unresolved"`.
    // The bare `v[k]` form dodged it because a NameRef argument ranks
    // by conversion_rank, which peels cv itself.
    //
    // The peel alternates with the alias unwrap and is bounded: an
    // alias can expand to a cv-qualified type, and `unwrap_alias` only
    // fires on a NameRef / QualifiedName at the TOP of the type, so
    // `const size_type&` hides its alias behind two wrappers.
    const Node* v = t.get();
    for (int i = 0; i < 16 && v; ++i) {
        if (const Node* u = unwrap_alias(v); u && u != v) {
            v = u;
            continue;
        }
        if ((v->kind == NodeKind::ReferenceType
             || v->kind == NodeKind::QualifiedType)
            && !v->children.empty() && v->children[0]) {
            v = v->children[0].get();
            continue;
        }
        break;
    }
    if (!v) return;
    if (v != t.get()) t = deep_copy(*v);
    if (is_sizeof_decltype(*t)) t = make_size_t_builtin(loc_src, ti);
}

// c6f7 — the alias-TEMPLATE half of the operand normaliser above, which
// needs the SymbolTable `peel_arith_operand_type` does not have. Hoisted
// from `infer_type`'s conditional-operator arm (where it reduced
// `remove_reference_t<unique_ptr<…>&>` to the class it names) so the
// BinaryOp ladder runs the SAME reduction on its operands:
// `try_reduce_alias_template_id` is the reduction the registry key and
// `lower_type` already run, bounded at 8 hops, re-peeled after each hop
// because the alias target may itself be a reference / cv-qualified /
// another alias. A decltype alias uses the same type-inference authority;
// leaving it opaque loses nullptr_t in comma and conditional expressions.
void reduce_arith_operand_aliases(NodePtr& ty, SymbolTable& st,
                                     const Node& loc_src) {
    for (int i = 0; i < 8; ++i) {
        if (!ty) break;
        // A member alias can arrive without a leaf pin, e.g. the
        // allocator_traits alias underlying vector::iterator. The
        // inferred-type walker resolves that qualified name through
        // its owning class, just as it does for auto variables.
        if (ty->kind == NodeKind::QualifiedName) {
            const Node* before = ty.get();
            reduce_inferred_alias_ids(ty, st);
            if (ty.get() == before) break;
            peel_arith_operand_type(ty, loc_src, st.target_info());
            continue;
        }
        NodePtr reduced;
        if (ty->kind == NodeKind::TemplateId) {
            reduced = try_reduce_alias_template_id(*ty, st);
        } else if (ty->kind == NodeKind::DecltypeExpr) {
            reduced = infer_decltype_type(*ty, st, nullptr);
        }
        if (!reduced) break;
        ty = std::move(reduced);
        peel_arith_operand_type(ty, loc_src, st.target_info());
    }
}

// ---- the [expr.arith.conv] ladder, shared by every operator that
// ---- performs the usual arithmetic conversions
//
// T2 (#2300) — over KINDS: an operand type is read through the ONE
// mapping (`int_kind_of` / `float_kind_of`, builtin_kinds.h) and the
// integer half is the ONE [conv.prom] + [expr.arith.conv]/1.5 rule
// (`promoted_int_kind`, `usual_arithmetic_int_kind`), whose "the signed
// type can represent every value of the unsigned one" leg is the
// target's WIDTH comparison — `long + unsigned int` is `long` on LP64 and
// `unsigned long` on ILP32. Before T2 this was a keyword-ordinal ladder
// that answered that leg as "the higher rank wins" (true on LP64 only)
// and declined every character type (`L'a' + 1` was untyped).
//
// These used to be lambdas inside `infer_type`'s BinaryOp / UnaryOp
// case. They are at file scope since #898, when the CONDITIONAL operator
// turned out to need the very same conversions on its two arms
// ([expr.cond]/7) — one rule, so a fix here reaches every operator that
// uses it at once.
struct ArithOperandKind {
    bool is_float = false;
    target::IntKind ik = target::IntKind::Int;
    target::FloatKind fk = target::FloatKind::Double;
};

// The arithmetic kind of a (peeled) operand type, or nullopt when the
// ladder does not apply: not an arithmetic BuiltinType (`void`, a class).
std::optional<ArithOperandKind> arith_operand_kind(const Node& t, const target::TargetInfo& ti) {
    if (const std::optional<target::IntKind> k = semantics::int_kind_of(t)) {
        ArithOperandKind a;
        a.ik = *k;
        return a;
    }
    if (t.kind == NodeKind::BuiltinType) {
        // every floating kind, the extended ones included (#2300 T6 S4):
        // the ranks are `usual_arithmetic_float_kind`'s
        if (const std::optional<target::FloatKind> f = semantics::float_kind_of(
                t, ti)) {
            ArithOperandKind a;
            a.is_float = true;
            a.fk = *f;
            return a;
        }
    }
    return std::nullopt;
}

// The PROMOTED type of one arithmetic operand ([conv.prom] for an
// integer kind; a floating one is unchanged), as a fresh node.
NodePtr promoted_arith_type(const ArithOperandKind& a, const Node& loc_src, const target::TargetInfo& ti) {
    if (a.is_float) return semantics::float_kind_type_node(a.fk, loc_src);
    return semantics::int_kind_type_node(
        semantics::promoted_int_kind(a.ik, ti),
        loc_src);
}

// The composite type of two operands under the usual arithmetic
// conversions, spelled as a fresh `BuiltinType` node. Null when the ladder
// does not apply (either operand is not a fundamental arithmetic type).
//
// `l` / `r` must already have been through `peel_arith_operand_type`.
NodePtr usual_arith_result_type(const Node& l, const Node& r,
                                const Node& loc_src, const target::TargetInfo& ti) {
    const std::optional<ArithOperandKind> a = arith_operand_kind(l, ti);
    const std::optional<ArithOperandKind> b = arith_operand_kind(r, ti);
    if (!a || !b) return nullptr;
    if (a->is_float || b->is_float) {
        // [expr.arith.conv]/1.2-1.4: the floating operand of greater
        // rank; an integer operand converts to the floating one.
        // Two floating operands: THE floating ladder
        // (`usual_arithmetic_float_kind`: [conv.rank]/2 with the extended
        // kinds — the one the IR and the executor use); null where the
        // ranks are unordered, as the IR refuses them.
        if (a->is_float && b->is_float) {
            const std::optional<target::FloatKind> k =
                semantics::usual_arithmetic_float_kind(a->fk, b->fk, ti);
            if (!k) return nullptr;
            return semantics::float_kind_type_node(*k, loc_src);
        }
        return semantics::float_kind_type_node(a->is_float ? a->fk : b->fk,
                                               loc_src);
    }
    return semantics::int_kind_type_node(
        semantics::usual_arithmetic_int_kind(a->ik, b->ik,
                                             ti),
        loc_src);
}

// The EnumDecl a type node names through its own pin (`E`) or the last
// component of a qualified name (`N::E`), else null. One predicate for
// "does this type name an enumeration" across infer_type's arms (#1052):
// operand promotion, the enum target of a conversion and the reversed
// built-in subscript (#2761) all ask it.
const Node* enum_decl_named_by_type(const Node* n) {
    if (!n) return nullptr;
    const Declaration* d = n->resolved_decl;
    if (!d && n->kind == NodeKind::QualifiedName
        && !n->children.empty() && n->children.back()) {
        d = n->children.back()->resolved_decl;
    }
    if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
        return d->ast_node;
    }
    return nullptr;
}

// [expr.arith.conv]/1 + [conv.prom]/3-4 — an operand of UNSCOPED
// enumeration type undergoes the integral promotions before the usual
// arithmetic conversions run. `arith_operand_kind` knows only BuiltinTypes,
// so before this every `K + 2` over an enumerator came back UNTYPED —
// and with it the `auto` return of any function or lambda returning one
// (#1606: `[] { return K + z; }` inside a class, template or not). The
// type it promotes from is `enum_promotion_type`'s (fold_constants.h) —
// the SAME answer the IR's enumeration type promotes by (its
// `enum_promotion` decoration, #2300 T3): the written enum-base (an alias
// base peeled by `peel_arith_operand_type`, so `: u64` is `unsigned long
// long` and `: short` then promotes to `int` in the ladder), or for no
// fixed type the first of int / unsigned / long holding every value of
// the range — not the storage type, which is the ABI's (#2314); an enum whose
// values do not fold stays UNTYPED (loud), never a guessed `int`. The
// operand EXPRESSION is read too: a name pinned to an enumerator names
// its EnumDecl even where the inferred type is missing (before #1648 an
// unnamed enum had no name `type_slot_of_enumerator` could spell; the
// parser now mints one, so this is the fallback, not the only route). A scoped enum (`enum class`) does not promote — its
// arithmetic is ill-formed — and keeps the ladder's null.
//
//
// `unscoped_enum_of_operand` answers which enumeration that is (its
// EnumDecl, or null) for an operand of type `t` (possibly null) and
// expression `e`; `promote_unscoped_enum_operand` replaces `t` by the
// promoted type.
const Node* unscoped_enum_of_operand(const Node* t, const Node& e) {
    auto enum_of_type = [](const Node* n) -> const Node* {
        return enum_decl_named_by_type(n);
    };
    const Node* ed = t ? enum_of_type(t) : nullptr;
    if (!ed && (e.kind == NodeKind::NameRef
                || e.kind == NodeKind::QualifiedName)) {
        const Declaration* d = e.resolved_decl;
        if (!d && e.kind == NodeKind::QualifiedName
            && !e.children.empty() && e.children.back()) {
            d = e.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Enumerator && d->enum_decl_node
            && d->enum_decl_node->kind == NodeKind::EnumDecl) {
            // Only when the type is missing or IS that enum: a pin to
            // an enumerator whose inferred type is something else is
            // not this rule's to override.
            if (!t || enum_of_type(t) == d->enum_decl_node) {
                ed = d->enum_decl_node;
            }
        }
    }
    if (!ed) return nullptr;
    if (ed->keyword_id == KeywordId::Class
        || ed->keyword_id == KeywordId::Struct) {
        return nullptr;
    }
    return ed;
}

void promote_unscoped_enum_operand(NodePtr& t, const Node& e,
                                   const Node& loc_src, const target::TargetInfo& ti) {
    const Node* ed = unscoped_enum_of_operand(t.get(), e);
    if (!ed) return;
    // [conv.prom]/3-4 — the type the enumeration promotes FROM: by its
    // value range when it has no fixed type (NOT its storage type, which
    // is the ABI's — `enum { a = 1 }` is stored in `unsigned int` and
    // promotes to `int`, #2314), its fixed type otherwise.
    NodePtr storage;
    const Node* under = semantics::enum_promotion_type(*ed, storage, ti);
    if (!under) return;   // values do not fold: no guess, the ladder declines
    NodePtr u = deep_copy(*under);
    peel_arith_operand_type(u, loc_src, ti);
    if (!u || !arith_operand_kind(*u, ti)) return;
    t = std::move(u);
}

// [conv.prom]/5 — an operand that NAMES a bit-field (`s.x`, `p->x`, an
// implicit-`this` member `x`, cv / parens peeled by the caller) promotes
// by its WIDTH, not by its declared type: to `int` if `int` holds every
// value of the field, else `unsigned int` if that does, else not at all
// (`promoted_bit_field_kind`, the ONE rule — T2, #2300). So `unsigned x :
// 3` is an `int` in arithmetic, where its declared `unsigned` made the
// ladder answer `unsigned` (g++: int). `t` is the operand's inferred,
// already-peeled type; it is replaced only for an integer kind (a
// bit-field of enumeration type promotes as its type does, /5 last
// sentence) whose width folds. Every other operand is left alone.
void promote_bit_field_operand(NodePtr& t, const Node& e, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry) {
    if (!t) return;
    const Node* x = &e;
    while (x && x->kind == NodeKind::ParenExpr && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return;
    const Declaration* d = nullptr;
    if (x->kind == NodeKind::MemberAccess) {
        d = member_access_field_decl(*x, st, scope, registry);
    } else if (x->kind == NodeKind::NameRef) {
        d = x->resolved_decl;
    } else if (x->kind == NodeKind::QualifiedName && !x->children.empty()
               && x->children.back()) {
        d = x->resolved_decl ? x->resolved_decl
                             : x->children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Variable || !d->ast_node
        || d->ast_node->kind != NodeKind::BitFieldDecl) {
        return;
    }
    const Node& bf = *d->ast_node;   // (Type, Name, Width)
    if (bf.children.size() < 3 || !bf.children[1] || !bf.children[2]
        || bf.children[1]->kind != NodeKind::NameRef) {
        return;
    }
    const std::optional<std::int64_t> w = semantics::nttp_value(*bf.children[2], st.target_info());
    if (!w || *w <= 0) return;
    const std::optional<target::IntKind> k = semantics::int_kind_of(*t);
    if (!k) return;
    if (const std::optional<target::IntKind> p = semantics::promoted_bit_field_kind(
            *k, static_cast<unsigned>(*w), st.target_info())) {
        t = semantics::int_kind_type_node(*p, e);
    }
}

// For a Declaration that's a Variable / Parameter / Field, the AST
// shape is one of:
//   VarDecl(Type, Name, …)
//   ParamDecl(Type, Name)
//   FieldDecl(Type, Name) — not yet a distinct kind, falls into VarDecl
// The type slot is children[0] of the decl's ast_node.
const Node* type_slot_of(const Declaration& d) {
    // Synthesised type takes precedence — used by structured-binding
    // names that don't have a VarDecl-shaped ast_node.
    if (d.synthesized_type) return d.synthesized_type.get();
    if (!d.ast_node) return nullptr;
    const Node& n = *d.ast_node;
    // A BIT-FIELD has its declared type too ([class.bit]/1, [expr.ref]:
    // `s.x` of `unsigned x : 3` is an `unsigned int` lvalue) — its WIDTH
    // only matters to the promotion (`promote_bit_field_operand`).
    if (n.kind == NodeKind::VarDecl
        || n.kind == NodeKind::ParamDecl
        || n.kind == NodeKind::FieldDecl
        || n.kind == NodeKind::BitFieldDecl
        // A non-type template parameter has a declared type even while
        // its value is dependent. auto x = N can deduce that type now.
        || n.kind == NodeKind::TemplateNonTypeParam) {
        if (!n.children.empty()) return n.children[0].get();
    }
    return nullptr;
}

// A type slot that is still the bare `auto` placeholder — no
// wrapper chain. Deliberately narrower than resolve_auto.cpp's
// `contains_auto_anchor`: the wrapper variants (`auto&`, `const
// auto`, `auto*`) need that pass's splice/peel rules, so we leave
// them alone here.
bool is_bare_auto_slot(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// #1453 — true when a type tree spells the `auto` placeholder
// ANYWHERE inside it, wrappers and template arguments alike. Such a
// tree is a NON-ANSWER, never a type: it means some entity the
// inference read has not been deduced on this hop. `infer_type` must
// not bake one into a COMPOSITE it synthesises (`initializer_list<E>`
// below), because the composite is no longer an `auto` anchor and
// resolve_auto.cpp's #577 refusal — which walks the anchor chain
// only — can never see the placeholder again.
bool type_spells_auto_placeholder(const Node& t) {
    if (is_bare_auto_slot(t)) return true;
    for (const auto& c : t.children) {
        if (c && type_spells_auto_placeholder(*c)) return true;
    }
    return false;
}

// ---- #731 part 2: structural receiver -> instance matching ---------
//
// String-key reconstruction (spell_instance_key above, and
// overload.cpp's fill-defaults retry) fundamentally cannot reach an
// instance whose key contains SUBSTITUTED defaults: `vector<
// unique_ptr<Leaf>>` registers as `vector<unique_ptr<Leaf,
// default_delete<Leaf>>, allocator<unique_ptr<Leaf,
// default_delete<Leaf>>>>` — the defaults are dependent
// (`allocator<T>`), so completing them requires the instantiator's
// build_mapping, not a spelling table. These helpers instead compare
// the receiver's WRITTEN TemplateId against each registry entry's
// pinned `specialization_args` tree, arg by arg, treating trailing
// registered args the written form omitted as defaults.

// Single-name Ordinary lookup used to re-resolve NameRefs inside
// resolved_decl-less copies (deep_copy drops `resolved_decl` by the
// #472 payload contract).
// `name_node`, when given, is the very node the name was read off, and
// the request asks #1242's helper about it: a `::A` must be looked up
// in the GLOBAL namespace, not from `scope` (#1279). Every caller here
// has that node in hand, so the parameter is passed, not defaulted, at
// the sites that resolve a written type name.
const Declaration* lookup_single_decl(std::string_view name,
                                      SymbolTable& st,
                                      const Scope* scope,
                                      const Node* name_node = nullptr) {
    LookupRequest r;
    r.path = {name};
    r.from_scope = const_cast<Scope*>(scope);
    r.kind = LookupKind::Ordinary;
    if (name_node) apply_global_qualifier(st, *name_node, r);   // #1279
    LookupResult res = lookup_declared_before(
        st, r, name_node ? name_node->tu_order : 0);   // #2612
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d) return d;
    }
    return nullptr;
}

const Declaration* resolve_class_decl_for_type(
        const Node* t, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry);
// `cv_out` (optional): the const / volatile peeled BELOW the last
// reference on the way down — the cv of the object an array result
// designates ([basic.type.qualifier]/3: an array's cv is its elements').
struct StrippedCv { bool is_const = false; bool is_volatile = false; };
const Node* strip_wrappers_and_aliases(const Node* t, SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry,
                                       StrippedCv* cv_out = nullptr);
const Scope* class_scope_of(const Declaration& d);
const Node* tid_head_leaf(const Node& head);
const Declaration* peel_alias_decl_to_class(
        const Declaration* d, SymbolTable& st,
        const InstanceRegistry* registry);

// The target of the alias `name` of the class `cls`, or of its bases.
const Node* member_alias_in_class(const Declaration& cls, const Node& name, SymbolTable& st) {
    if (!cls.introduced_scope || scope_inside_template(cls.introduced_scope)) return nullptr;
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = cls.introduced_scope;
    req.kind = LookupKind::Ordinary;
    req.tu = name.tu_index;
    const LookupResult found = lookup(st, req);
    if (found.candidates.size() != 1 || found.is_ambiguous) return nullptr;
    const Declaration* d = found.candidates[0];
    return d && !d->is_template && d->ast_node && d->owning_scope
            && d->owning_scope->kind == ScopeKind::Class
        ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
}

// The class that `name`, bound to `pin` or found from `from`, stands for, one a `decltype` computes too
// (`using R = decltype(f());`).
const Declaration* class_of_named_type(const Node& name, const Declaration& pin, SymbolTable& st, const Scope* from,
                                       const InstanceRegistry* registry) {
    if (const Declaration* const cls = resolve_class_decl_for_type(&name, st, from, registry)) return cls;
    const Node* const named = peel_type_alias_chain(&name, st, from, registry);
    const NodePtr denoted = named && named->kind == NodeKind::DecltypeExpr
        ? infer_decltype_type(*named, st, pin.owning_scope, registry) : nullptr;
    return denoted && denoted->kind != NodeKind::ReferenceType
        ? resolve_class_decl_for_type(denoted.get(), st, pin.owning_scope, registry) : nullptr;
}

// `V::t` where a class `A` has taken the place of `V`: what the alias `t` of
// `A`, or of a base, stands for. Null when `t` is bound already or no alias.
// `home`: the scope `t` is written in, where a `V` nothing has bound yet is looked up
// (`using const_iterator = typename List::const_iterator;` in a class with `using List = …;`).
const Node* member_alias_of_named_class(const Node& t, SymbolTable& st,
                                        const InstanceRegistry* registry, const Scope* home) {
    if (t.kind != NodeKind::QualifiedName || t.children.size() != 2 || t.resolved_decl
        || !t.children[0] || t.children[0]->kind != NodeKind::NameRef
        || !t.children[1] || t.children[1]->kind != NodeKind::NameRef
        || t.children[1]->resolved_decl) return nullptr;
    const Declaration* pin = t.children[0]->resolved_decl;
    const Scope* from = &st.root();
    if (!pin && home && !scope_inside_template(home)) {
        pin = lookup_single_decl(t.children[0]->text, st, home, t.children[0].get());
        from = home;
    }
    if (!pin || (pin->kind != DeclKind::Type && pin->kind != DeclKind::TypeAlias)
        || pin->is_template) return nullptr;
    const Declaration* const cls = class_of_named_type(*t.children[0], *pin, st, from, registry);
    return cls ? member_alias_in_class(*cls, *t.children[1], st) : nullptr;
}

// Alias peel that survives copies: prefer the node's own
// resolved_decl (via unwrap_alias), fall back to name lookup, and
// resolve MEMBER-TYPE paths (`allocator_traits<X>::const_pointer`)
// through the named class's (instance) scope — chasing until the
// name bottoms out in a concrete shape. Never peels pointers or
// wrappers; that stays the caller's decision.
const Node* peel_alias_by_name(const Node* t, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry = nullptr) {
    static const bool dbg = std::getenv("CPPLET_DBG_PEEL") != nullptr;
    const Scope* home = nullptr;   // where the alias `t` was the target of is declared
    for (int i = 0; t && i < 10; ++i) {
        if (dbg) {
            std::fprintf(stderr, "[peel] hop %d kind=%d text='%.*s'\n", i,
                         static_cast<int>(t->kind),
                         static_cast<int>(t->text.size()), t->text.data());
        }
        if (const Node* u = unwrap_alias(t); u && u != t) {
            home = t->resolved_decl ? t->resolved_decl->owning_scope : nullptr;
            t = u;
            continue;
        }
        if (t->kind == NodeKind::NameRef) {
            if (scope_pred::is_class_or_enum(t->resolved_decl)) return t;
            const Declaration* d = lookup_single_decl(t->text, st, scope, t);
            if (!d || !d->ast_node) return t;
            const Node& decl = *d->ast_node;
            const Node* target = nullptr;
            if (decl.kind == NodeKind::UsingAliasDecl
                && decl.children.size() >= 2) {
                target = decl.children[1].get();
            } else if (decl.kind == NodeKind::TypedefDecl
                       && !decl.children.empty()) {
                target = decl.children[0].get();
            }
            if (!target || target == t) return t;
            home = d->owning_scope;
            t = target;
            continue;
        }
        if (const Node* u = member_alias_of_named_class(*t, st, registry, home)) {
            home = nullptr;
            t = u;
            continue;
        }
        // `Class<...>::member_type` — resolve the class component,
        // then chase the leaf alias inside its scope.
        if (t->kind == NodeKind::QualifiedName
            && t->children.size() >= 2
            && t->children.back()
            && t->children.back()->kind == NodeKind::NameRef
            && t->children[t->children.size() - 2]
            && t->children[t->children.size() - 2]->kind
                   == NodeKind::TemplateId) {
            const Node* tid = t->children[t->children.size() - 2].get();
            if (dbg) {
                const Node* hl = tid->children.empty()
                                     ? nullptr
                                     : tid_head_leaf(*tid->children[0]);
                std::fprintf(stderr, "[peel] qn: class='%.*s' leaf='%.*s'\n",
                             hl ? static_cast<int>(hl->text.size()) : 0,
                             hl ? hl->text.data() : "",
                             static_cast<int>(t->children.back()->text.size()),
                             t->children.back()->text.data());
            }
            const Declaration* cd = resolve_class_decl_for_type(
                tid, st, scope, registry);
            if (!cd) {
                if (dbg) std::fprintf(stderr, "[peel] stop: no class decl\n");
                return t;
            }
            const Scope* cs = class_scope_of(*cd);
            if (!cs) {
                if (dbg) std::fprintf(stderr, "[peel] stop: no class scope\n");
                return t;
            }
            const auto* hit =
                cs->find_direct(t->children.back()->text);
            if (!hit || hit->empty()) {
                if (dbg) std::fprintf(stderr, "[peel] stop: no member '%.*s'\n",
                                      static_cast<int>(t->children.back()->text.size()),
                                      t->children.back()->text.data());
                const Node* inherited = member_alias_in_class(*cd, *t->children.back(), st);
                if (!inherited) return t;
                t = inherited;
                continue;
            }
            const Node* target = nullptr;
            for (const Declaration* ad : *hit) {
                if (!ad || !ad->ast_node) continue;
                if (ad->ast_node->kind == NodeKind::UsingAliasDecl
                    && ad->ast_node->children.size() >= 2) {
                    target = ad->ast_node->children[1].get();
                    break;
                }
                if (ad->ast_node->kind == NodeKind::TypedefDecl
                    && !ad->ast_node->children.empty()) {
                    target = ad->ast_node->children[0].get();
                    break;
                }
            }
            if (!target || target == t) return t;
            t = target;
            continue;
        }
        // `Id<X>`; a `decltype` that is written stays: not each reader of this looks through it.
        if (const Node* const meant = t->kind == NodeKind::DecltypeExpr ? nullptr : type_behind_alias_template(*t, st)) {
            t = meant;
            continue;
        }
        return t;
    }
    return t;
}

const Node* tid_head_leaf(const Node& head) {
    const Node* h = &head;
    if (h->kind == NodeKind::QualifiedName && !h->children.empty()
        && h->children.back()) {
        h = h->children.back().get();
    }
    return h;
}

bool written_matches_registered(const Node& w0, const Node& r0,
                                SymbolTable& st, const Scope* scope,
                                int depth = 0);

bool written_matches_registered(const Node& w0, const Node& r0,
                                SymbolTable& st, const Scope* scope,
                                int depth) {
    if (depth > 8) return false;
    const Node* w = peel_alias_by_name(&w0, st, scope);
    const Node* r = unwrap_alias(&r0);
    if (!w || !r) return false;
    if (w->kind == NodeKind::TemplateId
        && r->kind == NodeKind::TemplateId) {
        if (w->children.size() < 2 || r->children.size() < 2
            || !w->children[0] || !r->children[0]
            || !w->children[1] || !r->children[1]) {
            return false;
        }
        const Node* wh = tid_head_leaf(*w->children[0]);
        const Node* rh = tid_head_leaf(*r->children[0]);
        if (wh->kind != NodeKind::NameRef || rh->kind != NodeKind::NameRef
            || wh->text != rh->text) {
            return false;
        }
        const auto& wa = w->children[1]->children;
        const auto& ra = r->children[1]->children;
        // Either side may carry trailing args the other omitted:
        // registered keys hold substituted defaults the written form
        // never spelled, while the written node may have been
        // default-filled IN PLACE by build_mapping (instantiation
        // mutates the input AST) after the registry keyed the shorter
        // as-written spelling. Written extras must carry the
        // default-filled mark; registered extras are accepted as the
        // defaults they are.
        const std::size_t common = wa.size() < ra.size() ? wa.size()
                                                         : ra.size();
        for (std::size_t i = 0; i < common; ++i) {
            if (!wa[i] || !ra[i]) return false;
            if (!written_matches_registered(*wa[i], *ra[i], st, scope,
                                            depth + 1)) {
                return false;
            }
        }
        for (std::size_t i = common; i < wa.size(); ++i) {
            if (!wa[i] || !wa[i]->is_default_filled_arg) return false;
        }
        return true;
    }
    // Leaf name forms: compare by (leaf) text so `Node` matches both
    // a bare NameRef and the trailing component of a QualifiedName.
    const bool w_name = w->kind == NodeKind::NameRef
                     || w->kind == NodeKind::QualifiedName;
    const bool r_name = r->kind == NodeKind::NameRef
                     || r->kind == NodeKind::QualifiedName;
    if (w_name && r_name) {
        const Node* wl = w->kind == NodeKind::QualifiedName
                             ? tid_head_leaf(*w) : w;
        const Node* rl = r->kind == NodeKind::QualifiedName
                             ? tid_head_leaf(*r) : r;
        return wl->kind == NodeKind::NameRef
            && rl->kind == NodeKind::NameRef
            && wl->text == rl->text;
    }
    return types_equal(*w, *r);
}

// Walk the registry for the unique instance whose head template name
// and (modulo trailing defaults) argument list match the receiver's
// written TemplateId. Returns the instance's registered class
// Declaration, or null when nothing (or more than one distinct
// candidate) matches.
const Declaration* find_instance_structural(const Node& receiver_tid,
                                            const InstanceRegistry& registry,
                                            SymbolTable& st,
                                            const Scope* scope) {
    if (receiver_tid.kind != NodeKind::TemplateId
        || receiver_tid.children.size() < 2
        || !receiver_tid.children[0]) {
        return nullptr;
    }
    const Node* head = tid_head_leaf(*receiver_tid.children[0]);
    if (head->kind != NodeKind::NameRef) return nullptr;
    const std::string_view head_name = head->text;
    const Declaration* match = nullptr;
    for (const Instance* inst : registry.entries_of(head_name)) {
        if (inst->pruned || !inst->decl) continue;
        if (inst->decl->kind != DeclKind::Type
            || !inst->decl->introduced_scope) {
            continue;
        }
        const Node* spec = inst->decl->specialization_args;
        if (!spec || spec->kind != NodeKind::TemplateArgList) continue;
        // Compare via a synthetic pairing: receiver args against the
        // pinned specialization args.
        if (receiver_tid.children[1]
            && receiver_tid.children[1]->kind == NodeKind::TemplateArgList) {
            const auto& wa = receiver_tid.children[1]->children;
            const auto& ra = spec->children;
            if (wa.size() > ra.size()) continue;
            bool ok = true;
            for (std::size_t i = 0; i < wa.size() && ok; ++i) {
                ok = wa[i] && ra[i]
                  && written_matches_registered(*wa[i], *ra[i], st, scope);
            }
            if (!ok) continue;
        } else {
            continue;
        }
        if (match && match != inst->decl) return nullptr;  // ambiguous
        match = inst->decl;
    }
    return match;
}

// #729 — resolve a type node (possibly an unannotated copy, alias
// chain, or wrapper chain) to the class Declaration it names, trying
// the lexical lookup first and the structural registry match last.
// A slimmer sibling of the MemberAccess branch's full key cascade,
// for call sites (unary `*` on an iterator) that only need the class
// scope, not the whole receiver protocol.
const Scope* class_scope_of(const Declaration& d) {
    const Scope* s = d.introduced_scope;
    if (s && s->kind != ScopeKind::Class) {
        for (const Scope* c : s->children) {
            if (c && c->kind == ScopeKind::Class) return c;
        }
    }
    return s;
}

// Reduce a written type node to the shape that actually NAMES a class:
// strip reference / cv wrappers and chase `using` / `typedef` chains
// until the node is a NameRef, QualifiedName or TemplateId that no
// longer aliases anything. Pointers are deliberately NOT peeled — a
// caller that wants the pointee has to say so, because `T*` and `T`
// mean different things to every one of them.
//
// Shared so that the class-resolving sites stay one implementation:
// `resolve_class_decl_for_type` below, and the #731 arrow chain in
// `infer_type`, whose own resolution cascade (#934) is the better one
// for a TemplateId but which could not REACH it while an alias sat in
// the way (#938).
const Node* strip_wrappers_and_aliases(const Node* t, SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry,
                                       StrippedCv* cv_out) {
    for (int i = 0; t && i < 8; ++i) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType) {
            if (cv_out) {
                // A cv applied to a reference is ignored ([dcl.ref]/1):
                // only what lies below the last reference counts.
                if (t->kind == NodeKind::ReferenceType) {
                    *cv_out = StrippedCv{};
                } else if (t->keyword_id == KeywordId::Const) {
                    cv_out->is_const = true;
                } else if (t->keyword_id == KeywordId::Volatile) {
                    cv_out->is_volatile = true;
                }
            }
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::NameRef
            || t->kind == NodeKind::QualifiedName) {
            const Node* next = unwrap_alias(t);
            if (next == t && t->kind == NodeKind::NameRef) {
                next = peel_alias_by_name(t, st, scope, registry);
            }
            if (next && next != t) {
                t = next;
                continue;
            }
        }
        break;
    }
    return t;
}

// A class NESTED in a class-template SPECIALIZATION, written through
// it: `W<int>::Ctx`, `ns::W<int>::In::Deep` ([temp.mem.class]: each
// specialization has its own member class, whose members are spelled
// in its own arguments). The QualifiedName's pin, when there is one,
// lands on the PRIMARY's nested class — a member of the pattern, not of
// `W<int>` — so the class the name denotes is found by resolving the
// LAST TemplateId component to its instance (the one
// `resolve_class_decl_for_type` ladder) and walking the remaining
// NameRef components through the instance's own member scopes. Every
// component before the TemplateId must be a plain NameRef (a namespace
// or class path, looked up from `scope`); a dependent, missing or
// non-class step answers null — the caller keeps whatever it had.
const Declaration* instance_nested_class_decl(
        const Node& qn, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry, bool allow_template_leaf = false) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) {
        return nullptr;
    }
    std::size_t tid = qn.children.size();
    for (std::size_t i = 0; i < qn.children.size(); ++i) {
        const Node* c = qn.children[i].get();
        if (!c) return nullptr;
        if (c->kind == NodeKind::TemplateId) {
            tid = i;
        } else if (c->kind != NodeKind::NameRef) {
            return nullptr;
        }
    }
    if (tid == qn.children.size() || tid + 1 == qn.children.size()) {
        return nullptr;
    }
    // The scope the specialization is named from: the path written
    // before the TemplateId (`ns::W<int>::Ctx` as three components) or
    // the qualifier of its head (`ns::W<int>` as one TemplateId whose
    // head is `ns::W`) — the instance is filed where its primary is.
    std::vector<std::string_view> prefix;
    for (std::size_t i = 0; i < tid; ++i) {
        prefix.push_back(qn.children[i]->text);
    }
    const Node& tid_node = *qn.children[tid];
    if (!tid_node.children.empty() && tid_node.children[0]
        && tid_node.children[0]->kind == NodeKind::QualifiedName) {
        const Node& head = *tid_node.children[0];
        for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
            if (!head.children[i]
                || head.children[i]->kind != NodeKind::NameRef) {
                return nullptr;
            }
            prefix.push_back(head.children[i]->text);
        }
    }
    const Scope* from = scope;
    if (!prefix.empty()) {
        LookupRequest r;
        r.path = prefix;
        r.from_scope = const_cast<Scope*>(scope);
        r.kind = LookupKind::Ordinary;
        apply_global_qualifier(st, tid > 0 ? qn : tid_node, r);
        LookupResult res = lookup(st, r);
        if (!res.found_any() || res.is_ambiguous) return nullptr;
        from = nullptr;
        for (const Declaration* d : res.candidates) {
            if (d && d->introduced_scope) {
                from = d->introduced_scope;
                break;
            }
        }
        if (!from) return nullptr;
    }
    const Declaration* cls = resolve_class_decl_for_type(
        qn.children[tid].get(), st, from, registry);
    if (!cls || cls->is_template || !cls->introduced_scope) return nullptr;
    for (std::size_t i = tid + 1; i < qn.children.size(); ++i) {
        const auto* hit =
            cls->introduced_scope->find_direct(qn.children[i]->text);
        if (!hit) return nullptr;
        const Declaration* next = nullptr;
        for (const Declaration* d : *hit) {
            if (d && d->kind == DeclKind::Type
                && (!d->is_template || (allow_template_leaf && i + 1 == qn.children.size()))
                && d->introduced_scope) {
                next = d;
                break;
            }
        }
        if (!next) return nullptr;
        cls = next;
    }
    return cls;
}

const Declaration* resolve_class_decl_for_type(
        const Node* t, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry) {
    t = strip_wrappers_and_aliases(t, st, scope, registry);
    if (!t) return nullptr;
    if (t->kind == NodeKind::QualifiedName) {
        if (const Declaration* d =
                instance_nested_class_decl(*t, st, scope, registry)) {
            return d;
        }
        // `N::It` with `using N = Range<int>;`: its pin, where it has one, is the member of the template.
        const Declaration* const own = member_in_instance(*t, st, scope);
        if (own && own->kind == DeclKind::Type && own->introduced_scope && !own->is_template) return own;
    }
    if (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName) {
        if (t->resolved_decl && t->resolved_decl->kind == DeclKind::Type
            && t->resolved_decl->introduced_scope) {
            return t->resolved_decl;
        }
        // `typename T::It` with a class for `T`: the argument is bound, `It` is not.
        if (t->kind == NodeKind::QualifiedName && !t->resolved_decl) {
            const Declaration* cls = t->children.size() == 2 && t->children[0] && t->children[1]
                && t->children[1]->kind == NodeKind::NameRef && !t->children[1]->resolved_decl
                ? t->children[0]->resolved_decl : nullptr;
            const Scope* const body = cls && cls->kind == DeclKind::Type && !cls->is_template ? class_scope_of(*cls) : nullptr;
            const auto* const found = body ? body->find_direct(t->children[1]->text) : nullptr;
            return found && found->size() == 1 && !found->front()->is_template
                ? peel_alias_decl_to_class(found->front(), st, registry) : nullptr;
        }
        if (t->kind == NodeKind::NameRef) {
            const Declaration* d = lookup_single_decl(t->text, st, scope, t);
            if (d && d->kind == DeclKind::Type && d->introduced_scope) {
                return d;
            }
        }
        return nullptr;
    }
    if (t->kind != NodeKind::TemplateId) return nullptr;
    // An alias-template-id names the type its alias denotes
    // ([temp.alias]/2): `AD<long>` with `template<class R> using AD =
    // D<R>;`, reached through `using DL = AD<long>;` (the alias peel
    // above stops at the target as written). Its key spells the alias,
    // which no class is filed under; the reduced id is the class.
    if (template_id_names_alias_template(*t)) {
        if (NodePtr reduced = try_reduce_alias_template_id(*t, st)) {
            return resolve_class_decl_for_type(reduced.get(), st, scope,
                                               registry);
        }
    }
    auto pick_concrete = [](const LookupResult& r) -> const Declaration* {
        if (!r.found_any() || r.is_ambiguous) return nullptr;
        for (const Declaration* d : r.candidates) {
            if (d && d->kind == DeclKind::Type && !d->is_template
                && d->introduced_scope) {
                return d;
            }
        }
        return nullptr;
    };
    // #1008 — same rule as the MemberAccess cascade in `infer_type`:
    // an `auto`-deduced type node spells its TemplateId head as a BARE
    // NameRef pinned at the primary template, so ordinary lookup from
    // the USE site cannot see an instance filed in the template's own
    // namespace. The pin carries that namespace; retry from it, never
    // in preference to a use-site hit.
    const Scope* head_pin_scope = nullptr;
    const Declaration* primary =
        (!t->children.empty() && t->children[0])
            ? class_template_primary(*t->children[0]) : nullptr;
    // A nested template head names the member template of its concrete
    // enclosing specialization, not the member of the outer primary.
    if (!t->children.empty() && t->children[0]
        && t->children[0]->kind == NodeKind::QualifiedName) {
        if (const Declaration* nested = instance_nested_class_decl(
                *t->children[0], st, scope, registry, true)) primary = nested;
    }
    if (primary && primary->owning_scope
        && primary->owning_scope->kind == ScopeKind::Class) {
        if (const Declaration* instance = class_template_instance_decl(*t, primary))
            return instance;
    }
    if (primary && primary->owning_scope
        && primary->owning_scope->kind == ScopeKind::Namespace
        && primary->owning_scope != scope) {
        head_pin_scope = primary->owning_scope;
    }
    auto by_key = [&](const std::string& key) -> const Declaration* {
        LookupRequest req;
        req.path = {st.intern(key)};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        // #1279 — `::ns::Tmpl<int>` as the resolved type: the instance
        // is filed in the GLOBAL namespace's tree, so the walk starts
        // there. `is_global_qualified_name` reads a TemplateId's HEAD.
        apply_global_qualifier(st, *t, req);
        if (const Declaration* d = pick_concrete(lookup(st, req))) return d;
        if (!head_pin_scope) return nullptr;
        LookupRequest alt;
        alt.path = {st.intern(key)};
        alt.from_scope = const_cast<Scope*>(head_pin_scope);
        alt.kind = LookupKind::Ordinary;
        return pick_concrete(lookup(st, alt));
    };
    static const bool dbg = std::getenv("CPPLET_DBG_PEEL") != nullptr;
    std::string key;
    if (spell_instance_key(*t, KeyPath::Leaf, /*strip_defaults=*/false, key, st.target_info())) {
        if (const Declaration* d = by_key(key)) {
            if (dbg) std::fprintf(stderr, "[rcd] key1 hit '%s'\n", key.c_str());
            return d;
        }
        if (dbg) std::fprintf(stderr, "[rcd] key1 miss '%s'\n", key.c_str());
    }
    std::string key2;
    if (spell_receiver_key_fill_defaults(*t, key2, st.target_info())) {
        if (const Declaration* d = by_key(key2)) {
            if (dbg) std::fprintf(stderr, "[rcd] key2 hit '%s'\n", key2.c_str());
            return d;
        }
        if (dbg) std::fprintf(stderr, "[rcd] key2 miss '%s'\n", key2.c_str());
    }
    // A default argument that reads an earlier parameter (`class A = Al<T>`), its value put in.
    if (primary && primary->owning_scope && primary->owning_scope->kind == ScopeKind::Namespace) {
        if (const Declaration* d = class_template_instance_decl(*t, primary)) return d;
    }
    if (registry) {
        if (const Declaration* d = class_instance_with_default_values(*t, st, *registry)) return d;
        const Declaration* d = find_instance_structural(*t, *registry, st, scope);
        if (dbg) std::fprintf(stderr, "[rcd] structural %s\n", d ? "hit" : "miss");
        return d;
    }
    if (dbg) std::fprintf(stderr, "[rcd] no registry\n");
    return nullptr;
}

// #997 — a name whose `resolved_decl` is a class-scope ALIAS
// (`using iter = iterator;`, `using It = typename Base<T>::iterator;`)
// is a Type declaration with NO `introduced_scope`, so every consumer
// that asks "which class is this?" answers null. Neither can its target
// be reached by name from the USE site: it is filed under its bare name
// inside a class-template INSTANCE's own scope, and no ordinary lookup
// from the call site walks that scope. The alias declaration itself
// knows where to look — `owning_scope` IS that scope — so resolve the
// alias's target node THERE. Aliases chain (`iter` -> `iterator`), hence
// the loop and its bound; a peel that does not land on a class returns
// null, so the caller keeps a NULL pin, never a wrong one.
const Declaration* peel_alias_decl_to_class(
        const Declaration* d, SymbolTable& st,
        const InstanceRegistry* registry) {
    for (int i = 0; d && i < 8; ++i) {
        if (d->kind != DeclKind::Type) return nullptr;
        if (d->introduced_scope) return d;
        if (!d->ast_node || !d->owning_scope) return nullptr;
        const Node& decl = *d->ast_node;
        const Node* target = nullptr;
        if (decl.kind == NodeKind::UsingAliasDecl
            && decl.children.size() >= 2) {
            target = decl.children[1].get();
        } else if (decl.kind == NodeKind::TypedefDecl
                   && !decl.children.empty()) {
            target = decl.children[0].get();
        }
        if (!target) return nullptr;
        const Declaration* next = resolve_class_decl_for_type(
            target, st, d->owning_scope, registry);
        if (!next || next == d) return nullptr;
        d = next;
    }
    return nullptr;
}

// Read a zero-arg member's return type off a class scope (used for
// `operator*` in deref inference). Class-scope aliases on the return
// slot (`using reference = T&;`) are chased inside the same scope so
// the caller gets a spellable shape, mirroring the #517/#731 splice
// in the member-access picker.
NodePtr member_return_type(const Scope& class_scope,
                           std::string_view member) {
    const auto* hit = class_scope.find_direct(member);
    if (!hit || hit->empty()) return nullptr;
    const Node* ret = nullptr;
    for (const Declaration* d : *hit) {
        if (!d || !d->ast_node || d->is_template) continue;
        if ((d->ast_node->kind == NodeKind::FuncDef
             || d->ast_node->kind == NodeKind::FuncDecl)
            && !d->ast_node->children.empty()) {
            ret = d->ast_node->children[0].get();
            break;
        }
    }
    if (!ret) return nullptr;
    NodePtr copy = deep_copy(*ret);
    // Chase class-scope aliases on the copy's core.
    Node* core = copy.get();
    while (core
           && (core->kind == NodeKind::ReferenceType
               || core->kind == NodeKind::QualifiedType
               || core->kind == NodeKind::PointerType)
           && !core->children.empty()) {
        core = core->children[0].get();
    }
    if (core && core->kind == NodeKind::NameRef) {
        if (const auto* ahit = class_scope.find_direct(core->text)) {
            for (const Declaration* ad : *ahit) {
                if (!ad || !ad->ast_node) continue;
                const Node* tgt = nullptr;
                if (ad->ast_node->kind == NodeKind::UsingAliasDecl
                    && ad->ast_node->children.size() >= 2) {
                    tgt = ad->ast_node->children[1].get();
                } else if (ad->ast_node->kind == NodeKind::TypedefDecl
                           && !ad->ast_node->children.empty()) {
                    tgt = ad->ast_node->children[0].get();
                }
                if (tgt) {
                    NodePtr tgt_copy = deep_copy(*tgt);
                    if (core == copy.get()) {
                        copy = std::move(tgt_copy);
                    } else {
                        // core is children[0] of its parent wrapper;
                        // find the parent and swap.
                        Node* parent = copy.get();
                        while (parent && parent->children[0].get() != core) {
                            parent = parent->children[0].get();
                        }
                        if (parent) parent->children[0] = std::move(tgt_copy);
                    }
                }
                break;
            }
        }
    }
    return copy;
}

// #731 — an `auto` anchor anywhere under a Reference / Qualified /
// Pointer wrapper chain (mirrors resolve_auto.cpp's
// `contains_auto_anchor`, including the `decltype(auto)` shape). Used
// by the MemberAccess branch to recognise that a return type read off
// a PRIMARY template's method carries no information yet — the
// receiver's instance (whose copy of the method has a deduced return)
// must be consulted instead. Declared in deduce.h (#2661: the
// object-expression call picker asks it too), so defined outside the
// anonymous namespace.
}  // namespace
bool type_contains_auto_anchor(const Node& t) {
    if (is_bare_auto_slot(t)) return true;
    if (t.kind == NodeKind::DecltypeExpr && t.children.size() == 1
        && t.children[0] && is_bare_auto_slot(*t.children[0])) {
        return true;
    }
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType) {
        if (!t.children.empty() && t.children[0]) {
            return type_contains_auto_anchor(*t.children[0]);
        }
    }
    return false;
}

bool type_awaits_arguments(const Node& type, SymbolTable& st, const Scope* scope, int depth) {
    const bool name = type.kind == NodeKind::NameRef || type.kind == NodeKind::QualifiedName;
    // `using V = Bx<V>;` in a class names the `V` outside, which the lookup from here does not find.
    const Node* const named = name && depth < 16
        ? peel_type_alias_chain(&type, st, scope, st.instance_registry()) : nullptr;
    const Node& t = named ? *named : type;
    if (t.kind == NodeKind::DecltypeExpr || t.keyword_id == KeywordId::Auto) return true;
    return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) {
        // A part of `n::C<X>` is no name of this scope.
        return c && !(t.kind == NodeKind::QualifiedName && c->kind == NodeKind::NameRef)
            && type_awaits_arguments(*c, st, scope, depth + 1);
    });
}

bool names_undeduced_variable(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Node* const type = n.resolved_decl && n.resolved_decl->kind == DeclKind::Variable
            ? type_slot_of(*n.resolved_decl) : nullptr;
        return type && type_contains_auto_anchor(*type);
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_undeduced_variable(*c); });
}

namespace {

bool type_mentions_dependent(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && type_mentions_dependent(*c)) return true;
    }
    return false;
}

// A type that is still the bare NAME of a class template — no argument
// list — under any reference / cv wrapper: `std::pair` read off the
// prvalue `std::pair{40, 2.0}` before `apply_ctad` has rewritten the
// callee into `std::pair<int, double>` ([dcl.type.class.deduct]/1 —
// a placeholder for a deduced class type, not a type). Not an answer
// yet: a caller that adopted it would fix a variable's type as the
// template name and never see the CTAD result (#2678 r5). Declared in
// deduce.h (#2760: the trait fold asks it of a `decltype` operand's
// declared type), so defined outside the anonymous namespace.
}  // namespace
bool type_is_pending_ctad_name(const Node& t) {
    const Node* p = &t;
    while (p && (p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)) {
        if (p->children.empty()) return false;
        p = p->children[0].get();
    }
    if (!p || (p->kind != NodeKind::NameRef
               && p->kind != NodeKind::QualifiedName)) {
        return false;
    }
    const Declaration* d = p->resolved_decl;
    if ((!d || !d->is_template) && p->kind == NodeKind::QualifiedName
        && !p->children.empty() && p->children.back()) {
        if (const Declaration* leaf = p->children.back()->resolved_decl)
            d = leaf;
    }
    return d && d->kind == DeclKind::Type && d->is_template
           && d->template_decl_node && d->ast_node
           && d->ast_node->kind == NodeKind::ClassDecl;
}

const Declaration* decltype_named_variable(const Node& decltype_expr) {
    const Node* op = decltype_expr.children.size() == 1
        ? decltype_expr.children[0].get() : nullptr;
    while (op && op->kind == NodeKind::ParenExpr && op->children.size() == 1)
        op = op->children[0].get();
    if (!op || (op->kind != NodeKind::NameRef && op->kind != NodeKind::QualifiedName))
        return nullptr;
    const Declaration* d = op->resolved_decl;
    if (!d && op->kind == NodeKind::QualifiedName && !op->children.empty()
        && op->children.back()) d = op->children.back()->resolved_decl;
    return d && d->kind == DeclKind::Variable && d->ast_node
            && d->ast_node->kind == NodeKind::VarDecl
            && !d->ast_node->children.empty() && d->ast_node->children[0]
        ? d : nullptr;
}
namespace {

// The reference-wrapper spelling of a still-unresolved `auto` slot:
// `auto&`, `auto&&`, `const auto&` — a Reference/Qualified wrapper
// chain that bottoms out in bare `auto` and contains at least one
// reference. Pointer wrappers (`auto*`) are excluded: their deduction
// peels a layer off the initializer instead of the wrapper supplying
// it, and nothing here needs that case.
bool is_ref_wrapped_auto_slot(const Node& n) {
    const Node* p = &n;
    bool saw_ref = false;
    while (p && (p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)) {
        saw_ref = saw_ref || p->kind == NodeKind::ReferenceType;
        if (p->children.empty() || !p->children[0]) return false;
        p = p->children[0].get();
    }
    return saw_ref && p && is_bare_auto_slot(*p);
}

// The cv-only spelling of a still-unresolved `auto` slot: `const
// auto`, `volatile auto`, `const volatile auto` — a QualifiedType chain
// bottoming out in bare `auto`, no reference, no pointer.
bool is_cv_wrapped_auto_slot(const Node& n) {
    const Node* p = &n;
    bool saw_cv = false;
    while (p && p->kind == NodeKind::QualifiedType) {
        saw_cv = true;
        if (p->children.empty() || !p->children[0]) return false;
        p = p->children[0].get();
    }
    return saw_cv && p && is_bare_auto_slot(*p);
}

// Replace the bare-`auto` anchor inside a COPY of a wrapper chain
// with `inferred`, keeping the user-written reference / cv shape.
// Mirrors resolve_auto.cpp's `splice_auto_anchor`, minus the pointer
// leg (see above).
bool splice_auto_anchor_copy(Node& t, NodePtr inferred) {
    if (t.children.empty() || !t.children[0]) return false;
    if (is_bare_auto_slot(*t.children[0])) {
        t.children[0] = std::move(inferred);
        return true;
    }
    if (t.children[0]->kind == NodeKind::ReferenceType
        || t.children[0]->kind == NodeKind::QualifiedType) {
        return splice_auto_anchor_copy(*t.children[0], std::move(inferred));
    }
    return false;
}

// The type of a name the capture list of a lambda in the tree declares: the
// captured variable's, or what `[v = e]` deduces from `e`, both read where the
// lambda is written. Null for another declaration and when not known yet.
// Asked under a `ReadThroughCaptures` only: in the tree of an instance the body
// of a lambda is still to be copied into its closure, whose member answers there.
thread_local int t_read_through_captures = 0;
// The declared type of `d`, `decltype(v)` or `const decltype(v)*`, as the type it denotes.
void name_types_of_decltypes(NodePtr& type, const Declaration& d, SymbolTable& st, const Scope* scope,
                             const InstanceRegistry* registry) {
    if (NodePtr denoted = answer_operand_decltype_leaf(*type, st, d.owning_scope ? d.owning_scope : scope, registry))
        type = std::move(denoted);
}

NodePtr captured_name_type(const Declaration& d, SymbolTable& st, const InstanceRegistry* registry) {
    const Node* cap = d.ast_node;
    if (!t_read_through_captures || !cap || cap->kind != NodeKind::Capture || cap->punct_id == PunctuatorId::Ellipsis
        || cap->keyword_id == KeywordId::This || cap->children.empty() || cap->children.size() > 2
        || !d.owning_scope || !d.owning_scope->parent) return nullptr;
    Scope* const outside = d.owning_scope->parent;
    static thread_local int depth = 0;
    if (depth >= 16) return nullptr;
    ++depth;
    NodePtr t;
    if (cap->children.size() == 2 && cap->children[1]) {
        t = infer_type(*cap->children[1], st, outside, registry);
        if (t && !cap->is_pack) {
            t = decay_auto_inference(std::move(t));
        } else if (t && t->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = PunctuatorId::Amp;
            ref->start_loc = t->start_loc;
            ref->end_loc = t->end_loc;
            ref->children.push_back(std::move(t));
            t = std::move(ref);
        }
    } else if (cap->children.size() == 1) {
        LookupRequest req;
        req.path = {d.name};
        req.from_scope = outside;
        req.kind = LookupKind::Ordinary;
        const LookupResult res = lookup_visible_at(st, req, cap->tu_order);
        if (!res.is_ambiguous && res.candidates.size() == 1
            && res.candidates.front()->kind == DeclKind::Variable) {
            Node name;
            name.kind = NodeKind::NameRef;
            name.text = d.name;
            name.tu_order = cap->tu_order;
            name.resolved_decl = res.candidates.front();
            t = infer_type(name, st, res.candidates.front()->owning_scope, registry);
        }
    }
    // The copy in a closure whose call operator is const.
    const Node* const lambda = d.owning_scope->ast_node;
    if (t && !cap->is_pack && lambda && lambda->kind == NodeKind::LambdaExpr
        && lambda_call_operator_is_const(*lambda)) {
        if (t->kind == NodeKind::ReferenceType && !t->children.empty() && t->children[0])
            hoist_child(t, 0);
        add_object_cv(t, true, false);
    }
    --depth;
    if (t && (type_contains_auto_anchor(*t) || type_mentions_dependent(*t))) return nullptr;
    return t;
}

// `auto v = init;` referenced BEFORE `resolve_auto_types` has run:
// the declaration's type slot is still the placeholder, so naive
// inference answers `auto`. `apply_ctad` sits earlier in
// run_pipeline than every resolve-auto hop, so a class-typed or
// lambda-typed `auto` variable used as a CTAD argument deduced
// `W<auto>` and the instance never materialised (#667 — the
// `overloaded{l1, l2}` idiom). Deduce through the initializer with
// the same rule resolve_auto will apply later, so the two agree.
//
// Returns null (caller falls back to the raw `auto` slot) when the
// declaration isn't a bare-`auto` variable with an initializer, or
// when the initializer's type still mentions a dependent name —
// writing a pre-substitution guess into a deduction is exactly the
// #268 failure mode.
//
// The `auto&` / `const auto&` / `auto&&` spellings go the same way,
// with resolve_auto's reference rule instead of the decay one (see
// the second half of the body) — that variant is the one that hides
// an ARRAY, because the wrapper suppresses the array-to-pointer
// decay and the referent type stays `T[N]` (#1063).
NodePtr read_auto_from_init(const Declaration& d, SymbolTable& st, const Scope* scope);

struct AutoTypes {
    struct Answer {
        NodePtr type;                      // null: not asked for since its initializer was resolved, or none yet
        std::size_t none_with = 0;         // "none yet" was the answer with so many instances
        bool waits = false, guesses = false;
    };
    int users = 0;
    std::unordered_map<std::uint64_t, Answer> known;
};
thread_local AutoTypes t_auto_types;

NodePtr infer_through_auto_init(const Declaration& d, SymbolTable& st, const Scope* scope) {
    const auto kept = [&] { return d.ast_node ? t_auto_types.known.find(d.ast_node->serial) : t_auto_types.known.end(); };
    const auto instances = [&] { return st.instance_registry() ? st.instance_registry()->entries().size() : 0; };
    if (const auto it = kept(); it != t_auto_types.known.end()) {
        if (it->second.type) return deep_copy(*it->second.type);
        // Every operand of the function asks again: `auto last = ranges::end(base_);` was read 36000 times.
        if (it->second.none_with && it->second.none_with == instances()) {
            if (it->second.waits) note_class_request_waited_for();
            if (it->second.guesses) note_undecided_alias_pick();
            return nullptr;
        }
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count();
    const std::size_t before = instances();
    NodePtr type = read_auto_from_init(d, st, scope);
    if (const auto it = kept(); it != t_auto_types.known.end()) {
        if (type) it->second.type = deep_copy(*type);
        else if (cuts == cut_evaluation_count() && before == instances())
            it->second = {nullptr, before, waits != class_requests_waited_for(), guesses != undecided_alias_pick_count()};
    }
    return type;
}

NodePtr read_auto_from_init(const Declaration& d, SymbolTable& st, const Scope* scope) {
    const Node* slot = type_slot_of(d);
    if (!slot) return nullptr;
    const bool bare = is_bare_auto_slot(*slot);
    // #1063 — `rewrite_array_range_fors` runs in the PRE segment and
    // asks `infer_type` "is the range an array?". With the slot still
    // spelled `auto&` the answer was "no", so the loop kept the
    // `__range.begin()` member-call form and lowered to a Placeholder.
    const bool ref_auto = !bare && is_ref_wrapped_auto_slot(*slot);
    // #2679 — `const auto e = init;` (a tuple-like structured binding's
    // hidden variable declared `const auto [a, b]`): by-value deduction
    // under a cv wrapper, the same decay as bare `auto`, then the
    // written cv on top.
    const bool cv_auto = !bare && !ref_auto && is_cv_wrapped_auto_slot(*slot);
    if (!bare && !ref_auto && !cv_auto) return nullptr;
    const Node* vd = d.ast_node;
    if (!vd || vd->kind != NodeKind::VarDecl) return nullptr;
    if (vd->children.size() < 3 || !vd->children[2]) return nullptr;
    // `auto x = x;` is ill-formed, but a malformed tree could still
    // hand us a cycle; cap the chain depth rather than recursing on
    // the native stack.
    static thread_local int depth = 0;
    if (depth >= 8) {
        note_cut_evaluation();
        return nullptr;
    }
    ++depth;
    // The member for `[v = e]` is declared in the closure, `e` is written
    // outside of it, where a name may be a capture of the lambda around.
    const bool of_closure = d.owning_scope && d.owning_scope->kind == ScopeKind::Class
        && d.owning_scope->lambda_enclosing;
    const Scope* init_scope = of_closure ? d.owning_scope->lambda_enclosing
        : d.owning_scope ? d.owning_scope : scope;
    std::optional<ReadThroughCaptures> around;
    if (of_closure) around.emplace();
    NodePtr inferred = infer_type(*vd->children[2], st, init_scope, st.instance_registry());
    // #2586 — the member-access cv, as resolve_auto.cpp's
    // `resolve_var_decl` adds it: `auto& c = t;` in a const member
    // function deduces `const M&`, here as later.
    inferred = qualify_member_expression_type(
        std::move(inferred), *vd->children[2],
        DecltypeCategoryContext{&st, init_scope, st.instance_registry()});
    --depth;
    if (!inferred) return nullptr;
    if (type_mentions_dependent(*inferred)) return nullptr;
    // #2678 r5 — CTAD has not run on the initializer yet (`auto p =
    // std::pair{40, 2.0};` read before `apply_ctad`): the inferred
    // type is the class template's bare name. Answer "not yet" in
    // every arm, so the caller keeps the raw `auto` slot and asks
    // again once the callee carries its deduced arguments.
    if (type_is_pending_ctad_name(*inferred)) return nullptr;
    if (bare || cv_auto) {
        inferred = decay_auto_inference(std::move(inferred));
        if (!inferred || is_bare_auto_slot(*inferred)) return nullptr;
        if (bare) return inferred;
        if (type_contains_auto_anchor(*inferred)) return nullptr;
        NodePtr out = deep_copy(*slot);
        if (!out || !splice_auto_anchor_copy(*out, std::move(inferred)))
            return nullptr;
        return out;
    }
    // Reference wrapper: per [dcl.spec.auto.deduct] the wrapper
    // supplies the binding, so the deduced `T` is the referent with
    // its cv intact — strip exactly one top-level reference and
    // splice, the same two steps resolve_auto.cpp's
    // `wrapper_chain_has_reference` leg takes.
    if (type_contains_auto_anchor(*inferred)) return nullptr;
    // #3134 — a reference placeholder binds a string literal's array
    // lvalue, not the decayed pointer `infer_type` reports.
    if (NodePtr lit = string_literal_lvalue_type(*vd->children[2]))
        inferred = std::move(lit);
    // #1529 (round 2) — a reference through an alias is a reference.
    inferred = expose_reference_alias(std::move(inferred), st, init_scope,
                                      st.instance_registry());
    // #2740 — `auto&& r = <lvalue>;` deduces `auto = A&` and reads `A&`,
    // the rule `resolve_var_decl` applies later (same predicate).
    const bool fwd_lvalue = forwarding_auto_deduces_lvalue_ref(
        *slot, inferred.get(), *vd->children[2],
        DecltypeCategoryContext{&st, init_scope, st.instance_registry()});
    if (!fwd_lvalue) {   // d15 — `auto&& x = mki();` is `int&&`
        inferred = forwarding_auto_prvalue_type(
            *slot, std::move(inferred), *vd->children[2],
            DecltypeCategoryContext{&st, init_scope, st.instance_registry()});
        if (!inferred) return nullptr;
    }
    if (inferred->kind == NodeKind::ReferenceType
        && inferred->children.size() == 1) {
        hoist_child(inferred, 0);
    }
    if (!inferred) return nullptr;
    inferred = strip_reference_pattern_cv(*slot, std::move(inferred), st,
                                          init_scope, st.instance_registry());
    NodePtr out = deep_copy(*slot);
    if (!out || !splice_auto_anchor_copy(*out, std::move(inferred))) {
        return nullptr;
    }
    if (fwd_lvalue) out->punct_id = PunctuatorId::Amp;
    return out;
}

// Synthesise the EnumDecl name as a NameRef for enumerators, so
// `E::A` (or unscoped `A`) deduces template parameters as `E`. The
// enum class scope's `ast_node` points back at the EnumDecl; its
// first NameRef child carries the enum's spelling. Returned node is
// stored on the Declaration itself (`synthesized_type`) so the
// caller can rely on its lifetime. CB-60.
const Node* type_slot_of_enumerator(Declaration& d) {
    if (d.kind != DeclKind::Enumerator) return nullptr;
    if (d.synthesized_type) return d.synthesized_type.get();
    // Scope-builder stamps the declaring EnumDecl on the Declaration,
    // which is the only reliable source for an *unscoped* enum: its
    // enumerators land in the enclosing scope, and that scope may be
    // the global one (no `ast_node`) or a class one (members hang off
    // a ClassBody child, not off the scope's own node). Both of the
    // AST walks below miss those two shapes. CB-60.
    const Node* enum_decl = d.enum_decl_node;
    // Scoped enum: owning_scope is the enum's introduced Class scope,
    // whose ast_node is the EnumDecl. Unscoped enum: owning_scope is
    // the enclosing namespace/block; walk up until we find a scope
    // whose ast_node is the EnumDecl that contains this Enumerator.
    if (!enum_decl) {
        for (const Scope* s = d.owning_scope; s; s = s->parent) {
            if (s->ast_node && s->ast_node->kind == NodeKind::EnumDecl) {
                for (const auto& c : s->ast_node->children) {
                    if (c.get() == d.ast_node) {
                        enum_decl = s->ast_node;
                        break;
                    }
                }
                if (enum_decl) break;
            }
        }
    }
    // Unscoped enum: the Enumerator's siblings live in the enclosing
    // scope, so the EnumDecl isn't on the owning_scope chain. Walk
    // the enclosing scope's AST children for an EnumDecl that lists
    // this Enumerator. CB-163.
    if (!enum_decl) {
        for (const Scope* s = d.owning_scope; s && !enum_decl; s = s->parent) {
            if (!s->ast_node) continue;
            const Node* container = s->ast_node;
            // NamespaceDecl's children = (NameRef, NamespaceBody).
            // The body holds the actual member decls.
            if (container->kind == NodeKind::NamespaceDecl
                && container->children.size() >= 2
                && container->children[1]
                && container->children[1]->kind == NodeKind::NamespaceBody) {
                container = container->children[1].get();
            }
            for (const auto& c : container->children) {
                if (!c || c->kind != NodeKind::EnumDecl) continue;
                for (const auto& ec : c->children) {
                    if (ec.get() == d.ast_node) {
                        enum_decl = c.get();
                        break;
                    }
                }
                if (enum_decl) break;
            }
        }
    }
    if (!enum_decl) return nullptr;
    // The name slot through the ONE layout reader (#1648): reading
    // "children[0] NameRef = the name" took the enum-base of `enum :
    // u64 { K }` for the enum's name, so K's type was `u64` itself —
    // not an enum at all. Every enum-specifier with a body now carries
    // a name (an unnamed one's is minted by the parser, rules/
    // enum_decl.cpp `unnamed_enum_name`), so K's type is the enum.
    const Node* name_child = ast_helpers::enum_decl_parts(*enum_decl).name;
    if (!name_child || name_child->kind != NodeKind::NameRef) return nullptr;
    auto nr = std::make_unique<Node>();
    nr->kind = NodeKind::NameRef;
    nr->text = name_child->text;
    nr->start_loc = d.ast_node ? d.ast_node->start_loc : SourceLocation{};
    nr->end_loc = d.ast_node ? d.ast_node->end_loc : SourceLocation{};
    // #1192 — the ENUM's own Declaration, stamped by scope-builder
    // next to `enum_decl_node`. The previous source, `d.owning_scope
    // ->owning_decl`, was wrong for BOTH flavours: a scoped enum's
    // introduced scope never had `owning_decl` set at all (scope
    // builder populates it for CLASS declarations only), so
    // `to_underlying<Scoped>` carried an unpinned argument; and an
    // UNSCOPED enum's `owning_scope` is the ENCLOSING scope, so
    // `struct Holder { enum Member { M0 }; };` pinned the synthesised
    // `NameRef Member` at `Holder` — a different entity. Both are the
    // "an enum type used as a template argument is unpinned" half of
    // #1192.
    nr->resolved_decl = d.enum_type_decl;
    // CB-163 — for a namespace-scoped enum, wrap the bare NameRef
    // in a QualifiedName(ns, E) so the inferred type matches a
    // param pattern spelled as `ns::E` (param-list keeps the
    // qualifier in the AST). Without this `infer_type(ns::X)`
    // yields plain `NameRef E` and `conversion_rank` rejects it
    // against the param's QualifiedName pattern.
    NodePtr typed = std::move(nr);
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (!s->ast_node) continue;
        if (s->ast_node->kind != NodeKind::NamespaceDecl) continue;
        if (s->ast_node->children.empty()
            || !s->ast_node->children[0]
            || s->ast_node->children[0]->kind != NodeKind::NameRef) continue;
        auto ns_ref = std::make_unique<Node>();
        ns_ref->kind = NodeKind::NameRef;
        ns_ref->text = s->ast_node->children[0]->text;
        ns_ref->start_loc = typed->start_loc;
        ns_ref->end_loc = typed->end_loc;
        auto qn = std::make_unique<Node>();
        qn->kind = NodeKind::QualifiedName;
        qn->start_loc = typed->start_loc;
        qn->end_loc = typed->end_loc;
        qn->resolved_decl = typed->resolved_decl;
        qn->children.push_back(std::move(ns_ref));
        qn->children.push_back(std::move(typed));
        typed = std::move(qn);
        // Only the immediate enclosing namespace matters for the
        // common `ns::E` shape; nested namespaces would need a
        // deeper walk but no current std-side surface exercises
        // that.
        break;
    }
    d.synthesized_type = std::move(typed);
    return d.synthesized_type.get();
}

// The declared return type of the function `decl` names, re-qualified
// for use OUTSIDE the namespace the function was written in. Shared by
// `infer_type`'s call/operator inference and its literal-operator
// inference (a `ud_suffix` literal is a call to its literal operator,
// [lex.ext]/2). `fn` must be `decl`'s FuncDef/FuncDecl AST node.
NodePtr resolved_return_type(const Declaration& decl, const Node& fn) {
    NodePtr ret = deep_copy(*fn.children[0]);
    // CB-160 — narrow qualification: only when the return type is a
    // QualifiedName whose FIRST segment names one of the function's
    // enclosing namespaces, prepend that namespace's parents. Catches
    // `chrono::year` written inside `namespace std::chrono { }` and
    // rewrites it to `std::chrono::year` for use sites outside that
    // namespace, without touching anything else.
    if (ret && ret->kind == NodeKind::QualifiedName
        && !ret->children.empty()
        && ret->children[0]
        && ret->children[0]->kind == NodeKind::NameRef) {
        std::string_view first_seg = ret->children[0]->text;
        // The match is against the innermost enclosing namespace
        // NAMED `first_seg`, not strictly the innermost namespace:
        // std/chrono's literal operators sit in
        // `std::chrono::literals::chrono_literals` yet still spell
        // their return types `chrono::day`, so stopping at the first
        // NamespaceDecl ancestor left them unqualifiable outside
        // `std::chrono` (#498). For the original CB-160 shape — the
        // return type written directly in the namespace it names —
        // the innermost ancestor IS the match and nothing changes.
        const Scope* s = decl.owning_scope;
        const Scope* inner_ns_scope = nullptr;
        while (s) {
            if (s->ast_node
                && s->ast_node->kind == NodeKind::NamespaceDecl
                && !s->ast_node->children.empty()
                && s->ast_node->children[0]
                && s->ast_node->children[0]->kind == NodeKind::NameRef
                && s->ast_node->children[0]->text == first_seg) {
                inner_ns_scope = s;
                break;
            }
            s = s->parent;
        }
        if (inner_ns_scope) {
            std::vector<std::string_view> outers;
            const Scope* p = inner_ns_scope->parent;
            while (p) {
                if (p->ast_node
                    && p->ast_node->kind == NodeKind::NamespaceDecl
                    && !p->ast_node->children.empty()
                    && p->ast_node->children[0]
                    && p->ast_node->children[0]->kind
                           == NodeKind::NameRef) {
                    outers.push_back(
                        p->ast_node->children[0]->text);
                }
                p = p->parent;
            }
            if (!outers.empty()) {
                auto qn = std::make_unique<Node>();
                qn->kind = NodeKind::QualifiedName;
                qn->start_loc = ret->start_loc;
                qn->end_loc = ret->end_loc;
                qn->resolved_decl = ret->resolved_decl;  // an alias is read through it
                for (auto it = outers.rbegin();
                     it != outers.rend(); ++it) {
                    auto nr = std::make_unique<Node>();
                    nr->kind = NodeKind::NameRef;
                    nr->text = *it;
                    nr->start_loc = ret->start_loc;
                    nr->end_loc = ret->end_loc;
                    qn->children.push_back(std::move(nr));
                }
                for (auto& c : ret->children) {
                    if (c) qn->children.push_back(std::move(c));
                }
                ret = std::move(qn);
            }
        }
    }
    return ret;
}

// The return-type node handed to `substitute_member_ret` is a COPY of
// the declaration's slot, and `resolved_decl` is the one payload field
// a copy deliberately drops (#472) — so `unwrap_alias` cannot follow a
// slot that merely NAMES a class-scope alias of the primary
// (`using reference = value_type&; reference operator[](size_type);` —
// the std container shape). Resolve such a name in the primary's own
// class scope instead, which is where the alias was declared, and
// splice its target in. Aliases chain (`reference` → `value_type&` →
// `T&`), hence the recursion and its depth bound; the caller's
// substitution then turns the primary's `T` into the receiver's arg.
// Names the caller is about to substitute (the template params) are
// left alone, and alias TEMPLATES are skipped — their own params would
// arrive unbound.
//
// `peelable` is false for a name that is NOT looked up in `cls`: a
// QualifiedName's non-first component is resolved in the scope its
// predecessor names, so `Other::reference` keeps Other's `reference`
// even when the receiver class declares an alias by that name.
// Peeling it against `cls` splices a foreign target into the middle
// of the qualified name and the caller reports a type nobody wrote
// (#521). Template ARGUMENTS of such a component are ordinary names
// in the current class scope, so only the template's own name is
// suppressed, not its args.
NodePtr peel_class_scope_aliases(const Node& n,
                                 const Scope& cls,
                                 const SubstitutionMap& mapping,
                                 int depth,
                                 bool peelable = true) {
    if (peelable && depth < 8 && n.kind == NodeKind::NameRef
        && mapping.find(n.text) == mapping.end()) {
        auto it = cls.by_name.find(n.text);
        if (it != cls.by_name.end() && it->second.size() == 1
            && it->second[0] && it->second[0]->ast_node
            && !it->second[0]->template_decl_node) {
            const Node& d = *it->second[0]->ast_node;
            const Node* target = nullptr;
            if (d.kind == NodeKind::UsingAliasDecl
                && d.children.size() >= 2) {
                target = d.children[1].get();
            } else if (d.kind == NodeKind::TypedefDecl
                       && !d.children.empty()) {
                target = d.children[0].get();
            }
            if (target) {
                return peel_class_scope_aliases(*target, cls, mapping,
                                                depth + 1);
            }
        }
    }
    NodePtr out = deep_copy(n);
    const bool qualified = out->kind == NodeKind::QualifiedName;
    const bool tail_tid =
        !peelable && out->kind == NodeKind::TemplateId;
    for (std::size_t i = 0; i < out->children.size(); ++i) {
        if (!out->children[i]) continue;
        bool child_peelable = true;
        if (qualified) child_peelable = i == 0 && peelable;
        else if (tail_tid) child_peelable = i != 0;
        out->children[i] = peel_class_scope_aliases(
            *out->children[i], cls, mapping, depth, child_peelable);
    }
    return out;
}

// The injected-class-name: inside `template<class T> struct It`, a
// member's return slot spelled bare `It` names the CURRENT
// INSTANTIATION, not the naked template. It is not a template
// parameter, so `substitute` below leaves it untouched and the caller
// ends up with a type that has no template arguments — an `auto`
// initialised from `it + 1` deduced `It` and every later use of the
// variable lowered to a Placeholder (#517 item 2). Rebind every such
// NameRef to the receiver's own TemplateId.
//
// Two positions are skipped, mirroring `peel_class_scope_aliases`:
// the HEAD of a TemplateId (a slot spelled `It<U>` already carries its
// own arguments) and any non-first component of a QualifiedName (that
// one is looked up in the scope its predecessor names, so a foreign
// `Other::It` must keep its own meaning).
void bind_injected_class_name(Node& n, std::string_view cls,
                              const Node& recv_tid) {
    const bool qualified = n.kind == NodeKind::QualifiedName;
    const bool template_id = n.kind == NodeKind::TemplateId;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        Node* c = n.children[i].get();
        if (!c) continue;
        if (template_id && i == 0) continue;
        if (qualified && i != 0) continue;
        if (c->kind == NodeKind::NameRef && c->text == cls) {
            n.children[i] = deep_copy(recv_tid);
            continue;
        }
        bind_injected_class_name(*c, cls, recv_tid);
    }
}

// #987 — a member's return type that NAMES A CLASS NESTED IN THE
// PRIMARY (`iterator find();` inside `template <class V> struct Map`)
// is invariant under substitution: the nested name mentions no
// template param, so `substitute` hands it straight back and the copy
// keeps the PRIMARY's nested class as its `resolved_decl`. Two things
// then go wrong for a caller asking what `auto it = m.find();` is:
// the primary's nested class still spells its members in `V`, and the
// BARE name `iterator` is not reachable by ordinary lookup from the
// call site at all — so `it->v` inferred nothing and the range-for
// over it lowered to `Placeholder "(Reference ?).begin"`.
// Re-pin such names to the RECEIVER INSTANCE's own nested class,
// whose members are already substituted.
//
// Deliberately narrow: only a NameRef whose text names a direct TYPE
// member of the PRIMARY's class scope is touched, and only when the
// receiver instance has a nested type of the same name. The node's
// spelling is untouched — this moves a pin, never a name, so the two
// canonical-spelling contracts stay where they are.
void rebind_nested_class_names(Node& n,
                               const Scope& primary_class_scope,
                               const Scope& instance_class_scope) {
    auto nested_type = [](const std::vector<Declaration*>* v)
                           -> const Declaration* {
        if (!v) return nullptr;
        for (Declaration* d : *v) {
            if (d && d->kind == DeclKind::Type
                && (d->introduced_scope
                    || (d->ast_node && d->ast_node->kind == NodeKind::EnumDecl))) {
                return d;
            }
        }
        return nullptr;
    };
    if (n.kind == NodeKind::NameRef && !n.text.empty()
        && nested_type(primary_class_scope.find_direct(n.text))) {
        if (const Declaration* inst =
                nested_type(instance_class_scope.find_direct(n.text))) {
            n.resolved_decl = inst;
            n.is_dependent = false;   // the instance's own class
        }
    }
    for (auto& c : n.children) {
        if (c) {
            rebind_nested_class_names(*c, primary_class_scope,
                                      instance_class_scope);
        }
    }
}

// The Class scope of a class Declaration: for a class TEMPLATE the
// `introduced_scope` is the TemplateParams wrapper and the members
// live one level down; for an instantiated spec it IS the Class
// scope. Same walk the member-access branch of `infer_type` does.
const Scope* class_member_scope(const Declaration* d) {
    if (!d || !d->introduced_scope) return nullptr;
    const Scope* s = d->introduced_scope;
    if (s->kind == ScopeKind::Class) return s;
    for (const Scope* c : s->children) {
        if (c && c->kind == ScopeKind::Class) return c;
    }
    return nullptr;
}

// C6 family L — the `operator()` of the closure class behind an
// IMMEDIATELY-INVOKED lambda, `[...](args)`.
//
// `resolve_callee` pins a CallExpr by looking its callee up BY NAME,
// and an IIFE's callee is a LambdaExpr node, not a name — so such a
// call is never pinned and every `expr.resolved_decl` arm of
// `infer_type` answered nothing: `auto x = [&]() -> T { … }();`
// stayed UNTYPED while the two-step `auto f = [&]() -> T { … };
// auto x = f();` typed fine (the second call's callee IS a name).
//
// The closure class is not missing at this point: `lower_lambdas`
// runs as pipeline pass #914, roughly 150 passes BEFORE
// `resolve_auto_types#1`, and stashes the class's synthesised name
// (`__lambda_N`) on the LambdaExpr's `text` — the same datum the
// `LambdaExpr` arm of `infer_type` already resolves to give a
// lambda OBJECT its type. So the call's type is the return type of
// that class's `operator()`, read through the very block that types
// a pinned call (deduced-`auto` body return and generic-lambda
// template deduction included), rather than off the LambdaExpr's
// own trailing-return child — which would answer only half the
// shapes and would answer them from a COPY of the body that
// `resolve_auto` has no reason to keep in step with the closure's.
//
// Conservative by construction: null unless the callee really is a
// LambdaExpr carrying a stashed name whose class exposes exactly
// one `operator()` Function. A generic lambda whose `operator()` is
// overloaded (it never is — one closure, one call operator, plus
// its instances) or a name that does not resolve keeps the old
// "answer nothing" behaviour.
const Declaration* iife_call_operator_decl(const Node& callee,
                                           SymbolTable& st,
                                           const Scope* scope) {
    const Node* c = ast_helpers::peel_parens(&callee);
    if (!c || c->kind != NodeKind::LambdaExpr || c->text.empty()) {
        return nullptr;
    }
    Node nr;
    nr.kind = NodeKind::NameRef;
    nr.text = c->text;
    nr.start_loc = c->start_loc;
    nr.end_loc = c->end_loc;
    const Declaration* cls =
        lookup_name_decl(nr, st, scope ? scope : &st.root());
    const Scope* body = class_member_scope(cls);
    if (!body) return nullptr;
    const auto* hit = body->find_direct(std::string_view("operator()"));
    if (!hit) return nullptr;
    const Declaration* only = nullptr;
    for (Declaration* op : *hit) {
        if (!op || op->kind != DeclKind::Function) continue;
        if (only) return nullptr;  // overloaded: not our shape
        only = op;
    }
    if (!only || !only->ast_node) return nullptr;
    return only;
}

// True when `t` holds an `auto` placeholder or a `decltype` operand
// anywhere: a lambda's return type the call cannot be typed from
// without the closure (deduction, or names of the lambda's own
// parameters).
bool type_needs_closure(const Node& t) {
    if (ast_helpers::is_auto_builtin(t) || t.kind == NodeKind::DecltypeExpr) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && type_needs_closure(*c)) return true;
    }
    return false;
}

// #2983 — the WRITTEN return type of an immediately-invoked lambda that
// has no closure: one in an alias template's type-id that names the
// alias's parameters (`template<class T> using L = decltype([]() -> T
// { return T{}; }());`), whose shared closure `lower_lambdas` withdraws
// because each specialization has a closure type of its own. The
// substituted copy's trailing return type IS the call's type
// ([expr.prim.lambda.closure]/1: the call operator's return type is
// the trailing-return-type) as long as the lambda is not generic and
// the type needs no deduction (`auto`, `decltype(auto)`) nor the
// lambda's own parameters (`decltype(x)`). Anything else stays untyped.
const Node* closureless_iife_written_return(const Node& callee) {
    const Node* c = ast_helpers::peel_parens(&callee);
    if (!c || c->kind != NodeKind::LambdaExpr || !c->text.empty()
        || c->children.size() < 4 || !c->children[1]
        || c->children[1]->kind != NodeKind::ParamList) {
        return nullptr;
    }
    for (const auto& p : c->children[1]->children) {
        if (p && p->kind == NodeKind::ParamDecl && !p->children.empty()
            && p->children[0] && type_needs_closure(*p->children[0])) {
            return nullptr;
        }
    }
    const Node* ret = nullptr;
    for (std::size_t i = 2; i + 1 < c->children.size(); ++i) {
        const Node* k = c->children[i].get();
        if (!k || k->kind == NodeKind::RequiresClause
            || k->kind == NodeKind::NoexceptSpec) {
            continue;
        }
        if (ret) return nullptr;
        ret = k;
    }
    if (!ret || type_needs_closure(*ret)) return nullptr;
    return ret;
}

// #1283 gap 4d — the bare leaf of a TemplateId's head (`TB` for
// `TB<int>` and for `ns::TB<int>`), which is what a class
// Declaration's `name` holds. Empty when the head is neither a
// NameRef nor a QualifiedName ending in one.
std::string_view template_id_leaf(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()
        || !tid.children[0]) {
        return {};
    }
    const Node& head = *tid.children[0];
    if (head.kind == NodeKind::NameRef) return head.text;
    if (head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()
        && head.children.back()->kind == NodeKind::NameRef) {
        return head.children.back()->text;
    }
    return {};
}

}  // namespace

// #1283 gap 4d — walk a class type's BASE chain to the specialization
// of `owner_name` (the class template that OWNS the member whose return
// type is being substituted) and hand back the base's TemplateId: the
// node whose ARGS map onto `owner`'s params.
//
// `struct Derived<T> : Base<double>` inherits `U& operator[](int)`
// from `Base`; the args that answer `U` are `Base<double>`'s, never
// `Derived<int>`'s. The receiver instance's own ClassDecl is where a
// concrete base survives — instantiation substitutes the BaseSpec, so
// a dependent base (`Derived<T> : Base<T>`) reads `Base<int>` there —
// which is also why this walks the INSTANCE
// (`resolve_class_decl_for_type`) and not the primary. Null when no
// base of that name is reachable; the caller then declines rather
// than guessing.
const Node* owner_base_specialization(const Node* type_node,
                                      std::string_view owner_name,
                                      SymbolTable& st, const Scope* scope,
                                      const InstanceRegistry* registry,
                                      int depth,
                                      std::vector<NodePtr>& storage) {
    if (!type_node || depth > 4 || owner_name.empty()) return nullptr;
    const Declaration* cls =
        resolve_class_decl_for_type(type_node, st, scope, registry);
    if (!cls || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    // Names in a base-specifier are spelled relative to the class that
    // wrote them, so resolve them from that class's own scope.
    const Scope* inner =
        cls->introduced_scope ? cls->introduced_scope : scope;
    const Node* found = nullptr;
    auto visit = [&](const Node& bs) {
        if (found || bs.children.empty() || !bs.children[0]) return;
        const Node* bt = strip_wrappers_and_aliases(bs.children[0].get(),
                                                    st, inner, registry);
        if (!bt) return;
        // #1283 gap 4i — `strip_wrappers_and_aliases` chases NAME
        // aliases only; an ALIAS TEMPLATE (`template <class X> using
        // BaseOf = Base<X>; template <class T> struct V : BaseOf<T>`)
        // still reads as a TemplateId spelling `BaseOf`, so the owner
        // match below failed and the mapping declined: `auto& r = v[0]`
        // kept the primary's dependent `U&` and lowered to the
        // half-typed `(Reference ?)`. Bind the alias template's own
        // parameters to the arguments written HERE — the only place
        // they exist — with the same reducer the canonical speller and
        // the instantiator use; `storage` (owned by the caller, which
        // reads the result long after this returns) keeps the
        // substituted node alive. Nothing changes when the head is a
        // real class template: the reducer answers null for it.
        if (bt->kind == NodeKind::TemplateId
            && template_id_leaf(*bt) != owner_name) {
            if (NodePtr reduced = try_reduce_alias_template_id(*bt, st)) {
                storage.push_back(std::move(reduced));
                if (const Node* peeled = strip_wrappers_and_aliases(
                        storage.back().get(), st, inner, registry)) {
                    bt = peeled;
                }
            }
        }
        if (bt->kind == NodeKind::TemplateId
            && template_id_leaf(*bt) == owner_name) {
            found = bt;
            return;
        }
        found = owner_base_specialization(bt, owner_name, st, inner, registry,
                                          depth + 1, storage);
    };
    for (const auto& c : cls->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) {
            visit(*c);
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& bs : c->children) {
                if (bs && bs->kind == NodeKind::BaseSpec) visit(*bs);
            }
        }
        if (found) break;
    }
    return found;
}

namespace {

// CB-72: a method / member operator picked on a class TEMPLATE spells
// its return type in the PRIMARY's template params (`T&`), even when
// the receiver is a concrete instance. Substitute those params from the
// receiver expression's TemplateId args so callers (resolve_callee, the
// picker, the lowerer's operator dispatch) see a concrete type instead
// of a dependent name. Returns null when the shape doesn't apply — the
// caller then keeps the unsubstituted return type.
NodePtr substitute_member_ret(const Declaration& member,
                               const Node& receiver,
                               const Node& ret,
                               SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry = nullptr) {
    if (!member.owning_scope
        || member.owning_scope->kind != ScopeKind::Class
        || !member.owning_scope->owning_decl
        || !member.owning_scope->owning_decl->template_decl_node) {
        return nullptr;
    }
    // #1283 gap 4d — the INSTANCE REGISTRY must travel with this
    // inference. Every other consumer in this function already takes
    // it (`strip_wrappers_and_aliases` below, and through it
    // `resolve_class_decl_for_type`), but the receiver's own type was
    // inferred WITHOUT it, and a class-template INSTANCE's scope is
    // reachable ONLY through the registry: the #729 deref leg answers
    // `*p` (`p` a `unique_ptr`) by looking up `operator*` in the
    // receiver instance's scope via `resolve_class_decl_for_type`,
    // which with no registry has neither its structural fallback nor
    // an instance to find and returns null. So `infer_type` of the
    // receiver `(*p)` came back NULL, this function bailed at the
    // `!base_t` guard, and the caller kept the PRIMARY's DEPENDENT
    // return slot (`reference` / `T&`), which `resolve_var_decl`
    // refuses via `mentions_dependent_name`. `auto& v = (*p)[0];` then
    // stayed `auto` forever and lowered to a half-typed
    // `(Reference ?)` whose every member call became a Placeholder.
    // #2260 — use the normalized operand type here too. A call such
    // as std::move(x) spells its return through remove_reference_t;
    // substituting the owner's parameters from that alias template's
    // arguments instead of the receiver class leaves the result dependent.
    NodePtr recv_t = infer_operand_type(receiver, st, scope, registry);
    const Node* base_t = recv_t.get();
    // Strip wrappers to find the TemplateId.
    while (base_t
           && (base_t->kind == NodeKind::ReferenceType
                || base_t->kind == NodeKind::PointerType
                || base_t->kind == NodeKind::QualifiedType)
           && !base_t->children.empty()) {
        base_t = base_t->children[0].get();
    }
    // #1235 — the receiver's declared type may be a type ALIAS
    // (`using NodePtr = std::unique_ptr<Node>;`), which hides the
    // TemplateId this substitution needs: without the peel the
    // member's `T&` return stayed DEPENDENT, `*ty` came back untyped
    // and `pick_best` then declined every overload set with more than
    // one candidate (`canonical::spell(*ty, out)` in cpplet's own
    // instantiate.cpp).
    if (base_t && base_t->kind != NodeKind::TemplateId) {
        if (const Node* peeled =
                strip_wrappers_and_aliases(base_t, st, scope, registry)) {
            base_t = peeled;
        }
    }
    if (!base_t || base_t->kind != NodeKind::TemplateId
        || base_t->children.size() < 2 || !base_t->children[1]) {
        return nullptr;
    }
    // #1283 gap 4d — the receiver's args answer the OWNER's params
    // only when the receiver's TemplateId denotes the owner's own
    // class template. For a member INHERITED from a base class
    // template it does not: `Derived<int> : Base<double>` mapped
    // `int` onto `Base`'s `U`, so `U& operator[](int)` came back
    // `int&` and `v = 1.5` truncated with no trap and no diagnostic.
    // Re-aim the mapping at the base chain's specialization of the
    // owner (`Base<double>`, `vector<double>`); when that cannot be
    // established, decline — a dependent return slot is loud
    // downstream, a wrongly-substituted one is not.
    const Declaration& owner_decl = *member.owning_scope->owning_decl;
    // #1283 gap 4i — owns any alias-template reduction the base walk
    // has to mint; `base_t` may point into it for the rest of this
    // function (the mapping, the injected-class-name rebind and the
    // `deep_copy(*base_t)` return all read it).
    std::vector<NodePtr> base_walk_storage;
    if (template_id_leaf(*base_t) != owner_decl.name) {
        const Node* via_base = owner_base_specialization(
            base_t, owner_decl.name, st, scope, registry, 0, base_walk_storage);
        if (!via_base || via_base->children.size() < 2
            || !via_base->children[1]) {
            return nullptr;
        }
        base_t = via_base;
    }
    const Node* tdecl =
        member.owning_scope->owning_decl->template_decl_node;
    if (tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.size() < 2
        || !tdecl->children[0]
        || tdecl->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node& params = *tdecl->children[0];
    const Node& targs = *base_t->children[1];
    SubstitutionMap mapping;
    SubstitutionPackMap pack_mapping;
    // #2736 — the owner is a PARTIAL specialisation (`template<class T>
    // struct P<T*>`): its parameters are not the receiver's arguments
    // in order but what matching its pattern against them deduces
    // ([temp.spec.partial.match]/2 — `P<int*>` binds `T = int`). Ask the
    // specialisation picker the instantiator asks; when it picks another
    // pattern for this receiver, the member is not the receiver's and
    // the substitution declines. `spec_match` owns the bindings.
    SpecMatch spec_match;
    if (owner_decl.specialization_of && owner_decl.specialization_args) {
        spec_match = select_specialization_for_template_id(
            st, *owner_decl.specialization_of, *base_t);
        if (spec_match.spec != &owner_decl) return nullptr;
        mapping = spec_match.spec_mapping;
        pack_mapping = spec_match.spec_pack_mapping;
    } else {
        for (std::size_t k = 0;
             k < params.children.size() && k < targs.children.size(); ++k) {
            const Node& p = *params.children[k];
            const Node* pname = p.kind == NodeKind::TemplateTypeParam
                    || p.kind == NodeKind::TemplateNonTypeParam
                ? ast_helpers::template_param_name_node(p) : nullptr;
            if (!pname) continue;
            if (p.is_pack) {   // the last one: it takes the rest
                auto& pack = pack_mapping[pname->text];
                for (std::size_t a = k; a < targs.children.size(); ++a)
                    pack.push_back(targs.children[a].get());
                break;
            }
            mapping[pname->text] = targs.children[k].get();
        }
    }
    if (mapping.empty() && pack_mapping.empty()) return nullptr;
    // A slot spelled through a class-scope alias (`reference`) carries
    // no `resolved_decl` on this copy, so peel it by name against the
    // primary's class scope first — otherwise `substitute` finds no
    // template param to replace and the caller keeps a dependent name.
    NodePtr peeled =
        peel_class_scope_aliases(ret, *member.owning_scope, mapping, 0);
    SubstitutionResult sr = substitute(peeled ? *peeled : ret, mapping,
                                       pack_mapping, st.target_info());
    if (!sr.ok || !sr.tree) return nullptr;
    const std::string_view cls_name =
        member.owning_scope->owning_decl->name;
    if (!cls_name.empty()) {
        if (sr.tree->kind == NodeKind::NameRef
            && sr.tree->text == cls_name) {
            return deep_copy(*base_t);
        }
        bind_injected_class_name(*sr.tree, cls_name, *base_t);
    }
    // Wave d10 F5 — the receiver's INSTANCE is only looked up here,
    // never requested, so a caller with no registry of its own (the
    // scope-less answer of a `decltype` template argument, and through
    // it the `decltype` slot answered below) reads the pipeline's
    // read-only view (`SymbolTable::instance_registry`, c6f4b). Without
    // it a nested defaulted `<=>` — `P1<P1<int>>`'s `decltype(std::
    // declval<const P1<int>&>() <=> …)` — found no `P1<int>` scope for
    // the inner operator, its own `decltype` stayed opaque, and
    // `decltype(a <=> b)` named no comparison category.
    const InstanceRegistry* lookup_registry =
        registry ? registry : st.instance_registry();
    // #987 — re-pin any nested-class name the substitution left alone
    // to the receiver instance's own nested class (see the comment on
    // `rebind_nested_class_names`).
    const Scope* inst_scope = class_member_scope(
        resolve_class_decl_for_type(base_t, st, scope, lookup_registry));
    if (inst_scope && inst_scope != member.owning_scope) {
        rebind_nested_class_names(*sr.tree, *member.owning_scope,
                                  *inst_scope);
    }
    // A declared return type `decltype(e)` ([dcl.type.decltype]/1)
    // denotes the type of `e`. The substitution above only re-spelled
    // `e` in the receiver's arguments, and a copy across the template
    // boundary keeps none of `e`'s function pins (C-2, substitute.cpp):
    // handed back as is, it is an opaque `decltype` node no caller can
    // read a class from — `(t <=> u) < 0` over `decltype(declval<const
    // B<T>&>() <=> …) operator<=>(…)` found no `operator<` for the
    // category, and the built-in `<` compared a struct. The receiver's
    // INSTANCE holds the same declaration re-resolved in its own scopes
    // (the instantiator's one re-resolution), so its written slot is
    // answered as `infer_type` answers a non-template callee's
    // `decltype` return. The instance's member is the one declared at
    // the same source position; with no single such member, or a
    // result that still has an open slot, the `decltype` spelling stays.
    if (sr.tree->kind == NodeKind::DecltypeExpr && inst_scope
        && inst_scope != member.owning_scope && member.ast_node) {
        const Node* slot = nullptr;
        int matches = 0;
        if (const auto* cands = inst_scope->find_direct(member.name)) {
            const SourceLocation& at = member.ast_node->start_loc;
            for (const Declaration* d : *cands) {
                const Node* fn = d ? d->ast_node : nullptr;
                if (!fn || d->is_template
                    || (fn->kind != NodeKind::FuncDef
                        && fn->kind != NodeKind::FuncDecl)
                    || fn->start_loc.offset != at.offset
                    || fn->start_loc.line != at.line
                    || fn->start_loc.column != at.column
                    || fn->children.empty() || !fn->children[0]) {
                    continue;
                }
                ++matches;
                slot = fn->children[0].get();
            }
        }
        if (matches == 1 && slot->kind == NodeKind::DecltypeExpr) {
            if (NodePtr denoted = infer_decltype_type(*slot, st, nullptr,
                                                      lookup_registry)) {
                std::function<bool(const Node&)> open_slot =
                    [&](const Node& t) -> bool {
                        if (t.is_dependent
                            || t.kind == NodeKind::DecltypeExpr) {
                            return true;
                        }
                        if (t.kind == NodeKind::BuiltinType
                            && t.keyword_id == KeywordId::Auto) {
                            return true;
                        }
                        for (const auto& c : t.children) {
                            if (c && open_slot(*c)) return true;
                        }
                        return false;
                    };
                if (!open_slot(*denoted)) return denoted;
            }
        }
    }
    // Wave d10 F5 — an `operator<=>` whose `decltype` return could not be
    // answered from the receiver's instance (not filed yet, or filed but
    // its slot not resolved yet) has NO answer yet, not the opaque
    // spelling: its result is a comparison category, read by the folds
    // that commit early — `std::is_same_v<…>` in an `if`, a class
    // template's default template argument `class C = decltype(std::
    // declval<const P1<T>&>() <=> …)` — and an opaque `decltype` there
    // was folded as "not `strong_ordering`" for good, while a
    // `static_assert` of the same expression, asked later, held. Left
    // unanswered, the question stays open until the instance can answer
    // it. A defaulted `<=>` of a class template returns such a
    // `decltype` (derive_comparison_ops.cpp); other members keep the
    // spelling, which a late `auto` still lowers.
    if (sr.tree->kind == NodeKind::DecltypeExpr
        && member.name == "operator<=>") {
        return nullptr;
    }
    return std::move(sr.tree);
}

// Defined beside `infer_operand_type`.
NodePtr answer_instance_member_alias_leaf(const Node& t, SymbolTable& st,
                                          const Scope* scope,
                                          const InstanceRegistry* registry);

// A Declaration that names a FUNCTION has no type slot
// (`type_slot_of` returns null), but its type is synthesisable:
// `FunctionType(ret_type, params)`. Shared by `infer_type`'s NameRef
// leg (`auto fp = freefunc;`) and its QualifiedName leg
// (`&S::get` — #828). Returns null when `d` is not a function.
NodePtr synth_function_type(const Declaration& d, const Node& expr) {
    if (!d.ast_node
        || (d.ast_node->kind != NodeKind::FuncDef
            && d.ast_node->kind != NodeKind::FuncDecl)
        || d.ast_node->children.size() < 3) {
        return nullptr;
    }
    auto fnt = std::make_unique<Node>();
    fnt->kind = NodeKind::FunctionType;
    fnt->start_loc = expr.start_loc;
    fnt->end_loc = expr.end_loc;
    // Propagate the function's exception spec onto its FunctionType —
    // needed for [conv.fctptr] ranking in the overload picker.
    fnt->is_noexcept = d.ast_node->is_noexcept;
    fnt->children.push_back(deep_copy(*d.ast_node->children[0]));
    // Parameter names and default arguments are not part of a function
    // type. Preserve the type slot even when it is itself a NameRef
    // (an alias, class or enum name), rather than filtering by node kind.
    NodePtr pl = deep_copy(*d.ast_node->children[2]);
    for (auto& pd : pl->children) {
        if (pd && pd->kind == NodeKind::ParamDecl) {
            // ParamDecl shape: [Type, NameRef?, Init?]. #2168.
            while (pd->children.size() > 1) pd->children.pop_back();
        }
    }
    fnt->children.push_back(std::move(pl));
    return fnt;
}

// `infer_type` reads a template-id that nothing pinned as a type, `type`. An operand
// `e` of `&` or `decltype` is none.
static bool is_the_operand_itself(const Node& type, const Node& e) {
    return e.kind == NodeKind::TemplateId && type.kind == NodeKind::TemplateId
        && type.start_loc.line == e.start_loc.line && type.start_loc.column == e.start_loc.column
        && !e.children.empty() && !type.children.empty() && e.children[0] && type.children[0]
        && e.children[0]->kind == type.children[0]->kind && e.children[0]->text == type.children[0]->text;
}

// The call `a.operator@(b)` that `a @ b`, `@a` or `a@` stands for ([over.match.oper]/3).
static NodePtr member_operator_call(const Node& e, std::string_view name) {
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = e.start_loc;
        n->end_loc = e.end_loc;
        n->tu_index = e.tu_index;
        n->tu_order = e.tu_order;
        return n;
    };
    if (e.children.empty() || !e.children[0]) return nullptr;
    NodePtr member = node(NodeKind::NameRef);
    member->text = name;
    NodePtr access = node(NodeKind::MemberAccess);
    access->punct_id = PunctuatorId::Dot;
    access->children.push_back(deep_copy(*e.children[0]));
    access->children.push_back(std::move(member));
    NodePtr args = node(NodeKind::ArgList);
    for (std::size_t i = 1; i < e.children.size(); ++i) {
        if (!e.children[i]) return nullptr;
        args->children.push_back(deep_copy(*e.children[i]));
    }
    if (e.kind == NodeKind::PostfixUnaryOp) {
        NodePtr zero = node(NodeKind::IntegerLit);
        zero->text = "0";
        args->children.push_back(std::move(zero));
    }
    NodePtr call = node(NodeKind::CallExpr);
    call->children.push_back(std::move(access));
    call->children.push_back(std::move(args));
    return call;
}

}  // namespace

// See deduce.h. Unary + and * need that type before auto deduction.
NodePtr closure_pointer_type(const Node& type, const Node& src,
                             SymbolTable& st, const Scope* scope,
                             const InstanceRegistry* registry) {
    const Declaration* cls = resolve_class_decl_for_type(&type, st, scope, registry);
    if (!cls || !cls->ast_node
        || cls->ast_node->lambda_pointer_conversion != LambdaPointerConversion::Available) {
        return nullptr;
    }
    const Scope* body = class_member_scope(cls);
    const auto* hit = body ? body->find_direct(std::string_view("operator()")) : nullptr;
    if (!hit || hit->size() != 1 || !(*hit)[0] || (*hit)[0]->is_template) return nullptr;
    NodePtr ft = synth_function_type(*(*hit)[0], src);
    if (!ft) return nullptr;
    if (type_contains_auto_anchor(*ft->children[0])) {
        NodePtr ret = infer_auto_return_type(*(*hit)[0]->ast_node, st,
                                             body, registry);
        if (!ret || type_contains_auto_anchor(*ret)) return nullptr;
        ft->children[0] = std::move(ret);
    }
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = src.start_loc;
    ptr->end_loc = src.end_loc;
    ptr->children.push_back(std::move(ft));
    return ptr;
}

namespace {

// #1983 r2 — copy a non-static member function's own cv / ref
// qualifiers (FuncDef / FuncDecl: `keyword_id` = Const,
// `is_volatile_method`, `punct_id` = Amp / LogicalAnd) onto the
// FunctionType synthesised for it — the SAME carriers
// func_pointer.cpp's `stamp_member_fn_suffix` writes on a declared
// member-pointer type, so `types_equal`, the canonical speller and
// `lower_type` read one fact on both sides. A no-op for anything
// that is not a FunctionType of a member function.
void stamp_member_fn_quals_from_decl(Node& fnt, const Declaration& d) {
    if (fnt.kind != NodeKind::FunctionType) return;
    if (d.kind != DeclKind::Function || d.is_static_member) return;
    const Node* fd = d.ast_node;
    if (!fd || (fd->kind != NodeKind::FuncDef
                && fd->kind != NodeKind::FuncDecl)) return;
    if (fd->keyword_id == KeywordId::Const) fnt.keyword_id = KeywordId::Const;
    if (fd->is_volatile_method) fnt.is_volatile_method = true;
    if (fd->punct_id == PunctuatorId::Amp
        || fd->punct_id == PunctuatorId::LogicalAnd) {
        fnt.punct_id = fd->punct_id;
    }
}

// #828 — [expr.unary.op]/4: `&C::m` on a NON-STATIC member yields a
// POINTER TO MEMBER (`int (C::*)()` / `int C::*`), not the ordinary
// pointer `&expr` produces everywhere else. Returns the owning class
// Declaration when `operand` names such a member, null otherwise —
// null keeps the caller on its historical PointerType leg, which is
// the right answer for `&C::static_fn`, `&C::static_data` and every
// namespace-qualified name.
//
// Gated on the QUALIFIED spelling because that is the only one the
// grammar allows for a pointer-to-member ([expr.unary.op]/4: the
// operand must be a qualified-id); a bare `&m` inside the class is
// not one.
const Declaration* addressed_member_decl(const Node& operand) {
    const Declaration* d = nullptr;
    if (operand.kind == NodeKind::TemplateId) {
        // #2005 — `&C::tg<int>` / `&Tm<int>::tg<int>`: a QUALIFIED
        // template-id naming a member function template specialisation.
        // `pin_single_specialization` pins the TemplateId to the
        // specialisation; the primary (still a template) has no type.
        if (operand.children.empty() || !operand.children[0]
            || operand.children[0]->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        d = operand.resolved_decl;
        if (!d || d->template_decl_node) return nullptr;
        // `static` is recorded on the PRIMARY template's Declaration
        // only (scope_builder); the instance's never carries it. Read
        // it there — the instance's back-pointer, else the head's pin
        // to the member template — and answer the ordinary pointer
        // when the primary is unknown: `&S::stg<int>` of a STATIC
        // member template is `int (*)(int)` ([expr.unary.op]/3), and a
        // member pointer for it made `f(14)` a "pointer to member
        // called as a function".
        const Declaration* primary = d->specialization_of;
        if (!primary) {
            const Node& head = *operand.children[0];
            primary = head.resolved_decl;
            if (!primary && !head.children.empty() && head.children.back())
                primary = head.children.back()->resolved_decl;
            if (primary && !primary->template_decl_node) primary = nullptr;
        }
        if (!primary || primary->is_static_member) return nullptr;
    } else if (operand.kind == NodeKind::QualifiedName) {
        // The pin lands on the QualifiedName itself or on its trailing
        // segment, depending on which resolve pass got there first.
        d = operand.resolved_decl;
        if (!d && !operand.children.empty() && operand.children.back()) {
            d = operand.children.back()->resolved_decl;
        }
    } else {
        return nullptr;
    }
    if (!d || d->is_static_member) return nullptr;
    if (d->kind != DeclKind::Function && d->kind != DeclKind::Variable) {
        return nullptr;
    }
    // A member of a NAMESPACE (`&N::f`) is an ordinary pointer; only
    // a class member becomes a pointer to member.
    const Scope* owner = d->owning_scope;
    if (!owner || owner->kind != ScopeKind::Class || !owner->owning_decl) {
        return nullptr;
    }
    return d;
}

}  // namespace

ReadThroughCaptures::ReadThroughCaptures() { ++t_read_through_captures; }
ReadThroughCaptures::~ReadThroughCaptures() { --t_read_through_captures; }

// c6f4b — the value category [temp.deduct.call]/3 reads for a
// forwarding-reference parameter. `is_lvalue_expr_shape` judges a call
// by its callee's DECLARED return slot through the pin
// ([expr.call]/14: an lvalue iff the result type is an lvalue
// reference); a call pinned to a function TEMPLATE — `declval<V&>()`
// in an alias template's type-id copied out of its definition context,
// bound there to the template, not to an instance — declares `T&&`,
// and only the SUBSTITUTED result type says `V&`. `inferred` is
// `infer_type`'s answer for that call, which IS the substituted
// return type (the pinned-function arm deduces and substitutes it), so
// an lvalue-reference answer makes the call an lvalue. Every other
// shape keeps the shape predicate's answer.
//
// #2076 — `inferred` is read through the ONE return-type category reader
// (`value_category::return_type_category`), which follows a PINNED alias
// before it tests for a reference: a call pinned to an instance member
// answers its DECLARED return slot, `reference` (`using reference =
// value_type&;`), not a written `T&` — so `isref(v.back())` deduced
// `T = int` instead of `int&` once the call was pinned (the unpinned
// arm splices the alias chain and answered `int&`).
bool arg_is_lvalue_for_deduction(const Node& arg,
                                 const Node& inferred,
                                 SymbolTable& st,
                                 const Scope* scope) {
    // #2913 — a data member of an xvalue / prvalue object, or an element
    // of such an array member, is an XVALUE ([expr.ref]/6.2,
    // [expr.sub]/2), which the shape rule below reads as an lvalue (it
    // cannot see the member's declaration). The overload ranker's
    // category (`argument_value_category`, overload.cpp's
    // `member_access_category`) proves it, and its reference-binding
    // check then refuses the `U&` this deduced — so `fwd(S{}.i)` with
    // `fwd(T&&)` had NO viable candidate. Deduce from the same answer —
    // for the BUILT-IN shapes only (a user-defined `operator[]` / `->`
    // answers below by its return type, as before). So of `E1.*E2`, a
    // conditional and a comma, which pass such a category on.
    // `decltype(r)(r)` and `static_cast<decltype(r)&&>(r)`: only the type says it for the name `r`
    // of a structured binding.
    const Node* const written = ast_helpers::peel_parens(&arg);
    const Node* to = (written->kind == NodeKind::CastExpr || written->kind == NodeKind::NamedCast)
            && !written->children.empty()
        ? written->children[0].get() : value_category::functional_cast_target(*written);
    while (to && to->kind == NodeKind::ReferenceType && !to->children.empty()) to = to->children[0].get();
    if (value_category::has_category_of_operands(arg) || (to && to->kind == NodeKind::DecltypeExpr)) {
        // `inferred` carries the const a member of a const object
        // takes ([expr.ref]/6.2 combines the cv of E1 and E2, and an
        // array's cv is its elements', [basic.type.qualifier]/3), so
        // `k(std::move(cs).c)` deduces `T = const C` and a forwarding
        // sink copies (wave-d10: this replaces the review's
        // "every object link provably non-const" fallback).
        const refbind::Category c =
            argument_value_category(arg, &inferred, st, scope);
        if (c != refbind::Category::Unknown) return c == refbind::Category::LValue;
    }
    // The call of an operator function has the category of what it returns ([over.match.oper]/2,
    // [expr.call]/14). A class template writes that with its own parameters (`Ref operator*() const`),
    // which says nothing; `inferred` is the type of this call.
    if (value_category::called_operator(*written)) {
        const value_category::OpCallCategory c = value_category::return_type_category(&inferred);
        if (c != value_category::OpCallCategory::Builtin) return c == value_category::OpCallCategory::LValue;
    }
    if (value_category::is_lvalue_expr_shape(arg)) return true;
    return arg.kind == NodeKind::CallExpr
        && value_category::return_type_category(&inferred)
               == value_category::OpCallCategory::LValue;
}

// c6f4b r2 — cost of the call-through-object arm of `infer_type`.
// The arm (collector + `pick_best` + the registry probe + a re-infer)
// is asked the SAME question thousands of times per TU: the key hook
// and the IR type lowerer re-expand one alias-template type-id
// (`iterator_t<V>`) into a fresh transient copy at every spelling,
// 265 distinct call sites answered ~8900 times on
// tests/std/ranges/take_drop_view. Two cuts, neither of which may
// change an answer:
//   * a TYPE-DEPENDENT argument makes the call type-dependent
//     ([temp.dep.expr]/3) — no `operator()` can be selected, so the
//     arm answers nothing before collecting;
//   * a POSITIVE answer is memoised on the exact inputs the picker
//     reads: the object (Variable), the callee as written, and per
//     argument its inferred type (structurally, pins included) and
//     the value category deduction reads — plus the scope, the symbol
//     table, the registry and the registry's SIZE (a later instance
//     can only turn "no answer" into an answer, so negative answers
//     are never stored). An argument with no inferred type is not
//     memoised at all.
static bool c6f4b_any_dependent(const Node& t) {
    if (t.is_dependent) return true;
    for (const auto& c : t.children) {
        if (c && c6f4b_any_dependent(*c)) return true;
    }
    return false;
}

void append_node_shape(const Node& t, std::string& out) {
    out += std::to_string(static_cast<int>(t.kind));
    out += ',';
    out += std::to_string(static_cast<int>(t.keyword_id));
    out += ',';
    out += std::to_string(static_cast<int>(t.punct_id));
    out += ',';
    out += std::to_string(static_cast<unsigned long long>(t.type_modifiers));
    out += ',';
    out += std::to_string(static_cast<long long>(t.int_value));
    out += ',';
    out += std::to_string(reinterpret_cast<std::uintptr_t>(t.resolved_decl));
    out += ',';
    if (t.kind == NodeKind::FloatLit) {   // by its bits: `0.0` and `-0.0` are two arguments
        std::uint64_t bits = 0;
        static_assert(sizeof bits == sizeof t.float_value);
        std::memcpy(&bits, &t.float_value, sizeof bits);
        out += std::to_string(bits);
        if (t.float_ext()) {
            out += '/' + std::to_string(t.float_ext_sig_hi()) + '/' + std::to_string(t.float_ext_sig()) + '/'
                + std::to_string(t.float_ext_se());
        }
        out += ',';
    }
    if (t.int_literal_form) {   // `char16_t(1)` and `short(1)` differ in the type that is stamped on them
        out += '#' + std::to_string(static_cast<int>(t.int_literal_form)) + ',';
    }
    ast_helpers::append_function_type_flags(t, out);
    out += t.text;
    if (!t.ud_suffix.empty()) (out += '_') += t.ud_suffix;
    out += '(';
    for (const auto& c : t.children) {
        if (c) append_node_shape(*c, out);
        else out += '-';
        out += ';';
    }
    out += ')';
}

struct C6f4bObjectCallMemo {
    const SymbolTable* st = nullptr;
    std::unordered_map<std::string, NodePtr> answers;
};

// See `UntypedObjectCalls`.
struct UntypedObjectCallMemo {
    const int* pins = nullptr;
    int pins_seen = 0;
    std::size_t entries_seen = 0;
    std::unordered_set<std::string> calls;
};
static UntypedObjectCallMemo& untyped_object_call_memo() {
    static thread_local UntypedObjectCallMemo memo;
    return memo;
}
// The calls that are known to have no type as things stand; null when nobody keeps them.
static std::unordered_set<std::string>* untyped_object_calls(const SymbolTable& st) {
    UntypedObjectCallMemo& memo = untyped_object_call_memo();
    if (!memo.pins || !st.instance_registry()) return nullptr;
    const std::size_t entries = st.instance_registry()->entries().size();
    if (memo.pins_seen != *memo.pins || memo.entries_seen != entries) {
        memo.calls.clear();
        memo.pins_seen = *memo.pins;
        memo.entries_seen = entries;
    }
    return &memo.calls;
}

static C6f4bObjectCallMemo& c6f4b_object_call_memo_storage() {
    static thread_local C6f4bObjectCallMemo memo;
    return memo;
}

static C6f4bObjectCallMemo& c6f4b_object_call_memo(const SymbolTable& st) {
    C6f4bObjectCallMemo& memo = c6f4b_object_call_memo_storage();
    if (memo.st != &st) {
        memo.answers.clear();
        memo.st = &st;
    }
    return memo;
}

// See deduce.h. The class is found by ordinary qualified lookup from
// the global scope — the same lookup `std::strong_ordering` written in
// the program performs — and the node is pinned so every consumer
// (`lower_type`, the canonical speller, overload ranking) resolves it
// from ANY scope, as the synthesized `initializer_list` head is.
NodePtr rewrite_reversed_builtin_spaceship(const Node& expr, SymbolTable& st,
                                           const Scope* scope,
                                           const InstanceRegistry* registry) {
    if (expr.kind != NodeKind::BinaryOp || expr.punct_id != PunctuatorId::Spaceship
        || !expr.is_rewritten_spaceship || !expr.is_reversed_operands
        || expr.rewritten_zero_cmp || !expr.resolved_decl) return nullptr;
    NodePtr call = deep_copy(expr);
    call->is_rewritten_spaceship = false;
    call->rewritten_zero_cmp = nullptr;
    NodePtr type = infer_operand_type(*call, st, scope, registry);
    const Node* core = type.get();
    for (int hop = 0; core && hop < 16; ++hop) {
        if (core->kind == NodeKind::QualifiedType || core->kind == NodeKind::ReferenceType)
            core = core->children.empty() ? nullptr : core->children[0].get();
        else if (const Node* alias = value_category::alias_hop_through_pin(core)) core = alias;
        else break;
    }
    if (!core) return nullptr;
    const auto integer = semantics::int_kind_of(*core);
    // Mixed bool/integer spaceship is ill-formed; 0 is an int.
    if ((!integer || *integer == target::IntKind::Bool)
        && !semantics::float_kind_of(*core, st.target_info())) return nullptr;
    auto zero = std::make_unique<Node>();
    zero->kind = NodeKind::IntegerLit;
    zero->int_value = 0;
    zero->start_loc = expr.start_loc;
    zero->end_loc = expr.end_loc;
    auto rewritten = std::make_unique<Node>();
    rewritten->kind = NodeKind::BinaryOp;
    rewritten->punct_id = PunctuatorId::Spaceship;
    rewritten->start_loc = expr.start_loc;
    rewritten->end_loc = expr.end_loc;
    rewritten->tu_index = expr.tu_index;
    rewritten->children.push_back(std::move(zero));
    rewritten->children.push_back(std::move(call));
    return rewritten;
}

namespace {
// A fresh `std::<cat>` QualifiedName for the class the program's own
// header declares, pinned as `std_comparison_category_type` documents
// (deduce.h); null when that header was not included.
NodePtr std_class_type(SymbolTable& st, std::string_view cat,
                       const Node& loc_src) {
    LookupRequest req;
    req.path = {std::string_view("std"), cat};
    req.from_scope = &st.root();
    req.kind = LookupKind::Ordinary;
    const Declaration* cls = nullptr;
    for (const Declaration* d : lookup(st, req).candidates) {
        if (d && d->kind == DeclKind::Type) { cls = d; break; }
    }
    if (!cls) return nullptr;
    const Declaration* ns = nullptr;
    {
        LookupRequest nreq;
        nreq.path = {std::string_view("std")};
        nreq.from_scope = &st.root();
        nreq.kind = LookupKind::Ordinary;
        for (const Declaration* d : lookup(st, nreq).candidates) {
            if (d && d->kind == DeclKind::Namespace) { ns = d; break; }
        }
    }
    auto name = [&](std::string_view text, const Declaration* pin) {
        auto n = std::make_unique<Node>();
        n->kind = NodeKind::NameRef;
        n->text = text;
        n->start_loc = loc_src.start_loc;
        n->end_loc = loc_src.start_loc;
        n->resolved_decl = pin;
        return n;
    };
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedName;
    q->start_loc = loc_src.start_loc;
    q->end_loc = loc_src.end_loc;
    q->resolved_decl = cls;
    q->children.push_back(name("std", ns));
    q->children.push_back(name(cat, cls));
    return q;
}
}  // namespace

NodePtr std_comparison_category_type(SymbolTable& st, bool partial,
                                     const Node& loc_src) {
    return std_class_type(st,
                          partial ? std::string_view("partial_ordering")
                                  : std::string_view("strong_ordering"),
                          loc_src);
}

namespace {
// The per-TU memo of `tu_declares_nonmember_operator`. Keyed by the
// SymbolTable's address, which is a local of `run_pipeline` and so is
// REUSED by the next Compiler in the same process — hence it lives here
// and `reset_deduce_process_state` clears it (#291: N inputs behave as N
// processes; w118 r8).
struct NonmemberOperatorMemo {
    const SymbolTable* st;
    std::string op;
    std::size_t n;
    std::size_t scanned;
    bool found;
};
std::vector<NonmemberOperatorMemo>& nonmember_operator_memos() {
    static thread_local std::vector<NonmemberOperatorMemo> memos;
    return memos;
}
}  // namespace

// See deduce.h. The address test above stays as the in-run guard; this
// is the per-Compiler one (#291: N inputs behave as N processes).
UntypedObjectCalls::UntypedObjectCalls(const int& pins) : before_(untyped_object_call_memo().pins) {
    untyped_object_call_memo().pins = &pins;
    untyped_object_call_memo().calls.clear();
}
UntypedObjectCalls::~UntypedObjectCalls() {
    untyped_object_call_memo().pins = before_;
    untyped_object_call_memo().calls.clear();
}

void reset_deduce_process_state() {
    C6f4bObjectCallMemo& memo = c6f4b_object_call_memo_storage();
    memo.answers.clear();
    memo.st = nullptr;
    nonmember_operator_memos().clear();
    clear_satisfaction_cache();
}

// w118 (#2136) — see deduce.h.
UnevaluatedOperandScope::UnevaluatedOperandScope(const Scope* scope)
    : scope_(scope), saved_(t_unevaluated_operand) {
    t_unevaluated_operand = this;
}

UnevaluatedOperandScope::~UnevaluatedOperandScope() {
    t_unevaluated_operand = saved_;
}

NodePtr infer_unevaluated_type(const Node& expr, SymbolTable& st,
                               const Scope* scope) {
    UnevaluatedOperandScope unevaluated(scope);
    semantics::NttpArgEvaluationForeignQuestion foreign_question;   // gc
    return infer_type(expr, st, scope);
}

namespace {
// w118 r2 (#2136) — a qualified name `Q::m` in a type with neither the
// name nor its last component pinned (and not dependent).
bool names_unlooked_member(const Node& t) {
    if (t.is_dependent) return false;
    if (t.kind == NodeKind::QualifiedName && !t.resolved_decl
        && !t.children.empty() && t.children.back()
        && t.children.back()->kind == NodeKind::NameRef
        && !t.children.back()->resolved_decl
        && !t.children.back()->is_dependent) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && names_unlooked_member(*c)) return true;
    }
    return false;
}

// w118 r2 (#2136) — does the operand hold a call by name that nothing
// has pinned yet — the calls `infer_type`'s unevaluated arm answers
// through the ranker (the same guard)?
bool has_unpinned_named_call(const Node& n) {
    if (n.kind == NodeKind::CallExpr && !n.resolved_decl
        && n.children.size() >= 2 && n.children[0] && n.children[1]
        && n.children[1]->kind == NodeKind::ArgList
        && (n.children[0]->kind == NodeKind::NameRef
            || n.children[0]->kind == NodeKind::QualifiedName
            || n.children[0]->kind == NodeKind::TemplateId
            || n.children[0]->kind == NodeKind::MemberAccess)) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && has_unpinned_named_call(*c)) return true;
    }
    return false;
}

// w118 r2 (#2136) — is the operand TYPE-DEPENDENT ([temp.dep.expr]/3):
// a dependent name in it, or an id-expression naming a variable /
// parameter / member declared with a dependent type (`x` of a generic
// lambda's `auto x`, `t` of `T t`)?
// #2729 — and [temp.dep.expr]/3.3: an id-expression naming a variable
// declared with a PLACEHOLDER type whose initializer is type-dependent
// (`auto x = u;`, `const auto y = u;` for `U u`, and a structured
// binding `auto& [c, n] = t;` for `T& t`): the slot says `auto`,
// nothing in it is dependent, yet its type is the instance's.
// `depth` bounds the walk through such initializers.
//
// #2729 — also a declared type that names the INJECTED-CLASS-NAME of
// an enclosing class template ([temp.dep.type]/1: the current
// instantiation, `S` for `S<T>` inside `S`'s own definition — `const
// S& o` of a member function). The name is pinned to the class
// template itself and carries no flag; it is dependent only where the
// declaration lives inside that template (a bare template name
// elsewhere is a placeholder for a deduced class type, not this).
bool names_enclosing_class_template(const Node& t, const Scope* where) {
    if (t.kind == NodeKind::TemplateId) {
        // `S<int>` names a specialization; its arguments decide.
        for (std::size_t i = 1; i < t.children.size(); ++i) {
            if (t.children[i]
                && names_enclosing_class_template(*t.children[i], where)) {
                return true;
            }
        }
        return false;
    }
    if (t.kind == NodeKind::NameRef && t.resolved_decl
        && t.resolved_decl->is_template && t.resolved_decl->ast_node
        && t.resolved_decl->ast_node->kind == NodeKind::ClassDecl) {
        for (const Scope* s = where; s; s = s->parent) {
            if (s->ast_node == t.resolved_decl->ast_node) return true;
        }
        return false;
    }
    for (const auto& c : t.children) {
        if (c && names_enclosing_class_template(*c, where)) return true;
    }
    return false;
}

// #2729 — `N` of `template<int N>` is VALUE-dependent only
// ([temp.dep.constexpr]/2): its type is `int` in every instance, so
// `auto x = N;` is not a type-dependent declaration and `decltype(x)`
// is `int` in the pattern already. The flag on the NameRef does not
// tell a non-type parameter from a type parameter (a dependent name is
// left unpinned), so the parameter is looked up from the scope the
// expression was written in; without a symbol table or a scope the
// answer stays the conservative "dependent".
bool names_value_dependent_only_nttp(const Node& n, const SymbolTable* st,
                                     const Scope* scope) {
    if (!st || !scope || n.kind != NodeKind::NameRef || n.resolved_decl
        || n.text.empty()) {
        return false;
    }
    LookupRequest req;
    req.path = {n.text};
    req.from_scope = const_cast<Scope*>(scope);
    const LookupResult r = lookup(*st, req);
    if (r.candidates.size() != 1 || !r.candidates[0]) return false;
    const Declaration* d = r.candidates[0];
    if (d->kind != DeclKind::TemplateParam || !d->ast_node
        || d->ast_node->kind != NodeKind::TemplateNonTypeParam
        || d->ast_node->is_pack || d->ast_node->children.empty()
        || !d->ast_node->children[0]) {
        return false;
    }
    std::function<bool(const Node&)> spells_auto = [&](const Node& t) {
        if (ast_helpers::is_auto_builtin(t)) return true;
        for (const auto& c : t.children) {
            if (c && spells_auto(*c)) return true;
        }
        return false;
    };
    const Node& ty = *d->ast_node->children[0];
    return !c6f4b_any_dependent(ty) && !spells_auto(ty);
}

}  // namespace

bool declared_in_template(const Declaration& d) {
    const Scope* s = d.owning_scope;
    if (!s) return true;
    for (; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
        if (s->kind == ScopeKind::TemplateParams) return true;
    return false;
}

const Declaration* alias_pin(const Node& type) {
    if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName)
        return nullptr;
    const Declaration* pin = type.resolved_decl;
    if (!pin && type.kind == NodeKind::QualifiedName && !type.children.empty()
        && type.children.back()) {
        pin = type.children.back()->resolved_decl;
    }
    return pin && pin->kind == DeclKind::Type && !pin->introduced_scope && pin->owning_scope
        && pin->ast_node && ast_helpers::alias_target_of(*pin->ast_node) ? pin : nullptr;
}

bool means_one_type(const Node& type, int depth) {
    if (depth > 8 || type.is_dependent) return false;
    if (const Declaration* pin = type.resolved_decl; pin && declared_in_template(*pin)) {
        const Declaration* alias = alias_pin(type);
        if (!alias || !means_one_type(*ast_helpers::alias_target_of(*alias->ast_node), depth + 1)) return false;
    }
    for (const auto& c : type.children)
        if (c && !means_one_type(*c, depth)) return false;
    return true;
}

namespace {

// `st` / `scope` (#2729): the symbol table and the scope `n` was
// written in, for `names_value_dependent_only_nttp`; null keeps every
// dependent name type-dependent.
// `names_count` false: only the VARIABLE arms below decide — the
// question `substitute` asks of a pattern operand (a dependent name is
// replaced by substitution; a variable's pin is the pattern's until the
// instance is re-marked).
bool operand_is_type_dependent(const Node& n, int depth = 0,
                               const SymbolTable* st = nullptr,
                               const Scope* scope = nullptr,
                               bool names_count = true) {
    if (names_count && n.is_dependent
        && !names_value_dependent_only_nttp(n, st, scope)) {
        return true;
    }
    // The declared type of a variable template is over the template's own
    // parameters: `vt<args>` is type-dependent when `args` is.
    if (n.kind == NodeKind::NameRef && n.resolved_decl
        && n.resolved_decl->is_template
        && n.resolved_decl->kind == DeclKind::Variable) {
        return false;
    }
    if (n.kind == NodeKind::NameRef && n.resolved_decl
        && n.resolved_decl->ast_node) {
        const Node& an = *n.resolved_decl->ast_node;
        // A parameter whose type is substituted already (constraint.cpp `parameter_scope_of_atom`).
        if (an.kind == NodeKind::ParamDecl && n.resolved_decl->synthesized_type
            && !c6f4b_any_dependent(*n.resolved_decl->synthesized_type)) return false;
        if ((an.kind == NodeKind::VarDecl || an.kind == NodeKind::ParamDecl
             || an.kind == NodeKind::FieldDecl)
            && !an.children.empty() && an.children[0]
            && (c6f4b_any_dependent(*an.children[0])
                || names_enclosing_class_template(
                       *an.children[0], n.resolved_decl->owning_scope))) {
            return true;
        }
        // A structured binding ([dcl.struct.bind]) is declared the same
        // way — `auto& [c, n] = t;` — its slot and initializer at the
        // VarDecl's indices. A variable outside every template has a type
        // that depends on nothing, whatever names the initializer declares
        // itself: `auto f = []<class A>(A) {};`.
        if ((an.kind == NodeKind::VarDecl
             || an.kind == NodeKind::StructuredBindingDecl)
            && depth < 8 && declared_in_template(*n.resolved_decl)
            && an.children.size() >= 3 && an.children[0] && an.children[2]
            && type_contains_auto_anchor(*an.children[0])
            && operand_is_type_dependent(*an.children[2], depth + 1, st,
                                         n.resolved_decl->owning_scope)) {
            return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && operand_is_type_dependent(*c, depth, st, scope,
                                           names_count)) {
            return true;
        }
    }
    return false;
}

// #2643 — is the operand TYPED through a call by name nothing has
// pinned yet, either directly (`has_unpinned_named_call`) or through a
// variable it names whose declared type is still answered from an
// expression: an `auto` slot answered from its initializer
// (`infer_through_auto_init`: `auto r = f(2);`) or a `decltype` slot
// answered from its operand (`decltype(f(2)) z;`). The answer the
// authority gives for `decltype(r)` / `decltype(z)` then comes from the
// same unevaluated ranker as `decltype(f(2))`'s, with the same
// unlooked `ei<…>::type` member in it, and is exactly as early.
bool typed_through_unpinned_call(const Node& n, int depth) {
    if (has_unpinned_named_call(n)) return true;
    if (depth >= 8) return false;
    std::vector<const Node*> work{&n};
    while (!work.empty()) {
        const Node* cur = work.back();
        work.pop_back();
        if (!cur) continue;
        const Declaration* d = cur->kind == NodeKind::NameRef
            ? cur->resolved_decl : nullptr;
        if (d && d->kind == DeclKind::Variable && d->ast_node
            && d->ast_node->kind == NodeKind::VarDecl
            && !d->ast_node->children.empty()
            && d->ast_node->children[0]) {
            const Node& vd = *d->ast_node;
            const Node& slot = *vd.children[0];
            if (type_contains_auto_anchor(slot) && vd.children.size() >= 3
                && vd.children[2]
                && typed_through_unpinned_call(*vd.children[2], depth + 1)) {
                return true;
            }
            std::vector<const Node*> types{&slot};
            while (!types.empty()) {
                const Node* t = types.back();
                types.pop_back();
                if (!t) continue;
                if (t->kind == NodeKind::DecltypeExpr && !t->children.empty()
                    && t->children[0]
                    && typed_through_unpinned_call(*t->children[0],
                                                   depth + 1)) {
                    return true;
                }
                for (const auto& c : t->children) types.push_back(c.get());
            }
        }
        for (const auto& c : cur->children) work.push_back(c.get());
    }
    return false;
}

// #2643 — an answer that still SPELLS a `decltype`: the scope-less
// authority hands `decltype(z)` for `decltype(f(2)) z;` back as the
// variable's declared `decltype(f(2))`, verbatim, while the call in it
// is unpinned. That is the operand again, not its type.
bool spells_decltype(const Node& t) {
    if (t.kind == NodeKind::DecltypeExpr) return true;
    for (const auto& c : t.children) {
        if (c && spells_decltype(*c)) return true;
    }
    return false;
}

// #2643 — an answer that still spells an ALIAS-TEMPLATE id the
// authority's reducer could not reduce: `eit<__is_integral(int),
// double>` substituted from `template<class T> eit<__is_integral(T),
// double> f(T)` (`std::enable_if_t<std::is_integral_v<T>, double>`)
// while the call is unpinned — an argument the reducer cannot fold
// yet. An alias is not a type ([dcl.typedef]/2): a trait that matches
// specializations against this spelling reads the primary.
bool spells_alias_template_id(const Node& t) {
    if (t.kind == NodeKind::TemplateId && !t.children.empty()
        && t.children[0]) {
        const Declaration* d = t.children[0]->resolved_decl;
        if (d && d->is_template && d->ast_node
            && d->ast_node->kind == NodeKind::UsingAliasDecl) {
            return true;
        }
    }
    for (const auto& c : t.children) {
        if (c && spells_alias_template_id(*c)) return true;
    }
    return false;
}
}  // namespace

// #2729 — see deduce.h.
bool decltype_is_type_dependent(const Node& decltype_expr,
                                const SymbolTable* st) {
    if (decltype_expr.kind != NodeKind::DecltypeExpr
        || decltype_expr.children.empty() || !decltype_expr.children[0]) {
        return false;
    }
    return operand_is_type_dependent(*decltype_expr.children[0], 0, st,
                                     decltype_expr.decltype_definition_scope);
}

// #2729 — see deduce.h.
bool decltype_dependent_through_variable(const Node& decltype_expr) {
    if (decltype_expr.kind != NodeKind::DecltypeExpr
        || decltype_expr.children.empty() || !decltype_expr.children[0]) {
        return false;
    }
    return operand_is_type_dependent(*decltype_expr.children[0], 0, nullptr,
                                     nullptr, /*names_count=*/false);
}

// #3247 r2 — see deduce.h.
bool expr_is_dependent_in_pattern(const Node& n) {
    return operand_is_type_dependent(n);
}

// Do two functions of the set return types that are spelled differently? A template beside
// another function: its specialization may.
static bool member_types_differ(const std::vector<Declaration*>& set) {
    const Node* first = nullptr;
    for (const Declaration* d : set) {
        if (d && d->is_template && set.size() > 1) return true;
        if (!d || !d->ast_node || d->ast_node->children.empty() || !d->ast_node->children[0]
            || (d->ast_node->kind != NodeKind::FuncDef && d->ast_node->kind != NodeKind::FuncDecl)) continue;
        const Node* const type = d->ast_node->children[0].get();
        if (first && !types_equal(*first, *type)) return true;
        first = type;
    }
    return false;
}

// An operand of the expression `n` is a name that nothing declares outside: the parameter
// `a` of `requires(T a) { requires __is_same(decltype(a), int); }`.
static bool names_unpinned_object(const Node& n) {
    switch (n.kind) {
    case NodeKind::NameRef: return !n.resolved_decl && !n.text.empty();
    case NodeKind::MemberAccess:
        return !n.children.empty() && n.children[0] && names_unpinned_object(*n.children[0]);
    case NodeKind::CallExpr:   // the callee's name is `has_unpinned_named_call`'s
        return !n.children.empty() && n.children[0]
            && ((n.children[0]->kind == NodeKind::MemberAccess && names_unpinned_object(*n.children[0]))
                || (n.children.size() > 1 && n.children[1] && names_unpinned_object(*n.children[1])));
    case NodeKind::NamedCast: case NodeKind::CastExpr:
        return n.children.size() > 1 && n.children[1] && names_unpinned_object(*n.children[1]);
    case NodeKind::DecltypeExpr: case NodeKind::ParenExpr: case NodeKind::ArgList: case NodeKind::UnaryOp:
    case NodeKind::PostfixUnaryOp: case NodeKind::BinaryOp: case NodeKind::SubscriptExpr:
    case NodeKind::TernaryExpr: case NodeKind::CommaExpr:
        return std::any_of(n.children.begin(), n.children.end(),
                           [](const NodePtr& c) { return c && names_unpinned_object(*c); });
    default: return false;
    }
}

// w118 r2 (#2136) — see deduce.h.
bool decltype_answer_not_yet_a_value(const Node& decltype_expr,
                                     const Node* answer) {
    if (!answer) return operand_is_type_dependent(decltype_expr)
        || has_unpinned_named_call(decltype_expr) || names_unpinned_object(decltype_expr);
    // #2760 — the answer is still the bare NAME of a class template:
    // the operand names a variable declared with a placeholder for a
    // deduced class type (`B b(3);`, `std::vector v{1, 2, 3};`) read
    // before `apply_ctad` has rewritten its slot into the deduced
    // specialisation ([dcl.type.class.deduct]/1 — the variable's type
    // is `B<int>`, never `B`). A trait or a specialisation pick that
    // committed it compared the template name structurally (a silent
    // `false` for `__is_same(decltype(b), B<int>)`, the primary's
    // `Tag<decltype(b)>::k`). Not an answer yet; the folds after
    // `apply_ctad` retry with the deduced slot.
    if (type_is_pending_ctad_name(*answer)) return true;
    return (names_unlooked_member(*answer) || spells_decltype(*answer)
            || spells_alias_template_id(*answer))
        && typed_through_unpinned_call(decltype_expr, 0);
}

// The types of the operands of the operators whose type is asked for now. The one of `a + b` in an
// unevaluated operand is that of a function `operator+` or of the built-in one, and both questions
// start with the types of `a` and `b`: asked twice at each level, a sum of thirty takes seconds.
// An entry is there while its operator is looked at, and its nodes as long.
struct KnownOperand {
    // How the type was asked for.
    struct Question {
        const Scope* scope;
        const InstanceRegistry* registry;
        bool unevaluated;
        const Scope* unevaluated_in;
        std::vector<const Node*> answering;     // the `decltype`s, innermost first
        int through_captures;
        std::size_t instances;
        bool operator==(const Question& o) const {
            return scope == o.scope && registry == o.registry && unevaluated == o.unevaluated
                && unevaluated_in == o.unevaluated_in && answering == o.answering
                && through_captures == o.through_captures && instances == o.instances;
        }
    };
    const Node* node;
    const Node* same_as;      // `node` is a copy of this operand
    std::vector<std::pair<Question, NodePtr>> types;
};
static std::vector<KnownOperand>& known_operands() {
    static thread_local std::vector<KnownOperand> operands;
    return operands;
}
class KnownOperands {
public:
    explicit KnownOperands(const Node& expr) : before_(known_operands().size()) {
        for (const auto& c : expr.children)
            if (c) add(*c, c.get());
    }
    ~KnownOperands() { known_operands().resize(before_); }
    KnownOperands(const KnownOperands&) = delete;
    KnownOperands& operator=(const KnownOperands&) = delete;
    void add_copy(const Node& copy, const Node& of) { add(copy, &of); }

private:
    static void add(const Node& node, const Node* same_as) { known_operands().push_back({&node, same_as, {}}); }
    std::size_t before_;
};
// See deduce.h.
OperandCopies::OperandCopies() : before_(known_operands().size()) {}
OperandCopies::~OperandCopies() { known_operands().resize(before_); }
void OperandCopies::add(const Node& copy, const Node& of) {
    std::vector<KnownOperand>& operands = known_operands();
    const auto known = std::find_if(operands.begin(), operands.end(), [&](const KnownOperand& o) { return o.node == &of; });
    if (known == operands.end()) return;
    const Node* const operand = known->same_as;
    operands.push_back({&copy, operand, {}});
}
// What a part of the evaluation left open, counted.
static long open_questions() {
    return cut_evaluation_count() + undecided_alias_pick_count() + class_requests_waited_for();
}

// See deduce.h.
NodePtr nested_commas(const Node& comma) {
    if (comma.kind != NodeKind::CommaExpr || comma.children.size() < 3) return nullptr;
    NodePtr left = deep_copy(*comma.children[0]);
    for (std::size_t i = 1; i < comma.children.size(); ++i) {
        auto pair = std::make_unique<Node>();
        pair->kind = NodeKind::CommaExpr;
        pair->start_loc = left->start_loc;
        pair->end_loc = comma.children[i]->end_loc;
        pair->tu_index = comma.tu_index;
        pair->children.push_back(std::move(left));
        pair->children.push_back(deep_copy(*comma.children[i]));
        left = std::move(pair);
    }
    return left;
}

// w118 r4 (#2136) — see deduce.h.
NodePtr unevaluated_member_operator_type(const Node& expr, SymbolTable& st,
                                         const Scope* scope,
                                         const InstanceRegistry* registry,
                                         bool comparison) {
    if (!scope || expr.resolved_decl) return nullptr;
    const bool postfix = expr.kind == NodeKind::PostfixUnaryOp;
    const bool unary = expr.kind == NodeKind::UnaryOp;
    const bool comma = expr.kind == NodeKind::CommaExpr;
    const bool binary = expr.kind == NodeKind::BinaryOp || comma;
    // w118 r6 — `a[i]` over a class is `(a).operator[](i)`, and
    // `operator[]` must be a member ([over.sub]/1): its candidate set
    // is member-only by definition.
    const bool subscript = expr.kind == NodeKind::SubscriptExpr;
    if (!postfix && !unary && !binary && !subscript) return nullptr;
    if (subscript ? expr.children.size() < 2
                  : expr.children.size() != (binary ? 2u : 1u)) {
        return nullptr;
    }
    for (const auto& c : expr.children) {
        if (!c) return nullptr;
    }
    // [over.match.oper]/3.4: an equality / relational / three-way
    // operator also has REWRITTEN and synthesized candidates (`b == a`,
    // `(a <=> b) < 0`), which a member lookup of the written name does
    // not see — not answered here, unless the caller asked for the
    // written-name selection alone (#2869 `comparison`; never `<=>`).
    if (!subscript) {
        switch (expr.punct_id) {
        case PunctuatorId::Equal: case PunctuatorId::NotEqual:
        case PunctuatorId::Less: case PunctuatorId::Greater:
        case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
            if (!comparison || !binary) return nullptr;
            break;
        case PunctuatorId::Spaceship: {
            // #3029 — `x <=> y` with x and y of ONE type (the same type,
            // the same value category: `a <=> b` over two `const C&`
            // requires-parameters): the synthesized reversed candidates
            // `y <=> x` ([over.match.oper]/3.4.3) are the written ones
            // with the argument positions swapped, so none is better than
            // the written best — that would make all four conversion
            // sequences equal, and a non-rewritten candidate wins that
            // tie ([over.match.best.general]/2.8). When the expression
            // is well-formed it calls the written-name selection,
            // answered as a #2869 comparison's (the re-entry below,
            // `comparison` set); an ambiguity with a reversal (`using
            // B::operator<=>;` in `D : B`) is typed too — the permissive
            // direction, the well-formedness check owns it. Any
            // other pair of operands stays declined, and so does an
            // answer that still holds a placeholder: a defaulted `auto
            // operator<=>` whose category is not deduced yet is no type
            // (a `static_assert` folded before the deduction would commit
            // it); the pin answers it later.
            if (comparison) break;
            if (!binary) return nullptr;
            NodePtr lt = infer_type(*expr.children[0], st, scope, registry);
            NodePtr rt = lt ? infer_type(*expr.children[1], st, scope, registry)
                            : nullptr;
            // One type: the same reference form, the same cv set (a
            // repeated `const` — `const remove_reference_t<const S&>&`
            // reduces to `const const S&` — is one `const`) and the same
            // core.
            struct Shape { const Node* core; int ref; bool c, v; };
            auto shape = [](const Node* t) {
                Shape s{t, 0, false, false};
                if (s.core && s.core->kind == NodeKind::ReferenceType
                    && !s.core->children.empty()) {
                    s.ref = s.core->punct_id == PunctuatorId::LogicalAnd ? 2 : 1;
                    s.core = s.core->children[0].get();
                }
                while (s.core && s.core->kind == NodeKind::QualifiedType
                       && !s.core->children.empty()) {
                    if (s.core->keyword_id == KeywordId::Const) s.c = true;
                    else if (s.core->keyword_id == KeywordId::Volatile) s.v = true;
                    else return Shape{nullptr, 0, false, false};
                    s.core = s.core->children[0].get();
                }
                return s;
            };
            if (!lt || !rt) return nullptr;
            const Shape ls = shape(lt.get()), rs = shape(rt.get());
            if (!ls.core || !rs.core) return nullptr;
            const bool one_type = ls.ref == rs.ref && ls.c == rs.c
                && ls.v == rs.v && types_equal(*ls.core, *rs.core);
            // A CLASS: an enumeration operand has a built-in `<=>`
            // candidate the written-name selection does not weigh (with
            // `operator<=>(T, E7) requires …` beside scoped `E7`, the
            // built-in wins, [over.match.best]/2.4).
            const auto is_class = [](const Declaration* c) {
                return c && c->ast_node
                    && c->ast_node->kind == NodeKind::ClassDecl;
            };
            const Declaration* lc = class_decl_for_type(*lt, st, scope, registry);
            const Declaration* rcls = class_decl_for_type(*rt, st, scope, registry);
            if (one_type ? !is_class(lc) || lc != rcls : !is_class(lc) && !is_class(rcls)) return nullptr;
            // `s <=> 1`, `s <=> "x"`: the built-in candidates are no better where the class converts to
            // no operand of theirs ([over.match.oper]/3.3).
            if (is_class(lc) != is_class(rcls)
                && !class_provably_converts_to_no_operand_with(is_class(lc) ? *lc : *rcls, is_class(lc) ? *rs.core : *ls.core,
                                                               st, scope)) return nullptr;
            std::function<bool(const Node&)> placeholder = [&](const Node& n) {
                if (n.kind == NodeKind::BuiltinType
                    && n.keyword_id == KeywordId::Auto) {
                    return true;
                }
                if (n.kind == NodeKind::DecltypeExpr) return true;
                for (const auto& c : n.children)
                    if (c && placeholder(*c)) return true;
                return false;
            };
            NodePtr ans = unevaluated_member_operator_type(
                expr, st, scope, registry, /*comparison=*/true);
            // A defaulted friend of a class template instance returns the
            // `decltype` of its members' comparisons.
            if (ans && ans->kind == NodeKind::DecltypeExpr)
                ans = infer_decltype_type(*ans, st, scope, registry);
            if (ans && placeholder(*ans)) ans = nullptr;
            if (one_type) return ans;
            // #3037 — operands of two class types (`W<B>` and `W<D>`, two
            // durations): the reversed candidates are those of `y <=> x`,
            // no longer the written ones swapped, so the selection is
            // among both sets ([over.match.oper]/3.4.3). The written-name
            // selection of each order answers it where the other order
            // cannot change the type:
            //   - both orders select, with ONE type: whichever is best
            //     ([over.match.best]/2.1 or the /2.8 tie-break), the
            //     expression has that type — `0 <=> (y <=> x)` of a
            //     comparison category is that category ([cmp.categories]);
            //     a reversed result of any other type stays declined;
            //   - one order selects and the other order's set PROVABLY
            //     holds no viable candidate (`operator_order_provably_
            //     unviable`: the resolver's own lookup, argument ranking
            //     and, for a non-member template, deduction): that
            //     selection.
            // Anything else — two different types, an order nothing
            // types — stays declined, as before. Like the one-type arm,
            // an ambiguity is typed (the permissive direction; the
            // requirement's well-formedness check owns it).
            Node swapped;
            swapped.kind = NodeKind::BinaryOp;
            swapped.punct_id = PunctuatorId::Spaceship;
            swapped.start_loc = expr.start_loc;
            swapped.end_loc = expr.end_loc;
            swapped.tu_index = expr.tu_index;
            swapped.children.push_back(deep_copy(*expr.children[1]));
            swapped.children.push_back(deep_copy(*expr.children[0]));
            NodePtr rev = unevaluated_member_operator_type(
                swapped, st, scope, registry, /*comparison=*/true);
            if (rev && placeholder(*rev)) rev = nullptr;
            const auto category_of = [&](const Node& t) -> bool {
                const Declaration* c = class_decl_for_type(t, st, scope, registry);
                if (!c) return false;
                for (std::string_view cat : {std::string_view("strong_ordering"),
                                             std::string_view("weak_ordering"),
                                             std::string_view("partial_ordering")}) {
                    LookupRequest req;
                    req.path = {std::string_view("std"), cat};
                    req.from_scope = &st.root();
                    req.kind = LookupKind::Ordinary;
                    for (const Declaration* d : lookup(st, req).candidates)
                        if (d == c) return true;
                }
                return false;
            };
            const auto same_answer = [&](const Node& a, const Node& b) {
                if (types_equal(a, b)) return true;
                const Declaration* ca = class_decl_for_type(a, st, scope, registry);
                return ca && a.kind != NodeKind::ReferenceType
                    && b.kind != NodeKind::ReferenceType
                    && a.kind != NodeKind::QualifiedType
                    && b.kind != NodeKind::QualifiedType
                    && ca == class_decl_for_type(b, st, scope, registry);
            };
            const auto none_viable = [&](const Node& a, const Node& b) {
                return operator_order_provably_unviable(
                    st, {&a, &b}, scope, "operator<=>", registry);
            };
            if (ans && rev) {
                return same_answer(*ans, *rev) && category_of(*rev) ? std::move(ans)
                                                                    : nullptr;
            }
            if (ans) {
                return none_viable(*expr.children[1], *expr.children[0])
                    ? std::move(ans) : nullptr;
            }
            if (rev && category_of(*rev)
                && none_viable(*expr.children[0], *expr.children[1])) {
                return rev;
            }
            return nullptr;
        }
        default:
            if (comparison) return nullptr;
            break;
        }
    }
    const std::string_view name = subscript
        ? std::string_view("operator[]")
        : comma ? std::string_view("operator,") : op_name_for_punct(expr.punct_id);
    if (name.empty()) return nullptr;
    KnownOperands operands_of_this(expr);
    // Only a CLASS left operand has a member `operator@`; a fundamental
    // or pointer one (seen through references and cv) is the built-in
    // arms' below, untouched — or, for a #2869 comparison (whose right
    // operand may be the class), the non-member half alone.
    bool left_has_members = true;
    {
        NodePtr lt = infer_type(*expr.children[0], st, scope, registry);
        const Node* l = lt.get();
        while (l && (l->kind == NodeKind::ReferenceType
                     || l->kind == NodeKind::QualifiedType)) {
            l = l->children.empty() ? nullptr : l->children[0].get();
        }
        if (!l) return nullptr;
        if (l->kind == NodeKind::BuiltinType
            || l->kind == NodeKind::PointerType
            || l->kind == NodeKind::ArrayType) {
            // `n + x` of a class `x` has the non-member candidates.
            const NodePtr rt = binary && !comparison && expr.punct_id != PunctuatorId::Assign
                ? infer_type(*expr.children[1], st, scope, registry) : nullptr;
            const Declaration* const right =
                rt ? class_decl_for_type(*rt, st, scope, registry) : nullptr;
            if (!comparison && (!right || !right->ast_node
                                || right->ast_node->kind != NodeKind::ClassDecl)) return nullptr;
            left_has_members = false;
        }
        // #2935 / #2839 — `a = b` over a class whose OWN lookup set of
        // `operator=` holds no declaration: every class declares its
        // copy and move assignment ([class.copy.assign]/2, /4), so the
        // implicit pair hides each base `operator=` and is the whole
        // candidate set ([class.member.lookup]/4). The member call
        // below would walk on into the bases (`decltype(d = d2)` read a
        // base `template<class T> long operator=(const T&)`'s `long`).
        // Declined: the implicit-assignment arm (`select_implicit_
        // assignment`) answers `X&` where it can prove the pick, and an
        // unproven one stays untyped rather than typed as a hidden base's.
        if (binary && expr.punct_id == PunctuatorId::Assign) {
            const Declaration* cls = class_decl_for_type(*lt, st, scope, registry);
            if (cls && cls->introduced_scope
                && cls->introduced_scope->kind == ScopeKind::Class) {
                std::vector<Declaration*> own;
                class_own_member_set(cls->introduced_scope, name, own);
                bool declared = false;
                for (const Declaration* d : own)
                    if (d && d->kind == DeclKind::Function) declared = true;
                if (!declared) return nullptr;
            }
        }
    }
    // No operand of class type and an ENUMERATION one: the non-member
    // ranking below sees every `operator@` as a call would, converting
    // constructors included, where [over.match.oper]/3.2 admits only a
    // function taking the enumeration. When no user candidate can apply
    // the expression is the built-in operator, answered by the arms
    // below.
    if ((unary || binary)
        && enum_operator_reading(
               st, expr,
               binary ? std::vector<const Node*>{expr.children[0].get(),
                                                 expr.children[1].get()}
                      : std::vector<const Node*>{expr.children[0].get()},
               scope, name, registry) == EnumOperatorReading::Builtin) {
        return nullptr;
    }
    // The non-member half of the candidate set ([over.match.oper]/3.2):
    // unqualified lookup of `operator@` in the context of the
    // expression (class members dropped, exactly as resolve_operator
    // drops them) and ADL over the operands' associated entities. An
    // operand nothing types declines.
    bool non_member = false;
    {
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        for (const Declaration* d : res.candidates) {
            if (subscript) break;   // [over.sub]/1: members only
            if (d && !(d->owning_scope
                       && d->owning_scope->kind == ScopeKind::Class)) {
                non_member = true;
                break;
            }
        }
        std::vector<const Node*> args;
        for (const auto& c : expr.children) {
            const NodePtr type = infer_type(*c, st, scope, registry);
            // Which one takes a `T` is a question for each instance.
            if (!type || tree_has_dependent_name_ref(*type)) return nullptr;
            args.push_back(c.get());
        }
        if (!non_member && !subscript) {
            AdlAssociated assoc =
                associated_entities(args, st, scope, registry);
            non_member = !adl_lookup_functions(name, assoc.namespaces,
                                               assoc.classes, scope).empty();
        }
    }
    // The member half: `a @ b` is `(a).operator@(b)`, `@a` is
    // `(a).operator@()`, and `a@` (postfix `++` / `--`) is
    // `(a).operator@(0)` ([over.match.oper]/2 table, [over.inc]/1) —
    // answered as that member call, by the one member ranker. A left
    // operand of non-class type has no member and answers null.
    const Node& obj = *expr.children[0];
    auto mname = std::make_unique<Node>();
    mname->kind = NodeKind::NameRef;
    mname->text = name;
    mname->start_loc = obj.start_loc;
    mname->end_loc = obj.end_loc;
    auto access = std::make_unique<Node>();
    access->kind = NodeKind::MemberAccess;
    access->punct_id = PunctuatorId::Dot;
    access->start_loc = obj.start_loc;
    access->end_loc = obj.end_loc;
    access->children.push_back(deep_copy(obj));
    access->children.push_back(std::move(mname));
    auto arglist = std::make_unique<Node>();
    arglist->kind = NodeKind::ArgList;
    arglist->start_loc = expr.start_loc;
    arglist->end_loc = expr.end_loc;
    if (subscript) {
        for (std::size_t i = 1; i < expr.children.size(); ++i) {
            arglist->children.push_back(deep_copy(*expr.children[i]));
        }
    } else if (binary) {
        arglist->children.push_back(deep_copy(*expr.children[1]));
    } else if (postfix) {
        auto zero = std::make_unique<Node>();
        zero->kind = NodeKind::IntegerLit;
        zero->text = "0";
        zero->int_value = 0;
        zero->start_loc = expr.start_loc;
        zero->end_loc = expr.end_loc;
        arglist->children.push_back(std::move(zero));
    }
    NodePtr free_args = deep_copy(*arglist);
    operands_of_this.add_copy(*access->children[0], obj);
    if (!postfix)
        for (std::size_t i = 0; i < arglist->children.size() && i + 1 < expr.children.size(); ++i) {
            operands_of_this.add_copy(*arglist->children[i], *expr.children[i + 1]);
            operands_of_this.add_copy(*free_args->children[i], *expr.children[i + 1]);
        }
    Node member_call;
    member_call.kind = NodeKind::CallExpr;
    member_call.start_loc = expr.start_loc;
    member_call.end_loc = expr.end_loc;
    member_call.children.push_back(std::move(access));
    member_call.children.push_back(std::move(arglist));
    UnevaluatedOperandScope unevaluated(scope);
    NodePtr member_answer;
    if (left_has_members) {
        const Node* saved_op_call = t_operator_member_call;
        t_operator_member_call = member_call.children[1].get();
        member_answer = infer_type(member_call, st, scope, registry);
        t_operator_member_call = saved_op_call;
    }
    if (!non_member) return member_answer;
    // A set with BOTH halves is compared whole (`choose_operator`). One
    // whose non-member half is provably not viable for these
    // operands (`operator_candidates`, the resolver's own lookup and
    // ranking) is the member half alone, and the other way round.
    if (left_has_members) {
        std::vector<const Node*> operands;
        for (const auto& c : expr.children) operands.push_back(c.get());
        if (postfix) operands.push_back(free_args->children[0].get());   // `0`
        const OperatorCandidates both = operator_candidates(st, operands, scope, name, registry);
        if (member_answer && operator_non_members_provably_unviable(st, both, operands, scope, registry))
            return member_answer;
        if (member_answer || !both.complete || both.any_member_viable) {
            const OperatorChoice choice = choose_operator(expr, st, scope);
            if (!choice.function || choice.rewritten) return nullptr;
            if (choice.member) return member_answer;
        }
    }
    // The non-member half alone: `a @ b` is `operator@(a, b)`, `@a`
    // `operator@(a)`, `a@` `operator@(a, 0)` — ranked by the one
    // unevaluated call ranker over the set `resolve_callee` collects
    // for that call (lookup here plus the ADL merge, #2031).
    free_args->children.insert(free_args->children.begin(),
                               deep_copy(obj));
    operands_of_this.add_copy(*free_args->children[0], obj);
    Node callee;
    callee.kind = NodeKind::NameRef;
    callee.text = name;
    callee.start_loc = expr.start_loc;
    callee.end_loc = expr.end_loc;
    UnevaluatedPick up = pick_unevaluated_call(
        st, callee, const_cast<Scope*>(scope), *free_args);
    if (up.owned_return) return std::move(up.owned_return);
    return up.return_type ? deep_copy(*up.return_type) : nullptr;
}

namespace {
// w118 r6 — the function's parameter list as written (a template's
// wrapped declaration), or null.
const Node* operator_param_list(const Declaration& d) {
    const Node* fn = d.ast_node;
    if (fn && fn->kind == NodeKind::TemplateDecl) {
        fn = template_wrapped_decl(*fn);
    }
    if (!fn || (fn->kind != NodeKind::FuncDef
                && fn->kind != NodeKind::FuncDecl)) {
        return nullptr;
    }
    for (const auto& c : fn->children) {
        if (c && c->kind == NodeKind::ParamList) return c.get();
    }
    return nullptr;
}

// w118 r6 — can the operator function `d` take `n` arguments? An
// operator function has no default arguments ([over.oper]/8), so its
// arity is its parameter count; a pack, a `...` or a list nothing can
// read answers "may" (it stays a candidate).
bool operator_may_take(const Declaration& d, std::size_t n) {
    const Node* pl = operator_param_list(d);
    if (!pl) return true;
    std::size_t params = 0;
    for (const auto& c : pl->children) {
        if (!c) return true;
        if (c->kind == NodeKind::VariadicEllipsis) return true;
        if (c->kind != NodeKind::ParamDecl) continue;
        if (c->is_pack) return true;
        ++params;
    }
    return params == n;
}

// w118 r7 — does ANY non-member operator function `op` that may take
// `n` arguments exist anywhere in the TU? A non-member is every
// Declaration whose owning scope is not a class: a namespace-scope or
// block-scope function, a function template, and a friend (a friend is
// filed in its enclosing namespace scope, the hidden ones too — they
// stay in `all_decls` after `by_name` drops them). This over-
// approximates BOTH halves of the non-member candidate set of
// [over.match.oper]/3.2 — unqualified lookup at the definition and ADL
// — for a caller that has no scope to look either up from: "no" here
// PROVES the set empty. Memoised per table and name; declarations only
// append, so the scan resumes where it stopped.
bool tu_declares_nonmember_operator(const SymbolTable& st,
                                    std::string_view op, std::size_t n) {
    std::vector<NonmemberOperatorMemo>& memos = nonmember_operator_memos();
    const auto& decls = st.all_decls();
    NonmemberOperatorMemo* m = nullptr;
    for (NonmemberOperatorMemo& e : memos) {
        if (e.st == &st && e.n == n && e.op == op) { m = &e; break; }
    }
    if (!m) {
        memos.push_back(NonmemberOperatorMemo{&st, std::string(op), n, 0, false});
        m = &memos.back();
    }
    if (m->scanned > decls.size()) { m->scanned = 0; m->found = false; }
    for (; !m->found && m->scanned < decls.size(); ++m->scanned) {
        const Declaration* d = decls[m->scanned].get();
        if (!d || d->name != op || d->kind != DeclKind::Function) continue;
        if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class) {
            continue;
        }
        if (operator_may_take(*d, n)) m->found = true;
    }
    return m->found;
}

// #2869 — the arity key `tu_declares_non_bool_operator` files its memo
// entries under: no operator function takes this many arguments.
constexpr std::size_t kNonBoolOperatorQuery = static_cast<std::size_t>(-1);

// #2869 — does ANY function named `op` declared in the TU (a member or a
// non-member, a template, a friend — hidden ones included) have a declared
// return type that is not provably `bool` (`operator_returns_bool`)? False
// PROVES that every user candidate of an `x @ y` spelled with `op` yields
// a `bool`, whichever is selected. Same memo and resumption as above.
bool tu_declares_non_bool_operator(const SymbolTable& st,
                                   std::string_view op) {
    std::vector<NonmemberOperatorMemo>& memos = nonmember_operator_memos();
    const auto& decls = st.all_decls();
    NonmemberOperatorMemo* m = nullptr;
    for (NonmemberOperatorMemo& e : memos) {
        if (e.st == &st && e.n == kNonBoolOperatorQuery && e.op == op) {
            m = &e;
            break;
        }
    }
    if (!m) {
        memos.push_back(NonmemberOperatorMemo{
            &st, std::string(op), kNonBoolOperatorQuery, 0, false});
        m = &memos.back();
    }
    if (m->scanned > decls.size()) { m->scanned = 0; m->found = false; }
    for (; !m->found && m->scanned < decls.size(); ++m->scanned) {
        const Declaration* d = decls[m->scanned].get();
        if (!d || d->name != op || d->kind != DeclKind::Function) continue;
        if (!operator_returns_bool(*d)) m->found = true;
    }
    return m->found;
}
}  // namespace

// #2509 — see deduce.h.
bool tu_may_declare_nonmember_operator(const SymbolTable& st,
                                       std::string_view op, std::size_t n) {
    return tu_declares_nonmember_operator(st, op, n);
}

namespace {
// `type`, an operand's, with the name under its reference and cv replaced until it finds a class:
// `ar<X>::type` is `It&` for an `It` nested in an instance, `using B = ar<X>::type;` too, and
// `ar<B&>::type` is `B&`. Left as it is when there is no class.
void read_to_class(NodePtr& type, SymbolTable& st, const InstanceRegistry* registry) {
    for (int step = 0; step < 8; ++step) {
        NodePtr* leaf = &type;
        while (*leaf && ((*leaf)->kind == NodeKind::ReferenceType || (*leaf)->kind == NodeKind::QualifiedType)) {
            if ((*leaf)->children.empty()) return;
            leaf = &(*leaf)->children[0];
        }
        const Node* path = leaf->get();
        if (!path || (path->kind != NodeKind::NameRef && path->kind != NodeKind::QualifiedName)) return;
        if (const Declaration* cls = resolve_class_decl_for_type(path, st, nullptr, registry)) {
            // `Pl::It` made by a substitution: `It` is not bound.
            if (path->kind == NodeKind::QualifiedName && !path->resolved_decl && path->children.size() == 2
                && path->children[0] && path->children[0]->kind == NodeKind::NameRef)
                (*leaf)->resolved_decl = const_cast<Declaration*>(cls);
            return;
        }
        for (int hop = 0; path && path->kind == NodeKind::NameRef && hop < 16; ++hop)
            path = path->resolved_decl && path->resolved_decl->ast_node
                ? ast_helpers::alias_target_of(*path->resolved_decl->ast_node) : nullptr;
        NodePtr next = path && path->kind == NodeKind::QualifiedName
            ? member_alias_type_as_written(*path, st) : nullptr;
        if (!next) return;
        *leaf = std::move(next);
    }
}
}  // namespace

// w118 r6 (#2136) — see deduce.h.
NodePtr selected_operator_return_type(const Node& expr, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry) {
    const Scope* sc = scope ? scope
        : (t_unevaluated_operand ? t_unevaluated_operand->scope() : nullptr);
    if (sc) return unevaluated_member_operator_type(expr, st, sc, registry);
    // No scope (the scope-less key hook, a decltype typed before its
    // scope is known): the unqualified half of [over.match.oper]/3.2
    // cannot be looked up, so the set is not known and nothing is
    // ranked. ONE case is still a selection without a ranking — the
    // one `infer_type`'s #729 arm answers by name: a unary `*` whose
    // class declares exactly ONE `operator*`, a non-template taking no
    // argument with no ref-qualifier (viable for every object category
    // and the only member candidate), and for which the non-member
    // candidate set is PROVABLY empty: no non-member `operator*` taking
    // one argument is declared anywhere in the TU (w118 r7 — ADL alone
    // is not the set: ordinary unqualified lookup at the definition
    // finds a global `int& operator*(A::X&)` ADL over `A::X` never
    // reaches, and it may be the better candidate).
    if (expr.resolved_decl || expr.kind != NodeKind::UnaryOp
        || expr.punct_id != PunctuatorId::Star
        || expr.children.size() != 1 || !expr.children[0]) {
        return nullptr;
    }
    if (tu_declares_nonmember_operator(st, "operator*", 1)) return nullptr;
    NodePtr t = infer_operand_type(*expr.children[0], st, nullptr, registry);
    if (!t) return nullptr;
    reduce_inferred_alias_ids(t, st);
    read_to_class(t, st, registry);
    const Node* d = t.get();
    while (d && (d->kind == NodeKind::ReferenceType
                 || d->kind == NodeKind::QualifiedType)) {
        d = d->children.empty() ? nullptr : d->children[0].get();
    }
    if (!d || (d->kind != NodeKind::NameRef
               && d->kind != NodeKind::QualifiedName
               && d->kind != NodeKind::TemplateId)) {
        return nullptr;
    }
    const Declaration* cd =
        resolve_class_decl_for_type(d, st, nullptr, registry);
    const Scope* cs = cd ? class_scope_of(*cd) : nullptr;
    if (!cs) return nullptr;
    const auto* hit = cs->find_direct(std::string_view("operator*"));
    if (!hit) return nullptr;
    const Declaration* only = nullptr;
    for (const Declaration* m : *hit) {
        if (!m || m->kind != DeclKind::Function) continue;
        if (only && only->ast_node == m->ast_node) continue;
        if (only) return nullptr;            // overloaded: not ranked here
        only = m;
    }
    if (!only || only->is_template || !only->ast_node
        || only->ast_node->punct_id == PunctuatorId::Amp
        || only->ast_node->punct_id == PunctuatorId::LogicalAnd
        || !operator_may_take(*only, 0)) {
        return nullptr;
    }
    {
        std::vector<const Node*> args{expr.children[0].get()};
        AdlAssociated assoc = associated_entities(args, st, nullptr, registry);
        for (const Declaration* f : adl_lookup_functions(
                 "operator*", assoc.namespaces, assoc.classes, scope)) {
            if (f && operator_may_take(*f, 1)) return nullptr;
        }
    }
    return member_return_type(*cs, "operator*");
}

// c6f4 — see deduce.h.
const Node* peel_type_alias_chain(const Node* t, SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry) {
    return peel_alias_by_name(t, st, scope, registry);
}

// Writes `quals` (outermost first) on the innermost element of `element`.
static void qualify_array_element(NodePtr& element, const std::vector<KeywordId>& quals) {
    NodePtr* slot = &element;
    while ((*slot)->kind == NodeKind::ArrayType && !(*slot)->children.empty()
           && (*slot)->children[0]) {
        slot = &(*slot)->children[0];
    }
    for (auto q = quals.rbegin(); q != quals.rend(); ++q) {
        auto w = std::make_unique<Node>();
        w->kind = NodeKind::QualifiedType;
        w->keyword_id = *q;
        w->start_loc = (*slot)->start_loc;
        w->end_loc = (*slot)->end_loc;
        w->children.push_back(std::move(*slot));
        *slot = std::move(w);
    }
}

// See deduce.h.
NodePtr array_with_element_cv(const Node& type, SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (type.kind != NodeKind::QualifiedType) return nullptr;
    std::vector<KeywordId> quals;
    const Node* t = &type;
    for (int hop = 0; t && hop < 32; ++hop) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()
            && (t->keyword_id == KeywordId::Const || t->keyword_id == KeywordId::Volatile)) {
            if (std::find(quals.begin(), quals.end(), t->keyword_id) == quals.end())
                quals.push_back(t->keyword_id);
            t = t->children[0].get();
            continue;
        }
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) break;
        const Node* next = peel_type_alias_chain(t, st, scope, registry);
        if (next == t) return nullptr;
        t = next;
    }
    if (!t || t->kind != NodeKind::ArrayType) return nullptr;
    NodePtr out = deep_copy(*t);
    qualify_array_element(out, quals);
    return out;
}

// [dcl.fct]/5 — see deduce.h. A parameter of type "array of T" is
// adjusted to "pointer to T" and one of function type to "pointer to"
// it. The declared type node keeps the written spelling, so the type of
// the id-expression is adjusted here, read through cv and aliases
// (`using A10 = int[10]; A10 a` is `int*`, `const A10 a` is `const
// int*` — the cv of an array type is its element's,
// [basic.type.qualifier]/3; `int a[3][4]` is `int (*)[4]`; a written
// `T a[N]` in a template is `T*`). A REFERENCE to an array (`int
// (&a)[10]`, or through `using RA = int(&)[10]`), a pack, or anything
// not provably an array or function type — a dependent name, an alias
// template — is left as written.
bool adjust_array_parameter_type(NodePtr& ty, const Declaration& d,
                                 SymbolTable& st, const Scope* scope,
                                 const InstanceRegistry* registry) {
    if (!ty || d.kind != DeclKind::Variable || d.synthesized_type
        || !d.ast_node || d.ast_node->kind != NodeKind::ParamDecl
        || d.ast_node->is_pack) {
        return false;
    }
    std::vector<KeywordId> quals;
    const Node* t = ty.get();
    for (int hop = 0; t && hop < 8; ++hop) {
        while (t && t->kind == NodeKind::QualifiedType
               && (t->keyword_id == KeywordId::Const
                   || t->keyword_id == KeywordId::Volatile)
               && !t->children.empty()) {
            quals.push_back(t->keyword_id);
            t = t->children[0].get();
        }
        if (!t || t->kind == NodeKind::ArrayType
            || t->kind == NodeKind::FunctionType) {
            break;
        }
        if (t->kind != NodeKind::NameRef
            && t->kind != NodeKind::QualifiedName) {
            return false;
        }
        const Node* next = peel_type_alias_chain(t, st, scope, registry);
        if (!next || next == t) return false;
        t = next;
    }
    if (!t) return false;
    NodePtr target;
    if (t->kind == NodeKind::FunctionType) {
        // A cv on a function type is ignored ([dcl.fct]/9).
        target = deep_copy(*t);
    } else if (t->kind == NodeKind::ArrayType && !t->children.empty()
               && t->children[0]) {
        target = deep_copy(*t->children[0]);
        qualify_array_element(target, quals);
    } else {
        return false;
    }
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = ty->start_loc;
    ptr->end_loc = ty->end_loc;
    ptr->children.push_back(std::move(target));
    ty = std::move(ptr);
    return true;
}

// #1529 — [dcl.ref]/1: a cv-qualifier applied to a reference type
// (which can only arrive through a typedef-name or a template type
// argument) is IGNORED. `const GR rb = b;` with `using GR = G&;`
// declares `rb` as `G&`, so the type of the expression `rb` is `G`, an
// lvalue, never `const G`: deduction against `T&` / `const T&` gets
// `T = G` from both and the less cv-qualified binding wins
// ([over.ics.rank]/3.2.6), and `std::move(rb)` is a `G&&`. The declared
// slot is `QualifiedType(const, NameRef GR)`; drop the cv layers when
// what they wrap names a reference through its aliases.
static void drop_cv_over_reference_in(NodePtr& ty, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry) {
    if (!ty || ty->kind != NodeKind::QualifiedType) return;
    const Node* inner = ast_helpers::peel_cv(ty.get());
    if (!inner || inner == ty.get()) return;
    // Only a NAME can stand for a reference type here; a written
    // `const T*` / `const int` is never one.
    if (inner->kind != NodeKind::NameRef
        && inner->kind != NodeKind::QualifiedName
        && inner->kind != NodeKind::TemplateId) return;
    const Node* bare = ast_helpers::peel_cv(peel_type_alias_chain(
        inner, st, scope, registry));
    if (bare && bare->kind == NodeKind::ReferenceType) {
        ty = deep_copy(*inner);
    } else if (inner->kind != NodeKind::NameRef && !tree_has_dependent_name_ref(*ty)) {
        // An alias template or a member type of an instance.
        if (NodePtr collapsed = collapsed_reference_argument(*ty, st, scope)) ty = std::move(collapsed);
    }
}

static void drop_cv_over_reference(NodePtr& ty, const Declaration& d,
                                   SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* registry) {
    drop_cv_over_reference_in(ty, st, d.owning_scope ? d.owning_scope : scope,
                              registry);
}

// wave d20 F13 — see deduce.h.
const Declaration* class_declaration_of_type(const Node& t, SymbolTable& st,
                                             const Scope* scope,
                                             const InstanceRegistry* registry) {
    return resolve_class_decl_for_type(&t, st, scope, registry);
}

// The declaration of a variable template (or of a specialisation of one)
// inside what is registered for it.
static const Node* variable_declarator_of(const Node* n) {
    while (n && (n->kind == NodeKind::TemplateDecl
                 || n->kind == NodeKind::DeclModifierList)) {
        n = n->children.empty() ? nullptr : n->children.back().get();
    }
    return n && n->kind == NodeKind::VarDecl && !n->children.empty()
            && n->children[0]
        ? n : nullptr;
}

// Is `type`, which the primary template of the variable template `d` declares, the
// type in every specialisation too: `constexpr bool same<A, A> = true;`?
static bool every_specialization_declares(const Node& type, const Declaration& d, const SymbolTable& st) {
    if (type.kind != NodeKind::BuiltinType || ast_helpers::is_auto_builtin(type)) return false;
    const auto& specs = st.specializations_of(&d);
    return std::all_of(specs.begin(), specs.end(), [&](const Declaration* spec) {
        const Node* const vd = spec ? variable_declarator_of(spec->ast_node) : nullptr;
        return vd && vd->children[0]->kind == NodeKind::BuiltinType
            && vd->children[0]->keyword_id == type.keyword_id
            && vd->children[0]->type_modifiers == type.type_modifiers && spec->is_constexpr == d.is_constexpr;
    });
}

// Does `n` name something dependent? A `decltype` has the stamp of the pattern in an
// instance too.
static bool names_dependent_parameter(const Node& n) {
    if (n.is_dependent && n.kind != NodeKind::DecltypeExpr) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_dependent_parameter(*c); });
}

// `vt<args>` names a variable ([temp.pre]/1): its type is the declared type
// of the specialisation the arguments pick, with the arguments put in, and
// `const` when the declaration is `constexpr`. Null when `tid` names no
// variable template, or for what is not known yet (a dependent argument, an
// argument with no value yet).
NodePtr variable_template_specialization_type(const Node& tid, SymbolTable& st,
                                              const Scope* scope,
                                              const InstanceRegistry* registry) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back() && head.children.back()->resolved_decl) {
        d = head.children.back()->resolved_decl;
    }
    // `T::template k<int>`, `H<int>::b<char>`: the class named has it.
    if (const Declaration* named = semantics::template_of_named_class(tid, st))
        d = named;
    if (!d || d->kind != DeclKind::Variable || !d->is_template || !d->template_decl_node) return nullptr;
    const Node* vd = variable_declarator_of(d->ast_node);
    // `same<decltype(f(x)), int>` in an instance is a `bool` before `f(x)` has a type.
    const auto whatever_the_arguments = [&]() -> NodePtr {
        if (!vd || !every_specialization_declares(*vd->children[0], *d, st)) return nullptr;
        NodePtr ty = deep_copy(*vd->children[0]);
        qualify_constexpr_object(ty, *d, st, scope, registry);
        return ty;
    };
    if (type_mentions_dependent(*tid.children[1]))
        return names_dependent_parameter(*tid.children[1]) ? nullptr : whatever_the_arguments();
    const Declaration* used = d;
    SpecMatch match;
    if (!st.specializations_of(d).empty()) {
        match = select_specialization_for_template_id(st, *d, tid);
        if (match.spec) {
            used = match.spec;
            vd = variable_declarator_of(used->ast_node);
        } else {
            std::vector<const Node*> requested;
            for (const auto& a : tid.children[1]->children)
                requested.push_back(a.get());
            SpecMatch evaluated;
            bool undecided = false;
            semantics::pick_specialization_evaluating_args(st, *d, requested,
                                                           evaluated, &undecided);
            if (undecided) return whatever_the_arguments();
        }
    }
    if (!vd) return nullptr;
    auto instantiated = [&](const Node& written) -> NodePtr {
        if (used == d) {
            return type_mentions_dependent(written)
                ? expand_over_template_params(tid, *d, written)
                : deep_copy(written);
        }
        if (match.spec_mapping.empty() && match.spec_pack_mapping.empty())
            return deep_copy(written);
        SubstitutionResult sub = substitute(written, match.spec_mapping,
                                            match.spec_pack_mapping, st.target_info());
        return sub.ok ? std::move(sub.tree) : nullptr;
    };
    NodePtr ty = instantiated(*vd->children[0]);
    if (ty && ast_helpers::is_auto_builtin(*ast_helpers::peel_cv(ty.get()))) {
        // `auto` alone: the decayed type of the initialiser.
        const bool is_const = value_category::is_const_qualified_type(ty.get());
        NodePtr init = vd->children.size() >= 3 && vd->children[2]
            ? instantiated(*vd->children[2]) : nullptr;
        NodePtr of = init ? infer_type(*init, st, used->owning_scope, registry) : nullptr;
        const Node* object = of.get();
        if (object && object->kind == NodeKind::ReferenceType)
            object = object->children.empty() ? nullptr : object->children[0].get();
        object = ast_helpers::peel_cv(object);
        if (!object || object->kind == NodeKind::ArrayType
            || object->kind == NodeKind::FunctionType
            || type_mentions_dependent(*object)) {
            return nullptr;
        }
        ty = deep_copy(*object);
        if (is_const) {
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = KeywordId::Const;
            q->start_loc = tid.start_loc;
            q->end_loc = tid.end_loc;
            q->children.push_back(std::move(ty));
            ty = std::move(q);
        }
    }
    if (!ty || type_mentions_dependent(*ty)) return nullptr;
    qualify_constexpr_object(ty, *used, st, scope, registry);
    return ty;
}

// #3031 — see deduce.h.
void qualify_constexpr_object(NodePtr& ty, const Declaration& d,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (!ty || d.kind != DeclKind::Variable || !d.is_constexpr) return;
    const Node* bare = ast_helpers::peel_cv(ty.get());
    bare = ast_helpers::peel_cv(peel_type_alias_chain(bare, st, scope, registry));
    if (!bare || bare->kind == NodeKind::ReferenceType) return;
    // #3035 r2 — a decltype-specifier slot (`constexpr decltype((gv)) r =
    // gv;`, `constexpr decltype(rgv) r2 = gv;`) is a reference exactly
    // when the type it DENOTES is one: computed in the declaration's own
    // scope, where its operand's names are looked up. One it cannot
    // compute is left unqualified — not known to be an object.
    if (bare->kind == NodeKind::DecltypeExpr) {
        NodePtr denoted = infer_decltype_type(
            *bare, st, d.owning_scope ? d.owning_scope : scope, registry);
        const Node* dn = denoted ? ast_helpers::peel_cv(denoted.get()) : nullptr;
        if (!dn || dn->kind == NodeKind::ReferenceType) return;
    }
    // A const array is an array of const elements ([basic.type.qualifier]
    // /3), spelled the way `const int a[3]` parses: the `const` wraps the
    // innermost element, not the `ArrayType`.
    NodePtr* slot = &ty;
    while ((*slot)->kind == NodeKind::ArrayType && !(*slot)->children.empty()
           && (*slot)->children[0]) {
        slot = &(*slot)->children[0];
    }
    if (value_category::is_const_qualified_type(slot->get())) return;
    auto qualified = std::make_unique<Node>();
    qualified->kind = NodeKind::QualifiedType;
    qualified->keyword_id = KeywordId::Const;
    qualified->start_loc = (*slot)->start_loc;
    qualified->end_loc = (*slot)->end_loc;
    qualified->children.push_back(std::move(*slot));
    *slot = std::move(qualified);
}

bool is_std_initializer_list_template(const Declaration* decl,
                                      const SymbolTable& st) {
    if (!decl || decl->kind != DeclKind::Type
        || decl->name != "initializer_list") return false;
    const auto* namespaces = st.root().find_direct("std");
    if (!namespaces) return false;
    for (const Declaration* ns : *namespaces) {
        if (ns && ns->kind == DeclKind::Namespace
            && ns->introduced_scope == decl->owning_scope) return true;
    }
    return false;
}

// #1203 — see deduce.h. The ONE place that answers "what type does
// this `decltype(expr)` denote", shared by the registry-key reduction
// (instantiate.cpp) and the IR type lowerer (lower_type.cpp).
// #2867 — see deduce.h.
bool names_local_hidden_from(const Node& operand, SymbolTable& st,
                                 const Scope* scope, int depth) {
    if (depth > 64 || operand.kind == NodeKind::LambdaExpr) return false;
    if (operand.kind == NodeKind::NameRef && operand.resolved_decl) {
        const Declaration* pin = operand.resolved_decl;
        if (pin->kind == DeclKind::Variable && pin->ast_node
            && pin->ast_node->kind == NodeKind::ParamDecl) {
            const Declaration* found = lookup_name_decl(operand, st, scope);
            if (found && found != pin && found->ast_node
                && found->ast_node->kind != NodeKind::ParamDecl) {
                return true;
            }
        }
        // A lambda that names a local variable in the operand only has no
        // capture of it: what is found instead is a global.
        if (pin->kind == DeclKind::Variable && pin->owning_scope
            && (pin->owning_scope->kind == ScopeKind::Block || pin->owning_scope->kind == ScopeKind::Function)) {
            const Declaration* found = lookup_name_decl(operand, st, scope);
            if (found && found != pin && found->owning_scope
                && (found->owning_scope->kind == ScopeKind::Global
                    || found->owning_scope->kind == ScopeKind::Namespace)) return true;
        }
    }
    for (const auto& c : operand.children) {
        if (c && names_local_hidden_from(*c, st, scope, depth + 1))
            return true;
    }
    return false;
}

// How the lambda with the captures `list` holds the variable `name` that it uses.
enum class Holds { Nothing, Copy, Reference };
static Holds how_lambda_holds(const Node& lambda, std::string_view name) {
    const Node* const list = lambda.children.empty() ? nullptr : lambda.children[0].get();
    if (!list || list->kind != NodeKind::CaptureList) return Holds::Nothing;
    for (const auto& c : list->children) {
        if (c && c->kind == NodeKind::Capture && c->keyword_id != KeywordId::This
            && !c->children.empty() && c->children[0]
            && c->children[0]->kind == NodeKind::NameRef && c->children[0]->text == name)
            return c->is_pack ? Holds::Reference : Holds::Copy;
    }
    return list->punct_id == PunctuatorId::Assign ? Holds::Copy
        : list->punct_id == PunctuatorId::Amp ? Holds::Reference : Holds::Nothing;
}

// Is `v`, named in the scope `from`, a `const` lvalue because of the closures
// around it ([expr.prim.id.unqual]/3)? The innermost lambda that copies it says
// so by the absence of `mutable`, whether it has a capture of `v` or (`[=] {
// decltype((v)) }` with no other use) would have one. When that one is `mutable`,
// its member has the type of what it copies: of the variable `entity`, except
// that a lambda in between which captures by reference refers to the `const`
// member of a closure (`[v] { [&] { [v]() mutable { decltype((v)) } } }`).
static bool names_const_copy(const Declaration& v, const Declaration& entity, const Scope* from) {
    const auto by_lambda = [](const Scope* s) {
        return s && s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr;
    };
    const Scope* stop = entity.owning_scope;
    if (stop && stop->kind == ScopeKind::Class) stop = stop->lambda_enclosing;
    else if (stop && entity.ast_node && entity.ast_node->kind == NodeKind::Capture) stop = stop->parent;
    bool by_reference = true;
    bool inside = true;   // the scope that declares `v` is still to come
    const Node* function = nullptr;
    for (const Scope* s = from; s != stop;) {
        const auto* const own = s ? s->find_direct(v.name) : nullptr;
        const Node* const node = own && !own->empty() && own->front() ? own->front()->ast_node : nullptr;
        // A closure made already: its call operator is the function around.
        const bool closure = s && s->kind == ScopeKind::Class && s->lambda_enclosing && function
            && node && node->kind == NodeKind::VarDecl && !node->children.empty() && node->children[0];
        // Another class, and a declaration of that name: `v` is the one of a copy
        // of this lambda.
        if (!s || (!closure && (s->kind == ScopeKind::Class
                                || (node && node->kind != NodeKind::Capture && s != v.owning_scope)))) {
            if (!inside || !by_lambda(v.owning_scope)) return false;
            s = v.owning_scope;
        }
        if (s == v.owning_scope) inside = false;
        if (s->kind == ScopeKind::Function) function = s->ast_node;
        const Holds holds = closure
            ? node->children[0]->kind == NodeKind::ReferenceType ? Holds::Reference : Holds::Copy
            : by_lambda(s) ? how_lambda_holds(*s->ast_node, v.name) : Holds::Nothing;
        if (holds == Holds::Reference) by_reference = true;
        if (holds == Holds::Copy) {
            if (by_reference && (closure ? function->keyword_id == KeywordId::Const
                                         : lambda_call_operator_is_const(*s->ast_node))) return true;
            by_reference = false;
        }
        s = closure ? s->lambda_enclosing : s->parent;
    }
    return false;
}

// `[v = e] { decltype(v) }`, asked in the lambda itself, whose closure has the
// member: what `auto v = e;` deduces ([expr.prim.lambda.capture]/6), and for
// `decltype((v))` a reference to it, const unless the lambda is `mutable`. The
// second goes for `[v]` too, whose member has the type of the variable, also when
// an enclosing lambda holds that by copy or by reference. Null for any other
// operand.
static NodePtr type_of_copied_capture(const Node& operand, SymbolTable& st, const Scope* from) {
    const Node* const name = ast_helpers::peel_parens(&operand);
    const Declaration* const d = name && name->kind == NodeKind::NameRef ? name->resolved_decl : nullptr;
    const Node* const cap = d ? d->ast_node : nullptr;
    const Scope* const body = d ? d->owning_scope : nullptr;
    if (!cap || !body) return nullptr;
    // The member of a closure made already: a lambda in it has a copy, or the
    // member has no type yet.
    bool member = false;
    if (cap->kind == NodeKind::VarDecl && body->kind == ScopeKind::Class && body->lambda_enclosing
        && name != &operand && !cap->children.empty() && cap->children[0]) {
        member = type_contains_auto_anchor(*cap->children[0]);
        for (const Scope* s = from; s && s != body; s = s->parent)
            member = member || (s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr
                                && how_lambda_holds(*s->ast_node, d->name) == Holds::Copy);
    }
    if (!member
        && (cap->kind != NodeKind::Capture || cap->is_pack || cap->punct_id != PunctuatorId::Invalid
            || !body->parent || !body->ast_node || body->ast_node->kind != NodeKind::LambdaExpr)) return nullptr;
    NodePtr type;
    const Declaration* entity = d;
    if (!member && cap->children.size() == 2 && cap->children[1]) {
        Node var;
        var.kind = NodeKind::VarDecl;
        var.start_loc = cap->start_loc;
        var.end_loc = cap->end_loc;
        auto placeholder = std::make_unique<Node>();
        placeholder->kind = NodeKind::BuiltinType;
        placeholder->keyword_id = KeywordId::Auto;
        var.children.push_back(std::move(placeholder));
        var.children.push_back(deep_copy(*cap->children[0]));
        var.children.push_back(deep_copy(*cap->children[1]));
        if (resolve_auto_var_decl(var, st, body->parent)) type = std::move(var.children[0]);
    } else if ((member || cap->children.size() == 1) && name != &operand) {
        entity = entity_behind_capture(st, *d, name->tu_order);
        if (!entity) entity = init_capture_behind(st, *d, name->tu_order);
        if (!entity || (entity == d && !member) || entity->ast_node->is_pack) return nullptr;
        Node of_entity;
        of_entity.kind = NodeKind::DecltypeExpr;
        of_entity.start_loc = operand.start_loc;
        of_entity.end_loc = operand.end_loc;
        of_entity.children.push_back(deep_copy(*name));
        of_entity.children[0]->resolved_decl = const_cast<Declaration*>(entity);
        type = infer_decltype_type(of_entity, st, nullptr, nullptr);
        if (type && type->kind == NodeKind::ReferenceType && !type->children.empty()) {
            NodePtr referent = std::move(type->children[0]);
            type = std::move(referent);
        }
    }
    if (!type || type_contains_auto_anchor(*type) || type_mentions_dependent(*type)) return nullptr;
    if (name == &operand) return type;
    const auto around = [&](NodeKind kind, NodePtr inner) {
        auto out = std::make_unique<Node>();
        out->kind = kind;
        out->start_loc = operand.start_loc;
        out->end_loc = operand.end_loc;
        out->children.push_back(std::move(inner));
        return out;
    };
    if (names_const_copy(*d, *entity, from)) {
        type = around(NodeKind::QualifiedType, std::move(type));
        type->keyword_id = KeywordId::Const;
    }
    type = around(NodeKind::ReferenceType, std::move(type));
    type->punct_id = PunctuatorId::Amp;
    return type;
}

// #2868 — see deduce.h.
bool decltype_type_in_progress(const Node& decltype_expr) {
    for (const DecltypeInProgress* f = t_decltype_in_progress; f;
         f = f->outer) {
        if (f->node == &decltype_expr) return true;
    }
    return false;
}

namespace {
// Does `n` name no variable and nothing unpinned?
bool names_only_pinned_types(const Node& n) {
    if (n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::ThisExpr) return false;
    if (n.kind == NodeKind::NameRef
        && (!n.resolved_decl || n.resolved_decl->kind == DeclKind::Variable)) return false;
    for (const auto& c : n.children)
        if (c && !names_only_pinned_types(*c)) return false;
    return true;
}

bool is_member_without_pin(const Node& n) {
    return n.kind == NodeKind::QualifiedName && !n.resolved_decl && n.children.size() >= 2 && n.children.back()
        && n.children.back()->kind == NodeKind::NameRef && !n.children.back()->resolved_decl;
}
bool names_member_without_pin(const Node& n) {
    return is_member_without_pin(n) || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
               return c && names_member_without_pin(*c);
           });
}

// `V<int>::m` in `n` was `V<X>::m` in a template, and got no pin when the instance of
// the template was made before that of `V`: pins each such member. Was there one?
bool pin_members_of_instances(Node& n, SymbolTable& st) {
    bool any = false;
    if (is_member_without_pin(n)) {
        const auto is_id = [](const NodePtr& c) {
            return c && c->kind == NodeKind::TemplateId && c->children.size() >= 2 && c->children[0]
                && c->children[1] && names_only_pinned_types(*c->children[1]);
        };
        // `H::m` with `using H = V<int>;`
        if (n.children[0] && n.children[0]->kind == NodeKind::NameRef) {
            const Node* cls = n.children[0].get();
            for (int hop = 0; hop < 16 && cls && cls->kind == NodeKind::NameRef; ++hop)
                cls = canonical::peel_alias_target(*cls);
            if (cls && cls->kind == NodeKind::TemplateId) n.children[0] = deep_copy(*cls);
        }
        // `decltype(f)::m`, likewise.
        if (n.children[0] && n.children[0]->kind == NodeKind::DecltypeExpr)
            if (NodePtr cls = infer_decltype_type(*n.children[0], st, nullptr, st.instance_registry()))
                if (const Node* const bare = ast_helpers::peel_cv(cls.get());
                    bare->kind == NodeKind::NameRef || bare->kind == NodeKind::TemplateId)
                    n.children[0] = deep_copy(*bare);
        // `L::m` that was `T::m`: the one member of that name of the class `L`.
        const Node* const plain = n.children.size() == 2 && n.children[0] && n.children[0]->kind == NodeKind::NameRef
            ? n.children[0].get() : nullptr;
        if (const Declaration* const cls = plain && plain->resolved_decl && !plain->is_dependent
                ? plain->resolved_decl : nullptr;
            cls && cls->kind == DeclKind::Type && !cls->is_template && cls->ast_node
            && cls->ast_node->kind == NodeKind::ClassDecl) {
            const std::string_view name = n.children[1]->text;
            const Scope* const members = class_member_scope(cls);
            std::vector<Declaration*> found;
            bool ambiguous = false;
            if (const auto* const own = members ? members->find_direct(name) : nullptr) found.assign(own->begin(), own->end());
            else if (members) collect_class_base_members(cls, name, found, ambiguous);
            if (found.size() == 1 && !ambiguous) {
                n.children[1]->resolved_decl = n.resolved_decl = found[0];
                any = true;
            }
        }
        if (!any && std::any_of(n.children.begin(), n.children.end(), is_id)) {
            mark_dependent_names(st, n);
            any = n.resolved_decl != nullptr;
            const InstanceRegistry* const made = st.instance_registry();
            if (!any && made && !made->root_ast()) note_class_request_waited_for();   // none is made yet
            for (std::size_t i = 0; !any && i < n.children.size(); ++i)
                if (is_id(n.children[i])) (void)request_class_instance(*n.children[i], st);
        }
    }
    for (auto& c : n.children)
        if (c && pin_members_of_instances(*c, st)) any = true;
    return any;
}

// The scope of the class template `lim` for a call `lim<float>::max(…)` that
// names no variable and nothing unpinned beside the members of the path.
const Scope* scope_of_static_member_call(const Node& call) {
    const Node* callee = call.children.empty() ? nullptr : call.children[0].get();
    if (!callee || callee->kind != NodeKind::QualifiedName || callee->children.size() < 2)
        return nullptr;
    const Node* head = callee->children[callee->children.size() - 2].get();
    if (!head || head->kind != NodeKind::TemplateId || head->children.empty()
        || !head->children[0]) return nullptr;
    const Declaration* tmpl = head->children[0]->resolved_decl;
    if (!tmpl || !tmpl->is_template) return nullptr;
    if (head->children.size() < 2 || !head->children[1] || !names_only_pinned_types(*head->children[1]))
        return nullptr;
    for (std::size_t i = 1; i < call.children.size(); ++i)
        if (call.children[i] && !names_only_pinned_types(*call.children[i])) return nullptr;
    return tmpl->owning_scope;
}

// Is `name` `n::f`, `n` a namespace for who writes it in `at`?
bool named_in_namespace(const Node& name, SymbolTable& st, const Scope* at) {
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2) return false;
    LookupRequest qualifier;
    for (std::size_t i = 0; i + 1 < name.children.size(); ++i) {
        const Node* const c = name.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) return false;
        qualifier.path.push_back(c->text);
    }
    qualifier.from_scope = const_cast<Scope*>(at);
    qualifier.kind = LookupKind::Ordinary;
    const LookupResult found = lookup(st, qualifier);
    return found.found_any() && std::all_of(found.candidates.begin(), found.candidates.end(), [](const Declaration* d) {
               return d && d->kind == DeclKind::Namespace;
           });
}
bool names_the_same_everywhere(const Node& n, SymbolTable& st, const Scope* at) {
    if (n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::ThisExpr) return false;
    if (named_in_namespace(n, st, at)) return true;
    if (n.kind == NodeKind::NameRef) return n.resolved_decl && n.resolved_decl->kind != DeclKind::Variable;
    return std::all_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return !c || names_the_same_everywhere(*c, st, at); });
}
// `n::get<0>(std::declval<X>())`, `n` a namespace, is the same call wherever it is copied to:
// written in `at`, does `call` name the function so, and no variable?
bool calls_function_of_namespace(const Node& call, SymbolTable& st, const Scope* at) {
    const Node* callee = at && !call.children.empty() ? call.children[0].get() : nullptr;
    if (callee && callee->kind == NodeKind::TemplateId && !callee->children.empty()) callee = callee->children[0].get();
    return callee && named_in_namespace(*callee, st, at) && names_the_same_everywhere(call, st, at);
}
}  // namespace

namespace {
struct DecltypeAnswers {
    struct Answer {
        NodePtr type;
        bool waits = false;     // rests on a class that is asked for, or on an undecided pick
        bool guesses = false;
    };
    int users = 0;
    unsigned long question = 0;
    std::size_t instances = 0;
    std::unordered_map<std::string, Answer> known;
};
thread_local DecltypeAnswers t_decltype_answers;
thread_local int t_reducing_answer = 0;   // see `decltype_type_now`

NodePtr decltype_type_now(const Node& decltype_expr, SymbolTable& st, const Scope* scope,
                          const InstanceRegistry* registry);
}  // namespace

AutoTypesKept::AutoTypesKept() { ++t_auto_types.users; }
AutoTypesKept::~AutoTypesKept() {
    if (--t_auto_types.users == 0) t_auto_types.known.clear();
}
void AutoTypesKept::initializer_resolved(const Node& variable) {
    if (t_auto_types.users) t_auto_types.known[variable.serial] = {};
}

DecltypeAnswersKept::DecltypeAnswersKept() {
    if (t_decltype_answers.users++ == 0) ++t_decltype_answers.question;
}
bool decltype_answer_being_reduced() { return t_reducing_answer != 0; }
unsigned long DecltypeAnswersKept::question() { return t_decltype_answers.users ? t_decltype_answers.question : 0; }
DecltypeAnswersKept::~DecltypeAnswersKept() {
    if (--t_decltype_answers.users == 0) t_decltype_answers.known.clear();
}

NodePtr function_type_of(const Declaration& function, const Node& at) { return synth_function_type(function, at); }

NodePtr infer_decltype_type(const Node& decltype_expr, SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry) {
    if (decltype_expr.kind != NodeKind::DecltypeExpr) return nullptr;
    DecltypeAnswers& kept = t_decltype_answers;
    // The operands inside this one ask the same few questions many times over.
    const DecltypeAnswersKept one_question;
    const auto instances = [&] { return st.instance_registry() ? st.instance_registry()->entries().size() : 0; };
    if (kept.instances != instances()) {
        kept.known.clear();
        kept.instances = instances();
    }
    std::string key;
    for (const void* const part : {static_cast<const void*>(&st), static_cast<const void*>(scope),
                                   static_cast<const void*>(registry),
                                   static_cast<const void*>(decltype_expr.decltype_definition_scope),
                                   static_cast<const void*>(current_substitution_scope())})
        key += std::to_string(reinterpret_cast<std::uintptr_t>(part)) + ',';
    key += std::to_string(decltype_expr.tu_order) + ',';
    append_node_shape(decltype_expr, key);
    if (const auto hit = kept.known.find(key); hit != kept.known.end()) {
        if (hit->second.waits) note_class_request_waited_for();
        if (hit->second.guesses) note_undecided_alias_pick();
        return hit->second.type ? deep_copy(*hit->second.type) : nullptr;
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count();
    NodePtr type = decltype_type_now(decltype_expr, st, scope, registry);
    // The `operator*` of an adaptor's iterator returns `decltype(*it)` for the iterator `it` below: it is no answer
    // to this very question, as a pin left in the class of that operator says.
    if (type && type->kind == NodeKind::ReferenceType && type->children.size() == 1 && type->children[0]
        && type->children[0]->kind == NodeKind::DecltypeExpr) {
        std::string asked, answered;
        append_node_shape(decltype_expr, asked);
        append_node_shape(*type->children[0], answered);
        if (asked == answered) {
            const NodePtr unpinned = deep_copy(decltype_expr);
            unpinned->children[0]->resolved_decl = nullptr;
            type = decltype_type_now(*unpinned, st, scope, registry);
        }
    }
    // `tuple_element_t<0, tuple<S&>>&`, what `std::get<0>(t)` returns, is `S&`.
    if (type && type->kind == NodeKind::ReferenceType)
        if (NodePtr collapsed = collapsed_reference_argument(*type, st, scope)) type = std::move(collapsed);
    if (cuts == cut_evaluation_count() && kept.instances == instances())
        kept.known[key] = {type ? deep_copy(*type) : nullptr, waits != class_requests_waited_for(),
                           guesses != undecided_alias_pick_count()};
    return type;
}

namespace {
NodePtr decltype_type_now(const Node& decltype_expr, SymbolTable& st, const Scope* scope,
                          const InstanceRegistry* registry) {
    if (decltype_expr.kind != NodeKind::DecltypeExpr) return nullptr;

    if (decltype_expr.children.size() != 1 || !decltype_expr.children[0]) {
        return nullptr;
    }
    // #2868 — a `decltype` whose answer needs itself has none here: the
    // type of `decltype(hv) hv` (or of `decltype(f()) f()`) re-asked for
    // the same specifier through the entity it declares, and recursed
    // until the stack overflowed. Answer "unknown" to the inner ask; the
    // outer one goes on to its other sources (the earlier declaration).
    if (decltype_type_in_progress(decltype_expr)) {
        note_cut_evaluation();
        return nullptr;
    }
    const DecltypeInProgressScope in_progress(decltype_expr);
    if (names_member_without_pin(*decltype_expr.children[0])) {
        const NodePtr pinned = deep_copy(decltype_expr);
        if (pin_members_of_instances(*pinned->children[0], st)) return decltype_type_now(*pinned, st, scope, registry);
    }
    // The operand EXACTLY as written. The parentheses are not noise:
    // `decltype((x))` is `int&` where `decltype(x)` is `int`
    // ([dcl.type.decltype]/1.2 vs /1.1), so the category rule below
    // reads THIS node, not the peeled one.
    const Node& operand = *decltype_expr.children[0];
    // `decltype(auto)` is a placeholder, not an operand to type.
    if (operand.kind == NodeKind::BuiltinType) return nullptr;
    // #3134 — a string literal, parenthesised or not, is an lvalue of
    // type `const charT[N]` and no id-expression: `decltype("a")` is
    // `const char (&)[2]` ([dcl.type.decltype]/1.5). `infer_type`
    // reports the decayed pointer.
    if (NodePtr lit = string_literal_lvalue_type(operand);
        lit && (ast_helpers::peel_parens(&operand)->kind == NodeKind::StringLit
                || infer_type(operand, st, scope, registry))) return lit;
    // The member of a closure stands for the variable captured: `decltype(x)`
    // is what `x` is declared as, by whatever way it is held.
    if (operand.kind == NodeKind::NameRef && operand.resolved_decl && operand.resolved_decl->ast_node)
        if (NodePtr entity = ast_helpers::captured_entity_type(*operand.resolved_decl->ast_node);
            entity && !type_contains_auto_anchor(*entity)) return entity;
    // The member has no type yet while the member of the enclosing closure that
    // it copies has none, and in a nested lambda the name stands for the capture
    // itself, which never has one: the variable has.
    if (operand.kind == NodeKind::NameRef && operand.resolved_decl && operand.resolved_decl->ast_node) {
        const Declaration& member = *operand.resolved_decl;
        const Node& held = *member.ast_node;
        const Declaration* entity = nullptr;
        if (held.kind == NodeKind::Capture
            || (held.kind == NodeKind::VarDecl && member.owning_scope && member.owning_scope->lambda_enclosing)) {
            entity = entity_behind_capture(st, member, operand.tu_order);
            if (!entity) entity = init_capture_behind(st, member, operand.tu_order);
        }
        if (entity && entity != &member && !entity->ast_node->is_pack) {
            const NodePtr of_entity = deep_copy(decltype_expr);
            of_entity->children[0]->resolved_decl = const_cast<Declaration*>(entity);
            NodePtr declared = infer_decltype_type(*of_entity, st, nullptr, registry);
            if (declared && !type_mentions_dependent(*declared) && !type_contains_auto_anchor(*declared))
                return declared;
            // The reference that the member of `[&]` is says nothing about it.
            if (held.kind == NodeKind::VarDecl && !held.children.empty() && held.children[0]
                && held.children[0]->kind == NodeKind::ReferenceType) return nullptr;
        }
    }
    if (NodePtr of_member = type_of_copied_capture(operand, st, decltype_expr.decltype_definition_scope)) return of_member;
    // `infer_type` has no ParenExpr arm; peel every layer for the
    // INFERENCE only — `((x))` is still a parenthesised lvalue.
    const Node* inner = &operand;
    while (inner->kind == NodeKind::ParenExpr
           && inner->children.size() == 1
           && inner->children[0]) {
        inner = inner->children[0].get();
    }
    // #2867 — an operand copied out of a function's declaration names
    // that function's PARAMETERS through its pins: the trailing return
    // type `decltype(enable_bits(a), E())` of `operator|(E a, E b)`,
    // substituted into the type of `auto a = m1 | m2;` and asked from
    // `main`. Looked up from the asker's scope, the parameter `a` is the
    // variable `a` being typed, whose type is this `decltype` again —
    // unbounded recursion. A parameter is in scope only in its own
    // function ([basic.scope.param]); when the asker's scope finds a
    // NON-parameter by that name instead, the pins answer, scope-less.
    if (scope && names_local_hidden_from(*inner, st, scope))
        scope = nullptr;
    // Operator selection needs the lexical ordinary-lookup context. A
    // copied template body must instead use its substituted pins/scopes.
    if (!scope && decltype_expr.decltype_definition_scope
        && !scope_inside_template(decltype_expr.decltype_definition_scope)
        && (inner->kind == NodeKind::UnaryOp || inner->kind == NodeKind::BinaryOp
            || inner->kind == NodeKind::PostfixUnaryOp
            || inner->kind == NodeKind::SubscriptExpr
            // a lambda's `this` reads its capture `this->__this`, whose
            // own `this` is the closure's (#2300 T7d-4 review r2)
            || (inner->kind == NodeKind::ThisExpr && !inner->children.empty())))
        scope = decltype_expr.decltype_definition_scope;
    // An alias template is a template by its parameters alone: around them its
    // operand has a scope like any other, where the operators of a class are
    // looked up.
    if (!scope && (inner->kind == NodeKind::UnaryOp || inner->kind == NodeKind::BinaryOp
                   || inner->kind == NodeKind::PostfixUnaryOp
                   || inner->kind == NodeKind::SubscriptExpr)) {
        const Scope* lexical = decltype_expr.decltype_definition_scope;
        while (lexical && lexical->kind == ScopeKind::TemplateParams) lexical = lexical->parent;
        const auto of_class = [&](const NodePtr& operand) {
            const NodePtr t = operand ? infer_type(*operand, st, nullptr, registry) : nullptr;
            if (!t) return false;
            const Node* object = t->kind == NodeKind::ReferenceType && !t->children.empty()
                ? t->children[0].get() : t.get();
            // A specialisation with no instance yet is a class too.
            return resolve_class_decl_for_type(t.get(), st, nullptr, registry) != nullptr
                || (object && type_names_class_directly(*ast_helpers::peel_cv(object)));
        };
        if (lexical && !scope_inside_template(lexical) && !operand_is_type_dependent(*inner)
            && std::any_of(inner->children.begin(), inner->children.end(), of_class))
            scope = lexical;
    }
    // w118 (#2136) — the operand is unevaluated: an unpinned call in
    // it answers through the one unevaluated ranker (see
    // `UnevaluatedOperand`).
    UnevaluatedOperandScope unevaluated(scope);
    // gc — the operand's type is a question foreign to any fold pass
    // in progress: its specialisation picks evaluate (specialize.h).
    semantics::NttpArgEvaluationForeignQuestion foreign_question;
    if (assignment_provably_deleted(*inner, st, scope)) return nullptr;
    NodePtr ty = infer_type(*inner, st, scope, registry);
    bool typed_without_scope = false;
    // A `decltype` operand inside a SUBSTITUTED instance body was
    // copied from wherever the use site wrote it — `array<decltype
    // (p.i), 3>` puts `p`, a local of `main`, inside `array`'s class
    // scope, where ordinary lookup cannot see it. The pins
    // `mark_dependent_names` left on that copy are then the only
    // truth, so retry the inference scope-lessly: `infer_type`'s
    // NameRef arm consults `resolved_decl` when, and only when, it has
    // no scope to look in. Confined to this path — widening the pin
    // fallback to every scoped `infer_type` caller changed which
    // `operator=` the picker chose for `c = d = e = 7`
    // (tests/unit/tree_interp/chained_user_assignment_uses_implicit_
    // copy), because arguments that used to reach `rank_args_vec`
    // untyped suddenly ranked.
    if (!ty && scope) {
        // Residue 289 — and the unevaluated operand's scope with it: the
        // operand's own lexical scope where it has one outside a pattern
        // (the scope the operator selection above asks), never the
        // instance scope it was substituted into, from which the inner
        // re-typings (`enum_operands_reading`'s operands) see nothing.
        const Scope* own = decltype_expr.decltype_definition_scope
                && !scope_inside_template(decltype_expr.decltype_definition_scope)
            ? decltype_expr.decltype_definition_scope : scope;
        UnevaluatedOperandScope relexed(own);
        ty = infer_type(*inner, st, nullptr, registry);
        typed_without_scope = ty != nullptr;
    }
    // A bare name whose declaration `infer_type` could not reach (no
    // scope, no usable type slot) still has its declared type hanging
    // off the pin `mark_dependent_names` left.
    if (!ty && inner->kind == NodeKind::NameRef && inner->resolved_decl) {
        const Declaration& d = *inner->resolved_decl;
        if (d.ast_node
            && (d.ast_node->kind == NodeKind::VarDecl
                || d.ast_node->kind == NodeKind::ParamDecl
                || d.ast_node->kind == NodeKind::FieldDecl)
            && !d.ast_node->children.empty()
            && d.ast_node->children[0]) {
            ty = deep_copy(*d.ast_node->children[0]);
        }
    }
    // `decltype(f())` — `infer_type` types a CallExpr only from a pin
    // overload resolution left on the node, and a `decltype` operand
    // never carries one: it is a type, so nothing ever resolved it as
    // a call. The callee's declared return type answers instead, when
    // the name denotes exactly one function.
    if (!ty
        && inner->kind == NodeKind::CallExpr
        && !inner->children.empty()
        && inner->children[0]
        && (inner->children[0]->kind == NodeKind::NameRef
            || inner->children[0]->kind == NodeKind::QualifiedName)) {
        // `unique_callee_return_type` takes a mutable scope handle
        // because `LookupRequest::from_scope` does; it only reads.
        if (NodePtr rt = semantics::call_expr_return_type(
                *inner, st, const_cast<Scope*>(scope))) {
            ty = std::move(rt);
        }
    }
    // `decltype(&f<int>)` of such a request: `f` is looked up where it is written.
    if ((!ty || is_the_operand_itself(*ty, *inner)) && !scope && decltype_expr.decltype_definition_scope) {
        const Node* const named = inner->kind == NodeKind::UnaryOp && inner->punct_id == PunctuatorId::Amp
                && inner->children.size() == 1 && inner->children[0]
            ? ast_helpers::peel_parens(inner->children[0].get()) : inner;
        if (named->kind == NodeKind::TemplateId)
            ty = infer_type(*inner, st, decltype_expr.decltype_definition_scope, registry);
    }
    // #2703 — `decltype(lim<float>::max())` of a request that waited for the
    // class: its copy has no scope and no pin, and the call names no local.
    // The class template's scope reads it.
    if (!ty && !scope && inner->kind == NodeKind::CallExpr) {
        const Scope* at = scope_of_static_member_call(*inner);
        const bool of_member = at != nullptr;
        if (!at && calls_function_of_namespace(*inner, st, decltype_expr.decltype_definition_scope))
            at = decltype_expr.decltype_definition_scope;
        if (at) {
            UnevaluatedOperandScope there(at);
            ty = infer_type(*inner, st, at, registry);
            // A type the class declares, `static auto en() { return g; }`, waits for
            // the call in the tree to be resolved.
            const std::function<bool(const Node&)> of_class = [&](const Node& n) {
                if (n.kind == NodeKind::NameRef
                    && (!n.resolved_decl || scope_inside_template(n.resolved_decl->owning_scope)
                        || (n.resolved_decl->owning_scope
                            && n.resolved_decl->owning_scope->kind == ScopeKind::Class)))
                    return true;
                return std::any_of(n.children.begin(), n.children.end(),
                                   [&](const NodePtr& c) { return c && of_class(*c); });
            };
            if (ty && of_member && of_class(*ty)) ty = nullptr;
        }
    }
    // `f<int>` in an instance, before the function it names is found.
    if (ty && is_the_operand_itself(*ty, *inner)) return nullptr;
    if (!ty) return nullptr;
    // `decltype(n)` of a variable, a capture's member included, whose type is
    // still `auto`.
    const auto names_untyped_member = [](const Node& t) {
        const Declaration* named = t.kind == NodeKind::DecltypeExpr && t.children.size() == 1
                && t.children[0] && t.children[0]->kind == NodeKind::NameRef
            ? t.children[0]->resolved_decl : nullptr;
        return named && named->ast_node && named->ast_node->kind == NodeKind::VarDecl
            && !named->ast_node->children.empty() && named->ast_node->children[0]
            && type_contains_auto_anchor(*named->ast_node->children[0]);
    };
    // #2031 — the operand's declared type is itself a `decltype`
    // (`decltype(g(5)) v; decltype(v)`): answer it here, from the
    // variable's own scope, while one is at hand — a scope-less
    // re-ask downstream cannot look an overload set up. Kept as
    // written when that answer is not available.
    if ((scope || names_untyped_member(*ty)) && ty->kind == NodeKind::DecltypeExpr
        && inner->kind == NodeKind::NameRef && inner->resolved_decl
        && inner->resolved_decl->kind == DeclKind::Variable
        && inner->resolved_decl->owning_scope) {
        if (NodePtr denoted = infer_decltype_type(
                *ty, st, inner->resolved_decl->owning_scope, registry)) {
            ty = std::move(denoted);
        }
    }
    // The type of `static_cast<decltype(k)>(3)` is what `decltype(k)` denotes: a
    // prvalue drops its cv ([expr.type]/2), which the spelling does not show.
    if (inner->kind == NodeKind::NamedCast || inner->kind == NodeKind::CastExpr
        || inner->kind == NodeKind::CallExpr) {
        NodePtr* core = &ty;
        while (((*core)->kind == NodeKind::QualifiedType || (*core)->kind == NodeKind::ReferenceType)
               && !(*core)->children.empty() && (*core)->children[0]) core = &(*core)->children[0];
        if ((*core)->kind == NodeKind::DecltypeExpr)
            if (NodePtr denoted = infer_decltype_type(**core, st, scope, registry))
                *core = std::move(denoted);
    }
    const Declaration* entity =
        (inner->kind == NodeKind::NameRef || inner->kind == NodeKind::QualifiedName)
            ? inner->resolved_decl : nullptr;
    if (!entity && inner->kind == NodeKind::QualifiedName
        && !inner->children.empty() && inner->children.back())
        entity = inner->children.back()->resolved_decl;
    if (!entity && inner->kind == NodeKind::NameRef)
        entity = lookup_name_decl(*inner, st, scope);
    if (inner->kind == NodeKind::MemberAccess)
        entity = member_access_field_decl(*inner, st, scope, registry);
    if (entity) {
        if (NodePtr inferred = infer_through_auto_init(*entity, st, scope))
            ty = std::move(inferred);
    }
    // The operand's declared type is still an `auto` anchor — this can
    // run before `resolve_auto_types`, and a placeholder is the ABSENCE
    // of an answer, not an answer. Decline; a later pass retries.
    {
        std::vector<const Node*> work{ty.get()};
        while (!work.empty()) {
            const Node* cur = work.back();
            work.pop_back();
            if (!cur) continue;
            if (ast_helpers::is_auto_builtin(*cur)) return nullptr;
            // So is `decltype(n)` of a capture whose member is not typed yet.
            if (names_untyped_member(*cur)) return nullptr;
            for (const auto& c : cur->children) work.push_back(c.get());
        }
    }
    // w118 (#2136) — the answer is the TYPE the operand has, so every
    // alias spelling an inferred type can still carry is reduced here,
    // once, for every consumer (the key hook, the spec picker, the IR
    // type, `fold_intrinsics`' traits): a call pinned to a function
    // template answers its SUBSTITUTED return spelling — `art<S>`,
    // `typename add_rvalue_reference<S>::type` — which a key would
    // otherwise file verbatim beside the reduced `S&&` (`Box<art<S>>`
    // next to `Box<S&&>`, one type, two classes). The ONE inferred-type
    // walker (#1052); anything it cannot reduce stays as it was.
    //
    // Not re-entered: the walker answers a nested `decltype` through
    // this function again (`try_reduce_decltype_arg`), and a variable
    // DEFINED with its own declaration's type — `decltype(H::m) H::m =
    // …;` — would recurse without end. The outer reduction completes
    // the answer; an inner one only types.
    if (t_reducing_answer == 0 && unevaluated_type_spells_reducible_alias(*ty)) {
        ++t_reducing_answer;
        reduce_inferred_alias_ids(ty, st);
        --t_reducing_answer;
    }
    // [dcl.constexpr]/10: constexpr qualifies the object itself, and it
    // must be present before decltype applies the entity-vs-
    // parenthesized-expression category rule.
    if (entity) qualify_constexpr_object(ty, *entity, st, scope, registry);
    if (entity && inner != &operand && inner->kind == NodeKind::NameRef && entity->kind == DeclKind::Variable
        && entity->owning_scope && !entity->is_static_local
        && (entity->owning_scope->kind == ScopeKind::Block || entity->owning_scope->kind == ScopeKind::Function)
        && names_const_copy(*entity, *entity, decltype_expr.decltype_definition_scope)) {
        if (ty->kind == NodeKind::ReferenceType && !ty->children.empty()) {
            NodePtr referent = std::move(ty->children[0]);
            ty = std::move(referent);
        }
        auto copy = std::make_unique<Node>();
        copy->kind = NodeKind::QualifiedType;
        copy->keyword_id = KeywordId::Const;
        copy->start_loc = ty->start_loc;
        copy->end_loc = ty->end_loc;
        copy->children.push_back(std::move(ty));
        ty = std::move(copy);
    }
    // From a scope that does not see `it`, `*it` has no operator, and what a
    // `operator*` returns by value would be read as the lvalue of a pointer.
    if (typed_without_scope && inner->kind == NodeKind::UnaryOp && inner->punct_id == PunctuatorId::Star) {
        UnevaluatedOperandScope nowhere(nullptr);
        return apply_decltype_category(
            std::move(ty), operand,
            DecltypeCategoryContext{&st, nullptr, registry, decltype_expr.decltype_definition_scope});
    }
    // w118 r5 — with the context, so an operator over a class / enum
    // operand reads as the CALL it is (`operator_expr_category`).
    return apply_decltype_category(
        std::move(ty), operand,
        DecltypeCategoryContext{&st, scope, registry,
                                decltype_expr.decltype_definition_scope});
}
}  // namespace

const Declaration* class_decl_for_type(const Node& type_node,
                                        SymbolTable& st,
                                        const Scope* scope,
                                        const InstanceRegistry* registry) {
    return resolve_class_decl_for_type(&type_node, st, scope, registry);
}

// #1685 — the TYPE side of [over.match.oper]/3's built-in candidates
// for a CLASS operand: replace `t` (a class type) by the scalar type its
// conversion function yields. The RULE is `builtin_operand_conversion::
// pick` — the one implementation the IR's #619 funnel
// (`pick_builtin_operand_conversion`) runs too; this supplies the AST
// representation of a target only: the conversion function's declared
// target with cv peeled (a REFERENCE to a scalar yields an lvalue of
// that scalar, so its target is the referent — #3017, as the IR's
// `builtin_operand_target`) and every alias chased
// (`peel_alias_by_name`, looked up from the class's own scope — the
// scope the conversion function was declared in), accepted when it
// bottoms out in a non-void builtin, a pointer or an ENUMERATION (what
// the IR's `is_scalar_kind` holds after lowering). Identity is the one
// conversion-name speller (`spell_conversion_target`) over that peeled
// target. Declines (leaves `t` alone) on no / an ambiguous pick.
static const Node* builtin_scalar_target(const Node* ty, SymbolTable& st,
                                         const Scope* scope,
                                         const InstanceRegistry* registry) {
    for (int i = 0; ty && i < 16; ++i) {
        // cv is not part of the IR type; a REFERENCE is not a scalar
        // there (`is_scalar_kind`), so it is not one here either. A
        // conversion function's reference target is peeled by its
        // caller (`builtin_operand_class_conversion`, #3017).
        if (ty->kind == NodeKind::QualifiedType && !ty->children.empty()) {
            ty = ty->children[0].get();
            continue;
        }
        if (ty->kind == NodeKind::PointerType) return ty;
        if (ty->kind == NodeKind::BuiltinType) {
            return ty->keyword_id == KeywordId::Void ? nullptr : ty;
        }
        if (ty->kind != NodeKind::NameRef
            && ty->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        const Declaration* d = ty->resolved_decl;
        if (!d && ty->kind == NodeKind::QualifiedName
            && !ty->children.empty() && ty->children.back()) {
            d = ty->children.back()->resolved_decl;
        }
        if (!d && ty->kind == NodeKind::NameRef) {
            d = lookup_single_decl(ty->text, st, scope, ty);
        }
        if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
            return ty;
        }
        const Node* u = peel_alias_by_name(ty, st, scope, registry);
        if (!u || u == ty) return nullptr;
        ty = u;
    }
    return nullptr;
}

// H5 r1 / #2509 — [over.match.conv]/1: the conversion functions of `cls`
// AND its bases that lookup finds — a nearer class's function of the same
// name (the same conversion-type-id) hides a base's — each with the scope
// its target type is looked up in. The IR side's
// `pick_builtin_operand_conversion` walks the same hierarchy
// (`conversion_functions_in_hierarchy` there), so `d <=> 4` with
// `B::operator int` on `D : B` has a type here too (#1841). Returns false
// when the walk cannot be complete (a base that does not resolve, or a
// cycle guard reached): the list is then a lower bound only.
static bool conversion_functions_in_hierarchy(
        const Declaration* cls, SymbolTable& st,
        std::vector<std::pair<const Declaration*, const Scope*>>& out) {
    bool complete = true;
    std::vector<const Declaration*> tier{cls};
    std::vector<const Declaration*> visited{cls};
    std::vector<std::string_view> seen_names;
    int guard = 0;
    for (; !tier.empty() && guard < 16; ++guard) {
        std::vector<const Declaration*> next;
        std::vector<std::string_view> tier_names;
        for (const Declaration* c : tier) {
            const Scope* s = c ? c->introduced_scope : nullptr;
            // A template (a base the scope builder answers with the
            // PRIMARY, CB-211) has a template-parameter scope, not its
            // instance's members: the list cannot be complete.
            if (!s || c->is_template) { complete = false; continue; }
            for (const auto& [name, decls] : s->by_name) {
                if (name.substr(0, 9) != "operator ") continue;
                if (name.substr(9, 3) == "new" || name.substr(9, 6) == "delete")
                    continue;
                if (std::find(seen_names.begin(), seen_names.end(), name)
                    != seen_names.end()) {
                    continue;
                }
                tier_names.push_back(name);
                for (const Declaration* d : decls) {
                    if (d && d->kind == DeclKind::Function && d->ast_node && !conversion_refused(*d, st)) {
                        out.emplace_back(d, s);
                    }
                }
            }
            for (const Declaration* b : c->bases) {
                if (!b) { complete = false; continue; }
                if (std::find(visited.begin(), visited.end(), b)
                              != visited.end()) {
                    continue;
                }
                visited.push_back(b);
                next.push_back(b);
            }
        }
        for (std::string_view nm : tier_names) seen_names.push_back(nm);
        tier = std::move(next);
    }
    if (!tier.empty()) complete = false;
    return complete;
}

static void builtin_operand_class_conversion(
        NodePtr& t, const Node* other, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry, const Node& loc_src) {
    if (!t) return;
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return;
    }
    const Declaration* cls =
        resolve_class_decl_for_type(t.get(), st, scope, registry);
    if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope) return;
    const Scope* cs = cls->introduced_scope;
    std::vector<const Declaration*> cands;
    // H5 r1 — [over.match.conv]/1: the conversion functions of the class
    // AND its bases (`conversion_functions_in_hierarchy`).
    std::vector<std::pair<const Declaration*, const Scope*>> cand_scope;
    (void)conversion_functions_in_hierarchy(cls, st, cand_scope);
    for (const auto& cs_pair : cand_scope) cands.push_back(cs_pair.first);
    auto scope_of = [&](const Declaration* d) -> const Scope* {
        for (const auto& [cd, s] : cand_scope) {
            if (cd == d) return s;
        }
        return cs;
    };
    auto target_of = [&](const Declaration* d) -> const Node* {
        for (const auto& c : d->ast_node->children) {
            if (c && c->kind == NodeKind::OperatorName) {
                const Node* tgt = conv_target_of_operator_name(*c);
                // #3017 — `operator const int&()`: the built-in operand
                // is an lvalue of the referent ([over.match.oper]/7).
                if (const Node* p = ast_helpers::peel_cv(tgt);
                    p && p->kind == NodeKind::ReferenceType
                    && !p->children.empty()) {
                    tgt = p->children[0].get();
                }
                return tgt ? builtin_scalar_target(tgt, st, scope_of(d),
                                                   registry)
                           : nullptr;
            }
        }
        return nullptr;
    };
    auto same = [](const Node* a, const Node* b) {
        std::string sa, sb;
        return spell_conversion_target(*a, sa)
            && spell_conversion_target(*b, sb) && sa == sb;
    };
    const Node* other_t =
        other ? builtin_scalar_target(other, st, scope, registry) : nullptr;
    auto p = builtin_operand_conversion::pick<const Node*,
                                              const Declaration*>(
        cands, other_t,
        builtin_operand_conversion::allows_explicit(/*contextual=*/false),
        target_of, [](const Declaration* d) { return d->is_explicit; },
        same);
    if (!p.target) return;
    t = deep_copy(*p.target);
    // The converted operand is an operand like any other: the same
    // promotion ([conv.prom]/3 — an unscoped-enumeration target) and
    // alias / cv peel the arithmetic ladder ran on the originals.
    promote_unscoped_enum_operand(t, loc_src, loc_src, st.target_info());
    peel_arith_operand_type(t, loc_src, st.target_info());
    reduce_arith_operand_aliases(t, st, loc_src);
}

// The scope that a parameter or a variable which `e` names is declared in.
static const Scope* scope_of_named_variable(const Node& e) {
    if (e.kind == NodeKind::NameRef && e.resolved_decl && e.resolved_decl->kind == DeclKind::Variable)
        return e.resolved_decl->owning_scope;
    for (const NodePtr& c : e.children)
        if (const Scope* const s = c ? scope_of_named_variable(*c) : nullptr) return s;
    return nullptr;
}

// #2764 — `converted_for_built_in_operator` where one of the types `types` of the operands is a class. Without a
// `scope` (the declared type `decltype(-t)` of a function) the operator is looked up where `t` is declared.
static bool class_operands_converted(const Node& expr, const std::vector<NodePtr*>& types, SymbolTable& st,
                                     const Scope* scope, const InstanceRegistry* registry) {
    const Scope* at = scope ? scope : scope_of_named_variable(expr);
    if (!at && t_unevaluated_operand) at = t_unevaluated_operand->scope();
    return at && !expr.resolved_decl && std::any_of(types.begin(), types.end(), [&](const NodePtr* t) {
        const Node* const core = *t ? strip_wrappers_and_aliases(t->get(), st, scope, registry) : nullptr;
        if (!core || (core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
                      && core->kind != NodeKind::TemplateId)) return false;
        const Declaration* const cls = resolve_class_decl_for_type(core, st, scope, registry);
        return cls && cls->kind == DeclKind::Type && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl;
    }) && converted_for_built_in_operator(expr, types, st, at);
}

// #2076 — the #935 / #731 alias-chain splice of a member function's
// return slot, factored out of `infer_type`'s by-name method pick so the
// PINNED call (`resolve_member_call` now pins `n.children.back()` once
// the receiver's cv is known) answers the same type: `const_reference`
// read verbatim made `*n.children.back()` find no class `operator*` and
// lower to a builtin dereference of a `unique_ptr`.
static NodePtr splice_member_alias_return(NodePtr ret,
                                          const Scope* class_scope) {
    if (!class_scope) return ret;
    if (ret && ret->kind == NodeKind::NameRef) {
        const Node* final_tgt = nullptr;
        std::string_view alias_name = ret->text;
        for (int hop = 0; hop < 8; ++hop) {
            const auto* ahit =
                class_scope->find_direct(alias_name);
            if (!ahit) break;
            const Node* tgt = nullptr;
            for (const Declaration* ad : *ahit) {
                if (!ad || !ad->ast_node) continue;
                if (ad->ast_node->kind
                        == NodeKind::UsingAliasDecl
                    && ad->ast_node->children.size() >= 2) {
                    tgt = ad->ast_node->children[1].get();
                } else if (ad->ast_node->kind
                               == NodeKind::TypedefDecl
                           && !ad->ast_node->children.empty()) {
                    tgt = ad->ast_node->children[0].get();
                }
                break;
            }
            if (!tgt) break;
            // #731 — also splice wrapper chains whose
            // CORE is a TemplateId (`using reference =
            // T&;` in a `vector<unique_ptr<...>>`
            // instance substitutes to
            // `unique_ptr<...>&`). The opaque
            // `reference` name blocked every
            // downstream hop the same way the bare-
            // TemplateId case did. Scalar aliases
            // (`size_type`) still keep their stable
            // spelling.
            const Node* core = tgt;
            while (core
                   && (core->kind == NodeKind::ReferenceType
                       || core->kind
                              == NodeKind::QualifiedType
                       || core->kind
                              == NodeKind::PointerType)) {
                core = core->children.empty()
                           ? nullptr
                           : core->children[0].get();
            }
            // A WRAPPED NameRef core (`using reference
            // = T&;` substituted to `NodePtr&`) is
            // spliced too — the wrapper is what the
            // downstream peel needs, and the inner
            // name, if itself an alias, is a lexically
            // visible one the caller-side peel can
            // chase. A BARE NameRef target (`using
            // value_type = T;`) keeps its alias name —
            // spelling-stable like the scalar case.
            if (tgt->kind == NodeKind::TemplateId
                || (core
                    && core != tgt
                    && (core->kind == NodeKind::TemplateId
                        || core->kind == NodeKind::NameRef
                        || core->kind
                               == NodeKind::QualifiedName))) {
                final_tgt = tgt;
                break;
            }
            // …unless that bare name is itself another
            // alias in THIS class scope, in which case
            // it is a hop, not the endpoint.
            if (tgt->kind == NodeKind::NameRef
                && tgt->text != alias_name) {
                alias_name = tgt->text;
                continue;
            }
            break;
        }
        if (final_tgt) ret = deep_copy(*final_tgt);
    }
    return ret;
}

// #2076 — see `t_member_field_out` and deduce.h.
const Declaration* member_access_field_decl(const Node& member_access,
                                            SymbolTable& st,
                                            const Scope* scope,
                                            const InstanceRegistry* registry) {
    if (member_access.kind != NodeKind::MemberAccess
        || member_access.children.size() != 2
        || !member_access.children[1]) {
        return nullptr;
    }
    const Node& m = *member_access.children[1];
    if (m.resolved_decl) {
        return m.resolved_decl->kind == DeclKind::Variable ? m.resolved_decl
                                                           : nullptr;
    }
    if ((m.kind != NodeKind::NameRef && m.kind != NodeKind::QualifiedName) || m.is_dependent) return nullptr;
    const Declaration* found = nullptr;
    const Declaration** saved_out = t_member_field_out;
    const Node* saved_args = t_member_call_args;
    t_member_field_out = &found;
    t_member_call_args = nullptr;
    (void)infer_type(member_access, st, scope, registry);
    t_member_field_out = saved_out;
    t_member_call_args = saved_args;
    return found;
}

// [over.match.oper]/1 — is `t` provably no class and no enumeration, so
// that an operand of it takes the built-in operator? One-sided: a type that
// is not known answers false.
static bool type_takes_no_user_operator(const Node* t) {
    for (int hops = 0; t && hops < 32; ++hops) {
        if (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (const Node* const aliased = canonical::peel_alias_target(*t)) {
            t = aliased;
            continue;
        }
        return t->kind == NodeKind::BuiltinType || t->kind == NodeKind::PointerType
            || t->kind == NodeKind::ArrayType || t->kind == NodeKind::FunctionType
            || t->kind == NodeKind::MemberPointerType;
    }
    return false;
}

// L7 (#1776) — does the class an operand of type `t` names declare a
// unary member `operator&` (no parameter, [over.oper.unary]) directly in
// its own scope? One-sided: a non-class or unresolvable type, an
// inherited or a non-member `operator&` answer false (the built-in
// reading stays, as before).
static bool class_declares_unary_member_amp(const Node* t, SymbolTable& st,
                                            const Scope* scope,
                                            const InstanceRegistry* registry) {
    const Declaration* cls =
        resolve_class_decl_for_type(t, st, scope, registry);
    if (!cls || !cls->introduced_scope) return false;
    auto it = cls->introduced_scope->by_name.find("operator&");
    if (it == cls->introduced_scope->by_name.end()) return false;
    for (const Declaration* d : it->second) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) continue;
        const Node& fn = *d->ast_node;
        if ((fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl)
            || fn.children.size() < 3 || !fn.children[2]
            || fn.children[2]->kind != NodeKind::ParamList) {
            continue;
        }
        bool has_param = false;
        for (const auto& c : fn.children[2]->children) {
            if (c && c->kind == NodeKind::ParamDecl) {
                has_param = true;
                break;
            }
        }
        if (!has_param) return true;
    }
    return false;
}

// #2509 — the ONE answer to "what is `!x`?" ([expr.unary.op]/9: the
// built-in `!` contextually converts its operand to `bool`; [over.match.
// oper]/1: a user `operator!` is a candidate only for a class or
// enumeration operand). Asked by infer_type (`Builtin` => the type is
// `bool`) and by the expression-SFINAE oracle (`IllFormed` => a
// substitution failure); a user `operator!` the resolver already pinned on
// the node is answered by its return type before either asks.
//   - an arithmetic (incl. `bool`, `__int128`, floating), pointer, pointer
//     to member, array or function operand: Builtin (no user operator can
//     take one);
//   - a class or enumeration operand: whether a user `operator!` could be a
//     candidate is asked of the operator resolution's OWN candidate
//     assembly (overload.h `operator_candidates`: members, unqualified
//     lookup and ADL — associated namespaces of bases and template
//     arguments, hidden friends of associated classes — each kept unless
//     the resolver's argument ranking proves it non-viable). Any such
//     candidate, or a set that cannot be known here, is Undecided: an
//     unproven "no user operator" must never yield IllFormed (that prunes
//     a viable candidate) or Builtin (that answers the wrong type);
//   - with provably no candidate: an UNSCOPED enumeration is Builtin, a
//     SCOPED one IllFormed ([conv.bool]: no contextual conversion). A
//     class: IllFormed when no conversion function of it or a base
//     (hidden ones included) could be a candidate, otherwise
//     BuiltinIfWellFormed — no [over.match.best] model (the class arm's
//     own comment says why).
// A class (or a base of it) whose body still holds an `operator` name the
// parser did not fold into a member declaration: its member set is not
// known (`int operator!(this const S&)`, C++23, is one today, #2531; a
// constrained conversion function was another until #2530 folded it).
bool class_has_unfolded_operator_member(const Declaration* cls) {
    std::vector<const Declaration*> todo{cls};
    std::vector<const Declaration*> seen;
    while (!todo.empty() && seen.size() < 64) {
        const Declaration* c = todo.back();
        todo.pop_back();
        if (!c || std::find(seen.begin(), seen.end(), c) != seen.end())
            continue;
        seen.push_back(c);
        if (c->ast_node)
            for (const auto& body : c->ast_node->children)
                if (body && body->kind == NodeKind::ClassBody)
                    for (const auto& m : body->children)
                        if (m && m->kind == NodeKind::OperatorName) return true;
        for (const Declaration* b : c->bases) todo.push_back(b);
    }
    return false;
}

LogicalNotVerdict logical_not_verdict(const Node* t, const Node& operand,
                                      const Node& loc_src, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry,
                                      const Node* definition_point) {
    using V = LogicalNotVerdict;
    if (!t) return V::Undecided;
    const target::TargetInfo& ti = st.target_info();
    NodePtr a = deep_copy(*t);
    peel_arith_operand_type(a, loc_src, ti);
    if (a && arith_operand_kind(*a, ti)) return V::Builtin;
    const Node* v = t;
    while (v && (v->kind == NodeKind::ReferenceType
                 || v->kind == NodeKind::QualifiedType)) {
        if (v->children.empty() || !v->children[0]) return V::Undecided;
        v = v->children[0].get();
    }
    if (!v) return V::Undecided;
    // #2509 review 11 — a type NAMED through an alias or typedef
    // (`using EA = E`, `typedef enum {…} Color`, `typename T::K`) is read
    // through the alias, as the -/~/+ leg of the SFINAE oracle does:
    // otherwise the alias's own Declaration answers every kind test.
    if (v->kind == NodeKind::NameRef || v->kind == NodeKind::QualifiedName
        || v->kind == NodeKind::TemplateId) {
        const Node* pv = peel_type_alias_chain(v, st, scope, registry);
        while (pv && (pv->kind == NodeKind::ReferenceType
                      || pv->kind == NodeKind::QualifiedType)
               && !pv->children.empty())
            pv = pv->children[0].get();
        if (pv) v = pv;
    }
    if (v->kind == NodeKind::PointerType
        || v->kind == NodeKind::MemberPointerType
        || v->kind == NodeKind::ArrayType
        || v->kind == NodeKind::FunctionType)
        return V::Builtin;
    if (v->kind == NodeKind::BuiltinType && v->keyword_id == KeywordId::Void)
        return V::IllFormed;
    // A class or an enumeration: the operator resolution's own candidates.
    const OperatorCandidates cands = operator_candidates(
        st, std::vector<const Node*>{&operand}, scope, "operator!", registry,
        definition_point);
    if (!cands.complete || cands.any_viable) return V::Undecided;
    // An enumeration (the type, or the enumerator the operand names).
    const Declaration* ed = v->resolved_decl;
    if (!ed && v->kind == NodeKind::QualifiedName && !v->children.empty()
        && v->children.back())
        ed = v->children.back()->resolved_decl;
    const Node* enum_node =
        ed && ed->ast_node && ed->ast_node->kind == NodeKind::EnumDecl
            ? ed->ast_node : nullptr;
    if (!enum_node && operand.resolved_decl
        && operand.resolved_decl->kind == DeclKind::Enumerator
        && operand.resolved_decl->enum_decl_node
        && operand.resolved_decl->enum_decl_node->kind == NodeKind::EnumDecl)
        enum_node = operand.resolved_decl->enum_decl_node;
    if (enum_node)
        return enum_node->keyword_id == KeywordId::Class
                       || enum_node->keyword_id == KeywordId::Struct
                   ? V::IllFormed : V::Builtin;
    const Declaration* cls = resolve_class_decl_for_type(v, st, scope, registry);
    // A closure that converts to a pointer to function has no declared function for it.
    if (closure_pointer_type(*v, operand, st, scope, registry)) return V::BuiltinIfWellFormed;
    // A CLASS only: an enumeration (or anything else) that reached here
    // through a name this did not read is not decided.
    if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope
        || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl)
        return V::Undecided;
    // A member the parser left unfolded (C++23 `operator!(this const S&)`
    // is one today, #2531) is a member this cannot see: neither the `operator!`
    // candidates nor the conversion functions are then known.
    if (class_has_unfolded_operator_member(cls)) return V::Undecided;
    // The class arm decides only what follows from the DECLARED conversion
    // functions, never from a model of [over.match.best]: that selection
    // needs the operand's cv and value category (which `t` does not
    // reliably carry — a member of a const object, `this` in a const
    // member, a const alias, a structured binding lose it) and hiding by
    // TYPE (`operator INT()` hides `operator int()`). Reviews 6, 8 and 10
    // of #2509 each found valid code a selection model called ill-formed.
    // So, over EVERY conversion function of the class and its bases —
    // hidden ones included, cv / ref-qualifier / access / deletedness
    // ignored:
    //   IllFormed  no candidate conceivable: no function whose target can
    //              reach `bool` ([over.match.conv]/1: a class target would
    //              need a second user-defined conversion; `void`, a scoped
    //              enumeration convert to nothing; an EXPLICIT function is
    //              a candidate only when it yields `bool`, /1.1 — a
    //              property of its declaration alone);
    //   BuiltinIfWellFormed  otherwise: no user `operator!` can be
    //              selected (above), so the expression IS the built-in —
    //              `bool` if well-formed; the well-formedness is not
    //              decided, and the oracle keeps it. (A narrower "provably
    //              well-formed" answer — one own, public, const, unqualified,
    //              non-deleted candidate — would type and keep exactly the
    //              same: nothing consumes the difference.)
    std::vector<std::pair<const Declaration*, const Scope*>> convs;
    {
        std::vector<const Declaration*> todo{cls};
        std::vector<const Declaration*> seen;
        while (!todo.empty()) {
            const Declaration* c = todo.back();
            todo.pop_back();
            if (!c) return V::Undecided;   // a base that does not resolve
            if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
            if (seen.size() >= 64) return V::Undecided;
            seen.push_back(c);
            const Scope* s = c->introduced_scope;
            // A template base (the PRIMARY, CB-211) has no instance members.
            if (!s || c->is_template) return V::Undecided;
            for (const auto& [name, decls] : s->by_name) {
                if (name.substr(0, 9) != "operator ") continue;
                if (name.substr(9, 3) == "new" || name.substr(9, 6) == "delete")
                    continue;
                for (const Declaration* d : decls)
                    if (d && d->kind == DeclKind::Function && d->ast_node && !conversion_refused(*d, st))
                        convs.emplace_back(d, s);
            }
            for (const Declaration* base : c->bases) todo.push_back(base);
        }
    }
    // A CLASS (struct / class / union) — not an enumeration or an alias,
    // which `DeclKind::Type` also covers.
    auto is_class = [](const Declaration* d) {
        return d && d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl;
    };
    int candidates = 0;
    for (const auto& [d, s] : convs) {
        const Node* fn = d->ast_node;
        // Whether this function CAN be a candidate; `exact` when its
        // target is known (the explicit rule below needs to know it).
        bool exact = !d->is_template
                     && !ast_helpers::has_explicit_object_parameter(*fn);
        for (const auto& c : fn->children)
            if (c && c->kind == NodeKind::RequiresClause) exact = false;
        const Node* tgt = nullptr;
        for (const auto& c : fn->children)
            if (c && c->kind == NodeKind::OperatorName)
                tgt = conv_target_of_operator_name(*c);
        bool is_bool = false;
        // The target is KNOWN not to be `bool` (a non-bool builtin, a
        // pointer, an enumeration — `enum E : bool` included): what the
        // explicit rule below needs, independent of `exact`.
        bool not_bool = false;
        // A scalar target's enumeration, scoped or not (null otherwise).
        auto enum_of = [](const Node* scalar) -> const Node* {
            if (!scalar || scalar->kind == NodeKind::BuiltinType
                || scalar->kind == NodeKind::PointerType)
                return nullptr;
            return enum_decl_named_by_type(scalar);
        };
        if (d->is_template || !tgt) {
            exact = false;           // a deduced or unknown target
        } else {
            const Node* peeled = ast_helpers::peel_cv(tgt);
            if (!peeled) {
                exact = false;
            } else if (peeled->kind == NodeKind::ReferenceType) {
                // Binds, then reads: not modelled — unless it refers to a
                // class, which would need a second user-defined conversion.
                const Node* r = peeled->children.empty()
                    ? nullptr : ast_helpers::peel_cv(peeled->children[0].get());
                const Node* rs = r ? builtin_scalar_target(r, st, s, registry) : nullptr;
                if (rs) {
                    if (const Node* en = enum_of(rs)) {
                        if (en->keyword_id == KeywordId::Class
                            || en->keyword_id == KeywordId::Struct)
                            continue;   // a scoped enumeration's glvalue
                        not_bool = true;
                    } else if (rs->kind == NodeKind::PointerType
                               || rs->keyword_id != KeywordId::Bool) {
                        not_bool = true;
                    } else {
                        is_bool = true;
                    }
                } else if (r && is_class(resolve_class_decl_for_type(r, st, s, registry))) {
                    continue;
                }
                exact = false;
            } else if (const Node* scalar = builtin_scalar_target(tgt, st, s, registry)) {
                if (scalar->kind == NodeKind::BuiltinType) {
                    is_bool = scalar->keyword_id == KeywordId::Bool;
                    not_bool = !is_bool;
                } else if (scalar->kind == NodeKind::PointerType) {
                    not_bool = true;
                } else {
                    if (enum_of(scalar)) not_bool = true;
                    // An enumeration.
                    const Declaration* te = scalar->resolved_decl;
                    if (!te && scalar->kind == NodeKind::QualifiedName
                        && !scalar->children.empty() && scalar->children.back())
                        te = scalar->children.back()->resolved_decl;
                    if (!te || !te->ast_node) {
                        exact = false;
                    } else if (te->ast_node->keyword_id == KeywordId::Class
                               || te->ast_node->keyword_id == KeywordId::Struct) {
                        continue;    // a scoped enumeration: no conversion to bool
                    } else if (const Node* eb =
                                   ast_helpers::enum_decl_parts(*te->ast_node).base) {
                        // [conv.prom]/4: a fixed base PROMOTES; `bool` is
                        // reached by a promotion, which is not modelled.
                        const Node* bt = ast_helpers::peel_cv(eb);
                        if (!bt || bt->kind != NodeKind::BuiltinType
                            || bt->keyword_id == KeywordId::Bool)
                            exact = false;
                    }
                }
            } else {
                // Not a scalar: a class (it would need a second user-
                // defined conversion), `void`, or a shape not modelled
                // (a member pointer, `nullptr_t`, an unresolved name).
                if (is_class(resolve_class_decl_for_type(peeled, st, s, registry)))
                    continue;
                if (peeled->kind == NodeKind::BuiltinType
                    && peeled->keyword_id == KeywordId::Void)
                    continue;
                exact = false;
            }
        }
        // [over.match.conv]/1.1: an EXPLICIT conversion function is a
        // candidate of `bool t(e);` only when it yields `bool` — decided by
        // its declared target alone, so only a target KNOWN not to be bool
        // drops it (an `enum E : bool` is not bool).
        if (d->is_explicit && ((exact && !is_bool) || not_bool)) continue;
        ++candidates;
    }
    if (candidates == 0) return V::IllFormed;
    // No user `operator!` can be selected (above), so the expression IS
    // the built-in: `bool` if well-formed — which is not decided here.
    return V::BuiltinIfWellFormed;
}

NodePtr named_class(const Declaration& cls, const Node& at) {
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = at.start_loc;
        n->end_loc = at.end_loc;
        return n;
    };
    NodePtr name = node(NodeKind::NameRef);
    name->text = cls.name;
    name->resolved_decl = const_cast<Declaration*>(&cls);
    // The class's own translation unit is asking: another one may hold a
    // class of the same name in its unnamed namespace.
    if (cls.ast_node) name->tu_index = cls.ast_node->tu_index;
    if (!cls.specialization_of || !cls.specialization_args) return name;
    name->text = cls.specialization_of->name;
    name->resolved_decl = cls.specialization_of;
    NodePtr id = node(NodeKind::TemplateId);
    id->resolved_decl = const_cast<Declaration*>(&cls);
    id->children.push_back(std::move(name));
    id->children.push_back(deep_copy(*cls.specialization_args));
    return id;
}

NodePtr infer_this_type(const Node& source, const Scope* scope) {
    // #1703 — a `this` the USER wrote inside a hoisted closure class is
    // the enclosing object's: [expr.prim.lambda.closure]/12 types `this`
    // "in the context of the lambda-expression", and an init-capture's
    // initializer is evaluated there too. The copy `build_capture_field`
    // puts into the closure field (`[self = *this]` → `auto self =
    // *this;`) is deduced from the closure's own class scope, where the
    // walk below met the CLOSURE first: the field became `__lambda_N` —
    // a class containing itself, with no layout. Such a `this` crosses
    // to the block the lambda was written in (`Scope::lambda_enclosing`,
    // #1397), as unqualified lookup does. The closure's OWN object
    // (`int_value` 2, `BodyRewriter::make_outer_obj`) stays the closure.
    const bool user_this =
        source.kind == NodeKind::ThisExpr && source.int_value != 2;
    const Node* member = nullptr;
    for (const Scope* s = scope; s;
         s = user_this && s->kind == ScopeKind::Class && s->lambda_enclosing
                 ? s->lambda_enclosing : s->parent) {
        if (user_this && s->kind == ScopeKind::Class && s->lambda_enclosing) {
            // The closure's call operator is not the member whose cv
            // `this` carries: the enclosing member function is.
            member = nullptr;
            continue;
        }
        // Original lambda bodies have lexical function scopes too; their
        // qualifiers belong to operator(), not to the captured object.
        // So has a requires-expression, for its parameters.
        if (!member && s->kind == ScopeKind::Function && s->ast_node
            && s->ast_node->kind != NodeKind::LambdaExpr && s->ast_node->kind != NodeKind::RequiresExpr) {
            member = s->ast_node;
        }
        if (s->kind != ScopeKind::Class || !s->owning_decl
            || s->owning_decl->name.empty()) continue;
        NodePtr object = named_class(*s->owning_decl, source);
        auto qualify = [&](KeywordId cv) {
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = cv;
            q->start_loc = source.start_loc;
            q->end_loc = source.end_loc;
            q->children.push_back(std::move(object));
            object = std::move(q);
        };
        if (member && (member->kind == NodeKind::FuncDef
                       || member->kind == NodeKind::FuncDecl)) {
            if (member->keyword_id == KeywordId::Const) qualify(KeywordId::Const);
            if (member->is_volatile_method) qualify(KeywordId::Volatile);
        }
        auto ptr = std::make_unique<Node>();
        ptr->kind = NodeKind::PointerType;
        ptr->start_loc = source.start_loc;
        ptr->end_loc = source.end_loc;
        ptr->children.push_back(std::move(object));
        return ptr;
    }
    return nullptr;
}

NodePtr star_this_capture_type(NodePtr object, const Node& source, const Scope* scope) {
    if (!object) return object;
    NodePtr ptr = infer_this_type(source, scope);
    bool is_const = false;
    for (const Node* q = ptr && !ptr->children.empty() ? ptr->children[0].get() : nullptr;
         q && q->kind == NodeKind::QualifiedType;
         q = q->children.empty() ? nullptr : q->children[0].get()) {
        if (q->keyword_id == KeywordId::Const) is_const = true;
    }
    if (!is_const) return object;
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = object->start_loc;
    q->end_loc = object->end_loc;
    q->children.push_back(std::move(object));
    return q;
}

// c6f4b / #2661 — the type of an object call `callee_n(args)` (the
// CallExpr `expr`) once `op`, the `operator()` it calls, is picked: the
// call read as if the resolver had pinned it to `op`, through the
// pinned-function arm of `infer_type`. `callee_n` is also the receiver a
// class-template functor's still-dependent return is substituted from.
// Null when `op` is not a function or the answer is still open.
static NodePtr object_call_operator_type(const Declaration& op_decl,
                                         const Node& expr,
                                         const Node& callee_n,
                                         SymbolTable& st,
                                         const Scope* scope,
                                         const InstanceRegistry* registry) {
    const Declaration* op = &op_decl;
    if (!op->ast_node
        || (op->ast_node->kind != NodeKind::FuncDef
            && op->ast_node->kind != NodeKind::FuncDecl)
        || op->ast_node->children.empty()
        || expr.children.size() < 2 || !expr.children[1]) {
        return nullptr;
    }
    Node repinned;
    repinned.kind = NodeKind::CallExpr;
    repinned.start_loc = expr.start_loc;
    repinned.end_loc = expr.end_loc;
    repinned.resolved_decl = op;
    repinned.children.push_back(deep_copy(callee_n));
    repinned.children.push_back(deep_copy(*expr.children[1]));
    // An instance whose `auto` return was never deduced still spells
    // `auto`: that is no answer, and a wrong answer written into an
    // `auto` slot is permanent.
    std::function<bool(const Node&)> open_slot =
        [&](const Node& t) -> bool {
            if (t.is_dependent) return true;
            if (t.kind == NodeKind::BuiltinType
                && t.keyword_id == KeywordId::Auto) {
                return true;
            }
            if (t.kind == NodeKind::DecltypeExpr) return true;
            for (const auto& c : t.children) {
                if (c && open_slot(*c)) return true;
            }
            return false;
        };
    NodePtr ret = infer_type(repinned, st, scope, registry);
    // c6f7 — a NON-template `operator()` of a class TEMPLATE
    // (`template<class T> struct E { T operator()(); }`, `e()` with `e`
    // an `E<unsigned>`) is picked from the PRIMARY's class scope (the
    // collector's own note: the primary defines the methods), so its
    // declared return still spells the primary's `T`. The member-call
    // spelling `e.operator()()` is answered through CB-72's
    // `substitute_member_ret` from the receiver's TemplateId; the
    // object-call spelling has the SAME receiver — the object itself,
    // `callee_n` (a Variable, or a data-member access) — and goes
    // through the same substitution, instead of reaching
    // `auto v = e();` as a dependent non-answer. A member template
    // winner never gets here dependent: it is answered by its filed
    // instance.
    if (ret && open_slot(*ret)) {
        if (NodePtr subst = substitute_member_ret(*op, callee_n, *ret, st,
                                                  scope, registry)) {
            ret = std::move(subst);
        }
    }
    if (ret && !open_slot(*ret)) return ret;
    return nullptr;
}

static NodePtr class_assignment_result_type(const Node& expr, const NodePtr& l);

// #2741 — the type of an unpinned `x = y` whose left operand is of
// class type X when the implicitly-declared copy / move assignment is
// PROVABLY the selected function: no user-declared `operator=` of X (or
// a base) and no non-member is viable (`operator_candidates`, the
// resolver's own lookup and ranking), X declares an implicit copy or
// move assignment, and `y` is an X or of a class derived from X (the
// reference binding [class.copy.assign] takes without a user-defined
// conversion). The result is `X&`, an lvalue naming the left operand.
// Null when any of it is not known — a const receiver, an unresolved
// class or a converting right operand included.
//
// #2741 r2 — without a USE SITE (`scope`; a decltype typed early
// through the scope-less key hook) `operator_candidates` ranks the
// operands in each candidate's own scope, where a LOCAL operand is
// invisible and reads Incompat, so "nothing viable" is a proof there
// only when there was nothing to rank: an EMPTY candidate set. And
// only when the implicit function the resolution would pick is USABLE for the right operand's value category
// ([over.match.funcs]/8 drops a defaulted-as-deleted move): an lvalue
// needs a non-deleted copy whose `const X&` (or `X&`, then a non-const
// operand) binds it; a provable rvalue the move, else that copy with a
// `const X&` parameter. Anything else — a deleted copy, a volatile
// operand, a category not proven — declines, so an ill-formed `a = b`
// is never typed `X&`.
static NodePtr implicit_class_assignment_type(const Node& expr,
                                              const NodePtr& l,
                                              const NodePtr& r,
                                              SymbolTable& st,
                                              const Scope* scope,
                                              const InstanceRegistry* registry) {
    if (!l || !r || expr.children.size() != 2 || !expr.children[0]
        || !expr.children[1])
        return nullptr;
    if (value_category::is_cv_qualified_type(l.get(), KeywordId::Const, {})
        || value_category::is_cv_qualified_type(l.get(), KeywordId::Volatile, {}))
        return nullptr;
    const Declaration* cls = class_decl_for_type(*l, st, scope, registry);
    const Declaration* rhs_cls = class_decl_for_type(*r, st, scope, registry);
    if (!cls || !rhs_cls || cls->kind != DeclKind::Type || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl)
        return nullptr;
    if (rhs_cls != cls && !is_derived_from(rhs_cls, cls)) return nullptr;
    const OperatorCandidates cands = operator_candidates(
        st, std::vector<const Node*>{expr.children[0].get(),
                                     expr.children[1].get()},
        scope, "operator=", registry);
    if (!cands.complete || cands.any_viable || (!scope && cands.any()))
        return nullptr;
    const semantics::ImplicitAssignmentSignatures sig =
        semantics::implicit_assignment_signatures(cls, st);
    if (!sig.known || (!sig.copy_present && !sig.move_present))
        return nullptr;
    if (value_category::is_cv_qualified_type(r.get(), KeywordId::Volatile, {}))
        return nullptr;
    const bool rhs_const =
        value_category::is_cv_qualified_type(r.get(), KeywordId::Const, {});
    const bool copy_usable = sig.copy_present && !sig.copy_deleted;
    // An explicit type conversion in functional notation, `M{…}` /
    // `M(…)` ([expr.type.conv]/2), is a prvalue too: the callee names a
    // TYPE, which `is_rvalue_expr_shape_proven` does not read.
    auto functional_cast = [](const Node& e) {
        const Node* c = e.kind == NodeKind::CallExpr && !e.children.empty()
            ? e.children[0].get() : nullptr;
        return c && c->resolved_decl
            && c->resolved_decl->kind == DeclKind::Type;
    };
    const Node& rhs = *expr.children[1];
    // A call not pinned yet, `dv<const T&>()`: its return type says it
    // ([expr.call]/14).
    const bool typed_call = rhs.kind == NodeKind::CallExpr && !rhs.resolved_decl;
    const Node* const returned =
        typed_call && r->kind == NodeKind::ReferenceType ? r.get() : nullptr;
    if (value_category::is_lvalue_expr_shape(rhs)
        || (returned && returned->punct_id == PunctuatorId::Amp)) {
        if (!copy_usable || (rhs_const && !sig.copy_const)) return nullptr;
    } else if (value_category::is_rvalue_expr_shape_proven(rhs) || functional_cast(rhs)
               || (returned && returned->punct_id == PunctuatorId::LogicalAnd)) {
        const bool move_picked = sig.move_present && !rhs_const;
        if (!move_picked && (!copy_usable || !sig.copy_const)) return nullptr;
    } else {
        return nullptr;
    }
    return class_assignment_result_type(expr, l);
}

// The type of a class assignment that calls the implicitly-declared
// copy / move assignment `X& X::operator=(…)`: `X&`, an lvalue naming
// the left operand (typed `l`). Null for a malformed reference.
static NodePtr class_assignment_result_type(const Node& expr, const NodePtr& l) {
    if (!l) return nullptr;
    if (l->kind == NodeKind::ReferenceType) {
        if (l->children.size() != 1 || !l->children[0]) return nullptr;
        if (l->punct_id == PunctuatorId::Amp) return deep_copy(*l);
    }
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = PunctuatorId::Amp;
    ref->start_loc = expr.start_loc;
    ref->end_loc = expr.end_loc;
    ref->children.push_back(deep_copy(
        l->kind == NodeKind::ReferenceType ? *l->children[0] : *l));
    return ref;
}

// [over.match.oper]/1-3 — how may the operator expression `expr` (operands
// `operands`, typed `types`, peeled to prvalue types) be read, when an
// operand is of unscoped-enumeration type (`enum_operator_reading`)?
//   Builtin      no user `operator@` can be selected: the operand promotes
//                ([conv.prom]/3-4) as the prvalue it is read as — `E`,
//                `E&`, `const E&` and an alias of `E` alike;
//   User         a user `operator@` taking the enumeration is provably
//                viable, and it beats the built-in's promotion (or the
//                expression is ambiguous): the expression is left untyped
//                here and the pin the resolver puts on it answers its type;
//   otherwise    (undecided, a class operand, no enumeration operand) the
//                arms answer exactly as before this rule existed.
// `types` may be empty: the operands are then typed here, once a user
// `operator@` is known to exist at all.
static EnumOperatorReading enum_operands_reading(
        const Node& expr, const std::vector<const Node*>& operands,
        const std::vector<const Node*>& types, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry,
        const Declaration** selected = nullptr) {
    if (selected) *selected = nullptr;
    std::string name = "operator";
    name += punct_spelling(expr.punct_id);
    // No non-member `operator@` of this arity anywhere in the TU (hidden
    // friends included): no user candidate can exist.
    if (!tu_may_declare_nonmember_operator(st, name, operands.size()))
        return EnumOperatorReading::Builtin;
    bool any_enum = false;
    for (std::size_t i = 0; i < operands.size(); ++i) {
        if (!operands[i]) continue;
        NodePtr own;
        const Node* t = i < types.size() ? types[i] : nullptr;
        if (types.empty()) {
            own = infer_type(*operands[i], st, scope, registry);
            peel_arith_operand_type(own, expr, st.target_info());
            t = own.get();
        }
        // Residue 289 — an alias-template spelling hides the enumeration
        // (`add_rvalue_reference_t<const E&>`, the type of
        // `std::declval<const E&>()` called through the primary): read it
        // reduced, as `operands_are_enum_only` does.
        if (t && t->kind == NodeKind::TemplateId) {
            if (!own || own.get() != t) own = deep_copy(*t);
            reduce_arith_operand_aliases(own, st, expr);
            t = own.get();
        }
        if (unscoped_enum_of_operand(t, *operands[i])) any_enum = true;
    }
    if (!any_enum) return EnumOperatorReading::NotEnumOnly;
    const Scope* sc = scope ? scope
        : (t_unevaluated_operand ? t_unevaluated_operand->scope() : nullptr);
    const EnumOperatorReading rd =
        enum_operator_reading(st, expr, operands, sc, name, registry, selected);
    // Once the resolver is done, an expression reaching here carries no
    // pin (a pinned one is typed by its function above), so the resolver
    // selected the built-in operator: a User reading left untyped would
    // stay untyped for good. It is read as the operands' prvalue
    // promotion then, the reading an Undecided answer gets.
    // Residue 289 — except where the caller asked for the selection (an
    // operand of `decltype`, which the resolver never pins: the premise
    // does not hold there) and the user candidate is proven selected.
    if (rd == EnumOperatorReading::User) {
        if (st.operator_pins_final()) {
            if (selected && *selected) return rd;
            return EnumOperatorReading::Undecided;
        }
        st.note_operator_typing_deferred();
    }
    return rd;
}

// Residue 289 — the type of an UNPINNED operator expression over
// enumeration operands inside an unevaluated operand, whose user
// candidate `enum_operator_reading` proved selected (`sel`): that
// function's declared return type. Nothing pins an operand of `decltype`
// (it is a type, never resolved as a call), so without this a copy of
// `decltype(a <=> b)` in an instance stayed untyped, and once the
// resolver was done read as the built-in operator — `std::strong_ordering`
// for an `E` whose `operator<=>(E, E)` returns `std::weak_ordering`.
// Only a non-template whose declared return type is written out (no
// placeholder, no `decltype`); anything else stays the pin's question.
static NodePtr selected_enum_operator_return_type(const Declaration* sel) {
    if (!sel || sel->is_template || !sel->ast_node) return nullptr;
    const Node& fn = *sel->ast_node;
    if ((fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl)
        || fn.children.empty() || !fn.children[0])
        return nullptr;
    const Node& ret = *fn.children[0];
    std::vector<const Node*> work{&ret};
    while (!work.empty()) {
        const Node* n = work.back();
        work.pop_back();
        if (n->kind == NodeKind::DecltypeExpr
            || (n->kind == NodeKind::BuiltinType
                && n->keyword_id == KeywordId::Auto))
            return nullptr;
        for (const auto& c : n->children)
            if (c) work.push_back(c.get());
    }
    return resolved_return_type(*sel, fn);
}

// #2869 — [over.match.oper]/2 and [expr.call]/14: a comparison, `&&` or `||`
// that selects a user `operator@` IS that call, and its type is the
// function's return type. Every other reading yields `bool`: a built-in
// candidate ([over.built]), a rewritten `!(x == y)` or reversed `y == x`
// (/9 requires the selected `==` to return `bool`), and a rewritten
// `(x <=> y) @ 0`. So an UNPINNED comparison over an operand of class (or
// unknown) type — a pinned one is typed by the pinned-call block — reads:
//   null, `pending` false  `bool`: no candidate of the written name that
//                          it may select yields anything else
//                          (`tu_declares_non_bool_operator`, then
//                          `operator_may_select_non_bool` over the set
//                          the resolver assembles), or the resolver is
//                          done and left it unpinned — the built-in;
//   a type                 inside an unevaluated operand, which nothing
//                          pins: the return type of the written-name
//                          candidate the unevaluated ranker selects
//                          (`unevaluated_member_operator_type`), else
//                          `bool` as above;
//   null, `pending` true   the type of an operand is dependent or not known,
//                          the unevaluated ranker cannot tell, or
//                          the resolver has not decided it yet: left
//                          untyped for the pin to answer, with the
//                          deferral `enum_operands_reading` uses, so a
//                          comparison it leaves unpinned is typed `bool`
//                          in the fixpoint's final round.
static NodePtr class_comparison_reading(const Node& expr, SymbolTable& st,
                                        const Scope* scope,
                                        const InstanceRegistry* registry,
                                        bool& pending) {
    pending = false;
    std::string name = "operator";
    name += punct_spelling(expr.punct_id);
    if (!tu_declares_non_bool_operator(st, name)) return nullptr;
    std::vector<const Node*> args;
    bool class_or_unknown = false;
    for (const auto& c : expr.children) {
        if (!c) return nullptr;
        args.push_back(c.get());
        NodePtr t = infer_type(*c, st, scope, registry);
        pending |= t ? tree_has_dependent_name_ref(*t) : t_unevaluated_operand != nullptr;
        peel_arith_operand_type(t, expr, st.target_info());
        reduce_arith_operand_aliases(t, st, expr);
        // [over.match.oper]/1: no operand of class or enumeration type is
        // the built-in operator; an enumeration-only one is the rule above.
        if (!t || (t->kind != NodeKind::BuiltinType
                   && t->kind != NodeKind::PointerType
                   && t->kind != NodeKind::ArrayType
                   && t->kind != NodeKind::MemberPointerType
                   && t->kind != NodeKind::FunctionType
                   && !enum_decl_named_by_type(t.get())))
            class_or_unknown = true;
    }
    pending = pending && class_or_unknown;
    if (pending || !class_or_unknown || !operator_may_select_non_bool(st, args, scope, name, registry))
        return nullptr;
    if (t_unevaluated_operand) {
        const Scope* sc = scope ? scope : t_unevaluated_operand->scope();
        NodePtr selected = unevaluated_member_operator_type(expr, st, sc, registry,
                                                            /*comparison=*/true);
        const OperatorChoice choice = selected ? OperatorChoice{} : choose_operator(expr, st, sc);
        pending = !selected && !choice.rewritten && !choice.built_in;
        return selected;
    }
    if (st.operator_pins_final()) return nullptr;
    st.note_operator_typing_deferred();
    pending = true;
    return nullptr;
}

// #1854 — [expr.type]/4, the COMPOSITE POINTER TYPE of two pointer
// operands, for the conditional's [expr.cond]/7.3 (the `nullptr` arms,
// /4.1-4.2, are answered by the caller). The pointer chain of each operand
// is read as its cv decomposition ([conv.qual]/1): `cv[i]` qualifies the
// (i+1)-th pointee, `base` is what the last pointer points to with its cv
// removed. An alias standing for a cv-qualified or pointer type is read
// through, so `using CP = const int*; CP* q` decomposes like `const int**`.
namespace {
struct PointerChain {
    std::vector<unsigned> cv;   // 1 = const, 2 = volatile
    const Node* base = nullptr;
};

const Node* peel_pointee_cv(const Node* t, unsigned& bits, SymbolTable& st,
                            const Scope* scope,
                            const InstanceRegistry* registry) {
    for (int guard = 0; t && guard < 32; ++guard) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()
            && t->children[0]) {
            if (t->keyword_id == KeywordId::Const) bits |= 1u;
            if (t->keyword_id == KeywordId::Volatile) bits |= 2u;
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName
            || t->kind == NodeKind::TemplateId) {
            const Node* peeled = peel_type_alias_chain(t, st, scope, registry);
            if (peeled && peeled != t
                && (peeled->kind == NodeKind::QualifiedType
                    || peeled->kind == NodeKind::PointerType)) {
                t = peeled;
                continue;
            }
        }
        break;
    }
    return t;
}

// Two array arms of a conditional, `a` with the cv `aq` on top and `b` with `bq`
// ([basic.type.qualifier]/3: the cv of its elements too): `First` or `Second`, the type at
// least as cv-qualified, where the other binds to a reference to it directly ([expr.cond]
// /4.1); `Other` for two bounds or cv sets of which none includes the other.
enum class ArrayPair { Unknown, Other, First, Second };
ArrayPair array_pair(const Node& a, unsigned aq, const Node& b, unsigned bq, SymbolTable& st,
                     const Scope* scope, const InstanceRegistry* registry) {
    const Node* x = &a;
    const Node* y = &b;
    while (x && y && x->kind == NodeKind::ArrayType && y->kind == NodeKind::ArrayType) {
        const Node* const xn = x->children.size() > 1 ? x->children[1].get() : nullptr;
        const Node* const yn = y->children.size() > 1 ? y->children[1].get() : nullptr;
        if (!xn || !yn || !x->children[0] || !y->children[0]) return ArrayPair::Unknown;
        const bool literals = xn->kind == NodeKind::IntegerLit && yn->kind == NodeKind::IntegerLit;
        if (literals ? xn->int_value != yn->int_value : !types_equal(*xn, *yn))
            return literals ? ArrayPair::Other : ArrayPair::Unknown;
        x = peel_pointee_cv(x->children[0].get(), aq, st, scope, registry);
        y = peel_pointee_cv(y->children[0].get(), bq, st, scope, registry);
    }
    if (!x || !y || !(types_equal(*x, *y) || same_canonical_type(*x, *y, st.target_info())))
        return ArrayPair::Unknown;
    if ((bq & ~aq) == 0) return ArrayPair::First;
    return (aq & ~bq) == 0 ? ArrayPair::Second : ArrayPair::Other;
}

bool pointer_chain_of(const Node* t, PointerChain& out, SymbolTable& st,
                      const Scope* scope, const InstanceRegistry* registry) {
    while (t && t->kind == NodeKind::PointerType && !t->children.empty()
           && t->children[0]) {
        if (out.cv.size() >= 32) return false;
        unsigned bits = 0;
        t = peel_pointee_cv(t->children[0].get(), bits, st, scope, registry);
        out.cv.push_back(bits);
    }
    out.base = t;
    return t && !out.cv.empty();
}
}  // namespace

// The composite pointer type of the pointer (prvalue) types `t` and `e`,
// or null when [expr.type]/4 names none or the shape is not one read
// here (a function pointer pair differing in `noexcept`, a pointer to
// member). Arms:
//   /4.3 `cv1 void*` and a pointer to an object type → `cv12 void*`;
//   /4.5 `cv1 C1*` and `cv2 C2*`, C1 and C2 a class and its base →
//        the base, `cv12 Base*`;
//   /4.7 similar types (same depth, same base type) → their
//        qualification-combined type ([conv.qual]/3): each level the
//        union of the two cvs, and `const` added at every shallower
//        level once a level gained a qualifier from the other side, so
//        `int**` and `const int**` meet at `const int* const*`.
static NodePtr composite_pointer_type(const Node& t, const Node& e,
                                      SymbolTable& st, const Scope* scope,
                                      const InstanceRegistry* registry) {
    PointerChain a;
    PointerChain b;
    if (!pointer_chain_of(&t, a, st, scope, registry)
        || !pointer_chain_of(&e, b, st, scope, registry)) {
        return nullptr;
    }
    const auto same_base = [&](const Node& x, const Node& y) {
        return types_equal(x, y) || same_canonical_type(x, y, st.target_info());
    };
    const auto is_void = [](const PointerChain& c) {
        return c.cv.size() == 1 && c.base->kind == NodeKind::BuiltinType
               && c.base->keyword_id == KeywordId::Void;
    };
    const Node* base = nullptr;
    std::vector<unsigned> cv;
    if (a.cv.size() == b.cv.size() && same_base(*a.base, *b.base)) {
        base = a.base;
        cv.resize(a.cv.size());
        for (std::size_t i = 0; i < cv.size(); ++i) {
            cv[i] = a.cv[i] | b.cv[i];
            if (cv[i] != a.cv[i] || cv[i] != b.cv[i]) {
                for (std::size_t k = 0; k < i; ++k) cv[k] |= 1u;
            }
        }
    } else if (is_void(a) || is_void(b)) {
        const PointerChain& other = is_void(a) ? b : a;
        // A pointer to a FUNCTION converts to no `void*` ([conv.ptr]/2).
        if (other.cv.size() == 1 && other.base->kind == NodeKind::FunctionType) {
            return nullptr;
        }
        base = is_void(a) ? a.base : b.base;
        cv = {a.cv[0] | b.cv[0]};
    } else if (a.cv.size() == 1 && b.cv.size() == 1) {
        const Declaration* ac = class_decl_for_type(*a.base, st, scope, registry);
        const Declaration* bc = class_decl_for_type(*b.base, st, scope, registry);
        if (!ac || !bc || ac == bc) return nullptr;
        if (derives_from(bc, ac, st)) {
            base = a.base;
        } else if (derives_from(ac, bc, st)) {
            base = b.base;
        } else {
            return nullptr;
        }
        cv = {a.cv[0] | b.cv[0]};
    } else {
        return nullptr;
    }
    NodePtr out = deep_copy(*base);
    const auto wrap = [&](NodeKind kind, KeywordId kw) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->keyword_id = kw;
        n->start_loc = t.start_loc;
        n->end_loc = t.end_loc;
        n->children.push_back(std::move(out));
        out = std::move(n);
    };
    for (std::size_t i = cv.size(); i-- > 0;) {
        // `const volatile T` parses as `const (volatile T)`.
        if (cv[i] & 2u) wrap(NodeKind::QualifiedType, KeywordId::Volatile);
        if (cv[i] & 1u) wrap(NodeKind::QualifiedType, KeywordId::Const);
        wrap(NodeKind::PointerType, KeywordId::Invalid);
    }
    return out;
}

static NodePtr infer_type_as_spelled(const Node& expr, SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry);

// Declared in deduce.h.
//
// We synthesize a `TemplateId(NameRef("initializer_list"),
// T)` carrying the element type — downstream lookups
// (qualified-name in `std`, lower-var-decl) recognise the
// shape via `text == "initializer_list"`. The element
// type is inferred from the first element; mixed-type
// lists fall back to the first element's type and rely
// on the parser's brace-init coercion.
NodePtr infer_initializer_list_type(const Node& expr, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry) {
    if (expr.children.empty()) return nullptr;
    const Node* first = expr.children[0].get();
    if (!first) return nullptr;
    NodePtr elem_t = infer_type(*first, st, scope, registry);
    if (!elem_t) return nullptr;
    // #1453 — the element type may still SPELL the `auto`
    // placeholder: `&lhs_lv` where `auto lhs_lv = f();` has
    // not been deduced on this hop infers `auto*`. #577's
    // rule (resolve_auto.cpp) already refuses such a
    // non-answer, but only along the ANCHOR chain
    // (`contains_auto_anchor` walks Reference / Qualified /
    // Pointer wrappers), and an `auto` buried in a
    // TemplateArgList is not on it: the slot was stamped
    // `initializer_list<auto*>`, which is no longer an
    // anchor, so no later hop ever re-asked. `__range` then
    // had no class, `__it = __range.begin()` no type, and
    // `for (const IrNodePtr* side : {&lhs_lv, &rhs})` — the
    // shape cpplet's own `lower_binary_op` writes twice —
    // trapped at run time on `<untyped>.begin`. Refuse the
    // synthesis instead: the slot keeps its `auto` anchor and
    // the next `resolve_auto_types` hop asks again, by which
    // time the element's own `auto` is deduced.
    if (type_spells_auto_placeholder(*elem_t)) return nullptr;
    // [temp.deduct.call]/1 — the element type is DEDUCED from the element
    // (P is `T`): `{r}` with `const int& r` makes `initializer_list<int>`.
    while ((elem_t->kind == NodeKind::ReferenceType
            || elem_t->kind == NodeKind::QualifiedType)
           && !elem_t->children.empty() && elem_t->children[0]) {
        NodePtr inner = std::move(elem_t->children[0]);
        elem_t = std::move(inner);
    }
    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = expr.start_loc;
    tid->end_loc = expr.end_loc;
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    head->text = "initializer_list";
    head->start_loc = expr.start_loc;
    head->end_loc = expr.start_loc;
    // Pin the head to std::initializer_list so consumers that
    // introspect the receiver type (the requires-expr member
    // check in constraint.cpp) resolve it from ANY scope —
    // an unpinned head only resolves where `initializer_list`
    // is visible unqualified, and the fail-open default then
    // satisfied both cbegin/begin CPO overloads (#495).
    {
        LookupRequest req;
        req.path = {std::string_view("std"),
                    std::string_view("initializer_list")};
        req.from_scope = &st.root();
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        for (const Declaration* d : res.candidates) {
            if (d && d->kind == DeclKind::Type) {
                head->resolved_decl = d;
                break;
            }
        }
    }
    tid->children.push_back(std::move(head));
    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = expr.start_loc;
    args->end_loc = expr.end_loc;
    args->children.push_back(std::move(elem_t));
    tid->children.push_back(std::move(args));
    return tid;
}

// #1529 (round 2) — [dcl.ref]/1 over EVERY answer, not only the three
// arms that copy a declaration's slot: a function declared `const GR
// fr()` (a call, `S{}.m()`), a conversion, a cast — wherever a spelled
// type is handed back, a cv-qualifier over a reference alias is not
// part of the type. The arms keep their own call (it peels in the
// declaration's scope); this is the backstop in the asker's.
// `f<A, B>()` before overload resolution pins it: `f` is one function
// template without parameters and the list gives every template argument,
// so nothing is deduced or chosen — the return type under the arguments.
static NodePtr explicit_nullary_call_type(const Node& call, SymbolTable& st) {
    if (call.children.size() != 2 || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList || !call.children[1]->children.empty()) return nullptr;
    const Node& callee = *call.children[0];
    if (callee.kind != NodeKind::TemplateId || callee.resolved_decl || callee.children.size() != 2
        || !callee.children[0] || !callee.children[1]) return nullptr;
    const Node* head = callee.children[0].get();
    if (!head->resolved_decl && head->kind == NodeKind::QualifiedName && !head->children.empty()
        && head->children.back()) head = head->children.back().get();
    const Declaration* f = head->resolved_decl;
    // The name may stand for the instance already (`dv<decltype(e)&>` in a copied `decltype`).
    if (f && f->kind == DeclKind::Function && !f->is_template && f->ast_node
        && (f->ast_node->kind == NodeKind::FuncDecl || f->ast_node->kind == NodeKind::FuncDef)
        && f->ast_node->children.size() >= 3 && f->ast_node->children[0] && f->ast_node->children[1]
        && f->ast_node->children[1]->kind == NodeKind::NameRef
        && f->ast_node->children[1]->text.size() > head->text.size()
        && f->ast_node->children[1]->text.substr(0, head->text.size()) == head->text
        && f->ast_node->children[1]->text[head->text.size()] == '<'
        && f->ast_node->children[0]->kind == NodeKind::ReferenceType
        && !type_contains_auto_anchor(*f->ast_node->children[0])
        && !tree_has_dependent_name_ref(*f->ast_node->children[0]))
        return deep_copy(*f->ast_node->children[0]);
    if (!f || f->kind != DeclKind::Function || !f->is_template || !f->template_decl_node
        || f->associated_constraints() || f->template_decl_node->children.empty()
        || !f->template_decl_node->children[0]) return nullptr;
    const Node& params = *f->template_decl_node->children[0];
    const auto& args = callee.children[1]->children;
    const Node* fn = f->ast_node;
    if (params.kind != NodeKind::TemplateParamList || params.children.size() != args.size() || !fn
        || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)
        || fn->children.size() < 3 || !fn->children[0] || !fn->children[2]
        || fn->children[2]->kind != NodeKind::ParamList || !fn->children[2]->children.empty()
        || type_contains_auto_anchor(*fn->children[0])
        // Written `auto`: what the pattern's body gave is not what each
        // instance's gives (a lambda has a closure type per instance).
        || st.deduced_returns.count(fn)) return nullptr;
    SubstitutionMap mapping;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* p = params.children[i].get();
        if (!p || !args[i] || p->kind != NodeKind::TemplateTypeParam || p->is_pack || p->children.empty()
            || !p->children[0] || p->children[0]->kind != NodeKind::NameRef
            || args[i]->kind == NodeKind::PackExpansion || tree_has_dependent_name_ref(*args[i])) return nullptr;
        mapping[p->children[0]->text] = args[i].get();
    }
    SubstitutionResult sub = substitute(*fn->children[0], mapping, st.target_info());
    if (!sub.ok || !sub.tree || tree_has_dependent_name_ref(*sub.tree)
        || type_contains_auto_anchor(*sub.tree)) return nullptr;
    // An alias template or a member type that is not known yet is read once the call is pinned.
    const auto is_read = [&] {
        const Node* named = ast_helpers::peel_cv(sub.tree.get());
        return named && (named->kind == NodeKind::ReferenceType || named->kind == NodeKind::PointerType
                         || named->kind == NodeKind::BuiltinType || named->kind == NodeKind::NameRef);
    };
    if (!is_read()) reduce_inferred_alias_ids(sub.tree, st);
    return sub.tree && is_read() ? std::move(sub.tree) : nullptr;
}

namespace {
bool operand_type_memo_verify();
bool same_inferred_type(const Node* a, const Node* b);

// CPPLET_INFER_MEMO_VERIFY=1: the type of `expr` is `known`.
void check_known_operand(const Node& expr, SymbolTable& st, const Scope* scope,
                         const InstanceRegistry* registry, const Node* known) {
    std::vector<KnownOperand> kept;
    kept.swap(known_operands());
    const NodePtr again = infer_type(expr, st, scope, registry);
    kept.swap(known_operands());
    if (same_inferred_type(again.get(), known)) return;
    std::fprintf(stderr, "internal error: the known type of an operand differs at %zu:%zu\n",
                 static_cast<std::size_t>(expr.start_loc.line), static_cast<std::size_t>(expr.start_loc.column));
    std::abort();
}
}  // namespace

NodePtr infer_type(const Node& expr,
                    SymbolTable& st,
                    const Scope* scope,
                    const InstanceRegistry* registry) {
    // The entry of the outermost operator that has this operand.
    const std::vector<KnownOperand>& operands = known_operands();
    const auto entry_of = [&](const Node* node) {
        return static_cast<std::size_t>(std::find_if(operands.begin(), operands.end(), [&](const KnownOperand& o) {
            return o.node == node; }) - operands.begin());
    };
    std::size_t at = operands.empty() ? 0 : entry_of(&expr);
    if (at < operands.size() && operands[at].same_as != &expr) at = entry_of(operands[at].same_as);
    // Not where more is asked for than the type: the member that an access names, the function
    // that the arguments of a call pick.
    const bool is_operand = at < operands.size() && !t_member_field_out && !t_member_call_args;
    const auto question = [&] {
        const InstanceRegistry* const all = st.instance_registry();
        std::vector<const Node*> answering;
        for (const DecltypeInProgress* d = t_decltype_in_progress; d; d = d->outer) answering.push_back(d->node);
        return KnownOperand::Question{scope, registry, t_unevaluated_operand != nullptr,
                                      t_unevaluated_operand ? t_unevaluated_operand->scope() : nullptr,
                                      std::move(answering), t_read_through_captures, all ? all->entries().size() : 0};
    };
    if (is_operand) {
        const auto& types = operands[at].types;
        KnownOperand::Question asked = question();
        const auto answer = [&] {
            return std::find_if(types.begin(), types.end(), [&](const auto& t) { return t.first == asked; });
        };
        auto known = answer();
        if (known == types.end() && !registry) {   // what is known with the instances does without them
            asked.registry = st.instance_registry();
            known = answer();
        }
        if (known != types.end()) {
            NodePtr ty = known->second ? deep_copy(*known->second) : nullptr;
            if (operand_type_memo_verify()) check_known_operand(expr, st, scope, registry, ty.get());
            return ty;
        }
    }
    const long open = is_operand ? open_questions() : 0;
    NodePtr ty = infer_type_as_spelled(expr, st, scope, registry);
    drop_cv_over_reference_in(ty, st, scope, registry);
    if (ty) {
        NodePtr& object = ty->kind == NodeKind::ReferenceType && !ty->children.empty()
            ? ty->children[0] : ty;
        if (object) {
            if (NodePtr array = array_with_element_cv(*object, st, scope, registry))
                object = std::move(array);
        }
    }
    if (is_operand && open == open_questions())
        known_operands()[at].types.emplace_back(question(), ty ? deep_copy(*ty) : nullptr);
    return ty;
}

bool names_variable_of_its_definition(const Node& n, const Declaration& found,
                                      const Scope* scope) {
    const Declaration* pin = n.resolved_decl;
    if (!pin || pin == &found || pin->kind != DeclKind::Variable || pin->is_dependent
        || found.kind == DeclKind::TemplateParam || !pin->owning_scope || !found.owning_scope
        || pin->owning_scope == found.owning_scope) return false;
    auto is_namespace = [](const Scope* s) {
        return s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global;
    };
    if (!is_namespace(pin->owning_scope)) return false;
    if (is_namespace(found.owning_scope)) return true;
    // A member of a base class that was not known yet hides the variable.
    for (const Scope* s = scope; s; s = s->parent)
        if (s == pin->owning_scope) return false;
    return scope != nullptr;
}

// The type of the operand that a conditional or a comma hands on. `infer_type` leaves the
// cv of the object off a member of it (`cs.m`), as an unparenthesised `decltype` wants.
static NodePtr type_with_object_cv(const Node& expr, SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* registry) {
    return qualify_member_expression_type(infer_type(expr, st, scope, registry), expr,
                                          DecltypeCategoryContext{&st, scope, registry});
}

static NodePtr infer_type_as_spelled(const Node& expr,
                                     SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry) {
    // A literal carrying a `ud_suffix` IS a call to the matching
    // literal operator ([lex.ext]/2), so its value type is that
    // operator's RETURN type, not the constant's own. `resolve_udl`
    // (overload.cpp) pins the operator on the literal node. Without
    // this, `13d` reported `int`, `resolve_operator` found no class
    // `operator==` for `day{13} == 13d`, and the comparison silently
    // fell back to a builtin `==` between a struct and an int (#498).
    if (!expr.ud_suffix.empty()
        && (expr.kind == NodeKind::IntegerLit
            || expr.kind == NodeKind::FloatLit
            || expr.kind == NodeKind::CharLit
            || expr.kind == NodeKind::StringLit)) {
        // #2207: auto inference also runs before resolve_udl. The raw
        // literal type is not an approximation of the operator's result:
        // committing it would permanently replace the auto anchor. Wait
        // for the operator pin; resolve_udl ranks its suffix-free clone.
        if (!expr.resolved_decl || !expr.resolved_decl->ast_node)
            return nullptr;
        const Node& fn = *expr.resolved_decl->ast_node;
        if ((fn.kind == NodeKind::FuncDef
             || fn.kind == NodeKind::FuncDecl)
            && !fn.children.empty() && fn.children[0]) {
            if (NodePtr ret =
                    resolved_return_type(*expr.resolved_decl, fn)) {
                return ret;
            }
        }
        return nullptr;
    }
    switch (expr.kind) {
        case NodeKind::ThisExpr:
            // #2300 T7d-4 review r2 — a lambda's `this` reads its capture
            // (bind_capture_types): the captured pointer, or the address
            // of the captured copy (`[*this]`, `int_value` 1).
            if (!expr.children.empty() && expr.children[0]) {
                NodePtr ct = infer_type(*expr.children[0], st, scope, registry);
                // Scope-less (a `decltype` keyed outside its body): the
                // capture member's declared type, through its pin.
                if (!ct) {
                    const Node& ma = *expr.children[0];
                    const Declaration* fd = ma.children.size() == 2 && ma.children[1]
                                                ? ma.children[1]->resolved_decl : nullptr;
                    const Node* dn = fd ? fd->ast_node : nullptr;
                    if (dn && (dn->kind == NodeKind::VarDecl || dn->kind == NodeKind::FieldDecl)
                        && !dn->children.empty() && dn->children[0])
                        ct = deep_copy(*dn->children[0]);
                }
                if (!ct) return nullptr;
                if (expr.int_value != 1) {
                    // A prvalue pointer: the member read through the
                    // (const) closure is `S* const`; `this` is `S*`
                    // ([expr.type]/2 drops a prvalue's top-level cv).
                    const Node* pt = ast_helpers::peel_cv(ct.get());
                    if (pt && pt->kind == NodeKind::ReferenceType && !pt->children.empty())
                        pt = ast_helpers::peel_cv(pt->children[0].get());
                    return pt ? deep_copy(*pt) : nullptr;
                }
                // #2300 T7d-4 — `[*this]`: the address of the captured
                // copy, a member of the closure's own object, so `const T*`
                // in a non-mutable lambda ([expr.prim.lambda.closure]/12).
                const Node* cc = ast_helpers::peel_cv(ct.get());
                const bool already_const =
                    ct->kind == NodeKind::QualifiedType && ct->keyword_id == KeywordId::Const;
                if (cc && cc->kind != NodeKind::ReferenceType && !already_const
                    && closure_object_is_const(scope)) {
                    auto q = std::make_unique<Node>();
                    q->kind = NodeKind::QualifiedType;
                    q->keyword_id = KeywordId::Const;
                    q->start_loc = expr.start_loc;
                    q->end_loc = expr.end_loc;
                    q->children.push_back(std::move(ct));
                    ct = std::move(q);
                }
                auto p = std::make_unique<Node>();
                p->kind = NodeKind::PointerType;
                p->start_loc = expr.start_loc;
                p->end_loc = expr.end_loc;
                p->children.push_back(std::move(ct));
                return p;
            }
            return infer_this_type(expr, scope);
        case NodeKind::IntegerLit: {
            // [lex.icon]/3 — the ONE literal-typing rule
            // (builtin_kinds.h): the suffix, the base and the value on
            // the compilation's target, so `0u`, `0ul`, `0ull` round-
            // trip as their declared types, `5000000000u` is unsigned
            // LONG on LP64 (`unsigned long long` on ILP32) and
            // `0x80000000` is `unsigned int` (#2299). Template deduction
            // reads this back to bind `T` — without the suffix
            // `rotl(0x80000000u, 1)` deduced `T = int`.
            const std::optional<target::IntKind> k =
                semantics::integer_literal_kind_of(
                    expr, st.target_info());
            if (!k) return nullptr;
            return semantics::int_kind_type_node(*k, expr);
        }
        case NodeKind::BoolLit:
        case NodeKind::NoexceptExpr:   // [expr.unary.noexcept]/1, before it has its value
            return make_builtin(KeywordId::Bool, expr);
        case NodeKind::NullPtrLit:
            // `nullptr` is of type `std::nullptr_t` ([lex.nullptr]).
            // cpplet uses a `BuiltinType(Nullptr)` sentinel so the
            // overload picker can spot it without dragging in
            // <cstddef>. Conversion to any pointer / pointer-to-
            // member ranks as a standard conversion.
            return make_builtin(KeywordId::Nullptr, expr);
        case NodeKind::CharLit:
            // #2203 — the encoding prefix is part of the literal's type,
            // not only its representation in IR ([lex.ccon]).
            switch (expr.keyword_id) {
                case KeywordId::Char8T:
                case KeywordId::Char16T:
                case KeywordId::Char32T:
                case KeywordId::WCharT:
                    return make_builtin(expr.keyword_id, expr);
                default:
                    // An ordinary multicharacter literal (`'ab'`) is
                    // an `int` ([lex.ccon]/3) — the one mapping.
                    return make_builtin(
                        semantics::character_literal_kind_of(expr)
                                == target::IntKind::Int
                            ? KeywordId::Int : KeywordId::Char,
                        expr);
            }
        case NodeKind::RequiresExpr:   // [expr.prim.req]/1
            return make_builtin(KeywordId::Bool, expr);
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::SizeofPack:
            // #952 — `sizeof e`, `sizeof(T)` and `sizeof...(pack)` are
            // all prvalues of type `std::size_t`
            // ([expr.sizeof]/1,6, [expr.prim.fold]) whatever the
            // operand is, dependent operands included. Without this
            // case `infer_type` answered NULL for every one of them,
            // and the null propagated three ways:
            //   * `f(sizeof(int))` could not deduce its argument at
            //     all and lowered to `Placeholder "call target
            //     unresolved"`;
            //   * the intrinsics' `decltype` fold (intrinsics.cpp)
            //     asks `infer_type` for the operand's type, so
            //     `using size_t = decltype(sizeof(0));` — how
            //     <cstddef> spells it — never folded, leaving the
            //     bare `DecltypeExpr` for the traits to classify.
            //     `__is_integral` wants a `BuiltinType` and answered
            //     a silent `false` for `is_integral_v<std::size_t>`;
            //   * that wrong `false` made `vector::assign`'s
            //     `requires (!is_integral_v<InputIt>)` TRUE for an
            //     integral `InputIt`, so `v.assign(other.size(),
            //     0xFF)` picked the iterator-pair template that the
            //     constraint exists to exclude — the parser rung's
            //     blocker.
            // `SizeofPack` is listed for completeness and is
            // currently UNREACHABLE: the pack size folds to a plain
            // `int` literal before this switch sees it, which is its
            // own defect (#953). It will start answering here the
            // moment that fold stops pre-empting it.
            //
            // The verdict matches what every other layer already
            // gives this shape: `peel_arith_operand_type` above,
            // overload.cpp's `alias_target_type`, lower_type.cpp's
            // `decltype(sizeof …)` leg and specialize.cpp all answer
            // `unsigned long`.
            return make_size_t_builtin(expr, st.target_info());
        case NodeKind::TypeidExpr: {
            // #2886 — [expr.typeid]/1: an lvalue of type `const
            // std::type_info`, whatever the operand. Without this case
            // the operand type was NULL, `resolve_operator` found no
            // `type_info::operator==` for `typeid(S) == ti()`, and the
            // comparison fell to a built-in `==` between the TypeId
            // cell's address and the bytes of the object `ti()` refers
            // to — always false. (`typeid(a) == typeid(b)` compared two
            // addresses, right only by luck.) Null without <typeinfo>:
            // [expr.typeid] makes that program ill-formed.
            NodePtr ti = std_class_type(st, "type_info", expr);
            if (!ti) return nullptr;
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->start_loc = expr.start_loc;
            cv->end_loc = expr.end_loc;
            cv->children.push_back(std::move(ti));
            return cv;
        }
        case NodeKind::FloatLit: {
            // [lex.fcon]/1 — the ONE floating-literal rule
            // (`floating_literal_kind_of`): `3.14` double, `3.14f`
            // float, `3.14L` long double.
            const std::optional<target::FloatKind> k =
                semantics::floating_literal_kind_of(expr, st.target_info());
            if (!k) return nullptr;
            // The literal's TYPE is its suffix's keyword (`1.0f32` is a
            // `_Float32`, not the `float` of its format — #2300 T6 S4
            // review B1): an extended keyword is spelled as such; the
            // standard three through their kind.
            if (expr.keyword_id != KeywordId::Float && expr.keyword_id != KeywordId::Double
                && semantics::is_floating_type_keyword(expr.keyword_id)) {
                auto t = std::make_unique<Node>();
                t->kind = NodeKind::BuiltinType;
                t->keyword_id = expr.keyword_id;
                t->start_loc = expr.start_loc;
                t->end_loc = expr.end_loc;
                return t;
            }
            return semantics::float_kind_type_node(*k, expr);
        }
        case NodeKind::TemplateId: {
            if (NodePtr vt = variable_template_specialization_type(expr, st, scope, registry))
                return vt;
            // w73 — a template-id pinned to a FUNCTION template
            // specialisation (overload.cpp `pin_single_specialization`
            // / `select_function_by_target`, [temp.arg.explicit]/4 and
            // [over.over]) is an lvalue of that function's type, not a
            // type-id.
            if (const Declaration* d = expr.resolved_decl) {
                if (d->kind == DeclKind::Function && !d->template_decl_node) {
                    if (NodePtr fnt = synth_function_type(*d, expr)) {
                        return fnt;
                    }
                }
            }
            // Wave d13 residue — a concept-id is an expression, a
            // prvalue of type `bool` ([expr.prim.id]/4, [temp.names]/8),
            // not a type: read as the type `Yes<int>` it deduced
            // `T = Yes<int>` for a user `template <class T> bool
            // operator!(T)` and `!Yes<int>` called it, where no operand
            // of class or enumeration type means the built-in `!`
            // ([over.match.oper]/1).
            if (!expr.children.empty() && expr.children[0]) {
                const Node& head = *expr.children[0];
                const Declaration* hd = head.resolved_decl;
                if (!hd && head.kind == NodeKind::QualifiedName
                    && !head.children.empty() && head.children.back()) {
                    hd = head.children.back()->resolved_decl;
                }
                if (hd && hd->kind == DeclKind::Concept) {
                    return make_builtin(KeywordId::Bool, expr);
                }
                // A function template-id no pass has identified yet has no
                // type: read as the type `f<int>` it gave `auto p = &f<int>;`
                // a pointer to it, for good (#2005).
                const auto function_template = [](const Declaration* t) {
                    if (!t || !t->template_decl_node) return false;
                    const Node* w = template_wrapped_decl(*t->template_decl_node);
                    return w && (w->kind == NodeKind::FuncDef || w->kind == NodeKind::FuncDecl);
                };
                // Its arguments may say it all the same: `decltype(f<int>)`.
                if (function_template(hd)) return type_of_named_specialization(expr, hd, st);
                // `Tm<int>::tg<int>` where nothing names the member yet: an
                // expression all the same, for a type wears `typename` or is
                // resolved.
                if (!hd && head.kind == NodeKind::QualifiedName && !expr.is_dependent
                    && std::any_of(head.children.begin(), head.children.end(),
                                   [](const NodePtr& c) {
                                       return c && c->kind == NodeKind::TemplateId;
                                   }))
                    return nullptr;
                if (!hd && head.kind == NodeKind::QualifiedName && !head.children.empty()
                    && head.children.back()
                    && st.member_variable_template_names.count(head.children.back()->text))
                    return nullptr;
                // An overload set is left unpinned on the head.
                if (!hd && scope && !head.is_dependent
                    && (head.kind == NodeKind::NameRef || head.kind == NodeKind::QualifiedName)) {
                    LookupRequest req;
                    if (head.kind == NodeKind::NameRef) req.path = {head.text};
                    else for (const auto& c : head.children) if (c) req.path.push_back(c->text);
                    req.from_scope = const_cast<Scope*>(scope);
                    req.kind = LookupKind::Ordinary;
                    req.tu = head.tu_index;
                    // (The instances made already are found beside the template.)
                    // The declarations of one template agree.
                    NodePtr type;
                    std::string shape;
                    int templates = 0;
                    for (const Declaration* c : lookup_declared_before(st, req, head.tu_order).candidates) {
                        if (!function_template(c)) continue;
                        NodePtr of_this = type_of_named_specialization(expr, c, st);
                        std::string its_shape;
                        if (of_this) append_node_shape(*of_this, its_shape);
                        if (!of_this || (templates++ && its_shape != shape)) return nullptr;
                        type = std::move(of_this);
                        shape = std::move(its_shape);
                    }
                    if (type) return type;
                }
            }
            // A TemplateId is already a type-shape node; deep-copy
            // so the caller's `owned_storage` retains lifetime.
            return deep_copy(expr);
        }
        case NodeKind::ReflectionExpr: {
            // `^^operand` always evaluates to a `std::meta::info`
            // prvalue per [expr.reflect]/4. Synthesise the
            // qualified name `std::meta::info`; the rest of the
            // pipeline resolves it through ordinary lookup.
            auto qn = std::make_unique<Node>();
            qn->kind = NodeKind::QualifiedName;
            qn->start_loc = expr.start_loc;
            qn->end_loc = expr.end_loc;
            auto add_part = [&](std::string_view text) {
                auto nr = std::make_unique<Node>();
                nr->kind = NodeKind::NameRef;
                nr->text = text;
                nr->start_loc = expr.start_loc;
                nr->end_loc = expr.end_loc;
                qn->children.push_back(std::move(nr));
            };
            add_part("std");
            add_part("meta");
            add_part("info");
            return qn;
        }
        case NodeKind::LambdaExpr: {
            // The lower-lambdas pass stashed the synth'd closure
            // class name on `expr.text`. Return it as a NameRef so
            // the lambda's value-type is the closure class — that
            // gives `auto f = lambda;` its proper type and lets the
            // picker dispatch `f(args)` through the class's
            // `operator()`.
            if (expr.text.empty()) return nullptr;
            auto nr = std::make_unique<Node>();
            nr->kind = NodeKind::NameRef;
            nr->text = expr.text;
            nr->start_loc = expr.start_loc;
            nr->end_loc = expr.end_loc;
            // #1192 — PIN the closure class. This node is BORN here,
            // long after `mark_dependent_names` walked the tree, so
            // the resolver's phase-1 binding never sees it and the
            // pin stayed null on a type that is as concrete as any
            // other class. Deduction then copies the unpinned leaf
            // into the mapping, and every key holding a closure type
            // (`isort<int, 4, __lambda_0>`) reads "unresolved name" to
            // any consumer that asks about the pin — which is exactly
            // what C-4 rule (a) of docs/design/consolidation/
            // instance-aliases.md wants to be able to refuse. The
            // closure class is hoisted to the front of its innermost
            // enclosing namespace by `lower_lambdas`, so ordinary
            // lookup from the lambda's own scope reaches it; the name
            // is `__lambda_N`, unique by construction, so the
            // single-candidate rule `lookup_name_decl` enforces is
            // never in doubt.
            nr->resolved_decl =
                lookup_name_decl(*nr, st, scope ? scope : &st.root());
            return nr;
        }
        case NodeKind::NameRef: {
            const Declaration* d = lookup_name_decl(expr, st, scope);
            // #1203 — `lookup_name_decl` needs a live scope handle, and
            // several callers run SCOPE-LESS: `try_reduce_decltype_arg`
            // (instantiate.cpp) spells a registry key with `scope ==
            // nullptr`, and the IR lowerer walks off-tree instance
            // bodies the same way. Those callers each grew their OWN
            // one-shot fallback to the `resolved_decl` that
            // `mark_dependent_names` pinned — but only for a BARE
            // top-level NameRef, so the moment the operand was compound
            // (`s.m`, `*p`, `a + b`, `p[0]`, `f()`) this arm was reached
            // by RECURSION, answered null, and the whole inference
            // failed. Ask the pin here, at the one place that knows the
            // name, so every recursive caller gets the same answer.
            // Deliberately confined to the SCOPE-LESS callers. With a
            // live scope, `lookup_name_decl` is authoritative and a
            // miss is an answer — widening the arm there changed which
            // `operator=` the picker chose for `c = d = e = 7`
            // (tests/unit/tree_interp/chained_user_assignment_uses_
            // implicit_copy), because an argument that used to reach
            // `rank_args_vec` untyped (and skip its conversion check)
            // suddenly ranked. Scope-less there is no lookup at all, so
            // the pin is strictly more information than the null the
            // old code returned.
            if (!d && !scope) d = expr.resolved_decl;
            // Of several functions the one that was selected ([over.over]/1).
            if (!d && expr.resolved_decl && expr.resolved_decl->kind == DeclKind::Function
                && !expr.resolved_decl->is_template) d = expr.resolved_decl;
            // A name of an alias template's or default argument's type-id was
            // looked up where that is written: `f` of `namespace v { long f;
            // template<class X> using t = decltype(f); }` is no other `f`
            // visible from the use.
            if (d && names_variable_of_its_definition(expr, *d, scope)) d = expr.resolved_decl;
            if (d) {
                if (const Node* t = type_slot_of(*d)) {
                    // The slot may still be an unresolved `auto`
                    // placeholder when we run ahead of
                    // `resolve_auto_types` (#667).
                    NodePtr ty = infer_through_auto_init(*d, st, scope);
                    if (!ty) {
                        ty = deep_copy(*t);
                        name_types_of_decltypes(ty, *d, st, scope, registry);
                    }
                    drop_cv_over_reference(ty, *d, st, scope, registry);
                    // [dcl.fct]/5: a PARAMETER declared `T a[N]` /
                    // `T a[]` (directly or through an alias, `A10 a`)
                    // has type `T*`, and one declared with a function
                    // type a pointer to it — `decltype(a)`, `sizeof(a)`
                    // and deduction from `a` see the adjusted type,
                    // which is the one its slot has.
                    if (adjust_array_parameter_type(ty, *d, st, scope,
                                                    registry)) {
                        return ty;
                    }
                    // #3031 — a constexpr variable is const.
                    qualify_constexpr_object(ty, *d, st, scope, registry);
                    return ty;
                }
                if (NodePtr ty = captured_name_type(*d, st, registry)) return ty;
                // #2586 — a structured binding `resolve_auto_types` has
                // not typed yet: its type is known as soon as its
                // initializer's is, exactly like the `auto&` variable
                // above, so answer it the same way — computed, not
                // stored (resolve_auto stores it, with the registry
                // that reaches substituted instance members). A
                // dependent source has no answer yet.
                if (d->ast_node
                    && d->ast_node->kind == NodeKind::StructuredBindingDecl) {
                    return infer_structured_binding_type(
                        *d, st, registry, [](const Node& src) {
                            return !type_mentions_dependent(src);
                        });
                }
                if (const Node* et = type_slot_of_enumerator(
                        *const_cast<Declaration*>(d))) {
                    return deep_copy(*et);
                }
                // A NameRef that resolves to a free function (no
                // type slot per `type_slot_of`) has a synthesisable
                // type: `FunctionType(ret_type, params)`. This makes
                // `auto fp = freefunc;` deduce `void(*)()` once the
                // standard array/function decay applies in
                // resolve_auto.
                if (NodePtr fnt = synth_function_type(*d, expr)) return fnt;
            }
            return nullptr;
        }
        case NodeKind::QualifiedName: {
            // `ns::name` — route through the resolved Declaration
            // pinned by `mark_dependent_names` (the same path that
            // `lower_qualified_name` consumes downstream). Falls
            // back to the leaf NameRef's `resolved_decl` if the
            // QualifiedName itself doesn't carry one. This unlocks
            // ADL on globals reached via a qualified name —
            // `std::cout << x` needs `infer_type(std::cout)` to
            // return the `basic_ostream<char>` class type so the picker can
            // associate the std namespace.
            const Declaration* d = expr.resolved_decl;
            if (!d && !expr.children.empty() && expr.children.back()) {
                d = expr.children.back()->resolved_decl;
            }
            // `using M = decltype(m);` then `M::name`: a static member, which nothing has bound. A member of the
            // object is left without a type: under `&` it would make a plain pointer of `&T::m`.
            if (!d && expr.children.size() == 2 && expr.children[0] && expr.children[1]
                && expr.children[0]->kind == NodeKind::NameRef && expr.children[1]->kind == NodeKind::NameRef) {
                const Declaration* const alias = expr.children[0]->resolved_decl;
                const Declaration* const cls = alias && alias->kind == DeclKind::Type && !alias->is_template
                    ? class_of_named_type(*expr.children[0], *alias, st, scope, registry) : nullptr;
                const Scope* const in = cls ? class_scope_of(*cls) : nullptr;
                const auto* const found = in ? in->find_direct(expr.children[1]->text) : nullptr;
                if (found && found->size() == 1 && found->front()->kind == DeclKind::Variable
                    && found->front()->is_static_member) d = found->front();
            }
            // `V<int>::e`, named before there was `V<int>`: its pin is the enumerator of the
            // template, and the enumeration of the instance is another type.
            if (d && d->kind == DeclKind::Enumerator && declared_in_template(*d) && !tree_has_dependent_name_ref(expr))
                if (const Declaration* const own = member_in_instance(expr, st, scope); own && own->kind == DeclKind::Enumerator)
                    d = own;
            if (d) {
                if (const Node* t = type_slot_of(*d)) {
                    NodePtr ty = deep_copy(*t);
                    drop_cv_over_reference(ty, *d, st, scope, registry);
                    // #3031 — a constexpr variable is const.
                    qualify_constexpr_object(ty, *d, st, scope, registry);
                    return ty;
                }
                if (const Node* et = type_slot_of_enumerator(
                        *const_cast<Declaration*>(d))) {
                    return deep_copy(*et);
                }
                // Same synthesis the NameRef arm does: a QUALIFIED
                // name denoting a free function has no type slot, so
                // without this the argument reached the picker with NO
                // type at all and `rank_args_vec` rejected every
                // concrete candidate (its CB-30 "unknown-typed arg"
                // guard). Before #1515, `std::cout << std::endl` found no
                // viable `operator<<(__ostream&, __ostream_manip)` and
                // degraded to the built-in `<<` — the newline was
                // silently dropped. #1118.
                if (NodePtr fnt = synth_function_type(*d, expr)) return fnt;
            }
            return nullptr;
        }
        case NodeKind::ThrowExpr: case NodeKind::DeleteExpr:   // [expr.throw]/1, [expr.delete]/1
            return make_builtin(KeywordId::Void, expr);
        case NodeKind::NewExpr: {
            // `new T(args)` / `new T{args}` → `T*`; `new T[N]` → `T*`
            // (decayed). The expression's TYPE is a pointer to the
            // new'd element. Picker uses `infer_type` to deduce a
            // template ctor's `U` against a `new`-prvalue arg
            // (`Cls<int[]>(new int[3])` shape). Without this branch
            // the call site silently can't deduce U and
            // `try_instantiate_ctor_template` fails — the ctor
            // template never materialises and the default-init path
            // leaves the receiver's pointer field null. CB-130.
            // The placement form, `new (p) T`, has the arguments of the
            // parentheses in front of the type.
            const std::size_t type_slot = expr.is_pack ? 1 : 0;
            if (expr.children.size() <= type_slot || !expr.children[type_slot]) return nullptr;
            const Node* tgt = expr.children[type_slot].get();
            // Array form `new T[N]` carries an `ArrayType(T, N)` slot;
            // the result type per [expr.new]/2 is `T*` (decayed).
            if (tgt->kind == NodeKind::ArrayType
                && !tgt->children.empty()
                && tgt->children[0]) {
                tgt = tgt->children[0].get();
            }
            // `new C(1)` before the class is deduced has no type yet, nor has `new auto(e)`.
            if (semantics::is_undeduced_class(*tgt, scope) || type_contains_auto_anchor(*tgt)) return nullptr;
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = expr.start_loc;
            ptr->end_loc = expr.end_loc;
            ptr->children.push_back(deep_copy(*tgt));
            return ptr;
        }
        case NodeKind::StringLit: {
            // `"..."` → `const char*`. Synthesise the type so the
            // overload picker can match against
            // `operator<<(Ostream&, const char*)` etc. The literal's
            // encoding prefix (carried as `keyword_id` per the
            // string-literal rule) determines the element type:
            // `L"…"` → `const wchar_t*`, `u"…"` → `const char16_t*`,
            // `U"…"` → `const char32_t*`, `u8"…"` → `const char8_t*`.
            KeywordId elem_kw = expr.keyword_id;
            if (elem_kw != KeywordId::WCharT
                && elem_kw != KeywordId::Char8T
                && elem_kw != KeywordId::Char16T
                && elem_kw != KeywordId::Char32T) {
                elem_kw = KeywordId::Char;
            }
            auto inner = make_builtin(elem_kw, expr);
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->start_loc = expr.start_loc;
            cv->end_loc = expr.end_loc;
            cv->children.push_back(std::move(inner));
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = expr.start_loc;
            ptr->end_loc = expr.end_loc;
            ptr->children.push_back(std::move(cv));
            return ptr;
        }
        case NodeKind::CallExpr:
        case NodeKind::BinaryOp:
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp:
        case NodeKind::SubscriptExpr:
        case NodeKind::CommaExpr: {
            if (expr.kind == NodeKind::CallExpr && !expr.resolved_decl) {
                // `x.~T()` ([expr.prim.id.dtor]/3).
                if (!expr.children.empty() && expr.children[0] && expr.children[0]->is_destructor_name)
                    return make_builtin(KeywordId::Void, expr);
                if (NodePtr t = explicit_nullary_call_type(expr, st)) return t;
            }
            if ((expr.kind == NodeKind::CallExpr || expr.kind == NodeKind::SubscriptExpr) && !expr.resolved_decl)
                if (const NodePtr call = explicit_object_call(expr, st, scope))
                    return infer_type(*call, st, scope, registry);
            if (expr.kind == NodeKind::CommaExpr
                && !value_category::is_overloaded_comma(expr)) {
                // c6f7 — [expr.comma]/1: "The type and value of the result
                // are the type and value of the right operand; the result
                // is of the same value category as its right operand". No
                // arm answered it, so every `decltype(e1, e2)` — the
                // expression-SFINAE idiom `-> decltype(t.mem(), int())` —
                // denoted nothing and the instance lost its return type,
                // and `return p, q;` left a deduced `auto` return open.
                // Same answer as the lowerer's CommaExpr arm, whose
                // ExprBlock takes the last operand's type (lower_expr.cpp);
                // a user `operator,` is the pinned-call reading below.
                //
                // [over.match.oper]/1: an operand of CLASS or ENUMERATION
                // type makes a user `operator,` a candidate, and then the
                // built-in reading above is not the answer. #782: the
                // resolver dispatches it — a pair a user candidate wins is
                // a two-operand CommaExpr pinned to that `operator,`
                // (`value_category::is_overloaded_comma`), answered by the
                // pinned-call block this arm shares with every other
                // operator. An UNPINNED comma answers only when BOTH
                // operands are provably of a type no `operator,` can take —
                // a built-in or a pointer, seen through references, cv and
                // aliases — and otherwise declines (untyped stays loud; an
                // unknown operand type is not a proof, and a class operand
                // the resolver has not seen yet may still dispatch).
                //
                // #2741 — a class or enumeration operand is decided too
                // when the operator resolution's OWN candidate set
                // (`operator_candidates`, the lookup `resolve_operator`
                // runs) is complete and holds nothing viable: then no
                // `operator,` can be selected and the built-in comma is
                // the reading — `auto& [c, d] = (n, m);` typed its
                // initialiser as nothing, and a tuple-like `m` was
                // decomposed member-wise.
                if (expr.children.size() < 2) return nullptr;
                const KnownOperands operands_of_this(expr);   // asked once each: a list nests as deep as it is long
                bool user_operator_possible = false;
                NodePtr last;   // read once: `(a, (b, (c, ...)))` nests as deep as its pack
                for (const auto& op : expr.children) {
                    if (!op) return nullptr;
                    NodePtr ot = infer_type(*op, st, scope, registry);
                    if (ot && &op == &expr.children.back()) last = deep_copy(*ot);
                    peel_arith_operand_type(ot, expr, st.target_info());
                    reduce_arith_operand_aliases(ot, st, expr);
                    if (!ot) return nullptr;
                    // #1723 — an ARRAY, a pointer-to-member and a
                    // function operand are no class or enumeration
                    // either ([over.match.oper]/1), so no `operator,`
                    // can take them: `(arr, arr[1])` is decided too.
                    if (ot->kind != NodeKind::BuiltinType
                        && ot->kind != NodeKind::PointerType
                        && ot->kind != NodeKind::ArrayType
                        && ot->kind != NodeKind::MemberPointerType
                        && ot->kind != NodeKind::FunctionType) {
                        user_operator_possible = true;
                    }
                }
                // Of `a, b, c` each operand is asked with the one before it,
                // the pairs `resolve_comma_operators` splits the list by.
                const Scope* const from = scope || !t_unevaluated_operand ? scope : t_unevaluated_operand->scope();
                for (std::size_t i = 1; user_operator_possible && i < expr.children.size(); ++i) {
                    const std::vector<const Node*> pair{expr.children[i - 1].get(), expr.children[i].get()};
                    // #2741 r2 — scope-less (the key hook typing a
                    // decltype early), `operator_candidates` ranks a LOCAL
                    // operand in the candidate's own scope, where it is
                    // invisible and reads Incompat: `same<decltype((x,
                    // y)), int>` with a viable `operator,(const X&, const
                    // Y&)` was typed as `y`. Its "nothing viable" is a
                    // proof there only when nothing was ranked.
                    // A template is asked for its deduction too: `T*` takes no `short`.
                    if (from && operator_order_provably_unviable(st, pair, from, "operator,", registry)) continue;
                    if (expr.children.size() == 2 && choose_operator(expr, st, from).built_in) continue;
                    const OperatorCandidates cands = operator_candidates(st, pair, from, "operator,", registry);
                    if (from || !cands.complete || cands.any()) {
                        if (!t_unevaluated_operand || expr.resolved_decl) return nullptr;
                        if (const NodePtr nested = nested_commas(expr))
                            return infer_type(*nested, st, scope, registry);
                        return unevaluated_member_operator_type(expr, st, from, registry);
                    }
                }
                return qualify_member_expression_type(
                    std::move(last), *expr.children.back(), DecltypeCategoryContext{&st, scope, registry});
            }
            // `&fn` where fn is a free function yields a function
            // pointer with the function's noexcept spec. We compute
            // the FunctionType via the operand's NameRef path and
            // wrap it in PointerType — gives the overload picker
            // the canonical `R(*)(Args) [noexcept]` arg type.
            // L7 (#1776) — a `&` the resolver PINNED to a user
            // `operator&` is that call ([over.match.oper]/2: the
            // operator notation is `operator&(c)` / `c.operator&()`),
            // and its type is the selected function's return type —
            // the pinned-call block below. Read as the built-in
            // address-of, `&c` typed `C*` while it IS an `It`, and
            // the enclosing `&c + 1` found no `operator+(It, int)`
            // candidate and fell to a built-in add on the struct.
            const bool amp_is_user_operator =
                expr.resolved_decl
                && expr.resolved_decl->kind == DeclKind::Function;
            if (expr.kind == NodeKind::UnaryOp
                && expr.punct_id == PunctuatorId::Amp
                && expr.children.size() == 1
                && !amp_is_user_operator) {
                // #828 — [expr.unary.op]/4: when the operand is a
                // qualified-id naming a NON-STATIC member, `&C::m` is
                // a POINTER TO MEMBER, not an ordinary pointer.
                // Without this leg `auto p = &S::get;` and every
                // deduced `template<class F> f(F)` called with
                // `&S::get` (exactly `std::function`'s
                // `__fn_holder<R, F, Args...>`) came back typed
                // `int(*)()`, so the later `(s.*p)()` reading found no
                // MemberPointerType and lowered to a Placeholder.
                const Declaration* member =
                    addressed_member_decl(*expr.children[0]);
                NodePtr inner_ty = infer_type(*expr.children[0], st, scope, registry);
                // `&f<int>` before `f` is resolved: which function it names is not known yet.
                if (inner_ty && is_the_operand_itself(*inner_ty, *expr.children[0])) return nullptr;
                // In a `decltype` nothing pins it.
                const bool built_in_only = type_takes_no_user_operator(inner_ty.get());
                if (inner_ty && !member && t_unevaluated_operand && !expr.is_builtin_addressof && !built_in_only
                    && (tu_may_declare_nonmember_operator(st, "operator&", 1)
                        || class_declares_unary_member_amp(inner_ty.get(), st, scope, registry))) {
                    const Scope* const from = scope ? scope : t_unevaluated_operand->scope();
                    if (NodePtr called = unevaluated_member_operator_type(expr, st, from, registry)) return called;
                    const OperatorCandidates user = operator_candidates(
                        st, {expr.children[0].get()}, from, "operator&", registry);
                    if ((!user.complete || (from ? user.any_viable : user.any()))
                        && !choose_operator(expr, st, from).built_in) return nullptr;
                }
                // L7 (#1776) — an UNPINNED `&x` whose operand's class
                // declares a unary member `operator&` is not provably
                // the built-in address-of ([over.match.oper]/3: that
                // member is a candidate, and it wins over the built-in
                // for an exact-match operand). Answering `X*` before the
                // resolver pins it committed `auto a = &c;` to `C*` for
                // good; undecided answers nothing, and the pinned call
                // above answers once the pin lands.
                // `__builtin_addressof`'s fold (#2714) is provably built-in.
                if (inner_ty && !member && !expr.resolved_decl
                    && !expr.is_builtin_addressof) {
                    if (class_declares_unary_member_amp(inner_ty.get(), st, scope, registry)) return nullptr;
                    // A free `operator&(const C&)` is a candidate as well.
                    if (!t_unevaluated_operand && !built_in_only
                        && tu_may_declare_nonmember_operator(st, "operator&", 1)) {
                        const OperatorCandidates user = operator_candidates(
                            st, {expr.children[0].get()}, scope, "operator&", registry);
                        if ((!user.complete || (scope ? user.any_viable : user.any()))
                            && !choose_operator(expr, st, scope).built_in) return nullptr;
                    }
                }
                if (!inner_ty && member) {
                    // A member FUNCTION has no type slot, and the
                    // QualifiedName leg only knows how to read one —
                    // synthesise the FunctionType the same way the
                    // NameRef leg does for a free function. Kept HERE
                    // rather than in the QualifiedName leg so no other
                    // caller's "infer_type answered null" contract
                    // shifts underneath it.
                    inner_ty = synth_function_type(*member, expr);
                }
                if (inner_ty && !member) {
                    // #2675 — `&e` points to the object `e` DESIGNATES,
                    // whose type is the expression's, not the member's
                    // declared one: a member of a const object (`&cs.n`,
                    // `&pc->x`, a bare `&n` in a const member function)
                    // is `const int*` ([expr.ref]/6.2, [expr.unary.op]/3).
                    // `infer_type(cs.n)` answers the declared `int`
                    // (what an unparenthesised `decltype` needs), so the
                    // object's cv is added by the one rule the operand
                    // funnel applies (`qualify_member_expression_type`).
                    inner_ty = qualify_member_expression_type(
                        std::move(inner_ty), *expr.children[0],
                        DecltypeCategoryContext{&st, scope, registry});
                }
                if (inner_ty) {
                    if (member) {
                        // #1983 r2 — `&C::f` names a member function
                        // whose TYPE includes its cv / ref qualifiers
                        // ([dcl.fct]/1): stamp them on the FunctionType
                        // with the carriers the member-pointer
                        // declarator uses (`stamp_member_fn_suffix`),
                        // so deduction binds `F = int() const C::*`,
                        // the registry files the qualified key, and
                        // the IR parameter type equals the FuncAddr
                        // argument's.
                        stamp_member_fn_quals_from_decl(*inner_ty, *member);
                        // `auto f(int) const;`: the type has what is deduced.
                        if (inner_ty->kind == NodeKind::FunctionType && !inner_ty->children.empty()
                            && inner_ty->children[0] && type_contains_auto_anchor(*inner_ty->children[0])) {
                            NodePtr result = member->ast_node
                                ? infer_auto_return_type(*member->ast_node, st, member->owning_scope, registry) : nullptr;
                            if (!result || type_contains_auto_anchor(*result)) return nullptr;
                            inner_ty->children[0] = std::move(result);
                        }
                        auto cls = named_class(*member->owning_scope->owning_decl, expr);
                        auto mp = std::make_unique<Node>();
                        mp->kind = NodeKind::MemberPointerType;
                        mp->start_loc = expr.start_loc;
                        mp->end_loc = expr.end_loc;
                        mp->children.push_back(std::move(inner_ty));
                        mp->children.push_back(std::move(cls));
                        return mp;
                    }
                    // `&x` yields a pointer to the operand's type
                    // (function pointer for free functions, ordinary
                    // pointer for any other Type). Without this branch
                    // function-template deduction against a pointer
                    // parameter (`template<class T> f(T*)` called as
                    // `f(&x)`) failed because the deduced arg type
                    // came back as the BuiltinType of `x` rather than
                    // a PointerType wrapping it.
                    // #2220: an expression denotes the referent, never a
                    // reference object. In particular &function_reference
                    // has a function-pointer type, not pointer-to-reference.
                    const Node* operand_type = peel_type_alias_chain(
                        inner_ty.get(), st, scope, registry);
                    if (operand_type && operand_type->kind == NodeKind::ReferenceType
                        && operand_type->children.size() == 1
                        && operand_type->children[0]) {
                        inner_ty = deep_copy(*operand_type->children[0]);
                    }
                    auto ptr = std::make_unique<Node>();
                    ptr->kind = NodeKind::PointerType;
                    ptr->start_loc = expr.start_loc;
                    ptr->end_loc = expr.end_loc;
                    ptr->children.push_back(std::move(inner_ty));
                    return ptr;
                }
            }
            // Compiler intrinsics fold to literals only AFTER the
            // resolver has run, but their return type is fixed by
            // name. Recognise the prefix here so `infer_type` returns
            // the right BuiltinType during the resolver walk —
            // otherwise `!__is_trivially_destructible(T)` ends up
            // with an un-typed operand, `rank_args_vec` skips its
            // conversion check, and any in-scope `operator!`
            // candidate (before #1515, `operator!(const __istream&)`)
            // wins by default.
            if (expr.kind == NodeKind::CallExpr
                && !expr.children.empty()
                && expr.children[0]
                && expr.children[0]->kind == NodeKind::NameRef) {
                std::string_view callee = expr.children[0]->text;
                auto starts_with = [&](std::string_view pfx) {
                    return callee.size() >= pfx.size()
                        && callee.compare(0, pfx.size(), pfx) == 0;
                };
                if (starts_with("__is_") || starts_with("__has_")
                    || callee == "__enum_values_fit") {
                    return make_builtin(KeywordId::Bool, expr);
                }
                if (callee == "__variant_fun_index") {
                    return semantics::size_t_type_node(expr, st.target_info());
                }
            }
            // w118 (#2136) — an UNPINNED call by name inside a
            // `decltype` operand (see `UnevaluatedOperand`): the
            // return type of the candidate the one unevaluated ranker
            // picks, its alias spellings reduced as an operand's are
            // (`typename ar<T>::type` substituted to `ar<S>::type`
            // is `S&&` — [temp.alias]/2, [dcl.typedef]/2 — whether or
            // not `ar<S>` has been instantiated yet). A type callee
            // (`S()`, a functional cast) and a callee nothing ranks
            // answer null here and keep the arms below.
            if (t_unevaluated_operand && expr.kind == NodeKind::CallExpr
                && !expr.resolved_decl && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList
                && (expr.children[0]->kind == NodeKind::NameRef
                    || expr.children[0]->kind == NodeKind::QualifiedName
                    || expr.children[0]->kind == NodeKind::TemplateId)) {
                const Scope* sc =
                    scope ? scope : t_unevaluated_operand->scope();
                if (NodePtr rt = semantics::call_expr_return_type(
                        expr, st, const_cast<Scope*>(sc))) {
                    if (unevaluated_type_spells_reducible_alias(*rt)) {
                        reduce_inferred_operand_type(rt, st);
                    }
                    return rt;
                }
            }
            // #2785 — an UNPINNED class assignment whose selected
            // function is the implicitly-declared copy / move
            // assignment ([class.copy.assign]/2-4) is a call to
            // `X& X::operator=(…)`, typed `X&`. The operator resolution
            // leaves exactly that node unpinned, and two shapes were
            // typed as another function or as nothing: beside a
            // declared `operator=` it beats (`template<class T> long
            // operator=(const T&)` against `v = v2` — tied, and a
            // non-template wins, [over.match.best]/2.4), the member
            // arm below answered the template's `long`; reached
            // through a converting constructor (`p = k` with `P(K)`),
            // nothing answered. Both ask the one comparison the
            // resolver and the lowering run (`pick_implicit_assignment`).
            if (expr.kind == NodeKind::BinaryOp
                && expr.punct_id == PunctuatorId::Assign
                && !expr.resolved_decl && expr.children.size() == 2
                && expr.children[0] && expr.children[1]) {
                const Scope* sc = scope ? scope
                    : t_unevaluated_operand ? t_unevaluated_operand->scope()
                    : nullptr;
                const ImplicitAssignmentPick implicit =
                    select_implicit_assignment(expr, st, sc);
                if (implicit.kind != ImplicitAssignmentPick::None
                    && !implicit.is_deleted) {
                    if (NodePtr t = class_assignment_result_type(
                            expr, infer_type(*expr.children[0], st, sc, registry)))
                        return t;
                }
            }
            std::optional<KnownOperands> operands_of_this;
            if (t_unevaluated_operand && !expr.resolved_decl && expr.kind != NodeKind::CallExpr
                && expr.kind != NodeKind::CommaExpr) operands_of_this.emplace(expr);
            // w118 r4 (#2136) — an UNPINNED operator over a class
            // operand inside a `decltype` operand: nothing pins it
            // (resolve_overloads never walks a substituted default),
            // and the built-in arms below answer `c++` with `C` whatever
            // `C::operator++(int)` returns. When the candidate set is
            // member-only, it is the member call's type (see
            // `unevaluated_member_operator_type`); otherwise the arms
            // below, as before.
            //
            // #2717 — a SUBSCRIPT over a class operand is the same
            // question: `v[0]` is `(v).operator[](0)` ([over.sub]/1),
            // and `unevaluated_member_operator_type` already answers it
            // (w118 r6). Left out of this gate, an unpinned `v[0]` fell
            // to the built-in subscript arm below, which types only an
            // array / pointer base — so `decltype(v[0])` read as no
            // type in an early `fold_intrinsics`, and `__is_same(
            // decltype(v[0]), int&)` committed a structural `false`
            // over the raw `DecltypeExpr`. The category side
            // (`operator_expr_category`) already reads the subscript
            // through the same selection.
            if (t_unevaluated_operand && !expr.resolved_decl
                && (expr.kind == NodeKind::PostfixUnaryOp
                    || expr.kind == NodeKind::UnaryOp
                    || expr.kind == NodeKind::BinaryOp
                    || expr.kind == NodeKind::SubscriptExpr)) {
                const Scope* sc =
                    scope ? scope : t_unevaluated_operand->scope();
                if (NodePtr rt = unevaluated_member_operator_type(
                        expr, st, sc, registry)) {
                    return rt;
                }
            }
            // #1241 — a CONSTRUCTOR pin. Since `param_type_at` learned
            // the ctor ParamList slot, `resolve_callee` pins a
            // constructor-call-by-class-name (`S(v + n)` inside a
            // member body) to the selected `CtorDef`. A ctor has no
            // return-type slot, so the FuncDef arm below cannot answer
            // — and answering nothing leaves the ENCLOSING call's
            // argument untyped, which `rank_args_vec` rejects (CB-30),
            // so the outer overload set falls through unresolved to
            // the by-name rescue's arity + source-order pick. The type
            // of a constructor call is its class ([expr.type.conv]).
            if (expr.kind == NodeKind::CallExpr
                && expr.resolved_decl && expr.resolved_decl->ast_node
                && (expr.resolved_decl->ast_node->kind == NodeKind::CtorDef
                    || expr.resolved_decl->ast_node->kind
                           == NodeKind::CtorDecl)
                && expr.resolved_decl->owning_scope
                && expr.resolved_decl->owning_scope->owning_decl) {
                const Declaration* owner =
                    expr.resolved_decl->owning_scope->owning_decl;
                // #1241 r2 — the answer must be the class's PROPER
                // SPELLING, not its bare leaf name. For a class-
                // template INSTANCE the owner Declaration's `name` is
                // the mangled key (`C<int>`); handing that back as a
                // bare NameRef makes every downstream speller treat it
                // as a plain class ARGUMENT, and a plain class argument
                // takes the #989 enclosing-NAMESPACE prefix — so
                // `Box<decltype(C<T>(v))>` inside `namespace ns`
                // spelled `Box<ns::C<int>>` while every `Box<C<T>>`
                // written in source spells `Box<C<int>>` (a TemplateId
                // head sits at `Pos::PathFirst` and takes no namespace).
                // Two keys, one type: the static `Box<C<int>>::n` then
                // resolved to nothing. Rebuild the instance's own
                // TemplateId instead — the head as the source spelled
                // it, the args as the registry filed them
                // (`Declaration::specialization_args`, pinned by
                // `Instance`) — so the node spells exactly like the
                // same type written by hand.
                const Node* head = nullptr;
                if (!expr.children.empty() && expr.children[0]) {
                    const Node& callee = *expr.children[0];
                    if (callee.kind == NodeKind::TemplateId
                        && !callee.children.empty()) {
                        head = callee.children[0].get();
                    } else if (callee.kind == NodeKind::QualifiedName
                               && !callee.children.empty()) {
                        head = callee.children.back().get();
                    } else if (callee.kind == NodeKind::NameRef) {
                        head = &callee;
                    }
                }
                if (owner->specialization_args && head
                    && !head->text.empty()) {
                    auto tid = std::make_unique<Node>();
                    tid->kind = NodeKind::TemplateId;
                    tid->start_loc = expr.start_loc;
                    tid->end_loc = expr.end_loc;
                    auto hd = std::make_unique<Node>();
                    hd->kind = NodeKind::NameRef;
                    hd->text = head->text;
                    hd->resolved_decl = owner;
                    hd->start_loc = expr.start_loc;
                    hd->end_loc = expr.end_loc;
                    tid->children.push_back(std::move(hd));
                    tid->children.push_back(
                        deep_copy(*owner->specialization_args));
                    return tid;
                }
                auto cls = std::make_unique<Node>();
                cls->kind = NodeKind::NameRef;
                cls->text = owner->name;
                cls->resolved_decl = owner;
                cls->start_loc = expr.start_loc;
                cls->end_loc = expr.end_loc;
                return cls;
            }
            // If overload resolution has already picked a target for
            // this expression, use the picked function's declared
            // return type as the expression's value type. Enables
            // chained operator resolution (`a << b << c`).
            //
            // C6 family L — plus the ONE callee overload resolution
            // structurally cannot pin, because it has no name: the
            // IMMEDIATELY-INVOKED lambda `[...](args)`. Its target is
            // the closure class's `operator()`, which
            // `iife_call_operator_decl` names; feeding it through
            // this same block (rather than reading the LambdaExpr's
            // trailing return child) gives the IIFE deduced-`auto`
            // body returns and generic-lambda argument deduction for
            // free.
            if (pick_implicit_assignment(expr, expr.resolved_decl, st, scope).kind
                != ImplicitAssignmentPick::None) {
                NodePtr lhs = infer_type(*expr.children[0], st, scope, registry);
                if (lhs && lhs->kind == NodeKind::ReferenceType) return lhs;
                if (lhs) {
                    auto ref = std::make_unique<Node>();
                    ref->kind = NodeKind::ReferenceType;
                    ref->punct_id = PunctuatorId::Amp;
                    ref->children.push_back(std::move(lhs));
                    return ref;
                }
            }
            if (NodePtr rewritten = rewrite_reversed_builtin_spaceship(expr, st, scope, registry))
                return infer_type(*rewritten, st, scope, registry);
            // #2869 — a comparison pinned to a REWRITTEN candidate
            // ([over.match.oper]/8-9) is not a call of the pinned function
            // alone: `x != y` read as `!(x == y)` is the built-in `!` over
            // the `==`, which /9 requires to return `bool`; `x < y` read as
            // `(x <=> y) < 0` compares the three-way result with `0` — a
            // call of the category's `operator@(C, int)` the resolver chose
            // (`rewritten_zero_cmp`), else the built-in comparison of a
            // scalar, a `bool`. Typed as the pinned `operator<=>`, an `int
            // operator<=>` made `a < b` an `int`.
            if (expr.kind == NodeKind::BinaryOp && expr.resolved_decl) {
                if (expr.is_rewritten_eq) return make_builtin(KeywordId::Bool, expr);
                if (expr.is_rewritten_spaceship) {
                    const Declaration* zd = expr.rewritten_zero_cmp;
                    const Node* zfn = zd ? zd->ast_node : nullptr;
                    if (zfn && (zfn->kind == NodeKind::FuncDef
                                || zfn->kind == NodeKind::FuncDecl)
                        && !zfn->children.empty() && zfn->children[0]) {
                        if (NodePtr r = resolved_return_type(*zd, *zfn)) return r;
                    }
                    if (expr.punct_id != PunctuatorId::Spaceship)
                        return make_builtin(KeywordId::Bool, expr);
                }
            }
            const Declaration* callee_decl = expr.resolved_decl;
            if (!callee_decl && expr.kind == NodeKind::CallExpr
                && !expr.children.empty() && expr.children[0]) {
                callee_decl =
                    iife_call_operator_decl(*expr.children[0], st, scope);
                if (!callee_decl) {
                    if (const Node* r = closureless_iife_written_return(
                            *expr.children[0])) {
                        return deep_copy(*r);
                    }
                }
            }
            if (callee_decl && callee_decl->ast_node) {
                const Node& fn = *callee_decl->ast_node;
                if ((fn.kind == NodeKind::FuncDef
                     || fn.kind == NodeKind::FuncDecl)
                    && !fn.children.empty()) {
                    NodePtr ret = resolved_return_type(*callee_decl, fn);
                    // #2045 — unevaluated calls can ask before the auto
                    // pass rewrites a closure's call operator. Use the same
                    // return deduction engine, without mutating its AST.
                    if (ret && type_contains_auto_anchor(*ret)
                        && !callee_decl->is_template) {
                        if (NodePtr inferred = infer_auto_return_type(
                                fn, st, callee_decl->owning_scope, registry))
                            ret = std::move(inferred);
                    }
                    // c6f4 (#1496 family 4) — a declared return type
                    // `decltype(expr)` ([dcl.type.decltype]/1) denotes
                    // the type of `expr`, and `expr` belongs to the
                    // CALLEE's declaration (`template<class C> auto
                    // begin(C& c) -> decltype(c.begin())`): its names
                    // are the callee's parameters, which no scope of
                    // the CALL SITE can see — so the one authority
                    // answers it here, scope-less, from the pins the
                    // callee's (instance) declaration carries. Handed
                    // back verbatim, the spelling reached the caller's
                    // deduction as an opaque `decltype` node: `auto b
                    // = std::begin(v);` lowered it late, but `auto* b`
                    // ([dcl.spec.auto.deduct] against `P*`) found no
                    // pointer shape and `b` stayed untyped. A
                    // type-dependent operand (the template primary's
                    // own `C&`) is refused inside, as for every key.
                    if (ret && ret->kind == NodeKind::DecltypeExpr
                        && !callee_decl->is_template) {
                        // #2868 — `ret` is a COPY of the written return
                        // type, fresh at every ask, so the in-progress
                        // test is on the written node: `decltype(f())
                        // f()` asks for `f()`'s type while answering its
                        // own return type, and this callee's return type
                        // is then no answer (its earlier declaration is,
                        // `call_expr_return_type`).
                        if (fn.children[0]
                            && decltype_type_in_progress(*fn.children[0])) {
                            return nullptr;
                        }
                        const DecltypeInProgressScope in_progress(
                            fn.children[0] ? *fn.children[0] : *ret);
                        if (NodePtr denoted =
                                infer_decltype_type(*ret, st, callee_decl->owning_scope,
                                                    registry)) {
                            std::function<bool(const Node&)> open_slot =
                                [&](const Node& t) -> bool {
                                    if (t.is_dependent) return true;
                                    if (t.kind == NodeKind::BuiltinType
                                        && t.keyword_id == KeywordId::Auto) {
                                        return true;
                                    }
                                    for (const auto& c : t.children) {
                                        if (c && open_slot(*c)) return true;
                                    }
                                    return false;
                                };
                            if (!open_slot(*denoted)) ret = std::move(denoted);
                        }
                    }
                    // Wave d10 — the same for a declared return spelled
                    // through a member alias of a class-template
                    // specialization (or an alias template naming one)
                    // whose target is a `decltype`:
                    // `std::compare_three_way_result_t<B> operator<=>(…)`.
                    // The reducers answer it from the primary's body,
                    // where it has no answer (see
                    // `instance_member_alias_decltype`).
                    if (ret && !callee_decl->is_template
                        && (ret->kind == NodeKind::QualifiedName
                            || ret->kind == NodeKind::TemplateId)) {
                        if (NodePtr answered = answer_instance_member_alias_leaf(
                                *ret, st, scope, registry)) {
                            ret = std::move(answered);
                        }
                    }
                    // When the callee is a function template, the
                    // raw return type still mentions the template's
                    // params (`T&&` for `std::move<T>`, etc.). Run
                    // deduction from the call args and substitute the
                    // template params in the return type, so callers
                    // (e.g. `auto v = std::move(obj)` in an init-
                    // capture) see the resolved type instead of the
                    // dependent placeholder.
                    if (callee_decl->is_template
                        && callee_decl->template_decl_node
                        && expr.children.size() >= 2
                        && expr.children[1]) {
                        const Node& call_args = *expr.children[1];
                        if (call_args.kind == NodeKind::ArgList) {
                            SubstitutionMap m;
                            SubstitutionPackMap mp;
                            std::vector<NodePtr> storage;
                            // Seed the deduction map with EXPLICIT
                            // template args from the call site's
                            // TemplateId callee (`make<Foo>(42)` →
                            // pre-bind T = Foo). The deduce pass
                            // then fills in any non-explicit params
                            // from the call args. Without this seed,
                            // a function template whose return type
                            // is its template param (`template<class T>
                            // T make(int)` returning `T`) leaves the
                            // return as a dependent NameRef because
                            // `T` isn't reachable from the args
                            // alone — `auto x = make<Foo>(42)` then
                            // sees `auto = T` (unknown) and `x`
                            // lands typed `?`. CB-99.
                            const Node& callee_n = *expr.children[0];
                            if (callee_n.kind == NodeKind::TemplateId
                                && callee_n.children.size() >= 2
                                && callee_n.children[1]
                                && callee_n.children[1]->kind
                                       == NodeKind::TemplateArgList) {
                                const Node& tpl_params =
                                    *callee_decl->template_decl_node
                                        ->children[0];
                                const Node& tpl_args =
                                    *callee_n.children[1];
                                if (tpl_params.kind
                                    == NodeKind::TemplateParamList) {
                                    std::size_t ai = 0;
                                    for (const auto& pp : tpl_params.children) {
                                        if (!pp) continue;
                                        if (pp->kind
                                            != NodeKind::TemplateTypeParam
                                            && pp->kind
                                            != NodeKind::TemplateNonTypeParam) {
                                            continue;
                                        }
                                        if (ai >= tpl_args.children.size()) break;
                                        if (!tpl_args.children[ai]) {
                                            ++ai; continue;
                                        }
                                        // The param's name slot is
                                        // its NameRef child — pick
                                        // it up to key the map.
                                        const Node* name_n = nullptr;
                                        for (const auto& cc : pp->children) {
                                            if (cc && cc->kind == NodeKind::NameRef) {
                                                name_n = cc.get();
                                                break;
                                            }
                                        }
                                        if (name_n) {
                                            m[name_n->text] =
                                                tpl_args.children[ai].get();
                                        }
                                        ++ai;
                                    }
                                }
                            }
                            if (deduce_template_args(
                                    *callee_decl->template_decl_node,
                                    call_args, st, scope,
                                    m, mp, storage)) {
                                SubstitutionResult sr =
                                    substitute(*ret, m, mp, st.target_info());
                                if (sr.ok && sr.tree) {
                                    return std::move(sr.tree);
                                }
                            } else if (!m.empty()) {
                                // Deduction from args failed (e.g.
                                // template param appears only in
                                // return type), but the explicit
                                // template-arg seed gives us enough
                                // to substitute. Try anyway.
                                SubstitutionResult sr =
                                    substitute(*ret, m, mp, st.target_info());
                                if (sr.ok && sr.tree) {
                                    return std::move(sr.tree);
                                }
                            }
                        }
                    }
                    // Operator picked as a MEMBER of a class template
                    // (`v[0]` → `Vec<T>::operator[]`, `it == e` →
                    // `Iter<T>::operator==`): the primary's return slot
                    // still spells `T&`, so an enclosing operator saw a
                    // dependent operand type and found no class
                    // candidate — `*v[0]` fell back to a built-in
                    // pointer dereference and read garbage. The
                    // receiver is the first operand for these node
                    // kinds (a CallExpr's children[0] is its callee,
                    // which the MemberAccess branch below handles).
                    if (expr.kind != NodeKind::CallExpr
                        && !expr.children.empty()
                        && expr.children[0]) {
                        // A deduced type is that of the instance's function, which
                        // the call by name finds: `*it` with `auto& operator*()`.
                        if (ret && type_contains_auto_anchor(*ret) && callee_decl->owning_scope
                            && callee_decl->owning_scope->kind == ScopeKind::Class) {
                            const NodePtr call = member_operator_call(expr, callee_decl->name);
                            NodePtr named = call ? infer_type(*call, st, scope, registry) : nullptr;
                            if (named && !type_contains_auto_anchor(*named)) return named;
                        }
                        if (NodePtr subst = substitute_member_ret(
                                *callee_decl, *expr.children[0],
                                *ret, st, scope, registry)) {
                            return subst;
                        }
                    }
                    // c6f7 — the same substitution for a call THROUGH
                    // AN OBJECT ([over.call.object]) that the resolver
                    // already pinned to a class template's `operator()`
                    // (`g()` with `g` an `E<unsigned>&`). The receiver
                    // is the object the callee NAMES, but the
                    // resolver's callable-object arm re-pins a bare
                    // NameRef callee to the operator (the lowerer's
                    // fn_ast_to_ir_ lookup reads it there), so the
                    // Variable is recovered by the same ordinary lookup
                    // of the written name that produced the resolver's
                    // candidate set; a QualifiedName callee keeps the
                    // Variable on its leaf (CB-102). Only an object
                    // call qualifies: the callee's name is not the
                    // operator's own.
                    if (ret && c6f4b_any_dependent(*ret)
                        && expr.kind == NodeKind::CallExpr
                        && !expr.children.empty() && expr.children[0]
                        && callee_decl->name == "operator()") {
                        const Node& cn = *expr.children[0];
                        const Declaration* obj = nullptr;
                        if (cn.kind == NodeKind::NameRef
                            && cn.text != callee_decl->name) {
                            obj = lookup_single_decl(cn.text, st, scope,
                                                     &cn);
                        } else if (cn.kind == NodeKind::QualifiedName
                                   && !cn.children.empty()
                                   && cn.children.back()) {
                            obj = cn.children.back()->resolved_decl;
                        }
                        if (obj && obj->kind == DeclKind::Variable) {
                            Node recv;
                            recv.kind = NodeKind::NameRef;
                            recv.text = obj->name;
                            recv.resolved_decl = obj;
                            recv.start_loc = cn.start_loc;
                            recv.end_loc = cn.end_loc;
                            if (NodePtr subst = substitute_member_ret(
                                    *callee_decl, recv, *ret, st, scope,
                                    registry)) {
                                return subst;
                            }
                        }
                    }
                    // #2076 — a call PINNED to a member function of a
                    // class answers the same alias-spliced return type the
                    // by-name pick below does (`reference` /
                    // `const_reference` of an instance → `T&`).
                    if (ret && expr.kind == NodeKind::CallExpr
                        && !expr.children.empty() && expr.children[0]
                        && expr.children[0]->kind == NodeKind::MemberAccess
                        && !callee_decl->is_template
                        && callee_decl->owning_scope
                        && callee_decl->owning_scope->kind
                               == ScopeKind::Class) {
                        ret = splice_member_alias_return(
                            std::move(ret), callee_decl->owning_scope);
                    }
                    return ret;
                }
            }
            // MemberAccess-callee `o.method(args)`: the call's value
            // type is the method's return type. Delegate to the
            // MemberAccess branch which knows how to walk the receiver
            // class's scope and pull the FuncDef's return-type AST.
            // Required for `auto n = o.make(&x);` where `make` lives
            // inside a class-template instance — without this, the
            // CallExpr falls through every other branch and returns
            // null, leaving `n`'s `auto` unresolved. CB-75.
            //
            // #2442 — `(o.method)(args)` is the same call
            // ([expr.prim.paren]/1) when `method` names member
            // FUNCTIONS; overload.cpp's walk exposes the access once the
            // member set is known, but a `decltype` folded before that
            // walk (a template argument of a constant) needs the type
            // now.
            //
            // #2661 — a DATA member is never delegated, parenthesised or
            // not: the MemberAccess arm answers the FIELD's type, and
            // `s.fobj(1)` is not the field — it is an object call
            // ([over.call.object]/1, `s.fobj.operator()(1)`) or an
            // indirect call through a pointer / reference to function
            // ([expr.call]/12). Answering `F` here wrote the functor's
            // class into `auto r = s.fobj(1);` before the resolver could
            // pin the call, and a pointer member's call kept the pointer
            // type even after it. A class-type member is typed below by
            // the picked `operator()`, the one collector and picker the
            // resolver pins with; a pointer / reference to function is
            // the callee-type arm's further down.
            const Node* member_callee =
                expr.kind == NodeKind::CallExpr && !expr.children.empty()
                    ? expr.children[0].get() : nullptr;
            while (member_callee && member_callee->kind == NodeKind::ParenExpr
                   && member_callee->children.size() == 1
                   && member_callee->children[0]) {
                member_callee = member_callee->children[0].get();
            }
            const Declaration* member_field =
                member_callee && member_callee->kind == NodeKind::MemberAccess
                    ? member_access_field_decl(*member_callee, st, scope,
                                               registry)
                    : nullptr;
            if (member_field && expr.children.size() >= 2
                && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList) {
                // The c6f4b dependent-argument cut: a dependent call has
                // no answer before instantiation.
                bool dependent_call = c6f4b_any_dependent(*member_callee);
                std::vector<const Node*> call_args;
                for (const auto& c : expr.children[1]->children) {
                    if (!c || dependent_call) break;
                    if (c6f4b_any_dependent(*c)) {
                        dependent_call = true;
                        break;
                    }
                    if (NodePtr at = infer_type(*c, st, scope, registry);
                        at && c6f4b_any_dependent(*at)) {
                        dependent_call = true;
                        break;
                    }
                    call_args.push_back(c.get());
                }
                if (!dependent_call) {
                    if (const Declaration* op =
                            call_operator_for_object_expression(
                                *member_callee, call_args, st, scope,
                                registry)) {
                        if (NodePtr ret = object_call_operator_type(
                                *op, expr, *member_callee, st, scope,
                                registry)) {
                            return ret;
                        }
                    }
                }
            }
            if (member_callee
                && member_callee->kind == NodeKind::MemberAccess
                && !member_field) {
                const Node* saved_args = t_member_call_args;
                t_member_call_args =
                    (expr.children.size() >= 2 && expr.children[1]
                     && expr.children[1]->kind == NodeKind::ArgList)
                        ? expr.children[1].get() : nullptr;
                NodePtr ret = infer_type(*member_callee, st, scope,
                                         registry);
                t_member_call_args = saved_args;
                if (ret) return ret;
            }
            // Brace-init / functional-cast prvalue: `CallExpr(Type,
            // InitList | ArgList)` where the callee is a type-shape
            // node. The expression's type IS that type — return a
            // deep copy so deduction (function-template arg matching
            // a class-typed parameter via this shape) can land on the
            // canonical TemplateId / NameRef the parser produced.
            if (expr.kind == NodeKind::CallExpr
                && expr.children.size() >= 2
                && expr.children[0]
                && expr.children[1]) {
                const Node& callee_n = *expr.children[0];
                // A QualifiedName / NameRef callee names a TYPE only
                // when its `resolved_decl` is a Type / TypeAlias.
                // Without this gate, calls to a *function* through a
                // QualifiedName (e.g. `std::move(x)`) were treated as
                // functional-cast prvalues and `infer_type` returned
                // the callee NameRef itself instead of the function's
                // return type — leaving downstream `auto`-deduction
                // for `[v = std::move(obj)]` with the literal name
                // `std::move` in the field's type slot.
                auto qname_is_type = [](const Node& n) -> bool {
                    if (!n.resolved_decl) return false;
                    return n.resolved_decl->kind == DeclKind::Type
                        || n.resolved_decl->kind == DeclKind::TypeAlias;
                };
                // TemplateId is a TYPE only when its head names a
                // class / alias template. Function templates
                // (`make<Foo>(42)`) carry a TemplateId callee too,
                // but those are CALL targets, not value-init
                // shapes — gate on the leaf's resolved_decl. CB-99.
                auto template_id_is_type = [&](const Node& tid) -> bool {
                    if (tid.kind != NodeKind::TemplateId) return false;
                    if (tid.children.empty() || !tid.children[0]) return false;
                    const Node& head = *tid.children[0];
                    if (head.resolved_decl) {
                        return head.resolved_decl->kind == DeclKind::Type
                            || head.resolved_decl->kind == DeclKind::TypeAlias;
                    }
                    // Head not pinned yet. An OVERLOADED function
                    // template never gets a `resolved_decl` before
                    // overload resolution runs, and `resolve_auto`
                    // runs first — so falling back to "assume type"
                    // there wrote the callee's own template-id
                    // (`make_unique<S>`) into the `auto` slot, which
                    // no later pass can undo. Ask lookup directly:
                    // if every candidate for the head name is a
                    // function, this is a call, not a value-init
                    // shape. #268.
                    // w118 (#2136) — with NO scope the lookup below
                    // finds nothing for ANY name, and "nothing found"
                    // then reads as "a type": inside a `decltype`
                    // operand typed scope-less (the key hook) an
                    // unpinned FUNCTION template head — two
                    // declarations of one template leave it unpinned
                    // (std::declval in <type_traits> and <utility>) —
                    // answered the call `da<S>()` with its own callee
                    // `da<S>` as the TYPE (#1721's shape; the key
                    // `Box<da<S>>`). No lookup is no proof of a type.
                    if (!scope && t_unevaluated_operand) return false;
                    std::vector<std::string_view> head_path;
                    if (head.kind == NodeKind::NameRef) {
                        head_path.push_back(head.text);
                    } else if (head.kind == NodeKind::QualifiedName) {
                        for (const auto& seg : head.children) {
                            if (!seg || seg->kind != NodeKind::NameRef) {
                                head_path.clear();
                                break;
                            }
                            head_path.push_back(seg->text);
                        }
                    }
                    bool ordinary_found_any = false;
                    if (!head_path.empty()) {
                        LookupRequest req;
                        req.path = std::move(head_path);
                        req.from_scope = const_cast<Scope*>(scope);
                        req.kind = LookupKind::Ordinary;
                        LookupResult res = lookup(st, req);
                        ordinary_found_any = res.found_any();
                        if (res.found_any()
                            && std::all_of(res.candidates.begin(),
                                           res.candidates.end(),
                                           [](const Declaration* d) {
                                               return d && d->kind
                                                   == DeclKind::Function;
                                           })) {
                            return false;
                        }
                    }
                    // #1283 — ordinary lookup found NOTHING for an
                    // UNQUALIFIED head. That is not evidence of a
                    // type: it is the exact shape of an ADL-only
                    // call, `get<0>(p)` being the canonical one
                    // (`std::get` is invisible to unqualified lookup
                    // from a block scope, and the `template for`
                    // desugar synthesises precisely this callee for
                    // every tuple-like range). Assuming "type" here
                    // wrote the callee's own template-id `get<0>`
                    // into the `auto&` slot — a permanent wrong
                    // answer no later round can undo, because the
                    // anchor is gone — and the declaration then
                    // lowered to the half type `(Reference ?)`.
                    // ADL never finds types ([basic.lookup.argdep],
                    // and `adl_lookup_functions` returns only
                    // `DeclKind::Function`), so a name it answers
                    // for is a CALL. Ask it before guessing.
                    // Gated on "ordinary lookup found nothing" exactly:
                    // [basic.lookup.argdep]/1 SUPPRESSES ADL when the
                    // unqualified lookup finds a class member, a block-
                    // scope non-function declaration, or a declaration
                    // that is not a function — a class TEMPLATE found
                    // here is a type, and the probe must not run
                    // (review round 1).
                    if (!ordinary_found_any
                        && head.kind == NodeKind::NameRef
                        && expr.children.size() >= 2
                        && expr.children[1]
                        && !expr.children[1]->children.empty()) {
                        std::vector<const Node*> args;
                        for (const auto& a : expr.children[1]->children) {
                            if (a) args.push_back(a.get());
                        }
                        AdlAssociated assoc =
                            associated_entities(args, st, scope, registry);
                        if (!adl_lookup_functions(head.text,
                                                  assoc.namespaces,
                                                  assoc.classes, scope).empty()) {
                            return false;
                        }
                    }
                    // Otherwise assume type — matches the historic
                    // behaviour before the function-template case
                    // got disambig'd.
                    return true;
                };
                auto names_a_type = [&](const Node& n) -> bool {
                    return template_id_is_type(n)
                        || n.kind == NodeKind::BuiltinType
                        || (n.kind == NodeKind::QualifiedName
                            && qname_is_type(n))
                        || (n.kind == NodeKind::NameRef
                            && n.resolved_decl
                            && (n.resolved_decl->kind == DeclKind::Type
                                || n.resolved_decl->kind
                                    == DeclKind::TypeAlias));
                };
                // #863: a value-initialised POINTER prvalue. The
                // parser cannot spell `S*()`, so a `PointerType` /
                // `MemberPointerType` / `QualifiedType` callee only
                // ever arrives by SUBSTITUTION — `T()` inside a
                // template instantiates to `CallExpr(PointerType(
                // NameRef S), ArgList)` when `T = S*`. Without
                // peeling the wrapper chain this shape matched none
                // of the leaf tests above, `infer_type` answered
                // null, and every consumer that needs the argument's
                // type went blind: deduction against a forwarding
                // pack `Args&&...` produced no binding, so
                // `traits<A>::construct(&slot, T())` (std/vector:46
                // and :354) stayed unresolved and lowered to a
                // `Placeholder`, and `auto x = T();` kept a bare
                // `auto` slot forever. Peel only the wrappers whose
                // pointee/pointer-to-member is itself spelled as a
                // type, then re-ask the same leaf question — the
                // wrapped form is recognised exactly when the bare
                // form is, and nothing else is loosened.
                // Two kinds are deliberately NOT peeled:
                //   * `ReferenceType` — `T()` with `T` a reference
                //     type is ill-formed ([expr.type.conv]), and
                //     typing it here would turn a loud failure into
                //     a silent one.
                //   * a TOP-LEVEL `QualifiedType` — for a non-class
                //     prvalue [expr.type]/2 adjusts `cv T` to `T`
                //     before any further analysis: `T()` with `T =
                //     const S* const` is a `const S*` (#887), read as
                //     that below. A class keeps its cv. It IS peeled
                //     once we are already inside a pointer, where the
                //     qualifier belongs to the pointee and must be
                //     kept: `const S*` is `PointerType(QualifiedType
                //     const (NameRef S))`, the exact shape this issue
                //     is about.
                const Node* callee_leaf = &callee_n;
                NodePtr unqualified;
                if (callee_n.kind == NodeKind::QualifiedType) {
                    unqualified = non_class_prvalue_type(callee_n, st, scope);
                    callee_leaf = unqualified ? unqualified.get()
                                              : ast_helpers::peel_cv(&callee_n);
                }
                bool under_pointer = false;
                for (;;) {
                    const NodeKind k = callee_leaf->kind;
                    const bool peelable =
                        k == NodeKind::PointerType
                        || k == NodeKind::MemberPointerType
                        || (under_pointer && k == NodeKind::QualifiedType);
                    if (!peelable
                        || callee_leaf->children.empty()
                        || !callee_leaf->children[0]) {
                        break;
                    }
                    if (k != NodeKind::QualifiedType) under_pointer = true;
                    callee_leaf = callee_leaf->children[0].get();
                }
                // `T()` with `T = int (*)(int)` or `int (*)[3]`: no expression is spelled so.
                const bool callee_is_type = names_a_type(*callee_leaf)
                    || (under_pointer && (callee_leaf->kind == NodeKind::FunctionType
                                          || callee_leaf->kind == NodeKind::ArrayType));
                const Node& args = *expr.children[1];
                // C++23 P0849 `auto(x)` / `auto{x}` — decay-copy. The
                // destination is a placeholder, so per
                // [dcl.type.auto.deduct] the result type is the one
                // `auto v = x;` would deduce: the operand's type with
                // top-level ref/cv stripped and arrays / functions
                // decayed. Answering the raw `auto` callee here (what
                // the generic functional-cast leg below does) leaves
                // the initialised declaration typeless forever.
                if (callee_n.kind == NodeKind::BuiltinType
                    && callee_n.keyword_id == KeywordId::Auto
                    && (args.kind == NodeKind::ArgList
                        || args.kind == NodeKind::InitList)
                    && args.children.size() == 1
                    && args.children[0]) {
                    NodePtr operand =
                        infer_type(*args.children[0], st, scope, registry);
                    if (!operand) return nullptr;
                    return decay_auto_inference(std::move(operand));
                }
                if (callee_is_type
                    && (args.kind == NodeKind::InitList
                        || args.kind == NodeKind::ArgList)) {
                    return unqualified ? std::move(unqualified)
                                       : deep_copy(*expr.children[0]);
                }
                // `typename T::m(1)` with the argument put in: nothing has bound `S::m`.
                if (callee_n.kind == NodeKind::QualifiedName && !callee_n.resolved_decl
                    && (args.kind == NodeKind::InitList || args.kind == NodeKind::ArgList)) {
                    if (NodePtr named = type_of_member_name(callee_n, st, scope)) return named;
                }
                // c6f7 — a functional cast whose destination is spelled
                // `decltype(e)` (#697: `decltype(a)(a)`), a
                // simple-type-specifier like any other
                // ([expr.type.conv]/1, [dcl.type.simple]): the result
                // type is the type the specifier DENOTES, answered by
                // the one decltype authority. Returning the
                // `DecltypeExpr` node itself would be no answer — an
                // enclosing `decltype(decltype(a)(a) + a)` needs the
                // arithmetic type — so the leg above cannot take it.
                if (callee_n.kind == NodeKind::DecltypeExpr
                    && (args.kind == NodeKind::InitList
                        || args.kind == NodeKind::ArgList)) {
                    if (NodePtr denoted = infer_decltype_type(
                            callee_n, st, scope, registry)) {
                        return denoted;
                    }
                }
            }
            // #1051 C6 family I — a call THROUGH an OBJECT of
            // function-pointer (or function-reference) type. The
            // resolver pins such a CallExpr to the VARIABLE it calls
            // (`CallExpr -> fp@3:12`), and every branch above answers
            // only for a pinned FUNCTION / constructor / member, so
            // `auto r = fp(x);` kept a bare `auto` slot forever. Through
            // a generic lambda it costs one more level: `[](auto&& f,
            // int x){ return f(x); }` instantiated with a function
            // pointer deduces `operator()<int(int)*&>`'s `auto` return
            // from `f(x)` — answering nothing there leaves the INSTANCE
            // with no return type, so every call of it is untyped in
            // turn. The type of the call is the function type's return
            // type ([expr.call]/12): ask the callee EXPRESSION for its
            // type and peel the wrappers a pointer-to-function can
            // legally wear — the reference of an `FP&` parameter (and
            // the one `F&&` collapses to), the pointer itself, and cv
            // on either side.
            //
            // Deliberately gated on having peeled at least one
            // POINTER / REFERENCE: a BARE `FunctionType` answer means
            // the callee names a function directly, which the pinned-
            // `FuncDef` branch above already types — firing here too
            // would newly type calls whose pin the resolver has not
            // made yet (an overload set mid-fixpoint), and a wrong
            // answer written into an `auto` slot is permanent.
            //
            // #2442 — a parenthesised callee designates the same
            // function ([expr.prim.paren]/1), so the gate above is
            // judged on the callee with its parentheses peeled: `(g)`
            // and `(a.f)` are NAMES (typed through the call's pin, as
            // `g` and `a.f` are), while `(*fp)`, `(**fpp)` and any
            // other non-name expression of FUNCTION type is a function
            // lvalue with no pin to wait for — its bare `FunctionType`
            // is the answer, not a sign of an unpicked overload set.
            // `(obj.*pmf)` / `(ptr->*pmf)` has no type of its own
            // ([expr.mptr.oper]/6: only the operand of a call), so the
            // call's type is read off the member pointer's function
            // type, once the object is proven to be of (a class
            // derived from) the member pointer's class.
            const Node* callee_bare =
                expr.kind == NodeKind::CallExpr && !expr.children.empty()
                    ? expr.children[0].get() : nullptr;
            while (callee_bare && callee_bare->kind == NodeKind::ParenExpr
                   && callee_bare->children.size() == 1) {
                callee_bare = callee_bare->children[0].get();
            }
            if (callee_bare && callee_bare->kind == NodeKind::BinaryOp
                && (callee_bare->punct_id == PunctuatorId::DotStar
                    || callee_bare->punct_id == PunctuatorId::ArrowStar)
                && callee_bare->children.size() == 2
                && callee_bare->children[0] && callee_bare->children[1]) {
                const bool arrow =
                    callee_bare->punct_id == PunctuatorId::ArrowStar;
                // #780 — the operand forms, which read through an alias
                // template in a call's return type (`std::declval`).
                NodePtr l = infer_operand_type(*callee_bare->children[0], st,
                                               scope, registry);
                NodePtr r = infer_operand_type(*callee_bare->children[1], st,
                                               scope, registry);
                auto peel_ref_cv = [&](const Node* t) {
                    t = t ? peel_type_alias_chain(t, st, scope, registry)
                          : nullptr;
                    while (t && (t->kind == NodeKind::ReferenceType
                                 || t->kind == NodeKind::QualifiedType)
                           && !t->children.empty() && t->children[0]) {
                        t = peel_type_alias_chain(t->children[0].get(), st,
                                                  scope, registry);
                    }
                    return t;
                };
                const Node* object = peel_ref_cv(l.get());
                if (arrow) {
                    object = object && object->kind == NodeKind::PointerType
                            && !object->children.empty()
                        ? peel_ref_cv(object->children[0].get())
                        : nullptr;
                }
                const Node* member = peel_ref_cv(r.get());
                const Node* fn_ty = member
                        && member->kind == NodeKind::MemberPointerType
                        && member->children.size() == 2
                        && member->children[0] && member->children[1]
                    ? peel_type_alias_chain(member->children[0].get(), st,
                                            scope, registry)
                    : nullptr;
                // A pointer to a DATA member (of function-pointer type,
                // `(a.*pfp)()`) is an object expression with a type of
                // its own: the callee-type arm below answers it.
                if (fn_ty && fn_ty->kind == NodeKind::FunctionType) {
                    if (!object || fn_ty->children.empty()
                        || !fn_ty->children[0]) {
                        return nullptr;
                    }
                    const Declaration* owner = resolve_class_decl_for_type(
                        member->children[1].get(), st, scope, registry);
                    const Declaration* object_class =
                        resolve_class_decl_for_type(object, st, scope,
                                                    registry);
                    if (!owner || !object_class
                        || (object_class != owner
                            && !derives_from(object_class, owner, st))) {
                        return nullptr;
                    }
                    return deep_copy(*fn_ty->children[0]);
                }
            }
            const bool callee_is_name = callee_bare
                && (callee_bare->kind == NodeKind::NameRef
                    || callee_bare->kind == NodeKind::QualifiedName
                    || callee_bare->kind == NodeKind::TemplateId
                    || callee_bare->kind == NodeKind::MemberAccess);
            if (expr.kind == NodeKind::CallExpr
                && !expr.children.empty()
                && expr.children[0]) {
                if (NodePtr callee_ty =
                        infer_operand_type(*expr.children[0], st, scope, registry)) {
                    const Node* leaf = callee_ty.get();
                    bool through_indirection = !callee_is_name;
                    for (int hop = 0; leaf && hop < 8; ++hop) {
                        // `using FP = int (*)(int); void f(FP& p)` —
                        // the wrapper chain bottoms out in the ALIAS
                        // NAME, not in the FunctionType it stands for.
                        if (const Node* un =
                                peel_alias_by_name(leaf, st, scope, registry)) {
                            leaf = un;
                        }
                        const NodeKind k = leaf->kind;
                        const bool peelable =
                            k == NodeKind::PointerType
                            || k == NodeKind::ReferenceType
                            || k == NodeKind::QualifiedType;
                        if (!peelable || leaf->children.empty()
                            || !leaf->children[0]) {
                            break;
                        }
                        if (k != NodeKind::QualifiedType) {
                            through_indirection = true;
                        }
                        leaf = leaf->children[0].get();
                    }
                    if (through_indirection
                        && leaf->kind == NodeKind::FunctionType
                        && !leaf->children.empty()
                        && leaf->children[0]) {
                        return deep_copy(*leaf->children[0]);
                    }
                }
            }
            // c6f4b (#1496 family 4) — a call THROUGH an OBJECT of CLASS
            // type ([over.call.object]): a CPO / niebloid
            // (`ranges::begin(declval<V&>())`), a function object, a
            // lambda variable. The resolver re-pins such a call to the
            // selected `operator()` (resolve_callee's callable-object
            // arm) — but only on trees `resolve_overloads` walks. A
            // `decltype` expanded TRANSIENTLY (an alias template's
            // type-id copied by lower_type / the key hook:
            // `iterator_t<V> = decltype(ranges::begin(declval<V&>()))`)
            // keeps the name-lookup pin on the VARIABLE, every branch
            // above answers only for a pinned function, and
            // `range_difference_t<vector<int>>` members lowered untyped.
            //
            // DESIGN (c6f4b option 1, chosen over expanding alias ids in
            // instance bodies before the resolve walk): the type of a
            // call is the callee's return type, and answering it is
            // this function's job, from the same candidate set and the
            // same picker the resolver uses —
            // `call_operator_for_object_call` (overload.cpp) is the
            // resolver's own collector + `pick_best`, and a template
            // winner answers only through the instance ALREADY filed
            // for its key (never materialised here, #854). Option 2
            // would have re-spelled every instance body and moved keys;
            // this moves none. The picked declaration then goes through
            // the pinned-function branch above, recursively, as if the
            // resolver had pinned it.
            if (expr.kind == NodeKind::CallExpr
                && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList) {
                const Node& callee_n = *expr.children[0];
                const Declaration* var = nullptr;
                if (expr.resolved_decl
                    && expr.resolved_decl->kind == DeclKind::Variable) {
                    var = expr.resolved_decl;
                } else if (!expr.resolved_decl) {
                    const Node* leaf = &callee_n;
                    if (leaf->kind == NodeKind::QualifiedName
                        && !leaf->resolved_decl
                        && !leaf->children.empty()
                        && leaf->children.back()) {
                        leaf = leaf->children.back().get();
                    }
                    if ((leaf->kind == NodeKind::NameRef
                         || leaf->kind == NodeKind::QualifiedName)
                        && leaf->resolved_decl
                        && leaf->resolved_decl->kind == DeclKind::Variable) {
                        var = leaf->resolved_decl;
                    }
                }
                // c6f4b r2 — the dependent-argument cut and the memo:
                // see `c6f4b_object_call_memo`.
                bool dependent_call = false;
                bool memo_ok = true;
                std::string memo_key;
                if (var) {
                    memo_key += std::to_string(
                        reinterpret_cast<std::uintptr_t>(var));
                    memo_key += '|';
                    memo_key += std::to_string(
                        reinterpret_cast<std::uintptr_t>(scope));
                    memo_key += '|';
                    memo_key += std::to_string(
                        reinterpret_cast<std::uintptr_t>(registry));
                    memo_key += '|';
                    memo_key += std::to_string(
                        registry ? registry->entries().size() : 0);
                    memo_key += '|';
                    append_node_shape(callee_n, memo_key);
                    for (const auto& c : expr.children[1]->children) {
                        if (!c) { memo_ok = false; continue; }
                        if (c6f4b_any_dependent(*c)) {
                            dependent_call = true;
                            break;
                        }
                        NodePtr at = infer_type(*c, st, scope, registry);
                        if (!at) { memo_ok = false; continue; }
                        if (c6f4b_any_dependent(*at)) {
                            dependent_call = true;
                            break;
                        }
                        memo_key += '|';
                        memo_key += arg_is_lvalue_for_deduction(
                                        *c, *at, st, scope)
                                        ? 'L' : 'R';
                        memo_key += std::to_string(static_cast<int>(c->kind));
                        append_node_shape(*at, memo_key);
                    }
                    if (dependent_call) var = nullptr;
                }
                if (var && memo_ok) {
                    auto& memo = c6f4b_object_call_memo(st).answers;
                    auto hit = memo.find(memo_key);
                    if (hit != memo.end()) return deep_copy(*hit->second);
                }
                const auto* const untyped = var && memo_ok ? untyped_object_calls(st) : nullptr;
                if (var && !(untyped && untyped->count(memo_key))) {
                    const long cuts = cut_evaluation_count();
                    std::vector<const Node*> call_args;
                    for (const auto& c : expr.children[1]->children) {
                        call_args.push_back(c.get());
                    }
                    if (const Declaration* op = call_operator_for_object_call(
                            *var, call_args, st, scope, registry)) {
                        if (NodePtr ret = object_call_operator_type(
                                *op, expr, callee_n, st, scope, registry)) {
                            if (memo_ok) {
                                c6f4b_object_call_memo(st)
                                    .answers[memo_key] = deep_copy(*ret);
                            }
                            return ret;
                        }
                    }
                    // What was asked on the way may have filed an instance.
                    const std::size_t entries = st.instance_registry() ? st.instance_registry()->entries().size() : 0;
                    if (untyped && cuts == cut_evaluation_count() && untyped_object_call_memo().entries_seen == entries)
                        if (auto* const calls = untyped_object_calls(st)) calls->insert(memo_key);
                }
            }
            // A call through a conversion function of the object ([over.call.object]/2).
            if (expr.kind == NodeKind::CallExpr && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList
                && (!expr.resolved_decl || expr.resolved_decl->kind != DeclKind::Function)
                && !c6f4b_any_dependent(expr)) {
                if (const Declaration* f = conversion_for_object_call(
                        *expr.children[0], *expr.children[1], st, scope, registry)) {
                    Node through;
                    through.kind = NodeKind::CallExpr;
                    through.start_loc = expr.start_loc;
                    through.end_loc = expr.end_loc;
                    through.children.push_back(
                        call_of_conversion_function(deep_copy(*expr.children[0]), *f));
                    through.children.push_back(deep_copy(*expr.children[1]));
                    return infer_type(through, st, scope, registry);
                }
            }
            // w118 (#2136) — a call THROUGH an OBJECT that is not a
            // named variable ([over.call.object]): `declval<F>()(a)`,
            // `std::invoke_result`'s `decltype(declval<Fn>()(declval<
            // Args>()...))`. In an UNEVALUATED operand nothing pins it,
            // and the variable arm above needs a Declaration. The call
            // IS `(e).operator()(args)` ([over.call.object]/1 — the
            // object is the implied object argument of the surrogate-
            // free candidate set, the class's `operator()`s), so it is
            // answered as that member call — the MemberAccess arm, the
            // one member ranker (`pick_unevaluated_among`). A receiver
            // of non-class type has no `operator()` and answers null.
            // So is the call through a parameter of a requires-expression,
            // which has no Declaration of its own either.
            const auto names_requires_parameter = [&](const Node& n) {
                for (const Scope* s = scope; n.kind == NodeKind::NameRef && !n.resolved_decl && s
                     && s->ast_node && s->ast_node->kind == NodeKind::RequiresExpr; s = s->parent) {
                    if (s->find_direct(n.text)) return true;
                }
                return false;
            };
            if (t_unevaluated_operand && expr.kind == NodeKind::CallExpr
                && !expr.resolved_decl && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList
                && (names_requires_parameter(*expr.children[0])
                    || expr.children[0]->kind == NodeKind::CallExpr
                    || expr.children[0]->kind == NodeKind::ParenExpr
                    || expr.children[0]->kind == NodeKind::SubscriptExpr
                    || expr.children[0]->kind == NodeKind::UnaryOp)) {
                const Node& obj = *expr.children[0];
                auto name = std::make_unique<Node>();
                name->kind = NodeKind::NameRef;
                name->text = "operator()";
                name->start_loc = obj.start_loc;
                name->end_loc = obj.end_loc;
                auto access = std::make_unique<Node>();
                access->kind = NodeKind::MemberAccess;
                access->punct_id = PunctuatorId::Dot;
                access->start_loc = obj.start_loc;
                access->end_loc = obj.end_loc;
                access->children.push_back(deep_copy(obj));
                access->children.push_back(std::move(name));
                Node member_call;
                member_call.kind = NodeKind::CallExpr;
                member_call.start_loc = expr.start_loc;
                member_call.end_loc = expr.end_loc;
                member_call.children.push_back(std::move(access));
                member_call.children.push_back(deep_copy(*expr.children[1]));
                if (NodePtr ret = infer_type(member_call, st, scope, registry)) {
                    return ret;
                }
                // #3116 — a LONE member template `operator()`
                // (`template<class A> int& operator()(A&&) const`, the
                // shape of `std::reference_wrapper`'s) is no candidate
                // of the arm's guess (it takes concrete members only)
                // and fewer than two are not ranked, so the call had no
                // type wherever no pin answered it — a class-scope alias
                // (`invoke_result`'s `type`) kept the `decltype` as
                // written and its key named a different type. Ask again
                // as the synthesised operator member call
                // (`t_operator_member_call`), which ranks a lone member
                // too — deducing the template's arguments — and answers
                // nothing for a non-viable set.
                {
                    const Node* saved_op_call = t_operator_member_call;
                    t_operator_member_call = member_call.children[1].get();
                    NodePtr ret = infer_type(member_call, st, scope, registry);
                    t_operator_member_call = saved_op_call;
                    if (ret) return ret;
                }
            }
            // Built-in subscript: `arr[i]` / `ptr[i]` yields the
            // element type of the array / pointer's pointee. Used by
            // `decltype(auto)` value-category preservation and
            // `auto` element-type deduction off raw arrays.
            if (expr.kind == NodeKind::SubscriptExpr
                && expr.children.size() == 2) {
                // wave-d10 — the element of an ARRAY operand carries the
                // array object's cv ([basic.type.qualifier]/3): a member
                // array of a const object (`cs.arr`, `std::move(cs).arr`
                // — [expr.ref]/6.2, the cv `qualify_member_expression_type`
                // adds onto the elements), a reference to a const array,
                // a const array spelled through an alias. A POINTER
                // operand's own cv is not its pointee's. Typed `C`, the
                // element of `cs.arr` bound `f(C&)`, a non-const
                // reference to a const object, and `std::move(cs).arr[0]`
                // picked `f(C&&)` / `C(C&&)` over the const overloads.
                const DecltypeCategoryContext cv_ctx{&st, scope, registry};
                auto element_of = [&](NodePtr owner,
                                      const Node& operand) -> NodePtr {
                    owner = qualify_member_expression_type(
                        std::move(owner), operand, cv_ctx);
                    if (!owner) return nullptr;
                    StrippedCv cv;
                    const Node* b = strip_wrappers_and_aliases(
                        owner.get(), st, scope, registry, &cv);
                    if (!b || b->children.empty() || !b->children[0]) {
                        return nullptr;
                    }
                    if (b->kind == NodeKind::PointerType) {
                        return deep_copy(*b->children[0]);
                    }
                    if (b->kind != NodeKind::ArrayType) return nullptr;
                    NodePtr elem = deep_copy(*b->children[0]);
                    add_object_cv(elem, cv.is_const, cv.is_volatile);
                    return elem;
                };
                NodePtr base_owner = infer_type(*expr.children[0], st, scope, registry);
                if (!base_owner) return nullptr;
                // `std::move(arr)[0]`: the array is `remove_reference_t<C (&)[2]>&&`.
                if (operand_type_spells_alias_template(*base_owner))
                    reduce_inferred_operand_type(base_owner, st);
                // Peel ReferenceType / QualifiedType wrappers before
                // asking for the element type — a reference bound to
                // an array (`auto& r = arr; r[0]`, which is exactly
                // what the range-for desugaring produces) infers as
                // `Reference(ArrayType …)`, and without the peel the
                // subscript reported "no type" and the surrounding
                // `auto` slot stayed unresolved. Aliases are peeled at
                // every layer too: `using A3 = int[3]; A3 a; a[0]`
                // infers the base as the alias NAME, and without the
                // peel the range-for over `a` — whose iterator is
                // `&__range_K[0]` — left `__it_K` untyped (#2584).
                const Node* base = strip_wrappers_and_aliases(
                    base_owner.get(), st, scope, registry);
                if (!base) return nullptr;
                if ((base->kind == NodeKind::ArrayType
                     || base->kind == NodeKind::PointerType)
                    && !base->children.empty()) {
                    return element_of(std::move(base_owner),
                                      *expr.children[0]);
                }
                // `x[1]` with `operator int*()`, and `1[x]`.
                if (NodePtr index = infer_type(*expr.children[1], st, scope, registry);
                    class_operands_converted(expr, {&base_owner, &index}, st, scope, registry)) {
                    const Node* const b = strip_wrappers_and_aliases(base_owner.get(), st, scope, registry);
                    const bool first = b && (b->kind == NodeKind::PointerType || b->kind == NodeKind::ArrayType);
                    return element_of(std::move(first ? base_owner : index), *expr.children[first ? 0 : 1]);
                }
                // #2761 — [expr.sub]/2: `E1[E2]` is `*((E1)+(E2))`, so
                // either operand may be the array / pointer and the
                // other the integral / unscoped-enum index: `1[a]`,
                // `0[p]`. A class left operand was the `operator[]`
                // arm's above; only a built-in index (an arithmetic
                // or enumeration type, never a pointer, which the
                // first test already took) lets the RIGHT operand
                // supply the element type. Like the forward form, this
                // types a scoped-enum or floating index too, which is
                // ill-formed — typing is not the place that rejects it.
                if (base->kind != NodeKind::BuiltinType
                    && !enum_decl_named_by_type(base)) {
                    return nullptr;
                }
                NodePtr rhs_owner = infer_type(*expr.children[1], st, scope, registry);
                if (!rhs_owner) return nullptr;
                return element_of(std::move(rhs_owner), *expr.children[1]);
            }
            // No resolved overload — apply the [expr.arith.conv]
            // usual-arithmetic-conversions ladder to BinaryOp /
            // UnaryOp operands. The ladder itself (`arith_operand_kind` /
            // `usual_arith_result_type` over the T2 kind rules, plus
            // the `peel_arith_operand_type` normaliser) lives at file
            // scope, because the CONDITIONAL operator performs the
            // very same conversions on its two arms ([expr.cond]/7)
            // and must not grow a second copy of the rank table
            // (#898).
            //
            // #723 — `a++` / `a--` on a built-in operand. A user-
            // defined `operator++` is already handled above (the
            // resolved-overload branch reads its return type); this is
            // the fallback for scalars and pointers, which had NO arm
            // at all: PostfixUnaryOp shares the case label with
            // UnaryOp / BinaryOp but neither of their arithmetic
            // ladders below tests for it, so the node fell out of
            // `infer_type` as null. An un-typed argument ranks
            // identically against EVERY candidate of an overload set,
            // so `std::to_string(g++)` (nine overloads) never picked
            // one and lowered to a Placeholder — which in turn left
            // `"x" + std::to_string(g++)` untyped and surfaced two
            // frames up as a bogus "ambiguous member 'push_back' …
            // multiple subobjects" on the enclosing container call.
            //
            // [expr.post.incr]/1: the result is a PRVALUE of the
            // cv-unqualified operand type. No integral promotion —
            // unlike unary `+` / `-` / `~` below, `char c; c++` stays
            // a `char` — so hand back the operand's own type with any
            // reference / cv wrapper peeled off.
            if (expr.kind == NodeKind::PostfixUnaryOp
                && expr.children.size() == 1) {
                NodePtr o = infer_type(*expr.children[0], st, scope, registry);
                if (!o) return nullptr;
                (void)class_operands_converted(expr, {&o}, st, scope, registry);
                const Node* v = o.get();
                while (v->kind == NodeKind::ReferenceType
                       || v->kind == NodeKind::QualifiedType) {
                    if (v->children.empty() || !v->children[0]) break;
                    v = v->children[0].get();
                }
                // `x++` of a class is an operator function's result, which
                // the arms above did not decide.
                const Declaration* const cls = resolve_class_decl_for_type(v, st, scope, registry);
                if (cls && cls->kind == DeclKind::Type && !cls->is_template && cls->introduced_scope
                    && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl
                    && !class_has_unfolded_operator_member(cls))
                    return nullptr;
                return v == o.get() ? std::move(o) : deep_copy(*v);
            }
            if (expr.kind == NodeKind::UnaryOp
                && expr.children.size() == 1) {
                NodePtr o = infer_type(*expr.children[0], st, scope, registry);
                if (!o) return nullptr;
                // The object of `w->operator=(y)`, with the `operator->` of a class `w`.
                if (expr.is_named_assign)
                    if (NodePtr p = arrow_pointer_type(*expr.children[0], st, scope)) o = std::move(p);
                // `!declval<T>()`, which returns `add_rvalue_reference_t<T>`: the type that an alias
                // template names, when that is no class.
                if (expr.punct_id == PunctuatorId::LogicalNot || expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Minus || expr.punct_id == PunctuatorId::Tilde) {
                    NodePtr value = deep_copy(*o);
                    peel_arith_operand_type(value, expr, st.target_info());
                    if (value->kind == NodeKind::TemplateId || value->kind == NodeKind::QualifiedName) {
                        reduce_arith_operand_aliases(value, st, expr);
                        if (value && (value->kind == NodeKind::BuiltinType || value->kind == NodeKind::PointerType
                                      || value->kind == NodeKind::MemberPointerType)) o = std::move(value);
                    }
                }
                if (expr.punct_id != PunctuatorId::LogicalNot && expr.punct_id != PunctuatorId::Amp)
                    (void)class_operands_converted(expr, {&o}, st, scope, registry);
                // [expr.pre.incr]/1-2: a built-in prefix `++` / `--`
                // yields its UPDATED OPERAND, an lvalue of the operand's
                // own type — not promoted like unary `+` / `-` / `~`
                // below: `++uc` is an `unsigned char`, so `g(++uc)` binds
                // `g(unsigned char&)` and `unsigned char& r = ++uc;`
                // binds `uc` (both were refused as an `int`). An
                // arithmetic or pointer operand only (`++p` had no type
                // at all); a class or enum operand's user `operator++`
                // is answered by its pin above.
                if (expr.punct_id == PunctuatorId::PlusPlus
                    || expr.punct_id == PunctuatorId::MinusMinus) {
                    if (o->kind == NodeKind::ReferenceType) {
                        if (o->children.empty() || !o->children[0]) return nullptr;
                        o = deep_copy(*o->children[0]);
                    }
                    const Node* v = peel_type_alias_chain(o.get(), st, scope, registry);
                    while (v && v->kind == NodeKind::QualifiedType && !v->children.empty())
                        v = v->children[0].get();
                    if (v && (v->kind == NodeKind::PointerType
                              || (v->kind == NodeKind::BuiltinType
                                  && v->keyword_id != KeywordId::Auto
                                  && v->keyword_id != KeywordId::Decltype))) {
                        return o;
                    }
                }
                // Unary `+` of an array or a function is the pointer it
                // decays to ([expr.unary.op]/7).
                if (expr.punct_id == PunctuatorId::Plus) {
                    const Node* v = o.get();
                    if (v->kind == NodeKind::ReferenceType && !v->children.empty())
                        v = v->children[0].get();
                    v = peel_type_alias_chain(v, st, scope, registry);
                    if (v && ((v->kind == NodeKind::ArrayType && !v->children.empty()
                               && v->children[0])
                              || v->kind == NodeKind::FunctionType)) {
                        auto ptr = std::make_unique<Node>();
                        ptr->kind = NodeKind::PointerType;
                        ptr->start_loc = expr.start_loc;
                        ptr->end_loc = expr.end_loc;
                        ptr->children.push_back(deep_copy(
                            v->kind == NodeKind::ArrayType ? *v->children[0] : *v));
                        return ptr;
                    }
                }
                if (expr.punct_id == PunctuatorId::Plus) {
                    const Node* v = o->kind == NodeKind::ReferenceType && !o->children.empty()
                        ? o->children[0].get() : o.get();
                    v = ast_helpers::peel_cv(peel_type_alias_chain(v, st, scope, registry));
                    if (v && v->kind == NodeKind::PointerType) return deep_copy(*v);
                }
                if (expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Star) {
                    if (NodePtr fp = closure_pointer_type(*o, expr, st, scope, registry)) {
                        return expr.punct_id == PunctuatorId::Plus
                            ? std::move(fp) : std::move(fp->children[0]);
                    }
                }
                // `*ptr` → pointee type. ArrayType decays to its
                // element type via the same path (`*arr` indexes the
                // first element). Required for function-template arg
                // deduction against shapes like `pred(*first)` where
                // the call site needs the deref's value type to
                // deduce the predicate's template parameter.
                if (expr.punct_id == PunctuatorId::Star) {
                    // c6f7 — an ALIAS-TEMPLATE spelling of the operand
                    // type is not a type either ([temp.alias]/2): a
                    // function template declared `add_rvalue_reference_t
                    // <T> declval()` (std/type_traits) answers its call
                    // with the substituted `add_rvalue_reference_t<int*&>`,
                    // and `peel_alias_by_name` below chases NAME aliases
                    // only — so `decltype(*declval<int*&>())`, the body of
                    // `iter_reference_t` and through it of every
                    // `range_reference_t<V> operator*()` of <ranges>,
                    // found no pointer and came back untyped. Reduced
                    // through the engine's two reducers (the pair the
                    // member-access receiver leg uses), bounded by the
                    // shared `kArgReductionBackstop` (specialize.h,
                    // #1619); a dependent or non-total reduction
                    // answers null and `o` is left as it was.
                    // Applied again below the reference / cv wrappers the
                    // peel strips (`declval<iterator_t<V>&>()` answers
                    // `iterator_t<V>&`); `reduced` owns every hop.
                    std::vector<NodePtr> reduced;
                    const auto reduce_alias_ids =
                        [&](const Node* t) -> const Node* {
                            for (int hop = 0;
                                 hop < kArgReductionBackstop && t; ++hop) {
                                NodePtr r;
                                if (t->kind == NodeKind::QualifiedName) {
                                    r = reduce_member_alias_for_key(*t, st);
                                } else if (t->kind == NodeKind::TemplateId) {
                                    r = try_reduce_alias_template_id(*t, st);
                                }
                                if (!r) break;
                                reduced.push_back(std::move(r));
                                t = reduced.back().get();
                            }
                            return t;
                        };
                    // Peel using-alias / typedef chains first, for the
                    // same reason the BinaryOp ladder below does: a
                    // container's `iterator` member alias hides the
                    // `T*` the deref needs to see, and without the peel
                    // `auto& x = *c.begin();` never deduces (the `auto`
                    // slot stays open and the member access on `x`
                    // lowers to Placeholder). #532.
                    // n3 + #1618 (n6) — the two legs ALTERNATE: a name alias
                    // may denote an alias-template id (`using Pt =
                    // ptr_t<int>;`, `using It = it_t<V>;`) and an
                    // alias-template body may be a name alias, so one
                    // reduce-then-peel left `Pt` at `ptr_t<int>` and
                    // `decltype(*j)` untyped. Iterated to a fixpoint
                    // under the same backstop. A `decltype` the chain
                    // bottoms out in (`it_t<V> = decltype(beg(
                    // declval<V&>()))`) is a type-id too
                    // ([dcl.type.decltype]/1): it denotes what the ONE
                    // decltype authority answers for it.
                    const auto normalize =
                        [&](const Node* t) -> const Node* {
                            for (int hop = 0;
                                 hop < kArgReductionBackstop && t; ++hop) {
                                t = reduce_alias_ids(t);
                                if (t && t->kind == NodeKind::DecltypeExpr) {
                                    NodePtr r = infer_decltype_type(
                                        *t, st, scope, registry);
                                    if (!r) break;
                                    reduced.push_back(std::move(r));
                                    t = reduced.back().get();
                                    continue;
                                }
                                const Node* u = peel_alias_by_name(
                                    t, st, scope, registry);
                                if (!u || u == t) break;
                                t = u;
                            }
                            return t;
                        };
                    // c1 (#1620 residue) — the operand type is often an
                    // INSTANTIATED return slot (`declval<X&>`'s
                    // `add_rvalue_reference_t<X&>`), and its alias-
                    // template ARGUMENTS are still spelled as written:
                    // `add_rvalue_reference_t<iterator_t<vector<int>>&>`
                    // reduces (above) to `iterator_t<vector<int>>&`,
                    // which is not a fully reduced shape, so the
                    // top-level reducers refused the whole chain and
                    // `decltype(*std::declval<std::ranges::iterator_t<V>
                    // &>())` — and with it `range_reference_t<V>` in a
                    // class-template member — came back untyped. The
                    // ONE walker for an inferred type (#1052,
                    // `reduce_inferred_alias_ids`: children first, its
                    // `decltype` arm through the one authority, a
                    // dependent or unreducible id left byte-identical)
                    // reduces the arguments before the chain is asked.
                    reduce_inferred_alias_ids(o, st);
                    const Node* d = normalize(o.get());
                    // A reference/cv wrapper hides the pointer the same
                    // way an alias does: `for (auto& p : v)` types `p`
                    // as ReferenceType(PointerType(T)), and deref acts
                    // on the referred-to value — peel like the
                    // postfix-++ case above, re-unwrapping aliases the
                    // wrapper may have hidden (#729: the unpeeled shape
                    // returned null here, the member call taking `*p`
                    // was never pinned, and lowering's fallback
                    // re-derivation misreported it as an ambiguous
                    // member).
                    while (d->kind == NodeKind::ReferenceType
                           || d->kind == NodeKind::QualifiedType) {
                        if (d->children.empty() || !d->children[0]) break;
                        d = normalize(d->children[0].get());
                    }
                    if (d->kind == NodeKind::PointerType
                        && !d->children.empty()) {
                        return deep_copy(*d->children[0]);
                    }
                    if (d->kind == NodeKind::ArrayType
                        && !d->children.empty()) {
                        return deep_copy(*d->children[0]);
                    }
                    if (d->kind == NodeKind::FunctionType) return deep_copy(*d);   // [conv.func]
                    // #729 — CLASS operand: `*it` on an iterator
                    // dispatches the member `operator*`; its return
                    // type (class-scope aliases chased) is the
                    // deref's type. Without this arm the desugared
                    // range-for's `const auto& d = *__it;` never
                    // deduced whenever the container's iterator is a
                    // class rather than a raw pointer.
                    if (d->kind == NodeKind::NameRef
                        || d->kind == NodeKind::QualifiedName
                        || d->kind == NodeKind::TemplateId) {
                        if (const Declaration* cd =
                                resolve_class_decl_for_type(
                                    d, st, scope, registry)) {
                            // w118 r6 (#2136) — the `operator*` overload
                            // resolution SELECTS (arity, the object's cv
                            // and value category against each member's
                            // cv- / ref-qualifier), not the first one by
                            // name: `int operator*(int) const; int&
                            // operator*() const;` is `int&`. Inside a
                            // decltype operand the r4 arm above already
                            // asked. Nothing selected: the by-name first
                            // member below, as before — and its category
                            // is never read as a call's
                            // (`selected_operator_return_type`).
                            if (!t_unevaluated_operand && scope) {
                                if (NodePtr r = selected_operator_return_type(
                                        expr, st, scope, registry)) {
                                    return r;
                                }
                            }
                            // Typed before its scope is known: later, where a function may be better.
                            if (t_unevaluated_operand && !scope && !t_unevaluated_operand->scope()
                                && tu_may_declare_nonmember_operator(st, "operator*", 1)) return nullptr;
                            if (const Scope* cs = class_scope_of(*cd)) {
                                if (NodePtr r = member_return_type(
                                        *cs, "operator*")) {
                                    return r;
                                }
                            }
                        }
                    }
                    return nullptr;
                }
                // #902 — the same normaliser the BinaryOp ladder below
                // runs on both its operands, and for the same reason:
                // an alias chain hides the arithmetic type from
                // `arith_operand_kind`, which then answers -1 and the whole
                // unary expression came back UNTYPED. `size_t` is the
                // shape that matters — it bottoms out in
                // `decltype(sizeof 0)` (#864) — so `+i` / `-i` / `~i`
                // on any index inferred nothing, the enclosing call's
                // template parameter was never deduced, and the result
                // lowered to a Placeholder. Binary `i + 0` on the same
                // variable always worked, which is what kept this
                // hidden.
                //
                // H6 (#1659 #1996) — [expr.unary.op]/7-/10: the operand
                // of unary `+` / `-` / `~` undergoes the integral
                // promotions, and for an UNSCOPED-enum operand that is
                // [conv.prom]/3-4 — the SAME promotion the BinaryOp arm
                // asks (`promote_unscoped_enum_operand`), so `-A` / `~A`
                // / `+A` is the enum's promoted type instead of untyped
                // (`arith_operand_kind` knows BuiltinTypes only). A scoped
                // enum keeps the null (its unary arithmetic is
                // ill-formed); a user `operator-(E)` pinned on this
                // node was answered above.
                // #2509 — [expr.unary.op]/9: the built-in `!` contextually
                // converts its operand to `bool` and yields a `bool`, never
                // the promoted operand type (the ladder below answered `int`
                // for `!b`, so `f(bool)` / `f(float)` tied and the first
                // candidate won). A user `operator!` pinned on this node was
                // answered above; `logical_not_verdict` answers whether the
                // built-in is provably the one, and otherwise `!` stays
                // undecided — never typed as its operand.
                if (expr.punct_id == PunctuatorId::LogicalNot) {
                    // The candidate lookup needs the use site's scope; a
                    // decltype typed before its scope is known lends the
                    // unevaluated operand's (as the #2136 operator arm
                    // does). With neither, the verdict is Undecided.
                    const Scope* sc = scope ? scope
                        : (t_unevaluated_operand ? t_unevaluated_operand->scope()
                                                 : nullptr);
                    const LogicalNotVerdict lv = logical_not_verdict(
                        o.get(), *expr.children[0], expr, st, sc, registry);
                    if (lv == LogicalNotVerdict::Builtin
                        || lv == LogicalNotVerdict::BuiltinIfWellFormed)
                        return make_builtin(KeywordId::Bool, expr);
                    return nullptr;
                }
                //
                // The operand is read as a prvalue first (reference, cv
                // and alias peeled), so `E&` / `const E&` / an alias of `E`
                // promote as `E` does. And the promotion is the built-in
                // operator's: a user `operator-(E)` the resolver has not
                // pinned yet is the function `-e` calls, so the type is
                // left to that pin when one provably applies
                // (`enum_operands_reading`).
                if (expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Minus
                    || expr.punct_id == PunctuatorId::Tilde) {
                    NodePtr pv = deep_copy(*o);
                    peel_arith_operand_type(pv, expr, st.target_info());
                    const EnumOperatorReading rd = enum_operands_reading(
                        expr, {expr.children[0].get()}, {pv.get()}, st,
                        scope, registry);
                    if (rd == EnumOperatorReading::User) return nullptr;
                    if (rd == EnumOperatorReading::Builtin) o = std::move(pv);
                    promote_unscoped_enum_operand(o, *expr.children[0], expr, st.target_info());
                }
                peel_arith_operand_type(o, expr, st.target_info());
                promote_bit_field_operand(o, *expr.children[0], st, scope,
                                          registry);
                // [expr.unary.op]/7-/10: the promoted operand's type.
                const std::optional<ArithOperandKind> ok =
                    arith_operand_kind(*o, st.target_info());
                if (!ok) return nullptr;
                return promoted_arith_type(*ok, expr, st.target_info());
            }
            if (expr.kind == NodeKind::BinaryOp
                && expr.children.size() == 2) {
                // #756 — a comparison or a logical operator yields `bool`
                // ([expr.eq]/[expr.rel]/[expr.log.and]), whatever its
                // operands are. The arithmetic ladder below answered the
                // operands' common type instead — `int` for `a == 5`
                // (harmless by luck) but the ENUM type for `p == B` and
                // nothing for a class operand — so `std::cout << (p ==
                // B)` found no `operator<<` and lowered to a builtin
                // shift over `cout`. A user-declared operator the
                // resolver pinned on this node was answered above, by
                // its own return type; this leg covers the built-in
                // candidates and the rewritten `==`/`<=>` forms.
                //
                // An unscoped-enumeration operand with a user `operator@`
                // that provably applies is the user function's call, typed
                // by its pin (`enum_operands_reading`) — `W
                // operator<(E, E)` makes `a < b` a `W`. The rewritten
                // forms all yield `bool` and need no such check.
                //
                // #2869 — a CLASS operand likewise: an unpinned comparison,
                // `&&` or `||` is `bool` only when no candidate it may select yields
                // anything else (`class_comparison_reading`).
                switch (expr.punct_id) {
                    case PunctuatorId::Equal:
                    case PunctuatorId::NotEqual:
                    case PunctuatorId::Less:
                    case PunctuatorId::Greater:
                    case PunctuatorId::LessEqual:
                    case PunctuatorId::GreaterEqual:
                    case PunctuatorId::LogicalAnd:
                    case PunctuatorId::LogicalOr: {
                        if (enum_operands_reading(
                                expr, {expr.children[0].get(),
                                       expr.children[1].get()},
                                {}, st, scope, registry)
                            == EnumOperatorReading::User)
                            return nullptr;
                        bool pending = false;
                        if (NodePtr sel = class_comparison_reading(
                                expr, st, scope, registry, pending))
                            return sel;
                        if (pending) return nullptr;
                        return make_builtin(KeywordId::Bool, expr);
                    }
                    default:
                        break;
                }
                NodePtr l = infer_type(*expr.children[0], st, scope, registry);
                NodePtr r = infer_type(*expr.children[1], st, scope, registry);
                // #780 — `.*` / `->*` read their operands as OPERANDS: a
                // `declval<T>()` returns through an alias template.
                if (expr.punct_id == PunctuatorId::DotStar
                    || expr.punct_id == PunctuatorId::ArrowStar) {
                    l = infer_operand_type(*expr.children[0], st, scope, registry);
                    r = infer_operand_type(*expr.children[1], st, scope, registry);
                }
                // #2193: these built-in operators preserve an object's type,
                // including cv. An unbound class assignment / operator->*
                // is not evidence for the builtin interpretation.
                if (l && r) {
                    const Node* left = peel_type_alias_chain(
                        l.get(), st, scope, registry);
                    while (left && (left->kind == NodeKind::ReferenceType
                                    || left->kind == NodeKind::QualifiedType)
                           && !left->children.empty())
                        left = peel_type_alias_chain(left->children[0].get(),
                                                     st, scope, registry);
                    // An enumeration left operand too: the built-in
                    // `E& operator=(E&, E)` ([over.built]) — no user
                    // `operator=` can take one, it is never a promotion.
                    if (expr.punct_id == PunctuatorId::Assign && left
                        && (left->kind == NodeKind::BuiltinType
                            || left->kind == NodeKind::PointerType
                            || enum_decl_named_by_type(left))) return l;
                    // [expr.assign]/1, /6: a built-in COMPOUND assignment
                    // yields its left operand too, an lvalue of that
                    // operand's own type — `s += 1` is a `short`, not the
                    // promoted `int` the ladder below answers, so `short&
                    // r = (s += 1);` / `g(s += 1)` for `g(short&)` bind
                    // `s`. A scalar right operand only: a class or enum
                    // one may select a free `operator@=` (pinned above
                    // when it is selected).
                    bool compound = false;
                    switch (expr.punct_id) {
                    case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
                    case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
                    case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
                    case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
                    case PunctuatorId::LeftShiftAssign:
                    case PunctuatorId::RightShiftAssign:
                        compound = true;
                        break;
                    default:
                        break;
                    }
                    // `x += 1` with `operator int&()` of the class of `x`.
                    if (compound && left && left->kind != NodeKind::BuiltinType && left->kind != NodeKind::PointerType
                        && class_operands_converted(expr, {&l, &r}, st, scope, registry)) {
                        left = peel_type_alias_chain(l.get(), st, scope, registry);
                        while (left && (left->kind == NodeKind::ReferenceType || left->kind == NodeKind::QualifiedType)
                               && !left->children.empty())
                            left = peel_type_alias_chain(left->children[0].get(), st, scope, registry);
                    }
                    if (compound && left
                        && ((left->kind == NodeKind::BuiltinType
                             && left->keyword_id != KeywordId::Auto
                             && left->keyword_id != KeywordId::Decltype)
                            || left->kind == NodeKind::PointerType)) {
                        (void)class_operands_converted(expr, {&l, &r}, st, scope, registry);
                        const Node* right = peel_type_alias_chain(r.get(), st, scope, registry);
                        while (right && (right->kind == NodeKind::ReferenceType
                                         || right->kind == NodeKind::QualifiedType)
                               && !right->children.empty())
                            right = peel_type_alias_chain(right->children[0].get(),
                                                          st, scope, registry);
                        if (right && right->kind == NodeKind::BuiltinType
                            && right->keyword_id != KeywordId::Auto
                            && right->keyword_id != KeywordId::Decltype) {
                            if (l->kind == NodeKind::ReferenceType && !l->children.empty()
                                && l->children[0]) {
                                return deep_copy(*l->children[0]);
                            }
                            return l;
                        }
                    }
                    // #2741 — an UNPINNED class assignment whose only
                    // candidates are the implicitly-declared copy / move
                    // `operator=` ([class.copy.assign]/2-4): the operator
                    // resolution's own candidate set is complete and none
                    // of it viable, and the right operand is of the
                    // receiver's class (or one derived from it), so the
                    // expression is a call to `X& X::operator=(…)` and
                    // its type is `X&` — the answer the pinned-template
                    // arm above gives through `pick_implicit_assignment`.
                    // Typed as nothing, `auto& [e, f] = (m = n);` was
                    // decomposed member-wise for a tuple-like `M`.
                    if (expr.punct_id == PunctuatorId::Assign
                        && !expr.resolved_decl) {
                        if (NodePtr t = implicit_class_assignment_type(
                                expr, l, r, st, scope, registry))
                            return t;
                    }
                    const bool arrow = expr.punct_id == PunctuatorId::ArrowStar;
                    if ((arrow || expr.punct_id == PunctuatorId::DotStar)
                        && (!arrow || (left && left->kind == NodeKind::PointerType))) {
                        const Node* member = peel_type_alias_chain(
                            r.get(), st, scope, registry);
                        while (member && (member->kind == NodeKind::ReferenceType
                                          || member->kind == NodeKind::QualifiedType)
                               && !member->children.empty())
                            member = peel_type_alias_chain(member->children[0].get(),
                                                           st, scope, registry);
                        if (member && member->kind == NodeKind::MemberPointerType
                            && member->children.size() == 2 && member->children[0]
                            && member->children[0]->kind != NodeKind::FunctionType) {
                            const Node* object = arrow
                                ? (left->children.empty() ? nullptr : left->children[0].get())
                                : l.get();
                            const Declaration* owner = resolve_class_decl_for_type(
                                member->children[1].get(), st, scope, registry);
                            const Declaration* object_class = resolve_class_decl_for_type(
                                object, st, scope, registry);
                            // A member pointer's owner is part of the builtin
                            // operation's validity: the object is of its class
                            // or of one it is an accessible, unambiguous base
                            // of ([expr.mptr.oper]/3). Do not turn a merely
                            // structural match into a type answer.
                            if (!owner || !object_class
                                || (object_class != owner
                                    && !semantics::derived_to_base_convertible(object_class, owner)
                                    && !concrete_base_convertible(object_class, owner, st))) {
                                return nullptr;
                            }
                            NodePtr result = deep_copy(*member->children[0]);
                            for (KeywordId qualifier : {KeywordId::Const, KeywordId::Volatile}) {
                                if (!value_category::is_cv_qualified_type(object, qualifier, {})
                                    || value_category::is_cv_qualified_type(result.get(), qualifier, {}))
                                    continue;
                                auto cv = std::make_unique<Node>();
                                cv->kind = NodeKind::QualifiedType;
                                cv->keyword_id = qualifier;
                                cv->children.push_back(std::move(result));
                                result = std::move(cv);
                            }
                            return result;
                        }
                    }
                }
                // An operand of unscoped-enumeration type promotes
                // ([conv.prom]/3-4) as a PRVALUE — `E&`, `const E&` and an
                // alias of `E` alike — and only under the built-in
                // operator: a user `operator|(E, E)` the resolver has not
                // pinned yet is the function `a | b` calls, so the type is
                // left to that pin when one provably applies
                // (`enum_operands_reading`).
                switch (expr.punct_id) {
                case PunctuatorId::Plus: case PunctuatorId::Minus: case PunctuatorId::Star: case PunctuatorId::Slash:
                case PunctuatorId::Percent: case PunctuatorId::Amp: case PunctuatorId::Pipe: case PunctuatorId::Caret:
                case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
                    if (l && r) (void)class_operands_converted(expr, {&l, &r}, st, scope, registry);
                    break;
                default:
                    break;
                }
                {
                    NodePtr pl = l ? deep_copy(*l) : nullptr;
                    NodePtr pr = r ? deep_copy(*r) : nullptr;
                    peel_arith_operand_type(pl, expr, st.target_info());
                    peel_arith_operand_type(pr, expr, st.target_info());
                    const Declaration* sel = nullptr;
                    const EnumOperatorReading rd = enum_operands_reading(
                        expr, {expr.children[0].get(), expr.children[1].get()},
                        {pl.get(), pr.get()}, st, scope, registry,
                        t_unevaluated_operand ? &sel : nullptr);
                    if (rd == EnumOperatorReading::User)
                        return selected_enum_operator_return_type(sel);
                    if (rd == EnumOperatorReading::Builtin) {
                        l = std::move(pl);
                        r = std::move(pr);
                    }
                }
                promote_unscoped_enum_operand(l, *expr.children[0], expr, st.target_info());
                promote_unscoped_enum_operand(r, *expr.children[1], expr, st.target_info());
                if (!l || !r) return nullptr;
                // Peel using-alias / typedef chains so the pointer-
                // arithmetic and rank ladders below see the concrete
                // type. CPO `auto`-return slots come back as the
                // member alias (`vector<int>::iterator`) — without
                // the peel `ranges::begin(v) + 2` fails to recognise
                // the lhs as a pointer and the BinaryOp returns
                // nullptr. CB-202(c). A chain that bottoms out in
                // `decltype(sizeof …)` (i.e. `size_t`) resolves to
                // `unsigned long` in the same step — #864.
                peel_arith_operand_type(l, expr, st.target_info());
                peel_arith_operand_type(r, expr, st.target_info());
                promote_bit_field_operand(l, *expr.children[0], st, scope,
                                          registry);
                promote_bit_field_operand(r, *expr.children[1], st, scope,
                                          registry);
                // c6f7 — and through an ALIAS-TEMPLATE spelling, as the
                // conditional operator's arms already are (#1398's
                // `reduce_alias_template_ids`, hoisted to one helper):
                // a member alias `using Idx = conditional_t<…, ptrdiff_t,
                // Bound>;` (std/ranges repeat_view's iterator) peels to
                // the TemplateId `conditional_t<…>`, which has no
                // arithmetic rank, so `x.cur <=> y.cur` — the whole body
                // of the iterator's `friend auto operator<=>` — typed as
                // nothing and the friend's `auto` return was never
                // deduced.
                reduce_arith_operand_aliases(l, st, expr);
                reduce_arith_operand_aliases(r, st, expr);
                // …and under `<=>` an operand whose ENUMERATION type only
                // that reduction revealed promotes like one spelled
                // directly: `std::declval<const E&>()` called through the
                // primary in a class template instance is typed
                // `add_rvalue_reference_t<const E&>`, so `std::declval<
                // const E&>() <=> std::declval<const E&>()` — a defaulted
                // `<=>`'s return type over a `T v` with `T = E` — typed
                // as nothing for an unscoped `E` (wave d10 F5). A no-op
                // for an operand already promoted above. Only `<=>`: the
                // user-operator check above (`enum_operands_reading`) did
                // not see such an operand as an enumeration either.
                if (expr.punct_id == PunctuatorId::Spaceship) {
                    promote_unscoped_enum_operand(l, *expr.children[0], expr, st.target_info());
                    promote_unscoped_enum_operand(r, *expr.children[1], expr, st.target_info());
                }
                // #1635 — the built-in three-way comparison
                // ([expr.spaceship]) yields a comparison-category CLASS,
                // never the operands' arithmetic type: the ladder below
                // answered `int` for `a <=> b` by accident and nothing
                // for pointers. Pointers ([expr.spaceship]/7) and two
                // operands of one scoped enumeration (/6: compared as
                // the underlying integral type) are `strong_ordering`;
                // arithmetic operands (an unscoped enumeration already
                // promoted above) take the usual arithmetic conversions
                // (/4), and a FLOATING result is `partial_ordering`,
                // an integral one `strong_ordering`. Anything else —
                // a pointer against a non-pointer, a class operand no
                // `operator<=>` was pinned for — has no built-in
                // candidate, and stays untyped.
                if (expr.punct_id == PunctuatorId::Spaceship) {
                    // #1685 — [over.match.oper]/3 + [over.built]/19: no
                    // user `operator<=>` was pinned (that is answered
                    // above), so a CLASS operand reaches the built-in
                    // candidates through its conversion function — the
                    // type-side twin of the IR's #619 funnel, with the
                    // same two rules (exact match to the other operand,
                    // else the unique scalar target).
                    // Both destinations from the ORIGINAL operand types,
                    // as the funnel picks them.
                    {
                        NodePtr lc = deep_copy(*l);
                        builtin_operand_class_conversion(lc, r.get(), st, scope, registry, expr);
                        builtin_operand_class_conversion(r, l.get(), st, scope, registry, expr);
                        l = std::move(lc);
                    }
                    // #1684 — [expr.spaceship]/3: array-to-pointer
                    // conversion first, so an array operand is a pointer.
                    const bool lp = l->kind == NodeKind::PointerType
                        || l->kind == NodeKind::ArrayType;
                    const bool rp = r->kind == NodeKind::PointerType
                        || r->kind == NodeKind::ArrayType;
                    if (lp || rp) {
                        if (!(lp && rp)) return nullptr;
                        return std_comparison_category_type(st, false, expr);
                    }
                    auto scoped_enum_of = [](const Node& t) -> const Node* {
                        const Declaration* d = t.resolved_decl;
                        if (!d && t.kind == NodeKind::QualifiedName
                            && !t.children.empty() && t.children.back()) {
                            d = t.children.back()->resolved_decl;
                        }
                        const Node* ed = d ? d->ast_node : nullptr;
                        if (ed && ed->kind == NodeKind::EnumDecl
                            && (ed->keyword_id == KeywordId::Class
                                || ed->keyword_id == KeywordId::Struct)) {
                            return ed;
                        }
                        return nullptr;
                    };
                    if (const Node* le = scoped_enum_of(*l)) {
                        if (le != scoped_enum_of(*r)) return nullptr;
                        return std_comparison_category_type(st, false, expr);
                    }
                    NodePtr u = usual_arith_result_type(*l, *r, expr, st.target_info());
                    if (!u) return nullptr;
                    const bool floating = semantics::is_floating_type_keyword(u->keyword_id);
                    return std_comparison_category_type(st, floating, expr);
                }
                // Pointer arithmetic — `p + i`, `p - i`, `p - q`:
                //   ptr + int      → ptr
                //   int + ptr      → ptr
                //   ptr - int      → ptr
                //   ptr - ptr      → std::ptrdiff_t ([expr.add]/5)
                // Arrays decay to pointers in this context per
                // [conv.array]/1, so `arr + 0` and `arr - 0` produce a
                // pointer to the array's element type. Without this
                // function-template deduction against an iterator-
                // shaped param (`template<class It> f(It, It)` called
                // as `f(arr + 0, arr + 3)`) saw both args as
                // un-inferable and rejected the candidate.
                auto as_pointer = [](NodePtr&& t) -> NodePtr {
                    if (!t) return nullptr;
                    if (t->kind == NodeKind::PointerType) return std::move(t);
                    if (t->kind == NodeKind::ArrayType
                        && !t->children.empty()) {
                        auto ptr = std::make_unique<Node>();
                        ptr->kind = NodeKind::PointerType;
                        ptr->start_loc = t->start_loc;
                        ptr->end_loc = t->end_loc;
                        ptr->children.push_back(deep_copy(*t->children[0]));
                        return ptr;
                    }
                    return nullptr;
                };
                if (expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Minus) {
                    // The elements of an array in a const object are const ([expr.ref]/6.2).
                    const auto operand = [&](const Node& t, std::size_t i) -> NodePtr {
                        if (t.kind != NodeKind::ArrayType) return deep_copy(t);
                        return qualify_member_expression_type(deep_copy(t), *expr.children[i],
                                                              DecltypeCategoryContext{&st, scope, registry});
                    };
                    NodePtr lp = as_pointer(operand(*l, 0));
                    NodePtr rp = as_pointer(operand(*r, 1));
                    // #2628 — [over.match.oper]/1-3: an operand of class
                    // (or enumeration) type makes a user `operator+` /
                    // `operator-` a candidate, and the built-in `ptr ± n`
                    // reading is the answer only once none of them can be
                    // selected. Answering the pointer operand's type for
                    // an UNPINNED `Str{2} + p` committed `auto x` to
                    // `const char*` before overload resolution pinned the
                    // user `Str operator+(const Str&, const char*)` (the
                    // `auto` pass runs first in the resolve chain, and a
                    // deduced type is final) — `auto s = std::string("a")
                    // + "b"; s.size()` was a member call on a pointer.
                    // The proof is the one the comma arm uses: the
                    // operator resolution's own candidate set, complete
                    // and with nothing viable. A pinned operator never
                    // reaches here (its return type answered above). A
                    // DEPENDENT operand (`s + p` with `S s` in a template
                    // pattern) is no proof either — the candidate set is
                    // incomplete, so the pattern's `auto` stays open and
                    // each instance deduces its own. An integral operand,
                    // or one whose type is not provably a class or an
                    // enumeration, keeps the built-in reading, as before.
                    const Node* other = lp && !rp ? r.get()
                                      : rp && !lp ? l.get() : nullptr;
                    const Node* other_core = other
                        ? peel_type_alias_chain(other, st, scope, registry)
                        : nullptr;
                    while (other_core
                           && (other_core->kind == NodeKind::ReferenceType
                               || other_core->kind == NodeKind::QualifiedType)
                           && !other_core->children.empty())
                        other_core = peel_type_alias_chain(
                            other_core->children[0].get(), st, scope, registry);
                    const bool other_may_select_user_op = other_core
                        && (other_core->kind == NodeKind::TemplateId
                            || tree_has_dependent_name_ref(*other_core)
                            || ((other_core->kind == NodeKind::NameRef
                                 || other_core->kind == NodeKind::QualifiedName)
                                && (resolve_class_decl_for_type(
                                        other_core, st, scope, registry)
                                    || enum_decl_named_by_type(other_core))));
                    if (other_may_select_user_op) {
                        const OperatorCandidates cands = operator_candidates(
                            st, std::vector<const Node*>{expr.children[0].get(),
                                                         expr.children[1].get()},
                            scope,
                            expr.punct_id == PunctuatorId::Plus ? "operator+"
                                                                : "operator-",
                            registry);
                        if (!cands.complete || cands.any_viable
                            || (!scope && cands.any()))
                            return nullptr;
                    }
                    if (lp && rp) {
                        // ptr - ptr → std::ptrdiff_t, the target's
                        // `ptrdiff_type` (#2290: it was `int`).
                        if (expr.punct_id == PunctuatorId::Minus) {
                            return semantics::ptrdiff_t_type_node(
                                expr, st.target_info());
                        }
                        // ptr + ptr is ill-formed; fall through.
                    } else if (lp) {
                        return lp;
                    } else if (rp && expr.punct_id == PunctuatorId::Plus) {
                        return rp;
                    }
                }
                // [expr.shift]/1: the type of the PROMOTED LEFT operand,
                // not the operands' common type (`1 << 2L` is `int`).
                if (expr.punct_id == PunctuatorId::LeftShift
                    || expr.punct_id == PunctuatorId::RightShift) {
                    const std::optional<ArithOperandKind> lk =
                        arith_operand_kind(*l, st.target_info());
                    const std::optional<ArithOperandKind> rk =
                        arith_operand_kind(*r, st.target_info());
                    if (!lk || !rk || lk->is_float || rk->is_float) {
                        return nullptr;
                    }
                    return promoted_arith_type(*lk, expr, st.target_info());
                }
                return usual_arith_result_type(*l, *r, expr, st.target_info());
            }
            return nullptr;
        }
        case NodeKind::TernaryExpr: {
            // #898 — [expr.cond]: the conditional operator has a type
            // of its own. There was NO arm here before, so `infer_type`
            // answered null for every `c ? a : b`; an argument with no
            // inferable type ranks IDENTICALLY against every candidate
            // of an overload set (CB-30), so `which(c ? i : l)` picked
            // whichever `which` happened to be DECLARED FIRST instead
            // of the `long` one. The matching wrong ANSWER — `(c ? i :
            // d) / 2` dividing as integers — lives one phase later, in
            // lower_expr.cpp's TernaryExpr case, which now runs the
            // IR-side twin of this ladder (ir/arith_conv.h).
            if (expr.children.size() < 3
                || !expr.children[1] || !expr.children[2]) {
                return nullptr;
            }
            // [expr.cond]/2: when exactly one arm is a throw-expression
            // it yields no value and never completes normally, so the
            // conditional's type is the OTHER arm's. Two throw arms
            // make the whole thing `void`.
            const bool then_throws =
                expr.children[1]->kind == NodeKind::ThrowExpr;
            const bool else_throws =
                expr.children[2]->kind == NodeKind::ThrowExpr;
            if (then_throws != else_throws) {
                return type_with_object_cv(
                    then_throws ? *expr.children[2] : *expr.children[1],
                    st, scope, registry);
            }
            if (then_throws) return make_builtin(KeywordId::Void, expr);
            NodePtr t = infer_operand_type(*expr.children[1], st, scope, registry);
            NodePtr e = infer_operand_type(*expr.children[2], st, scope, registry);
            if (!t || !e) return nullptr;
            // [expr.cond]/4: of a class and its base, or of one type with more and with
            // less cv, one arm is converted to match the other.
            if (ConditionalConversion to = conditional_conversion(expr, *t, *e, st, scope); to.arm)
                (to.arm == 1 ? t : e) = std::move(to.type);
            // #1992 — the arms' CONSTNESS, read before the prvalue peel
            // below drops it: the [expr.cond]/4 class-arm leg further
            // down asks whether a conversion FUNCTION is callable on the
            // class arm, and a non-const member is not callable on a
            // `const S` operand ([over.match.funcs]/4).
            const bool t_const = value_category::is_const_qualified_type(t.get());
            const bool e_const = value_category::is_const_qualified_type(e.get());
            const bool t_volatile = value_category::is_cv_qualified_type(t.get(), KeywordId::Volatile, {});
            const bool e_volatile = value_category::is_cv_qualified_type(e.get(), KeywordId::Volatile, {});
            // An arithmetic conditional is a PRVALUE ([expr.cond]/7),
            // so the reference / cv wrappers an lvalue arm carries are
            // not part of its type — and `const int` has no rank. Peel
            // them the way the postfix-++ arm above does. (The
            // glvalue-glvalue form of [expr.cond]/4 is an lvalue, but
            // `value_category::is_lvalue_expr_shape` has no
            // TernaryExpr arm either, so every consumer of this answer
            // already treats a conditional as a prvalue; reporting the
            // stripped type keeps the two halves consistent.)
            //
            // This runs BEFORE `peel_arith_operand_type` and the order
            // is load-bearing: `unwrap_alias` only fires on a NameRef /
            // QualifiedName at the TOP of the type, so a `const
            // size_type&` arm hides its alias behind the wrappers and
            // the normaliser would walk straight past it.
            auto peel_prvalue = [](NodePtr ty) -> NodePtr {
                const Node* v = ty.get();
                while (v && (v->kind == NodeKind::ReferenceType
                             || v->kind == NodeKind::QualifiedType)) {
                    if (v->children.empty() || !v->children[0]) break;
                    v = v->children[0].get();
                }
                if (!v) return nullptr;
                return v == ty.get() ? std::move(ty) : deep_copy(*v);
            };
            t = peel_prvalue(std::move(t));
            e = peel_prvalue(std::move(e));
            if (!t || !e) return nullptr;
            // Same normaliser the BinaryOp arm uses: peel `using` /
            // `typedef` chains, and resolve a chain bottoming out in
            // `decltype(sizeof …)` (i.e. `size_t`) to `unsigned long`.
            // An alias may itself expand to a cv-qualified type, so
            // strip once more afterwards.
            peel_arith_operand_type(t, expr, st.target_info());
            peel_arith_operand_type(e, expr, st.target_info());
            t = peel_prvalue(std::move(t));
            e = peel_prvalue(std::move(e));
            if (!t || !e) return nullptr;
            // The peels above reduce an alias NAME (`unwrap_alias`
            // fires on a NameRef / QualifiedName). An ALIAS TEMPLATE
            // specialization is a `TemplateId`, so they walk straight
            // past it — and that is the spelling EVERY `std::move` /
            // `std::forward` return type arrives in
            // (`remove_reference_t<T>&&`). So the two arms of
            // `auto body = c ? std::move(inner) : NodePtr{};` — the
            // shape cpplet's own `namespace_decl` rule is written in —
            // reached the comparison below as
            // `remove_reference_t<unique_ptr<Node, default_delete<
            // Node>>&>` against `unique_ptr<Node, default_delete<
            // Node>>`: ONE type under two spellings, `types_equal`
            // says no, the arithmetic ladder answers null for a class,
            // and the whole conditional — hence the `auto` it
            // initialises and every later use of `body` — came back
            // UNTYPED. `try_reduce_alias_template_id` is the same
            // reduction the registry key and `lower_type` already run
            // (instantiate.cpp), bounded at 8 hops; re-peel afterwards
            // because the alias target may itself be a reference /
            // cv-qualified / another alias.
            reduce_arith_operand_aliases(t, st, expr);
            reduce_arith_operand_aliases(e, st, expr);
            t = peel_prvalue(std::move(t));
            e = peel_prvalue(std::move(e));
            if (!t || !e) return nullptr;
            // [expr.cond]/3-4: compatible glvalue arms keep their common
            // category and cv. Incomparable arithmetic cv sets instead
            // undergo lvalue-to-rvalue conversion; class arms are invalid.
            const unsigned tq = (t_const ? 1u : 0u) | (t_volatile ? 2u : 0u);
            const unsigned eq = (e_const ? 1u : 0u) | (e_volatile ? 2u : 0u);
            const bool incomparable = (tq & ~eq) && (eq & ~tq);
            const DecltypeCategoryContext category{&st, scope, registry};
            const bool common_glvalue =
                (value_category::is_lvalue_expr_shape(*expr.children[1])
                 && value_category::is_lvalue_expr_shape(*expr.children[2]))
                || (expression_is_xvalue(*expr.children[1], category)
                    && expression_is_xvalue(*expr.children[2], category))
                // #3139 — lvalue arms the shape classifier cannot read
                // (`declval<const T&>()`: a `T&` behind an alias template).
                || (conditional_arm_is_lvalue(*expr.children[1], category)
                    && conditional_arm_is_lvalue(*expr.children[2], category));
            // #3139 — a class PRVALUE keeps its cv-qualification too
            // ([expr.cond]/4.3.1, [basic.lval]/6 for non-class only):
            // `false ? declval<const S(&)()>()() : …` is a `const S`.
            if ((tq || eq)
                && (common_glvalue
                    || resolve_class_decl_for_type(t.get(), st, scope, registry))
                && same_canonical_type(*t, *e, st.target_info())) {
                if (incomparable && resolve_class_decl_for_type(t.get(), st, scope, registry)) return nullptr;
                if (!incomparable) {
                    auto qualify = [&](KeywordId kw) {
                        auto cv = std::make_unique<Node>();
                        cv->kind = NodeKind::QualifiedType; cv->keyword_id = kw;
                        cv->start_loc = expr.start_loc; cv->end_loc = expr.end_loc;
                        cv->children.push_back(std::move(t)); t = std::move(cv);
                    };
                    if (t_const || e_const) qualify(KeywordId::Const);
                    if (t_volatile || e_volatile) qualify(KeywordId::Volatile);
                    return t;
                }
            }
            // [expr.cond]/7 first sentence: operands of the SAME type
            // give the conditional that type — the conversions never
            // run, so no promotion either. `c ? ch1 : ch2` is a `char`,
            // not an `int`, and pushing it through the ladder below
            // would hand the overload ranker the wrong one.
            if (t->kind == NodeKind::BuiltinType
                && e->kind == NodeKind::BuiltinType
                && t->keyword_id == e->keyword_id
                && builtin_identity_modifiers(t->keyword_id, t->type_modifiers)
                       == builtin_identity_modifiers(e->keyword_id,
                                                     e->type_modifiers)) {
                return t;
            }
            // #1000 — the same sentence of [expr.cond]/7 for a
            // NON-arithmetic conditional: two arms of the same type
            // give the conditional THAT type, no conversion involved.
            // The ladder below only knows arithmetic, so a CLASS
            // conditional answered null — and an argument with no
            // inferable type is invisible to overload ranking, which
            // is why `x = c ? a : b;` never found `S::operator=` at
            // all and lowered to a memberwise `Assign` (the #788
            // carve-out in bind_callsites.cpp reads a null RHS type as
            // "no user operator takes this"). That bitwise assign
            // copies a temporary's owning members out and then the
            // temporary is destroyed at the end of the full
            // expression, which is how `r.s_ = c ? s_ : s_.substr(n);`
            // left `r.s_` pointing at freed memory once the lvalue arm
            // became a real copy ([expr.cond]/4).
            //
            // Deliberately AFTER the peels: an alias arm (`string_type`
            // vs `basic_string<char>`) and a `const S&` arm must reach
            // the same spelling as a bare `S` arm. Value CATEGORY is
            // not part of this answer — `value_category::
            // is_lvalue_expr_shape` already has the [expr.cond]/4 arm
            // and every consumer asks it separately.
            if (t->kind != NodeKind::BuiltinType && types_equal(*t, *e)) {
                return t;
            }
            // #1495 — the SAME sentence again, for one type reaching
            // the two arms under two SPELLINGS. `types_equal` is
            // STRUCTURAL: a member read `t->kind` infers the member's
            // declared spelling (a bare `NameRef K` written inside
            // `namespace ir`), while an ENUMERATOR operand infers the
            // CB-163 synthesis — `QualifiedName(ir, K)` — so
            // `t ? t->kind : K::Ref` compared `K` against `ir::K`,
            // answered "not the same type", fell through the
            // arithmetic ladder (which knows nothing of enums) and
            // came back NULL. That is a whole conditional with no
            // type; when it is a `return` of a lambda with a DEDUCED
            // return, [dcl.spec.auto]/9's agreement check
            // (`resolve_auto.cpp`) gets NOTHING from that return and
            // the closure's `operator()` keeps no return type at all,
            // so the `auto` call result reached the lowerer untyped
            // (`const TypeKind lk = peeled_kind(...)`,
            // lower_operators.cpp:1340 — #1495's census sites).
            // `same_canonical_type` (overload.cpp, #1385) is the one
            // predicate for "two spellings, one type": it asks the
            // canonical registry-key speller, which qualifies through
            // the pin and peels aliases at any depth, and refuses the
            // unspellable escape hatches — so it can only ever
            // CONFIRM an identity `types_equal` missed, never invent
            // one. Returning the QUALIFIED spelling when exactly one
            // arm carries it keeps the answer usable in a scope where
            // the bare name does not resolve.
            if (t->kind != NodeKind::BuiltinType
                && e->kind != NodeKind::BuiltinType
                && same_canonical_type(*t, *e, st.target_info())) {
                if (e->kind == NodeKind::QualifiedName
                    && t->kind != NodeKind::QualifiedName) {
                    return e;
                }
                return t;
            }
            // [expr.cond]/7 → [expr.type]/5, the COMPOSITE POINTER
            // TYPE, in the ONE shape where it is provable from the two
            // arm types alone: exactly one arm is the `nullptr`
            // sentinel (`BuiltinType(Nullptr)`, what the NullPtrLit arm
            // of `infer_type` answers) and the other is a pointer or a
            // pointer-to-member. [expr.type]/5.3 then makes the
            // composite the OTHER arm's type — no conversion to choose,
            // no cv-union to compute, no base to find. Without it
            // `auto* p = c ? q : nullptr;` deduced NOTHING (the ladder
            // below only knows arithmetic), so `p` reached the lowerer
            // untyped and every use of it became a Placeholder —
            // `!p` / `*p` / `p->m` (the `NsdmiInit` arm of cps_interp's
            // own `exec_stmt`, 13 untyped operands from one `auto*`).
            // Deliberately NOT widened to the cv-union / derived-to-
            // base / `void*` arms of [expr.type]/5: each needs a
            // conversion decision this function does not make, and a
            // WRONG composite is worse than none — an argument with no
            // inferable type is merely invisible to the ranker (CB-30),
            // one with the wrong type outranks the right candidate.
            const auto is_null_sentinel = [](const Node* n) {
                return n && n->kind == NodeKind::BuiltinType
                       && n->keyword_id == KeywordId::Nullptr;
            };
            const auto is_pointerish = [](const Node* n) {
                return n && (n->kind == NodeKind::PointerType
                             || n->kind == NodeKind::MemberPointerType);
            };
            if (is_null_sentinel(t.get()) && is_null_sentinel(e.get())) return t;
            // The literal 0 is a null pointer constant too ([conv.ptr]/1).
            const auto is_null_constant = [&](const Node* type, const Node* arm) {
                while (arm && arm->kind == NodeKind::ParenExpr && arm->children.size() == 1)
                    arm = arm->children[0].get();
                return is_null_sentinel(type)
                    || (arm && arm->kind == NodeKind::IntegerLit
                        && arm->int_value == 0 && arm->ud_suffix.empty());
            };
            if (is_null_constant(t.get(), expr.children[1].get()) && is_pointerish(e.get())) return e;
            if (is_null_constant(e.get(), expr.children[2].get()) && is_pointerish(t.get())) return t;
            // #1854 — [expr.cond]/7: arms of different types that are
            // pointers once the array-to-pointer and function-to-pointer
            // conversions ran (/7, first sentence) meet at their
            // COMPOSITE POINTER TYPE (/7.3, [expr.type]/4) — a prvalue:
            // `c ? p : q` with `int* p; const int* q` is a `const int*`,
            // `c ? p : arr` with `int arr[3]` an `int*`. No composite
            // (unrelated pointees) answers null, never one arm's type.
            {
                const auto decays_to_pointer = [](const Node* n) {
                    return n && (n->kind == NodeKind::PointerType
                                 || n->kind == NodeKind::ArrayType
                                 || n->kind == NodeKind::FunctionType);
                };
                const auto decay = [&](NodePtr ty) -> NodePtr {
                    if (ty->kind == NodeKind::PointerType) return ty;
                    if (ty->kind == NodeKind::ArrayType
                        && (ty->children.empty() || !ty->children[0])) {
                        return nullptr;
                    }
                    auto ptr = std::make_unique<Node>();
                    ptr->kind = NodeKind::PointerType;
                    ptr->start_loc = expr.start_loc;
                    ptr->end_loc = expr.end_loc;
                    ptr->children.push_back(ty->kind == NodeKind::ArrayType
                                                ? std::move(ty->children[0])
                                                : std::move(ty));
                    return ptr;
                };
                // [expr.cond]/4.1 comes first: two lvalue arrays of ONE
                // bound whose elements differ only in cv, one set
                // including the other, are an LVALUE of the more
                // qualified array type (the other binds to a reference to
                // it directly) — `c ? a : ca` with `int a[3]; const int
                // ca[3]` is a `const int[3]`, not a `const int*`. Bounds
                // that cannot be compared answer null.
                if (t->kind == NodeKind::ArrayType
                    && e->kind == NodeKind::ArrayType) {
                    const ArrayPair pair = array_pair(*t, tq, *e, eq, st, scope, registry);
                    if (pair == ArrayPair::Unknown
                        || (pair != ArrayPair::Other
                            && !(value_category::is_lvalue_expr_shape(*expr.children[1])
                                 && value_category::is_lvalue_expr_shape(*expr.children[2])))) {
                        return nullptr;
                    }
                    if (pair == ArrayPair::First || pair == ArrayPair::Second) {
                        NodePtr more = pair == ArrayPair::First ? std::move(t) : std::move(e);
                        const unsigned top = pair == ArrayPair::First ? tq : eq;
                        std::vector<KeywordId> quals;
                        if (top & 1u) quals.push_back(KeywordId::Const);
                        if (top & 2u) quals.push_back(KeywordId::Volatile);
                        if (!quals.empty()) qualify_array_element(more, quals);
                        return more;
                    }
                    // Incomparable cv or two bounds: neither binds, so /7 decays both.
                }
                // A string literal is typed `const char*` here, not as the
                // `const char[N]` lvalue it is, so beside an ARRAY arm the
                // bound that decides /4.1 against /7 is unknown.
                const auto is_string_literal = [](const Node* n) {
                    while (n && n->kind == NodeKind::ParenExpr
                           && !n->children.empty()) {
                        n = n->children[0].get();
                    }
                    return n && n->kind == NodeKind::StringLit;
                };
                if ((is_string_literal(expr.children[1].get())
                     && e->kind == NodeKind::ArrayType)
                    || (is_string_literal(expr.children[2].get())
                        && t->kind == NodeKind::ArrayType)) {
                    return nullptr;
                }
                const bool t_ptr = decays_to_pointer(t.get());
                const bool e_ptr = decays_to_pointer(e.get());
                if ((t_ptr || is_null_sentinel(t.get()))
                    && (e_ptr || is_null_sentinel(e.get()))) {
                    if (!t_ptr) return decay(std::move(e));
                    if (!e_ptr) return decay(std::move(t));
                    NodePtr dt = decay(std::move(t));
                    NodePtr de = decay(std::move(e));
                    if (!dt || !de) return nullptr;
                    return composite_pointer_type(*dt, *de, st, scope, registry);
                }
            }
            // #1992 — [expr.cond]/4: exactly ONE arm has class type and
            // the other a provably NON-class type (arithmetic, `bool`,
            // `nullptr_t`, a pointer, a pointer-to-member, an enum). An
            // implicit conversion sequence is formed from each operand
            // to the type the other has after the lvalue-to-rvalue /
            // array-to-pointer conversions ([expr.cond]/4.3.3); exactly
            // one direction viable makes THAT the conditional's type
            // (a prvalue, [expr.cond]/6), both or neither is ill-formed.
            // `os << (c ? s : "?")` with a `std::string s` found no
            // `operator<<` without this — the conditional had no type,
            // so it was lowered as a BUILT-IN shift of the stream.
            // The ONE question asked both ways is `user_conversion_exists`
            // (overload.cpp, the #1939 `is_convertible` leg): a
            // non-explicit converting constructor of the class for the
            // scalar source, or the one best non-explicit conversion
            // function of the class whose result standard-converts to
            // the scalar. It is one-sided (false for a shape it cannot
            // read), so "exactly one true" can at worst type an
            // ill-formed conditional that the lowering's own
            // [expr.cond]/4.3 probe (lower_expr.cpp) rejects loudly;
            // both true answers null — never a guess.
            {
                const auto provably_non_class = [&](const Node& ty) {
                    switch (ty.kind) {
                        case NodeKind::BuiltinType:
                            return ty.keyword_id != KeywordId::Void;
                        case NodeKind::PointerType:
                        case NodeKind::MemberPointerType:
                            return true;
                        default:
                            break;
                    }
                    const Node* peeled =
                        strip_wrappers_and_aliases(&ty, st, scope, registry);
                    if (!peeled) return false;
                    if (peeled->kind == NodeKind::BuiltinType) {
                        return peeled->keyword_id != KeywordId::Void;
                    }
                    if (peeled->kind == NodeKind::PointerType
                        || peeled->kind == NodeKind::MemberPointerType) {
                        return true;
                    }
                    if ((peeled->kind == NodeKind::NameRef
                         || peeled->kind == NodeKind::QualifiedName)
                        && peeled->resolved_decl
                        && peeled->resolved_decl->ast_node
                        && peeled->resolved_decl->ast_node->kind
                               == NodeKind::EnumDecl) {
                        return true;
                    }
                    return false;
                };
                const auto class_decl_of =
                    [&](const Node& ty) -> const Declaration* {
                    if (ty.kind == NodeKind::BuiltinType
                        || ty.kind == NodeKind::PointerType
                        || ty.kind == NodeKind::MemberPointerType) {
                        return nullptr;
                    }
                    const Declaration* d =
                        resolve_class_decl_for_type(&ty, st, scope, registry);
                    if (!d || d->kind != DeclKind::Type || !d->ast_node
                        || d->ast_node->kind != NodeKind::ClassDecl) {
                        return nullptr;
                    }
                    return d;
                };
                // An implicit conversion sequence is formed from a class that is complete.
                bool waits = false;
                for (const Node* arm : {t.get(), e.get()}) {
                    const Node* const named = peel_type_alias_chain(arm, st, scope, registry);
                    if (named && named->kind == NodeKind::TemplateId
                        && !class_instance_for_type(*named, st, scope, registry))
                        waits |= request_class_instance(*named, st);
                }
                if (waits) {
                    note_undecided_alias_pick();   // a specialization that reads the type waits too
                    return nullptr;
                }
                const Declaration* tc = class_decl_of(*t);
                const Declaration* ec = class_decl_of(*e);
                // #3139 — [expr.cond]/4.1, /4.3.2: an operand of a class
                // DERIVED from the other operand's class converts to that
                // base (a glvalue binds directly, a prvalue is sliced) and
                // the base never converts to the derived class, so the
                // conditional has the base type, with the base operand's
                // cv-qualification when that is at least the derived
                // operand's — the other order is declined (g++ rejects it).
                // `false ? der : base` was untyped before: no user-defined
                // conversion runs between the two.
                if (tc && ec && tc != ec) {
                    const bool t_derived = derives_from(tc, ec, st);
                    if (t_derived != derives_from(ec, tc, st)) {
                        const unsigned dq = t_derived ? tq : eq;
                        const unsigned bq = t_derived ? eq : tq;
                        if (dq & ~bq) return nullptr;
                        NodePtr base = t_derived ? std::move(e) : std::move(t);
                        for (const KeywordId kw : {KeywordId::Const, KeywordId::Volatile}) {
                            if (!(bq & (kw == KeywordId::Const ? 1u : 2u))) continue;
                            auto cv = std::make_unique<Node>();
                            cv->kind = NodeKind::QualifiedType;
                            cv->keyword_id = kw;
                            cv->start_loc = expr.start_loc;
                            cv->end_loc = expr.end_loc;
                            cv->children.push_back(std::move(base));
                            base = std::move(cv);
                        }
                        return base;
                    }
                }
                const bool t_is_cls = tc && (ec || provably_non_class(*e));
                const bool e_is_cls = ec && (tc || provably_non_class(*t));
                if (t_is_cls || e_is_cls) {
                    const Declaration* cd = t_is_cls ? tc : ec;
                    const Node& cls_ty = t_is_cls ? *t : *e;
                    const Node& oth_ty = t_is_cls ? *e : *t;
                    const Node& cls_ex = *expr.children[t_is_cls ? 1 : 2];
                    const Node& oth_ex = *expr.children[t_is_cls ? 2 : 1];
                    const bool cls_const = t_is_cls ? t_const : e_const;
                    const bool oth_const = t_is_cls ? e_const : t_const;
                    const bool oth_lv = oth_ex.kind != NodeKind::StringLit
                        && value_category::is_lvalue_expr_shape(oth_ex);
                    const bool to_class = user_conversion_exists(
                        oth_ty, t_is_cls ? ec : tc, cls_ty, cd, st, scope,
                        oth_lv, oth_const, /*to_lvalue_ref=*/false);
                    const bool to_other = user_conversion_exists(
                        cls_ty, cd, oth_ty, t_is_cls ? ec : tc, st, scope,
                        value_category::is_lvalue_expr_shape(cls_ex),
                        cls_const, /*to_lvalue_ref=*/false);
                    if (to_class == to_other) return nullptr;
                    // #3139 — [expr.cond]/4.3.3: the target is the type the
                    // converted-to operand has after lvalue-to-rvalue
                    // conversion, which keeps a CLASS type's cv
                    // ([conv.lval]/1): `false ? s : cm` (`const M cm`,
                    // `M(const S&)`) is a `const M`.
                    const bool to_t = to_class == t_is_cls;
                    NodePtr result = to_t ? std::move(t) : std::move(e);
                    if ((to_t ? t_const : e_const) && (to_t ? tc : ec)) {
                        auto cv = std::make_unique<Node>();
                        cv->kind = NodeKind::QualifiedType;
                        cv->keyword_id = KeywordId::Const;
                        cv->start_loc = expr.start_loc;
                        cv->end_loc = expr.end_loc;
                        cv->children.push_back(std::move(result));
                        result = std::move(cv);
                    }
                    return result;
                }
            }
            // Otherwise the usual arithmetic conversions decide, on the
            // one shared ladder. Anything they do not cover
            // ([expr.cond]/4-6 — class conversions, the rest of the
            // composite POINTER type) stays un-inferable rather than
            // guessing one arm: `usual_arith_result_type` answers null
            // there, which is exactly the behaviour every
            // non-arithmetic conditional had before this arm existed.
            //
            // #1740 — [expr.cond]/7.2: the usual arithmetic conversions
            // apply to an unscoped-enumeration arm exactly as they do to
            // a BinaryOp operand ([expr.arith.conv]/1.3: integral
            // promotion first), so `c ? K : 7` is an `int`. The ladder
            // knows no enum, and the arm answered null — `decltype(c ?
            // K : 7) x` declared an untyped `x`. Same helper the BinaryOp
            // arm runs; a scoped enum does not promote and stays null
            // (loud). Two arms of the SAME enum returned above, unpromoted.
            promote_unscoped_enum_operand(t, *expr.children[1], expr, st.target_info());
            promote_unscoped_enum_operand(e, *expr.children[2], expr, st.target_info());
            return usual_arith_result_type(*t, *e, expr, st.target_info());
        }
        case NodeKind::ParenExpr:
            if (!expr.children.empty()) {
                return infer_type(*expr.children[0], st, scope, registry);
            }
            return nullptr;
        case NodeKind::CoAwaitExpr:
            return awaited_value_type(st, expr, scope);
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            // `static_cast<T>(x)` / `(T)x` — the expression's TYPE is
            // the cast's target type. Without this branch
            // `value_category::is_lvalue_expr_shape(...)` correctly reports a NamedCast as
            // non-lvalue but `infer_type` returns null, so
            // `rank_args_vec` skips the position entirely and the
            // ref-binding penalty in `conversion_rank` never gets a
            // chance to fire — the lvalue / rvalue ref overload pair
            // ties at rank 0 and the picker resolves by source order.
            //
            // Peel any outer ReferenceType wrapper from the target:
            // `static_cast<T&>(x)` and `static_cast<T&&>(x)` produce
            // expressions whose TYPE is `T`; the reference part is
            // encoded in the value category (lvalue / xvalue), which
            // the picker reads separately via `is_lvalue_expr_shape`. Without
            // the peel, the ranker would compare arg type
            // `ReferenceType(T, &&)` against the candidate's param
            // pattern (e.g. `pair<T1,T2>&`) — non-ref-pattern-vs-
            // ref-arg fails in `deduce_pattern` and every overload
            // rejects.
            if (!expr.children.empty() && expr.children[0]) {
                const Node* tgt = expr.children[0].get();
                // `const L&&` where `L` names `T&` is `T&`.
                const NodePtr collapsed = tree_has_dependent_name_ref(*tgt)
                    ? nullptr : collapsed_reference_argument(*tgt, st, scope);
                if (collapsed) tgt = collapsed.get();
                if (tgt && tgt->kind == NodeKind::ReferenceType
                    && !tgt->children.empty()
                    && tgt->children[0]) {
                    tgt = tgt->children[0].get();
                }
                return deep_copy(*tgt);
            }
            return nullptr;
        }
        case NodeKind::InitList: {
            // Direct-list-init `auto p{X}` (C++17): a single-element
            // InitList deduces the element's type.
            if (expr.children.size() == 1 && expr.children[0]) {
                return infer_type(*expr.children[0], st, scope, registry);
            }
            // Multi-element copy-list-init (`auto x = {a, b, c}`):
            // the standard says this deduces `std::initializer_list<T>`
            // where `T` is the common element type. We can't tell
            // copy-list-init (`=`) from direct-list-init (`{...}`)
            // here — both produce the same `InitList` AST — but
            // direct-list-init with multiple elements is ill-formed
            // for `auto` under C++17, so accepting it as
            // `initializer_list<T>` is consistent: the only legal
            // shape that reaches here matches that interpretation.
            return infer_initializer_list_type(expr, st, scope, registry);
        }
        case NodeKind::MemberAccess: {
            // `obj.field` / `ptr->field`. If member-call resolution
            // annotated the inner NameRef with a function decl,
            // produce that function's return type. Otherwise look
            // up the member as a field in the receiver's class scope
            // and return its declared type.
            // #2031 — the enclosing call's arguments, when THIS access
            // is its callee; consumed here so nothing nested sees them.
            const Node* call_args = t_member_call_args;
            t_member_call_args = nullptr;
            const Declaration** field_out = t_member_field_out;
            t_member_field_out = nullptr;
            if (expr.children.size() != 2) return nullptr;
            // `x.C::m` — the member `m` of the class `C`, a base of `x`'s or its own
            // ([class.qual]): asked of an object of type `C` with the cv of `x`. A qualified
            // member function is typed by its caller.
            const Node* const member = expr.children[1].get();
            const bool qualified = member && member->kind == NodeKind::QualifiedName
                && member->children.size() >= 2 && member->children.back() && !call_args;
            const Node& method = qualified ? *member->children.back() : *member;
            if (method.kind != NodeKind::NameRef) return nullptr;
            if (qualified && method.resolved_decl
                && method.resolved_decl->kind != DeclKind::Variable) return nullptr;
            if (!qualified && method.resolved_decl && method.resolved_decl->ast_node) {
                const Node& fn = *method.resolved_decl->ast_node;
                if ((fn.kind == NodeKind::FuncDef
                     || fn.kind == NodeKind::FuncDecl)
                    && !fn.children.empty()) {
                    // When `method.resolved_decl` points to a method
                    // of a class TEMPLATE and the receiver is a
                    // concrete instance, the primary method's return
                    // slot still references the primary's template
                    // params (`T&`) — substitute from the receiver's
                    // TemplateId args. Without this, an earlier resolve
                    // pass that pinned `method.resolved_decl` to the
                    // primary (when the instance hadn't been
                    // materialised yet) leaves later passes returning
                    // the dependent shape, and recursive calls like
                    // `cref(t.get())` (cref-of-cref) can't deduce
                    // their template args. CB-72.
                    //
                    // #731 — but when the pinned method's return slot
                    // still carries an `auto` anchor (the primary's
                    // return is undeduced BY DESIGN — its body is
                    // dependent), the copy answers nothing: splicing it
                    // kept chained instance deductions
                    // (`auto get() { return c.get(); }`) open forever.
                    // Fall through to the receiver lookup below, which
                    // lands on the INSTANCE scope whose copy of the
                    // method has a real deduced return.
                    NodePtr ret_copy = deep_copy(*fn.children[0]);
                    if (NodePtr subst = substitute_member_ret(
                            *method.resolved_decl, *expr.children[0],
                            *ret_copy, st, scope, registry)) {
                        if (!type_contains_auto_anchor(*subst)) {
                            return subst;
                        }
                    } else if (!type_contains_auto_anchor(*ret_copy)) {
                        // #2076 — the pinned method's alias-spliced
                        // return, as the by-name pick answers it.
                        const Scope* owner = method.resolved_decl->owning_scope;
                        if (owner && owner->kind == ScopeKind::Class
                            && !method.resolved_decl->is_template) {
                            return splice_member_alias_return(
                                std::move(ret_copy), owner);
                        }
                        return ret_copy;
                    }
                }
            }
            NodePtr recv = infer_type(*expr.children[0], st, scope, registry);
            if (!recv) return nullptr;
            if (qualified) {
                NodePtr* slot = &recv;
                while (((*slot)->kind == NodeKind::ReferenceType || (*slot)->kind == NodeKind::QualifiedType
                        || (*slot)->kind == NodeKind::PointerType)
                       && !(*slot)->children.empty() && (*slot)->children[0]) {
                    slot = &(*slot)->children[0];
                }
                NodePtr named = deep_copy(member->children.size() == 2 ? *member->children[0] : *member);
                if (member->children.size() > 2) named->children.pop_back();
                *slot = std::move(named);
            }
            // #3195 — a receiver DECLARED with a `decltype` type
            // (`[](decltype(gr) r) { return r.k; }`, `decltype(g)& r`)
            // answers that specifier as written, and a `decltype` is no
            // class name the lookup below can enter: the member was
            // never found, a deduced return stayed `auto` and every call
            // of the function was untyped. Put the specifier — at the
            // top or under the reference / cv / pointer wrappers the
            // peels below strip — through `infer_decltype_type`, the one
            // authority for what a `decltype` denotes ([dcl.type.decltype]
            // /1); kept as written when it has no answer.
            for (NodePtr* slot = &recv; slot && *slot;) {
                Node& n = **slot;
                if (n.kind == NodeKind::DecltypeExpr) {
                    if (NodePtr denoted =
                            infer_decltype_type(n, st, scope, registry)) {
                        *slot = std::move(denoted);
                    }
                    break;
                }
                if ((n.kind != NodeKind::ReferenceType
                     && n.kind != NodeKind::QualifiedType
                     && n.kind != NodeKind::PointerType)
                    || n.children.empty()) {
                    break;
                }
                slot = &n.children[0];
            }
            // w118 (#2136) — inside a `decltype` operand the receiver
            // is typed before anything is instantiated: a call PINNED
            // to a function template answers its substituted return
            // spelling (`typename add_rvalue_reference<S>::type`,
            // std::declval's <utility> declaration), whose class the
            // lookup below cannot reach until that member's class is
            // instantiated. Reduced as an operand's type is (the
            // member-alias reduction needs no instance).
            // #970 — an evaluated receiver can name the same alias-
            // template through a member alias (`using Parent =
            // conditional_t<Const, const View, View>; Parent* parent`).
            // The name-alias chase below exposes the template-id AFTER
            // the template-id reducer has run. Normalize this spelling
            // with the existing operand-type funnel before either peel,
            // preserving the receiver's pointer / reference / cv shape.
            // Keep the broader qualified-member guard unevaluated-only
            // (#2136): a class-template argument's written member alias
            // can still be part of the instance lookup contract.
            if (operand_type_spells_alias_template(*recv)
                || (t_unevaluated_operand
                    && unevaluated_type_spells_reducible_alias(*recv))) {
                reduce_inferred_operand_type(recv, st);
            }
            // `K k; k.m()` and `dv<K&>().m()` with `using K = decltype(x);`.
            if (NodePtr denoted = answer_operand_decltype_leaf(*recv, st, scope, registry)) recv = std::move(denoted);
            if (t_unevaluated_operand) read_to_class(recv, st, registry);
            const Node* base = recv.get();
            // #731 — remember whether the `->` was satisfied by a raw
            // pointer peel; a class-typed receiver keeps the arrow
            // pending and is routed through `operator->` after the
            // class scope is resolved below.
            bool arrow_consumed = expr.punct_id != PunctuatorId::Arrow;
            if (expr.punct_id == PunctuatorId::Arrow
                && base->kind == NodeKind::PointerType
                && !base->children.empty()) {
                base = base->children[0].get();
                arrow_consumed = true;
            }
            // Peel one layer of ReferenceType / QualifiedType: a
            // reference-typed receiver (`const P& p; p.x`) lands
            // here with `recv = Reference(QualifiedType const NameRef P)`,
            // but field lookup wants the underlying class name. The
            // peel is conservative — single reference + single const
            // wrapper — matching how `recv` is produced from
            // VarDecl / ParamDecl type slots.
            while (base
                   && (base->kind == NodeKind::ReferenceType
                       || base->kind == NodeKind::QualifiedType)) {
                if (base->children.empty()) break;
                base = base->children[0].get();
            }
            if (!base) return nullptr;
            // A raw pointer that was hiding under the reference/cv
            // wrappers (`T*&`, `T* const`) satisfies the arrow the
            // same way the top-level peel above does.
            if (!arrow_consumed
                && base->kind == NodeKind::PointerType
                && !base->children.empty()) {
                base = base->children[0].get();
                arrow_consumed = true;
                while (base
                       && (base->kind == NodeKind::ReferenceType
                           || base->kind == NodeKind::QualifiedType)) {
                    if (base->children.empty()) break;
                    base = base->children[0].get();
                }
                if (!base) return nullptr;
            }
            // c6f4b r2 (R4b) — a receiver typed by a CONCRETE
            // `Cls<args>::member` qualified name or an alias-template
            // id: the call `declval<V&>()` answers its callee's
            // declared return with the template arguments put in
            // (`typename add_rvalue_reference<vector<int>&>::type`,
            // or `add_rvalue_reference_t<vector<int>&>` for the other
            // std declaration). That IS the type ([temp.alias]/2, and
            // the member alias of a concrete specialization), but the
            // class-scope lookup below needs the CLASS it denotes, so
            // `decltype(declval<V&>().begin())` found no `begin` and
            // every member typed through it lowered untyped. Reduce it
            // through the engine's own two reducers — the member-alias
            // leg the registry key uses (`reduce_member_alias_for_key`,
            // no registry, no materialisation) and the alias-template
            // expander (`try_reduce_alias_template_id`) — then peel
            // the reference / cv / pointer the answer carries exactly
            // as for a written receiver type. A dependent or
            // non-total reduction answers null and the receiver is
            // left as it was.
            NodePtr reduced_recv;
            for (int hop = 0; hop < 4 && base; ++hop) {
                NodePtr r;
                if (base->kind == NodeKind::QualifiedName) {
                    r = reduce_member_alias_for_key(*base, st);
                } else if (base->kind == NodeKind::TemplateId) {
                    r = try_reduce_alias_template_id(*base, st);
                }
                if (!r) break;
                reduced_recv = std::move(r);
                base = reduced_recv.get();
                while (base
                       && (base->kind == NodeKind::ReferenceType
                           || base->kind == NodeKind::QualifiedType)
                       && !base->children.empty()) {
                    base = base->children[0].get();
                }
                if (base && !arrow_consumed
                    && base->kind == NodeKind::PointerType
                    && !base->children.empty()) {
                    base = base->children[0].get();
                    arrow_consumed = true;
                    while (base
                           && (base->kind == NodeKind::ReferenceType
                               || base->kind == NodeKind::QualifiedType)
                           && !base->children.empty()) {
                        base = base->children[0].get();
                    }
                }
            }
            if (!base) return nullptr;
            // CB-125: peel using-alias chain when the base is a
            // NameRef bound to a UsingAliasDecl whose target is a
            // TemplateId. This handles the `using Node =
            // __list_node<T>;` shape inside `list<T>` — without
            // the peel, the lookup lands on the alias decl
            // (whose `introduced_scope` doesn't contain the
            // forwarded class's fields), `infer_type` returns
            // null, and the picker drops the `operator=` dispatch
            // on `nn->val = v`. Restricted to NameRef bases with
            // TemplateId targets so we don't disturb other alias
            // paths.
            // #729 widening: chase the whole alias chain (resolved_decl
            // via unwrap_alias, or name lookup for unannotated copies),
            // peeling reference/cv wrappers an alias target may carry
            // (`using value_type = T;` in a vector<NodePtr> instance
            // reaches `std::unique_ptr<Node>` only through
            // value_type -> NodePtr -> unique_ptr<...>). The base is
            // still replaced ONLY when the chase lands on a TemplateId
            // — non-TemplateId targets keep the original name, exactly
            // the old contract.
            //
            // #1283 gap 4c — with ONE addition: when the arrow is
            // still PENDING and the chase bottoms out in a
            // `PointerType`, the alias WAS the pointer (`using
            // TypePtr = Type*;`). Consuming it does not widen the
            // TemplateId contract above (a class NAME is still never
            // replaced by a different spelling) — it is the very peel
            // the two `PointerType` arms above already do for a
            // WRITTEN `Type*`, one alias hop later. Without it the
            // lookup below landed on the ALIAS declaration, whose
            // scope holds no fields, so `infer_type` returned null:
            // the range-for's `auto& __range_K = t->xs` stayed
            // undeduced — `(Reference ?)`, the #1283 half-type — and
            // `__range_K.begin()` lowered to `Placeholder
            // "member-call on non-class type"`, trapping at run time.
            // The rounds let an alias-to-pointer whose POINTEE is
            // itself an alias (`using VecPtr = Vec*;` with `using Vec
            // = vector<int>;`) reach the TemplateId arm afterwards.
            // L7 (#2108) — the class the LAST round's alias chase
            // landed on, by its pin (see the QualifiedName arm below).
            const Declaration* chased_class = nullptr;
            for (int round = 0; round < 4; ++round) {
                if (base->kind != NodeKind::NameRef
                    && base->kind != NodeKind::QualifiedName) {
                    break;
                }
                const Node* probe = base;
                for (int i = 0; i < 8 && probe; ++i) {
                    if (probe->kind == NodeKind::ReferenceType
                        || probe->kind == NodeKind::QualifiedType) {
                        probe = probe->children.empty()
                                    ? nullptr
                                    : probe->children[0].get();
                        continue;
                    }
                    if (probe->kind == NodeKind::TemplateId) break;
                    if (probe->kind != NodeKind::NameRef
                        && probe->kind != NodeKind::QualifiedName) {
                        break;
                    }
                    const Node* next = unwrap_alias(probe);
                    if (next == probe
                        && probe->kind == NodeKind::NameRef) {
                        next = peel_alias_by_name(probe, st, scope,
                                                  registry);
                    }
                    if (!next || next == probe) break;
                    probe = next;
                }
                chased_class =
                    (probe && probe->kind == NodeKind::NameRef
                     && probe->resolved_decl
                     && probe->resolved_decl->kind == DeclKind::Type
                     && probe->resolved_decl->ast_node
                     && probe->resolved_decl->ast_node->kind
                            == NodeKind::ClassDecl
                     // never a class nested in a template PRIMARY: its
                     // members are spelled in the primary's parameters
                     && !(probe->resolved_decl->owning_scope
                          && probe->resolved_decl->owning_scope->kind
                                 == ScopeKind::Class
                          && probe->resolved_decl->owning_scope->owning_decl
                          && probe->resolved_decl->owning_scope
                                 ->owning_decl->is_template))
                        ? probe->resolved_decl
                        : nullptr;
                if (probe && probe->kind == NodeKind::TemplateId) {
                    base = probe;
                    break;
                }
                if (arrow_consumed || !probe
                    || probe->kind != NodeKind::PointerType
                    || probe->children.empty()) {
                    break;
                }
                base = probe->children[0].get();
                arrow_consumed = true;
                while (base
                       && (base->kind == NodeKind::ReferenceType
                           || base->kind == NodeKind::QualifiedType)) {
                    if (base->children.empty()) break;
                    base = base->children[0].get();
                }
                if (!base) return nullptr;
            }
            // CB-67 — `a.rbegin()` where `a`'s type is a TemplateId
            // (`array<int, 4>`). The base lookup needs to land on
            // the class-instance Declaration so the inner class
            // scope's `rbegin` method is reachable. Spell the
            // TemplateId canonically (mirrors how the instantiator
            // files instances under their `name<args>` form) and
            // route the lookup through it.
            std::string tid_canonical;
            std::vector<std::string_view> qualified_path;
            const Declaration* nested_in_instance = nullptr;
            if (base->kind == NodeKind::TemplateId) {
                // Recursive spelling so nested-TemplateId args
                // (`outer<int, myalloc<int>>`) canonicalise to the
                // same key the instantiator registers them under.
                // CB-82: without this the canonical builder bailed
                // on the nested arg, infer_type returned null, and
                // `auto b = l.begin()` later fell back to the
                // primary template's begin (whose return-type
                // NameRef points at the primary's nested iter —
                // not in `class_ast_to_ir_`).
                // Leaf-everywhere shape: QualifiedNames truncate to
                // their leaf in head AND arg position, defaults kept.
                if (!spell_instance_key(*base, KeyPath::Leaf,
                                        /*strip_defaults=*/false,
                                        tid_canonical, st.target_info())) {
                    return nullptr;
                }
            } else if (base->kind == NodeKind::QualifiedName) {
                // #942 — a receiver whose declared type is written
                // QUALIFIED (`ns::N d;` / `Outer::Nested d;`) was
                // rejected outright here, and `base->text` is empty
                // for a QualifiedName anyway, so even reaching the
                // lookup below would have looked up "".
                //
                // Field access was the whole of the damage, and it is
                // easy to miss: a member CALL takes the
                // `method.resolved_decl` shortcut at the top of this
                // branch, `d.field` in a condition or an `int`
                // initializer never asks for the type, and lowering
                // has its own class resolution. What breaks is a site
                // that needs the AST-level type of `d.field` —
                // `std::cout << d.n` finds no viable `operator<<` for
                // an untyped operand and lowers to a BUILTIN shift
                // over `cout`, trapping as "unsupported pointer binary
                // op".
                //
                // Spell the path from the components and let the same
                // lookup below do the work. A component that is not a
                // plain NameRef (`Cont<int>::iterator`) keeps today's
                // decline: the TemplateId cascade above is where that
                // shape belongs.
                for (const auto& c : base->children) {
                    if (!c || c->kind != NodeKind::NameRef) {
                        qualified_path.clear();
                        break;
                    }
                    qualified_path.push_back(c->text);
                }
                // A class nested in a class-template specialization
                // (`W<int>::Ctx c; c.k`) is resolved through the
                // instance, never through the pattern's nested class.
                if (qualified_path.empty()) {
                    nested_in_instance = instance_nested_class_decl(
                        *base, st, scope, registry);
                    // L7 (#2108) — a MEMBER ALIAS of a specialization
                    // (`allocator<E>::value_type`, which std::vector's
                    // `iterator = pointer` reaches through
                    // `allocator_traits<A>::pointer` = `value_type*`)
                    // names no nested class, but the alias chase above
                    // already followed it to the class it denotes, and
                    // that NameRef is PINNED to the class's
                    // Declaration ([dcl.typedef]/2: the alias IS that
                    // type). The pin is the identity, so no spelling
                    // is substituted. Without it `ei->name` was
                    // untyped while `(*ei).name` was a `std::string`,
                    // and `ei->name != "ab"` lost its `operator!=` to
                    // a built-in Ne on the class value.
                    if (!nested_in_instance) {
                        nested_in_instance = chased_class;
                    }
                    if (!nested_in_instance) return nullptr;
                }
            } else if (base->kind != NodeKind::NameRef) {
                return nullptr;
            }
            // Try unqualified lookup first (matches a bare-name
            // alias parked in the surrounding scope). For
            // namespaced TemplateId heads (`ns::W<int, 8>`), fall
            // back to a qualified path [ns..., W<int, 8>] when
            // the unqualified lookup misses — the instantiator
            // parks specs in the primary's owning namespace. CB-86.
            // #1008 — the receiver's declared type node may name its
            // template with a BARE NameRef head that ordinary lookup
            // from THIS scope cannot see. That is what `auto`
            // deduction writes: `auto p = std::make_unique<P>(…)`
            // stamps `unique_ptr<P>` with the head pinned to
            // `std::unique_ptr` but spelled unqualified, while the
            // hand-written `std::unique_ptr<P> p = …` keeps the
            // QualifiedName every namespaced retry below reads. So the
            // whole cascade missed on the `auto` spelling only, and
            // `infer_type` answered null — which made
            // `operand_is_class_typed` false at `p->n_ == "main"`,
            // cleared the free-operator candidate set in
            // `resolve_operator`, and silently lowered a BUILTIN
            // `BinaryOp Eq` over two `basic_string_view` structs.
            //
            // The pin IS the missing qualification: the primary
            // template's Declaration knows the namespace it lives in,
            // and the instance is filed in that same namespace scope.
            // Retry every key shape from THERE when the use-site
            // lookup misses — one place, so all the spellings below
            // inherit it, and never in preference to a use-site hit.
            const Scope* head_pin_scope = nullptr;
            {
                const Node* head =
                    (base->kind == NodeKind::TemplateId
                     && !base->children.empty() && base->children[0])
                        ? base->children[0].get()
                        : nullptr;
                const Declaration* primary =
                    head ? class_template_primary(*head) : nullptr;
                if (primary && primary->owning_scope
                    && primary->owning_scope->kind == ScopeKind::Namespace
                    && primary->owning_scope != scope) {
                    head_pin_scope = primary->owning_scope;
                }
            }
            auto try_lookup = [&](std::vector<std::string_view> path)
                                  -> LookupResult {
                LookupRequest r;
                r.path = path;
                r.from_scope = const_cast<Scope*>(scope);
                r.kind = LookupKind::Ordinary;
                LookupResult out = lookup(st, r);
                if (head_pin_scope
                    && (!out.found_any() || out.is_ambiguous)) {
                    LookupRequest r2;
                    r2.path = std::move(path);
                    r2.from_scope = const_cast<Scope*>(head_pin_scope);
                    r2.kind = LookupKind::Ordinary;
                    LookupResult alt = lookup(st, r2);
                    if (alt.found_any() && !alt.is_ambiguous) return alt;
                }
                return out;
            };
            std::vector<std::string_view> unqualified =
                !qualified_path.empty()
                    ? qualified_path
                    : std::vector<std::string_view>{
                          base->kind == NodeKind::TemplateId
                              ? st.intern(tid_canonical)
                              : base->text};
            // #517 — the leaf-everywhere `tid_canonical` spelling above
            // truncates a QualifiedName ARGUMENT to
            // its leaf, so `RI<Cont<int>::iterator>` keys as
            // `RI<iterator>`. That degenerate key can COLLIDE with a
            // real instance the instantiator filed for a class-scope
            // alias whose argument was never substituted: `using
            // reverse_iterator = std::reverse_iterator<iterator>;`
            // inside `list<T>` registers `reverse_iterator<iterator>`.
            // Landing on THAT instance reads `base()`'s return slot in
            // the primary's dependent spelling, so `auto b = r.base()`
            // deduced nothing and every later use of `b` lowered as an
            // untyped local. The full-path-arg spelling is strictly more
            // specific, so when the registry holds it, it is the
            // instance the receiver actually names — try it first and
            // leave every existing fallback untouched when it misses.
            // A receiver TemplateId reaches here AFTER `build_mapping`
            // appended the primary's defaults (`Cont<int>` becomes
            // `Cont<int, int>` with `is_default_filled_arg` set), while
            // the registry key was spelled from the user-written shape.
            // So try the stripped spelling first and the as-written one
            // second; both are more specific than `tid_canonical`.
            LookupResult res;
            bool res_pinned = false;
            for (int strip_defaults = 1;
                 base->kind == NodeKind::TemplateId && !res_pinned
                     && strip_defaults >= 0;
                 --strip_defaults) {
                std::string full_arg_key;
                // Bare head, full-path args; the loop tries the
                // default-stripped shape first, then as-written.
                bool ok = spell_instance_key(
                    *base, KeyPath::LeafHead,
                    /*strip_defaults=*/strip_defaults != 0, full_arg_key, st.target_info());
                if (ok && full_arg_key != tid_canonical) {
                    LookupResult full_res =
                        try_lookup({st.intern(full_arg_key)});
                    if ((!full_res.found_any() || full_res.is_ambiguous)
                        && !base->children.empty() && base->children[0]
                        && base->children[0]->kind
                                == NodeKind::QualifiedName) {
                        const Node& qn = *base->children[0];
                        std::vector<std::string_view> qpath;
                        bool qok = true;
                        for (std::size_t i = 0;
                             i + 1 < qn.children.size(); ++i) {
                            if (!qn.children[i]
                                || qn.children[i]->kind != NodeKind::NameRef) {
                                qok = false; break;
                            }
                            qpath.push_back(qn.children[i]->text);
                        }
                        if (qok) {
                            qpath.push_back(st.intern(full_arg_key));
                            full_res = try_lookup(std::move(qpath));
                        }
                    }
                    if (full_res.found_any() && !full_res.is_ambiguous) {
                        res = full_res;
                        res_pinned = true;
                    }
                }
            }
            if (nested_in_instance) {
                res.candidates.push_back(nested_in_instance);
                res_pinned = true;
            }
            if (!res_pinned) res = try_lookup(unqualified);
            // #3161 — the receiver's type is the DECLARED type of the
            // object, copied out of its declaration (`inline Entry
            // table[64];` inside `std::__env_detail`), so a bare class
            // name in it was bound where it was WRITTEN, and its pin
            // says to what. Looking the spelling up again from the USE
            // site answers a different question: from `std::unsetenv`
            // the walk reaches the global namespace, where a user's own
            // `struct Entry { std::string_view name; };` lives, and
            // `__env_detail::table[idx].name = nullptr` was typed as
            // the user's `string_view` member — the copy assignment
            // picked from it selected the deleted
            // `basic_string_view(nullptr_t)` and rejected a program
            // that never names `unsetenv` ([basic.lookup]/1: a name in
            // a declaration is looked up where the declaration is).
            // The pin wins only when it is a non-template class at
            // namespace scope or nested in classes that are no templates
            // (`ref at(int);` in `struct BS { struct ref …; }`, #2758),
            // and the use-site hit lives in another scope — a different
            // entity by construction. A redeclared class (same scope), a
            // class nested in a template or a block (whose pin may be a
            // pattern's in an instantiated body), an alias hop, and a
            // use-site miss keep today's answer. A template-id is read by
            // the pin of its head (`Kt<3> k();` with a member template
            // `Kt` beside a namespace-scope one).
            const auto written_in_concrete_scope = [](const Declaration& d) {
                const Scope* sc = d.owning_scope;
                for (; sc && sc->kind == ScopeKind::Class; sc = sc->parent) {
                    if (!sc->owning_decl || sc->owning_decl->is_template) return false;
                }
                return sc && (sc->kind == ScopeKind::Namespace || sc->kind == ScopeKind::Global);
            };
            if (!res_pinned || base->kind == NodeKind::TemplateId) {
                const Declaration* pinned = nullptr;
                if (base->kind == NodeKind::NameRef && chased_class
                    && base->resolved_decl == chased_class && !chased_class->is_template) {
                    pinned = chased_class;
                } else if (base->kind == NodeKind::TemplateId && !base->children.empty()
                           && base->children[0] && base->children[0]->resolved_decl
                           && base->children[0]->resolved_decl->is_template) {
                    pinned = base->children[0]->resolved_decl;
                }
                const bool member_template = pinned && pinned->is_template
                    && pinned->owning_scope && pinned->owning_scope->kind == ScopeKind::Class;
                const bool other_entity = pinned && written_in_concrete_scope(*pinned)
                    && !res.is_ambiguous
                    && (res.found_any() || member_template)
                    && std::all_of(res.candidates.begin(), res.candidates.end(),
                                   [&](const Declaration* d) {
                                       return d && d->owning_scope != pinned->owning_scope;
                                   });
                if (other_entity && pinned->is_template) {
                    pinned = class_instance_for_type(*base, st, pinned->owning_scope, registry);
                    // No instance yet: never one of a namesake.
                    if (member_template && (!pinned || pinned->is_template)) return nullptr;
                }
                if (other_entity && pinned && !pinned->is_template) {
                    res = LookupResult{};
                    res.candidates.push_back(pinned);
                    res_pinned = true;
                }
            }
            if ((!res.found_any() || res.is_ambiguous)
                && base->kind == NodeKind::TemplateId
                && !base->children.empty()
                && base->children[0]
                && base->children[0]->kind == NodeKind::QualifiedName) {
                const Node& qn = *base->children[0];
                std::vector<std::string_view> qpath;
                bool ok = true;
                for (std::size_t i = 0; i + 1 < qn.children.size(); ++i) {
                    if (!qn.children[i]
                        || qn.children[i]->kind != NodeKind::NameRef) {
                        ok = false; break;
                    }
                    qpath.push_back(qn.children[i]->text);
                }
                if (ok) {
                    qpath.push_back(st.intern(tid_canonical));
                    res = try_lookup(std::move(qpath));
                }
            }
            // CB-203: if both attempts missed AND the TemplateId
            // carries any `is_default_filled_arg` children (post-
            // build_mapping mutation), retry with those stripped.
            // Per-instance class registration uses the user-written
            // shape from before the mutation, so the stripped form
            // is what the registry holds. Restricted to the
            // strip-required case — otherwise the regular path
            // still wins.
            if ((!res.found_any() || res.is_ambiguous)
                && base->kind == NodeKind::TemplateId) {
                std::string stripped;
                // CB-203 / CB-205: spell with default-filled args
                // stripped. The top-level TemplateId's head is emitted
                // BARE (leaf only) so the result matches the
                // `inst->name` form produced by instantiate.cpp's
                // `spell_canonical` — which writes the primary's bare
                // name followed by spell()'d args. Nested QualifiedName
                // ARG paths are emitted in FULL so they line up with
                // the canonical_name.cpp `spell` used at registration.
                if (spell_instance_key(*base, KeyPath::LeafHead,
                                       /*strip_defaults=*/true, stripped, st.target_info())
                    && stripped != tid_canonical) {
                    res = try_lookup({st.intern(stripped)});
                    // Also try qpath when the base's head is a
                    // QualifiedName, mirroring the regular post-
                    // `unqualified` retry above. The instance class is
                    // parked in its primary template's owning namespace
                    // scope, not at the current call site's scope.
                    if (!res.found_any()
                        && !base->children.empty()
                        && base->children[0]
                        && base->children[0]->kind == NodeKind::QualifiedName) {
                        const Node& qn = *base->children[0];
                        std::vector<std::string_view> qpath;
                        bool ok = true;
                        for (std::size_t i = 0;
                             i + 1 < qn.children.size(); ++i) {
                            if (!qn.children[i]
                                || qn.children[i]->kind != NodeKind::NameRef) {
                                ok = false; break;
                            }
                            qpath.push_back(qn.children[i]->text);
                        }
                        if (ok) {
                            qpath.push_back(st.intern(stripped));
                            res = try_lookup(std::move(qpath));
                        }
                    }
                }
                // Second strip attempt: spell QualifiedName args with
                // their full path (mirrors the CB-125 full-path
                // retry). Class instances whose template-arg type
                // lives in a namespace (`Holder<std::vector<int>>`)
                // are registered under the full-path spelling.
                if (!res.found_any()
                    && base->kind == NodeKind::TemplateId) {
                    std::string stripped_full;
                    if (spell_instance_key(*base, KeyPath::Full,
                                           /*strip_defaults=*/true,
                                           stripped_full, st.target_info())
                        && stripped_full != tid_canonical
                        && stripped_full != stripped) {
                        res = try_lookup({st.intern(stripped_full)});
                    }
                }
            }
            // CB-125 second-attempt: the `tid_canonical` spelling truncates
            // a QualifiedName arg to its leaf
            // (`Node<std::tracked<int>>` → `Node<tracked<int>>`),
            // missing instances the instantiator registered under
            // their full-path canonical name. When the leaf-only
            // key misses OR resolves only to the primary template,
            // retry with a full-path spelling. Only adopt the
            // second result when it yields a concrete (non-
            // primary) Type — preserves existing test paths that
            // rely on the leaf form.
            bool only_primary = false;
            if (res.found_any() && !res.is_ambiguous) {
                bool any_concrete = false;
                for (const Declaration* d : res.candidates) {
                    if (d && d->kind == DeclKind::Type) {
                        if (!d->is_template) any_concrete = true;
                    }
                }
                if (!any_concrete) only_primary = true;
            }
            if ((!res.found_any() || res.is_ambiguous || only_primary)
                && base->kind == NodeKind::TemplateId) {
                std::string full;
                if (spell_instance_key(*base, KeyPath::Full,
                                       /*strip_defaults=*/false, full, st.target_info())
                    && full != tid_canonical) {
                    LookupResult full_res = try_lookup({st.intern(full)});
                    bool got_concrete = false;
                    if (full_res.found_any() && !full_res.is_ambiguous) {
                        for (const Declaration* d : full_res.candidates) {
                            if (d && d->kind == DeclKind::Type && !d->is_template) {
                                got_concrete = true;
                                break;
                            }
                        }
                    }
                    if (got_concrete) res = std::move(full_res);
                }
            }
            // Last key shape: BARE head + FULL-path args, with the
            // default-filled args KEPT. That is exactly the form
            // instantiate.cpp registers a class instance under (its
            // `spell_canonical` writes the primary's bare name then
            // canonical_name.cpp's `spell` for every arg, defaults
            // included) — and it is the one combination none of the
            // attempts above produce: `spell` truncates namespaced
            // args to their leaf, and both strip variants drop the
            // default-filled args. Without it, a container whose
            // element type lives in a namespace
            // (`vector<N::S>` → `vector<N::S, allocator<N::S>>`)
            // never finds its instance scope, so `auto& x =
            // *a.begin();` leaves the `auto` open and the member
            // access on `x` lowers to Placeholder. #532.
            if ((!res.found_any() || res.is_ambiguous)
                && base->kind == NodeKind::TemplateId) {
                std::string bare_full;
                if (spell_instance_key(*base, KeyPath::LeafHead,
                                       /*strip_defaults=*/false, bare_full, st.target_info())
                    && bare_full != tid_canonical) {
                    res = try_lookup({st.intern(bare_full)});
                    // The instance is parked in the primary
                    // template's owning namespace, not at the call
                    // site — mirror the qualified retry the plain
                    // `tid_canonical` attempt does above.
                    if ((!res.found_any() || res.is_ambiguous)
                        && !base->children.empty()
                        && base->children[0]
                        && base->children[0]->kind
                                == NodeKind::QualifiedName) {
                        const Node& qn = *base->children[0];
                        std::vector<std::string_view> qpath;
                        bool ok = true;
                        for (std::size_t i = 0;
                             i + 1 < qn.children.size(); ++i) {
                            if (!qn.children[i]
                                || qn.children[i]->kind
                                        != NodeKind::NameRef) {
                                ok = false; break;
                            }
                            qpath.push_back(qn.children[i]->text);
                        }
                        if (ok) {
                            qpath.push_back(st.intern(bare_full));
                            res = try_lookup(std::move(qpath));
                        }
                    }
                }
            }
            // #731 — final attempt: the registration key with default
            // args COMPLETED recursively from the head template's
            // params (overload.cpp's CB-135 receiver-retry speller).
            // A receiver written `vector<unique_ptr<Leaf>>` registers
            // as `vector<unique_ptr<Leaf, default_delete<Leaf>>,
            // allocator<...>>` — no as-written spelling above can
            // reconstruct that, and the miss left every member call
            // on such a receiver un-inferred (the range-for auto
            // chain over `vector<unique_ptr<T>>` never resolved).
            // Fires when the previous attempts found nothing OR only
            // the primary template.
            {
                bool have_concrete = false;
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && d->kind == DeclKind::Type
                            && !d->is_template) {
                            have_concrete = true;
                            break;
                        }
                    }
                }
                if (!have_concrete
                    && base->kind == NodeKind::TemplateId) {
                    std::string filled;
                    if (spell_receiver_key_fill_defaults(*base, filled, st.target_info())) {
                        LookupResult r = try_lookup({st.intern(filled)});
                        if (r.found_any() && !r.is_ambiguous) {
                            for (const Declaration* d : r.candidates) {
                                if (d && d->kind == DeclKind::Type
                                    && !d->is_template) {
                                    res = std::move(r);
                                    have_concrete = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                // Structural registry match — the only route that
                // survives dependent defaults (`allocator<T>`) the
                // spellings above cannot substitute.
                if (!have_concrete && registry
                    && base->kind == NodeKind::TemplateId) {
                    if (const Declaration* d = find_instance_structural(
                            *base, *registry, st, scope)) {
                        res = LookupResult{};
                        res.candidates.push_back(d);
                    }
                }
            }
            // #948 — the #729 alias chase above replaces `base` only
            // when it lands on a TemplateId, so a class-scope alias to
            // a plain class (`using reference = Frame&;`, which is what
            // `std::vector::front()` returns) kept the ALIAS name: the
            // lookup asked for a class called `reference`, found the
            // alias declaration itself (kind `Type`, no
            // `introduced_scope`), reached no member scope, and
            // `infer_type` answered null — so a template parameter
            // deduced from `<call-through-alias>.member` was never
            // deduced and the call lowered to `Placeholder "call target
            // unresolved"`. `x[0].member` was unaffected, because the
            // subscript path does not go through this branch.
            //
            // A RETRY rather than a replacement, and deliberately so:
            // `base` still spells the key every attempt above needs,
            // and cb105's contract — instance member keys use the ALIAS
            // name — depends on that spelling surviving. This only adds
            // a last resort for the case where the alias name reaches
            // no class scope at all.
            const bool res_has_class_scope = [&] {
                if (!res.found_any() || res.is_ambiguous) return false;
                for (const Declaration* d : res.candidates) {
                    if (d && d->kind == DeclKind::Type
                        && d->introduced_scope) return true;
                }
                return false;
            }();
            if (!res_has_class_scope
                && (base->kind == NodeKind::NameRef
                     || base->kind == NodeKind::QualifiedName)) {
                const Node* peeled =
                    strip_wrappers_and_aliases(base, st, scope, registry);
                if (peeled && peeled != base) {
                    std::vector<std::string_view> ppath;
                    if (peeled->kind == NodeKind::NameRef) {
                        ppath.push_back(peeled->text);
                    } else if (peeled->kind == NodeKind::QualifiedName) {
                        for (const auto& c : peeled->children) {
                            if (!c || c->kind != NodeKind::NameRef) {
                                ppath.clear();
                                break;
                            }
                            ppath.push_back(c->text);
                        }
                    }
                    if (!ppath.empty()) {
                        LookupResult pres = try_lookup(std::move(ppath));
                        if (pres.found_any() && !pres.is_ambiguous) {
                            for (const Declaration* d : pres.candidates) {
                                if (d && d->kind == DeclKind::Type
                                    && d->introduced_scope) {
                                    res = std::move(pres);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            // #987 — every attempt above asks a NAME-based question,
            // and a class NESTED IN A CLASS-TEMPLATE INSTANCE has no
            // answer to it: it is filed inside the instance's own
            // scope under its BARE name (`iterator`), unreachable from
            // the call site. The receiver's type node carries the pin
            // instead (`substitute_member_ret` re-points it at the
            // instance's nested class), so trust it as a LAST resort —
            // after every existing lookup has failed to reach a class
            // scope, which keeps the cb105 spelling contract intact.
            //
            // #997 — the same pin can land on a class-scope ALIAS of
            // that nested class (`using iter = iterator;`) or on one
            // naming a type of a DEPENDENT BASE (`using It = typename
            // Base<T>::iterator;`). Such a declaration has no
            // `introduced_scope` of its own, so peel it to the class it
            // names first; the peel resolves the target in the scope the
            // ALIAS was declared in, the only scope where the instance's
            // bare nested name is findable.
            if ((base->kind == NodeKind::NameRef
                 || base->kind == NodeKind::QualifiedName)
                && base->resolved_decl
                && base->resolved_decl->kind == DeclKind::Type) {
                const Declaration* pin =
                    base->resolved_decl->introduced_scope
                        ? base->resolved_decl
                        : peel_alias_decl_to_class(base->resolved_decl, st,
                                                   registry);
                bool have_scope = false;
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && d->kind == DeclKind::Type
                            && d->introduced_scope) {
                            have_scope = true;
                            break;
                        }
                    }
                }
                if (pin && !have_scope) {
                    res = LookupResult{};
                    res.candidates.push_back(pin);
                }
            }
            if (!res.found_any() || res.is_ambiguous) return nullptr;
            // The candidate set may carry a Function decl (ctor /
            // dtor of the class itself) alongside the Type. In a
            // type / member-access context we need the Type; pick it
            // by kind rather than insisting on a single-candidate
            // lookup. CB-35.
            const Declaration* cls = nullptr;
            for (const Declaration* d : res.candidates) {
                if (d && d->kind == DeclKind::Type && d->introduced_scope) {
                    cls = d;
                    break;
                }
            }
            if (!cls) return nullptr;
            // For class templates, `introduced_scope` is the
            // TemplateParams wrapper — the actual member scope is
            // the Class child. For instantiated specs, the
            // `introduced_scope` IS the Class scope directly. Walk
            // through TemplateParams wrappers to land on the Class
            // scope before doing the field lookup.
            const Scope* class_scope = cls->introduced_scope;
            if (class_scope->kind != ScopeKind::Class) {
                for (const Scope* c : class_scope->children) {
                    if (c && c->kind == ScopeKind::Class) {
                        class_scope = c;
                        break;
                    }
                }
            }
            // #731 — `->` on a CLASS receiver (smart pointer): no raw
            // pointer peel fired, so the member lives behind
            // `operator->`. Follow the operator's return type down to
            // the pointee class — chaining like the language does,
            // with a small cap — and re-anchor the member lookup
            // there. Without this, `p->text` with `p` a
            // `unique_ptr<Node>` inferred nothing, the whole
            // desugared range-for auto chain over
            // `vector<unique_ptr<Node>>` stayed open, and lowering's
            // fallback misreported the downstream call as an
            // ambiguous member.
            for (int hop = 0; !arrow_consumed && hop < 4; ++hop) {
                const auto* arrows = class_scope->find_direct("operator->");
                std::vector<Declaration*> inherited;
                if ((!arrows || arrows->empty()) && cls) {
                    bool ambiguous = false, undecided = false;
                    collect_class_base_members(cls, "operator->", inherited, ambiguous, &undecided);
                    if (!ambiguous && !undecided) arrows = &inherited;
                }
                if (!arrows || arrows->empty()) return nullptr;
                const Scope* arrow_scope = class_scope;
                const Node* op_ret = nullptr;
                for (const Declaration* d : *arrows) {
                    if (!d || !d->ast_node || d->is_template) continue;
                    if ((d->ast_node->kind == NodeKind::FuncDef
                         || d->ast_node->kind == NodeKind::FuncDecl)
                        && !d->ast_node->children.empty()) {
                        op_ret = d->ast_node->children[0].get();
                        if (arrows == &inherited && d->owning_scope) arrow_scope = d->owning_scope;
                        break;
                    }
                }
                if (!op_ret) return nullptr;
                // Peel wrappers and class-scope aliases (`pointer` =
                // `T*`) off the operator's return type. The alias's
                // NameRef may lack a resolved_decl inside an instance
                // tree — fall back to a direct name lookup in the
                // class's own scope.
                const Node* t = op_ret;
                for (int peel = 0; t && peel < 8; ++peel) {
                    if (t->kind == NodeKind::ReferenceType
                        || t->kind == NodeKind::QualifiedType) {
                        t = t->children.empty() ? nullptr
                                                : t->children[0].get();
                        continue;
                    }
                    if (t->kind == NodeKind::NameRef) {
                        if (const Node* u = unwrap_alias(t); u && u != t) {
                            t = u;
                            continue;
                        }
                        const auto* ali = arrow_scope->find_direct(t->text);
                        const Node* target = nullptr;
                        if (ali) {
                            for (const Declaration* d : *ali) {
                                if (!d || !d->ast_node) continue;
                                const Node& dn = *d->ast_node;
                                if (dn.kind == NodeKind::UsingAliasDecl
                                    && dn.children.size() >= 2) {
                                    target = dn.children[1].get();
                                    break;
                                }
                                if (dn.kind == NodeKind::TypedefDecl
                                    && !dn.children.empty()) {
                                    target = dn.children[0].get();
                                    break;
                                }
                            }
                        }
                        if (target && target != t) {
                            t = target;
                            continue;
                        }
                    }
                    break;
                }
                if (!t) return nullptr;
                if (t->kind == NodeKind::PointerType) {
                    arrow_consumed = true;
                    t = t->children.empty() ? nullptr
                                            : t->children[0].get();
                    while (t
                           && (t->kind == NodeKind::ReferenceType
                               || t->kind == NodeKind::QualifiedType)) {
                        t = t->children.empty() ? nullptr
                                                : t->children[0].get();
                    }
                    if (!t) return nullptr;
                }
                // #938 — the pointee may still be an ALIAS. `operator->`
                // returns `pointer`, and `unique_ptr<std::string>`'s
                // peels to `std::string`, whose `resolved_decl` is the
                // `using string = basic_string<char, …>` declaration:
                // `DeclKind::Type` with no `introduced_scope`, so both
                // arms below decline and the whole chain answers
                // nothing. Reduce to the shape that names a class
                // first; that is also what hands a TemplateId to the
                // #934 cascade below, which is the only lookup here
                // that finds an instance parked in its primary
                // template's namespace.
                t = strip_wrappers_and_aliases(t, st, scope, registry);
                if (!t) return nullptr;
                // Re-anchor `class_scope` on the (pointee or chained
                // smart-pointer) class. Prefer the type node's own
                // resolved_decl; fall back to name lookup.
                const Declaration* next_cls = nullptr;
                if (t->kind == NodeKind::NameRef
                    || t->kind == NodeKind::QualifiedName) {
                    if (t->resolved_decl
                        && t->resolved_decl->kind == DeclKind::Type
                        && t->resolved_decl->introduced_scope) {
                        next_cls = t->resolved_decl;
                    } else if (t->kind == NodeKind::NameRef) {
                        LookupResult r = try_lookup({t->text});
                        if (r.found_any() && !r.is_ambiguous) {
                            for (const Declaration* d : r.candidates) {
                                if (d && d->kind == DeclKind::Type
                                    && d->introduced_scope) {
                                    next_cls = d;
                                    break;
                                }
                            }
                        }
                    }
                } else if (t->kind == NodeKind::TemplateId) {
                    // #934 — find the instance the key names. The
                    // sibling class-instance sites ~350 lines above
                    // already carry all three of these retries; this
                    // arm, the #731 arrow chain, had none of them, so
                    // `infer_type` answered NOTHING for `it->member`
                    // whenever the pointee instance was registered
                    // under any spelling but the bare leaf one, or
                    // parked in a namespace the call site cannot see
                    // unqualified. It answers nothing SILENTLY: the
                    // damage lands a phase later, as an unresolved
                    // template call (a `Placeholder`) or, for a member
                    // `operator=` template, as a lost dispatch that
                    // lowers to a raw `Assign` into a struct slot and
                    // traps at the next read — the #811 shape one arm
                    // over.
                    //
                    // Two key spellings, because a class instance may
                    // be registered under either: leaf-only ARG paths
                    // (`pair<const string_view, K>`) or full ones
                    // (`pair<const std::string_view, K>`, which is what
                    // `unordered_map`'s iterator actually needs). And
                    // three lookups per key, because the instantiator
                    // parks a spec in its PRIMARY TEMPLATE'S OWNING
                    // NAMESPACE, not at the call site's scope: the
                    // plain one, a qualified path rebuilt from a
                    // `ns::W<…>` head, and — for a return type written
                    // bare INSIDE its own namespace, which is how
                    // `__umap_iterator::operator->` spells
                    // `pair<const Key, T>*` — a lookup from the
                    // operator's own class scope.
                    auto probe_key = [&](const std::string& k)
                                         -> LookupResult {
                        LookupResult r = try_lookup({st.intern(k)});
                        if (!r.found_any()
                            && !t->children.empty() && t->children[0]
                            && t->children[0]->kind
                                   == NodeKind::QualifiedName) {
                            const Node& qn = *t->children[0];
                            std::vector<std::string_view> qpath;
                            bool ok = true;
                            for (std::size_t i = 0;
                                 i + 1 < qn.children.size(); ++i) {
                                if (!qn.children[i]
                                    || qn.children[i]->kind
                                           != NodeKind::NameRef) {
                                    ok = false;
                                    break;
                                }
                                qpath.push_back(qn.children[i]->text);
                            }
                            if (ok) {
                                qpath.push_back(st.intern(k));
                                r = try_lookup(std::move(qpath));
                            }
                        }
                        if (!r.found_any() && arrow_scope) {
                            LookupRequest lr;
                            lr.path = {st.intern(k)};
                            lr.from_scope = const_cast<Scope*>(arrow_scope);
                            lr.kind = LookupKind::Ordinary;
                            r = lookup(st, lr);
                        }
                        return r;
                    };
                    std::vector<std::string> keys;
                    {
                        std::string k;
                        if (spell_instance_key(*t, KeyPath::Leaf,
                                               /*strip_defaults=*/false, k, st.target_info())) {
                            keys.push_back(k);
                        }
                        std::string kf;
                        if (spell_instance_key(*t, KeyPath::LeafHead,
                                               /*strip_defaults=*/false, kf, st.target_info())
                            && (keys.empty() || kf != keys.front())) {
                            keys.push_back(kf);
                        }
                    }
                    for (const std::string& k : keys) {
                        LookupResult r = probe_key(k);
                        if (!r.found_any() || r.is_ambiguous) continue;
                        for (const Declaration* d : r.candidates) {
                            if (d && d->kind == DeclKind::Type
                                && !d->is_template
                                && d->introduced_scope) {
                                next_cls = d;
                                break;
                            }
                        }
                        if (next_cls) break;
                    }
                }
                if (!next_cls) return nullptr;
                cls = next_cls;
                class_scope = next_cls->introduced_scope;
                if (class_scope->kind != ScopeKind::Class) {
                    for (const Scope* c : class_scope->children) {
                        if (c && c->kind == ScopeKind::Class) {
                            class_scope = c;
                            break;
                        }
                    }
                }
            }
            if (!arrow_consumed) return nullptr;
            // w110 (#2122) — the receiver class's OWN lookup set, built
            // by the one producer member access reads (lookup.h
            // `class_own_member_set`): own declarations first, each
            // using-declaration entry as the base INSTANCE's members it
            // denotes. The raw bucket held a using-declaration's
            // PATTERN entries as registered (the primary's, or since
            // w110 a specialisation's, `F(T)` with `T` unbound), which
            // this unevaluated pick ranked as if they were members — an
            // `F(T)` of the pattern beat nothing or tied everything,
            // and `decltype(d().F(x))` through an unpinned call
            // answered nothing.
            std::vector<Declaration*> own_hits;
            class_own_member_set(class_scope, method.text, own_hits);
            const std::vector<Declaration*>* hit =
                own_hits.empty() ? nullptr : &own_hits;
            // #811 — an INHERITED member is not in the receiver class's
            // own scope, and `find_direct` never leaves it, so
            // `infer_type` used to answer NOTHING for `d.base_member`.
            // Two things then broke silently, both one phase later:
            // `auto x = d.base_member;` stayed undeduced, and the
            // lowerer's `resolve_binary_op_target` — which reads the
            // receiver's class back out of `infer_type` — could not find
            // the class, so it dropped the `operator=` dispatch on
            // `d.base_member = rhs`. The assignment then lowered to a
            // RAW `Assign` with the RHS unconverted, storing e.g. a
            // `StringConst` straight into a struct-typed field slot;
            // the next read of that field trapped at runtime with
            // "FieldAccess parent is not a struct value". Walk the
            // transitive bases the same way qualified lookup does
            // (lookup.cpp's `Derived::name` step). Strictly a fallback:
            // a name in the class's own scope hides the base's, so this
            // fires only when `find_direct` missed, and an ambiguous
            // base path keeps the old "answer nothing" behaviour.
            std::vector<Declaration*> base_hits;
            if ((!hit || hit->empty()) && cls) {
                bool base_ambiguous = false;
                collect_class_base_members(cls, method.text, base_hits,
                                           base_ambiguous);
                if (base_ambiguous) return nullptr;
                if (!base_hits.empty()) hit = &base_hits;
            }
            if (!hit || hit->empty()) return nullptr;
            // `find_direct` returns the per-name overload set in
            // declaration order. The field's Declaration can live
            // alongside Mem-init / ctor-shaped entries that share
            // the same name (e.g. `_alloc` is the name of both the
            // field and a `_alloc(a)` mem-init the parser folded as
            // a ctor-shape). Walk the set for the VarDecl /
            // FieldDecl / ParamDecl entry — that's the one with a
            // real type slot — and fall back to the first hit so
            // synthesised-type variables (structured bindings) keep
            // working.
            const Declaration* fd = nullptr;
            for (const Declaration* d : *hit) {
                if (!d || !d->ast_node) continue;
                if (d->ast_node->kind == NodeKind::VarDecl
                    || d->ast_node->kind == NodeKind::FieldDecl
                    || d->ast_node->kind == NodeKind::BitFieldDecl
                    || d->ast_node->kind == NodeKind::ParamDecl) {
                    fd = d;
                    break;
                }
            }
            if (qualified && !fd) return nullptr;
            if (field_out && fd && fd->kind == DeclKind::Variable) {
                *field_out = fd;   // #2076
            }
            // A member's type slot is written in the CLASS's own scope,
            // so a sibling class template of a namespaced container
            // comes back spelled BARE (`It<int>`, never `ns::It<int>`).
            // At a use site outside that namespace the bare name
            // resolves to nothing: the receiver of `auto it = c.begin();
            // it + 1` has no class, the member `operator+` is never
            // dispatched, and the expression lowers to a Placeholder
            // (#517). Prepend the enclosing namespace path — but only
            // when the caller really sits outside it, so the spelling
            // dump goldens pin for same-namespace code is untouched.
            auto qualify_for_caller = [&](NodePtr t) -> NodePtr {
                // #945 — the same hazard one spelling over, and the one
                // the #942 QualifiedName receiver arm made reachable: a
                // member's type slot written PARTLY qualified inside its
                // own namespace (`chrono::year year() const;` in
                // `namespace std::chrono`) is spellable there and
                // nowhere else. Copied verbatim to a caller at global
                // scope, `chrono::year` resolves to nothing, the local
                // it deduces lowers with NO IR type, and the `(int)y`
                // conversion silently disappears — the struct is
                // compared to an int as if it were one.
                //
                // Prepend only the part of the namespace path the
                // written prefix does NOT already spell: `chrono::year`
                // under `std::chrono` gets `std`, not `std::chrono`.
                const bool is_qname = t && t->kind == NodeKind::QualifiedName
                                      && t->children.size() >= 2;
                if (!t
                    || (!is_qname
                        && (t->kind != NodeKind::TemplateId
                            || t->children.empty() || !t->children[0]
                            || t->children[0]->kind != NodeKind::NameRef))) {
                    return t;
                }
                std::vector<std::string_view> ns_path;
                const Scope* ns = nullptr;
                for (const Scope* s = cls->owning_scope; s; s = s->parent) {
                    if (s->ast_node
                        && s->ast_node->kind == NodeKind::NamespaceDecl
                        && !s->ast_node->children.empty()
                        && s->ast_node->children[0]
                        && s->ast_node->children[0]->kind
                               == NodeKind::NameRef) {
                        if (!ns) ns = s;
                        ns_path.push_back(s->ast_node->children[0]->text);
                    }
                }
                if (!ns || ns_path.empty()) return t;
                // Caller already inside — the bare name resolves.
                for (const Scope* s = scope; s; s = s->parent) {
                    if (s == ns) return t;
                }
                // `ns_path` was collected innermost-first; the written
                // spelling reads outermost-first.
                std::vector<std::string_view> outer(ns_path.rbegin(),
                                                    ns_path.rend());
                auto make_path_prefix = [&](std::size_t count,
                                            const Node& src) {
                    std::vector<NodePtr> out;
                    for (std::size_t i = 0; i < count; ++i) {
                        auto nr = std::make_unique<Node>();
                        nr->kind = NodeKind::NameRef;
                        nr->text = outer[i];
                        nr->start_loc = src.start_loc;
                        nr->end_loc = src.end_loc;
                        out.push_back(std::move(nr));
                    }
                    return out;
                };
                if (is_qname) {
                    // Components before the leaf are what the type
                    // already spells. Find where that prefix sits in the
                    // namespace path and prepend only what precedes it;
                    // a prefix that is not a suffix of the path is
                    // something else entirely and is left alone.
                    std::vector<std::string_view> written;
                    for (std::size_t i = 0; i + 1 < t->children.size(); ++i) {
                        if (!t->children[i]
                            || t->children[i]->kind != NodeKind::NameRef) {
                            return t;
                        }
                        written.push_back(t->children[i]->text);
                    }
                    if (written.empty() || written.size() >= outer.size()) {
                        return t;
                    }
                    const std::size_t start = outer.size() - written.size();
                    for (std::size_t i = 0; i < written.size(); ++i) {
                        if (outer[start + i] != written[i]) return t;
                    }
                    auto prefix = make_path_prefix(start, *t);
                    if (prefix.empty()) return t;
                    for (auto& c : t->children) prefix.push_back(std::move(c));
                    t->children = std::move(prefix);
                    return t;
                }
                // Only qualify a name the namespace actually declares.
                const auto* nh = ns->find_direct(t->children[0]->text);
                if (!nh || nh->empty()) return t;
                auto qn = std::make_unique<Node>();
                qn->kind = NodeKind::QualifiedName;
                qn->start_loc = t->start_loc;
                qn->end_loc = t->end_loc;
                for (auto& part : make_path_prefix(outer.size(), *t)) {
                    qn->children.push_back(std::move(part));
                }
                qn->children.push_back(std::move(t->children[0]));
                t->children[0] = std::move(qn);
                return t;
            };
            // Member method (FuncDef / FuncDecl) — return type lives at
            // children[0]. Required for `o.make` where `make` is a
            // method of a class template instance and the method's
            // NameRef has no `resolved_decl` set (no phase-1 pin); the
            // unqualified-method-call path above won't fire, leaving the
            // FuncDef-shaped Declaration to surface here. CB-75.
            //
            // Overload-set picker (no call-arg context available
            // here):
            //   * drop function-template Decls (`is_template`) —
            //     their primary signature has a dependent return
            //     type the caller can't lower.
            //   * dispatch on receiver cv-qualification: a const-
            //     qualified receiver picks the const-qualified
            //     method overload; a non-const receiver picks the
            //     non-const one. Matches `begin() noexcept` vs
            //     `begin() const noexcept` on the typical
            //     `auto b = v.begin()` shape.
            //   * if still ambiguous, bail — the caller's
            //     CallExpr-with-resolved_decl branch will run after
            //     a later resolve_overloads pass pins the site.
            if (!fd) {
                // Receiver const-ness — re-walk `recv` (we already
                // peeled to `base`, but the const qualifier is
                // recorded on the outer QualifiedType wrapper).
                bool recv_is_const = false;
                {
                    const Node* probe = recv.get();
                    while (probe) {
                        if (probe->kind == NodeKind::QualifiedType
                            && probe->keyword_id == KeywordId::Const) {
                            recv_is_const = true;
                            break;
                        }
                        if (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::PointerType) {
                            if (probe->children.empty()) break;
                            probe = probe->children[0].get();
                            continue;
                        }
                        break;
                    }
                }
                // The type of `a.m` does not carry the cv of `a`.
                if (!recv_is_const && hit->size() > 1)
                    recv_is_const = member_object_is_const(expr, scope, st);
                const Declaration* matching_cv = nullptr;
                const Declaration* any_concrete = nullptr;
                int n_concrete = 0;
                for (const Declaration* d : *hit) {
                    if (!d || !d->ast_node) continue;
                    if (d->is_template) continue;
                    // A specialization that another call made is chosen through its template.
                    if (d->is_specialization && d->specialization_of
                        && std::find(hit->begin(), hit->end(), d->specialization_of) != hit->end()) continue;
                    if (d->ast_node->kind != NodeKind::FuncDef
                        && d->ast_node->kind != NodeKind::FuncDecl) {
                        continue;
                    }
                    ++n_concrete;
                    if (!any_concrete) any_concrete = d;
                    if (d->is_const_method == recv_is_const
                        && !matching_cv) {
                        matching_cv = d;
                    }
                }
                // #2031 — the FIRST same-cv overload is a guess the
                // call's arguments decide. When this access is a call's
                // callee, rank the class's WHOLE same-name set — member
                // templates included, the set `resolve_member_call`
                // ranks — through the one ranker. A concrete winner, or
                // a template whose declared return type does not depend
                // on the deduction, replaces the guess; a template
                // winner whose return type names its parameters answers
                // that type with the ranker's deduced bindings
                // substituted, and one that still needs a deduction
                // (`auto`, `decltype`, a pack) answers NOTHING here —
                // the guess is known wrong; the call's own pin answers
                // after `resolve_overloads`. No single best (an untyped
                // argument, a tie) keeps the guess.
                if (call_args) {
                    // w118 r4 — the synthesised operator member call
                    // (`t_operator_member_call`) ranks a lone member
                    // too, and a non-viable set answers nothing. A lone
                    // member template is no guess: it is ranked as well.
                    const bool operator_call =
                        t_operator_member_call
                        && t_operator_member_call == call_args;
                    UnevaluatedPick up = pick_unevaluated_among(
                        *hit, expr, recv_is_const, *call_args, st, scope,
                        operator_call || n_concrete == 0 ? 1 : 2);
                    if (operator_call && !up.decl) return nullptr;
                    // An argument without a type yet (`p.y(mk(1))` while the call `mk(1)` has no
                    // pin) decides between members of different types: a later pass knows it.
                    if (!up.decl && member_types_differ(*hit)
                        && std::any_of(call_args->children.begin(), call_args->children.end(),
                                       [&](const NodePtr& a) {
                                           const NodePtr t = a ? infer_type(*a, st, scope, registry) : nullptr;
                                           return a && (!t || type_contains_auto_anchor(*t));
                                       }))
                        return nullptr;
                    if (up.decl) {
                        if (up.owned_return) {
                            return std::move(up.owned_return);
                        }
                        if (up.is_template && !up.return_type) {
                            return nullptr;
                        }
                        matching_cv = up.decl;
                    }
                }
                const Declaration* picked_fn =
                    matching_cv ? matching_cv
                                : (n_concrete == 1 ? any_concrete : nullptr);
                if (picked_fn && !picked_fn->ast_node->children.empty()) {
                    NodePtr ret = deep_copy(*picked_fn->ast_node->children[0]);
                    // #3025 — a declared return type `decltype(e)`
                    // denotes the type of `e` ([dcl.type.decltype]/1).
                    // The picked member is the receiver's own declaration
                    // (an instance's, re-resolved in its scopes), so its
                    // slot is answered as the pinned-call block answers a
                    // non-template callee's (c6f4) — from the member's
                    // class scope, where an operator in `e` the resolver
                    // has not pinned yet still finds its candidates.
                    // Handed back verbatim, the member call synthesised
                    // for an UNPINNED operator (`unevaluated_member_
                    // operator_type`) typed `V<W>{} + V<W>{}` as the
                    // opaque `decltype(dv<const W&>() + …)`, and
                    // `is_same<…, int>` committed false. A slot already
                    // being answered (the authority's #2868 guard
                    // answers null) or an answer with an open slot keeps
                    // the spelling.
                    if (ret && ret->kind == NodeKind::DecltypeExpr
                        && !picked_fn->is_template) {
                        if (NodePtr denoted = infer_decltype_type(
                                *picked_fn->ast_node->children[0], st,
                                picked_fn->owning_scope, registry)) {
                            std::function<bool(const Node&)> open_slot =
                                [&](const Node& t) -> bool {
                                    if (t.is_dependent
                                        || t.kind == NodeKind::DecltypeExpr) {
                                        return true;
                                    }
                                    if (t.kind == NodeKind::BuiltinType
                                        && t.keyword_id == KeywordId::Auto) {
                                        return true;
                                    }
                                    for (const auto& c : t.children) {
                                        if (c && open_slot(*c)) return true;
                                    }
                                    return false;
                                };
                            if (!open_slot(*denoted)) return denoted;
                        }
                    }
                    // A method whose return slot is a class-scope
                    // ALIAS (`using iterator = It<T>;` → `iterator
                    // begin()`) hands the caller the alias NAME. The
                    // name is correct but opaque: overload resolution
                    // spells a receiver's class by that name and finds
                    // no class `iterator`, so `auto it = c.begin();
                    // it + 1` never dispatches the member `operator+`
                    // and lowers to a Placeholder (#517 item 2).
                    // Splice the alias's TARGET — read out of the
                    // INSTANCE's own scope, so it is the substituted
                    // `It<int>` — in its place. Restricted to
                    // TemplateId targets: the class-shaped case is the
                    // one that needs a spellable name, and leaving
                    // scalar aliases (`size_type`) alone keeps their
                    // spelling stable.
                    //
                    // #935 — chase the alias CHAIN, not one hop of
                    // it. `using const_iterator = iterator;` on top
                    // of `using iterator = __umap_iterator<Key, T>;`
                    // is two hops, and the bare-NameRef rule below
                    // stopped on the first: `const_iterator` was
                    // left in place, so every `auto it =
                    // const_map.find(k)` stayed undeduced and its
                    // template-deduced consumers lowered to a
                    // Placeholder. Walk WITHOUT committing and adopt
                    // only a target the splice rule actually accepts,
                    // so a chain that ends in a spelling-stable bare
                    // name (`using value_type = T;`) keeps the name
                    // it had rather than an intermediate alias's.
                    ret = splice_member_alias_return(std::move(ret),
                                                     class_scope);
                    // CB-203: if the picked method's return-type slot
                    // is a bare NameRef referring to a nested type of
                    // the class template (its `resolved_decl` lives in
                    // a Class scope different from the instance's),
                    // repoint it to the same-named member in the
                    // INSTANCE'S class_scope so downstream
                    // `class_ast_to_ir_` finds the per-instance class.
                    // CB-205: skip the repoint when the leaf maps to a
                    // member-typedef / using-alias rather than a
                    // nested CLASS — for an alias the resolved Decl
                    // chases to the same underlying type either way,
                    // while repointing it can collide with an
                    // identically-named nested class in the
                    // *caller's* enclosing scope (e.g. `iterator`
                    // shadows when the call site lives inside a
                    // class with its own nested `iterator`).
                    auto leaf_is_class = [](const Declaration* d) {
                        return d && d->ast_node
                            && d->ast_node->kind == NodeKind::ClassDecl;
                    };
                    if (ret && ret->kind == NodeKind::NameRef
                        && ret->resolved_decl
                        && leaf_is_class(ret->resolved_decl)
                        && ret->resolved_decl->owning_scope
                        && ret->resolved_decl->owning_scope->kind
                                == ScopeKind::Class
                        && ret->resolved_decl->owning_scope
                                != class_scope) {
                        const auto* mhit =
                            class_scope->find_direct(ret->text);
                        if (mhit) {
                            for (Declaration* md : *mhit) {
                                if (!md
                                    || (md->kind != DeclKind::Type
                                        && md->kind != DeclKind::TypeAlias)) {
                                    continue;
                                }
                                ret->resolved_decl = md;
                                break;
                            }
                        }
                    }
                    return qualify_for_caller(std::move(ret));
                }
                // For multiple concrete overloads with no cv-match,
                // fall through — resolved_decl path will run after
                // resolve_overloads pins the call site.
            }
            if (!fd) fd = hit->front();
            if (const Node* t = type_slot_of(*fd)) {
                NodePtr ret = deep_copy(*t);
                name_types_of_decltypes(ret, *fd, st, scope, registry);
                drop_cv_over_reference(ret, *fd, st, scope, registry);
                // CB-205: same gate as the picked_fn path — only
                // repoint when the original Decl is a nested CLASS,
                // not an alias.
                auto leaf_is_class_fd = [](const Declaration* d) {
                    return d && d->ast_node
                        && d->ast_node->kind == NodeKind::ClassDecl;
                };
                if (ret && ret->kind == NodeKind::NameRef
                    && ret->resolved_decl
                    && leaf_is_class_fd(ret->resolved_decl)
                    && ret->resolved_decl->owning_scope
                    && ret->resolved_decl->owning_scope->kind
                            == ScopeKind::Class
                    && ret->resolved_decl->owning_scope != class_scope) {
                    const auto* mhit =
                        class_scope->find_direct(ret->text);
                    if (mhit) {
                        for (Declaration* md : *mhit) {
                            if (!md
                                || (md->kind != DeclKind::Type
                                    && md->kind != DeclKind::TypeAlias)) {
                                continue;
                            }
                            ret->resolved_decl = md;
                            break;
                        }
                    }
                }
                ret = qualify_for_caller(std::move(ret));
                // #3031 — `s.m` of a `static constexpr` member is const.
                qualify_constexpr_object(ret, *fd, st, scope, registry);
                return ret;
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}


// time7 — see `OperandTypeMemoScope` in deduce.h.
namespace {
struct OperandTypeMemoEntry {
    std::uint64_t serial;
    const Scope* scope;
    const InstanceRegistry* registry;
    NodePtr type;  // null = a remembered "uninferable"
};
struct OperandTypeMemo {
    const Node* site = nullptr;
    std::uint64_t site_serial = 0;
    OperandTypeMemo* prev = nullptr;
    std::uint64_t gen = 0;
    std::vector<OperandTypeMemoEntry> entries;
};
thread_local OperandTypeMemo* t_operand_type_memo = nullptr;

bool operand_type_memo_verify() {
    static const bool v = [] {
        const char* e = std::getenv("CPPLET_INFER_MEMO_VERIFY");
        return e && *e == '1';
    }();
    return v;
}

// Two inferred types are the same answer: the same printed tree and the
// same pins at every node.
bool same_inferred_tree(const Node& a, const Node& b) {
    if (a.resolved_decl != b.resolved_decl
        || a.children.size() != b.children.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node* x = a.children[i].get();
        const Node* y = b.children[i].get();
        if (!x || !y) {
            if (x != y) return false;
            continue;
        }
        if (!same_inferred_tree(*x, *y)) return false;
    }
    return true;
}

bool same_inferred_type(const Node* a, const Node* b) {
    if (!a || !b) return a == b;
    std::ostringstream sa, sb;
    print_ast(*a, sa);
    print_ast(*b, sb);
    return sa.str() == sb.str() && same_inferred_tree(*a, *b);
}
}  // namespace

OperandTypeMemoScope::OperandTypeMemoScope(const Node& site) {
    OperandTypeMemo* cur = t_operand_type_memo;
    if (cur && cur->site == &site && cur->site_serial == site.serial) {
        return;  // the same operator site: share its memo
    }
    auto* m = new OperandTypeMemo();
    m->site = &site;
    m->site_serial = site.serial;
    m->prev = cur;
    t_operand_type_memo = m;
    owner_ = true;
}

OperandTypeMemoScope::~OperandTypeMemoScope() {
    if (!owner_) return;
    OperandTypeMemo* m = t_operand_type_memo;
    t_operand_type_memo = m->prev;
    delete m;
}

OperandTypeMemoSuspend::OperandTypeMemoSuspend()
    : prev_(t_operand_type_memo) {
    t_operand_type_memo = nullptr;
}

OperandTypeMemoSuspend::~OperandTypeMemoSuspend() {
    t_operand_type_memo = static_cast<OperandTypeMemo*>(prev_);
}

void operand_type_memo_invalidate() {
    if (OperandTypeMemo* m = t_operand_type_memo) {
        m->entries.clear();
        ++m->gen;
    }
}

namespace {

// Wave d10 — the type a member alias of a class-template SPECIALIZATION
// denotes when its target is a `decltype` (`template<class T, class U =
// T> struct compare_three_way_result { using type = decltype(declval<T>()
// <=> declval<U>()); };`), for an operand spelled `Head<Args>::member`
// or through an alias template naming one (`compare_three_way_result_t<
// B>`). The reducers answer such a spelling from the PRIMARY's body
// (`reduce_member_alias_for_key`, which needs no instance — keys may not
// depend on one): the substituted `decltype` keeps none of its operand's
// function pins (C-2, substitute.cpp), and its `<=>` over a class is an
// operator the unevaluated ranker deliberately leaves to the resolver
// (`unevaluated_member_operator_type` declines `<=>`). The INSTANCE
// `Head<Args>` holds the same alias re-resolved in its own scopes, so
// its target is answered here, as a non-template callee's `decltype`
// return is (`infer_decltype_type`, scope-less, from its pins). The key
// reducers are untouched; an inferred type answered here may still reach
// a key as the type it denotes. Null when the shape does not apply or
// the answer still has an open slot.
NodePtr instance_member_alias_decltype(const Node& t, SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry,
                                       int depth) {
    if (depth > 4) return nullptr;
    if (t.kind == NodeKind::TemplateId) {
        // An alias template: substitute its target once, with the
        // written arguments completed by the template's defaults.
        if (t.children.size() < 2 || !t.children[0] || !t.children[1])
            return nullptr;
        const Node& head = *t.children[0];
        const Declaration* ad = head.resolved_decl;
        if (!ad && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            ad = head.children.back()->resolved_decl;
        }
        if (!ad
            || (ad->kind != DeclKind::Type && ad->kind != DeclKind::TypeAlias)
            || !ad->ast_node
            || ad->ast_node->kind != NodeKind::UsingAliasDecl
            || ad->ast_node->children.size() < 2
            || !ad->ast_node->children[1] || !ad->template_decl_node
            || ad->template_decl_node->children.empty()
            || !ad->template_decl_node->children[0]) {
            return nullptr;
        }
        NodePtr full = complete_defaulted_template_args(t, st.target_info());
        const Node& tid = full ? *full : t;
        if (tid.children.size() < 2 || !tid.children[1]) return nullptr;
        const Node& params = *ad->template_decl_node->children[0];
        const Node& args = *tid.children[1];
        if (params.children.size() != args.children.size()) return nullptr;
        SubstitutionMap mapping;
        for (std::size_t k = 0; k < params.children.size(); ++k) {
            const Node* p = params.children[k].get();
            if (!p || p->kind != NodeKind::TemplateTypeParam || p->is_pack
                || p->children.empty() || !p->children[0]
                || p->children[0]->kind != NodeKind::NameRef
                || !args.children[k] || c6f4b_any_dependent(*args.children[k])) {
                return nullptr;
            }
            mapping[p->children[0]->text] = args.children[k].get();
        }
        SubstitutionResult sr = substitute(*ad->ast_node->children[1], mapping,
                                           SubstitutionPackMap{},
                                           st.target_info());
        if (!sr.ok || !sr.tree) return nullptr;
        return instance_member_alias_decltype(*sr.tree, st, scope, registry,
                                              depth + 1);
    }
    if (t.kind != NodeKind::QualifiedName || t.children.size() < 2) {
        return nullptr;
    }
    const Node* member = t.children.back().get();
    if (!member || member->kind != NodeKind::NameRef) return nullptr;
    bool has_template_id = false;
    for (std::size_t k = 0; k + 1 < t.children.size(); ++k) {
        if (t.children[k] && t.children[k]->kind == NodeKind::TemplateId) {
            has_template_id = true;
        }
    }
    if (!has_template_id || c6f4b_any_dependent(t)) return nullptr;
    NodePtr head_holder;
    const Node* head = t.children[0].get();
    if (t.children.size() > 2) {
        head_holder = deep_copy(t);
        head_holder->children.pop_back();
        head_holder->resolved_decl = nullptr;
        head = head_holder.get();
    }
    if (!head) return nullptr;
    const Declaration* cls =
        resolve_class_decl_for_type(head, st, scope, registry);
    if (!cls || cls->is_template || cls->is_dependent) return nullptr;
    const Scope* body = class_member_scope(cls);
    const auto* hit = body ? body->find_direct(member->text) : nullptr;
    if (!hit || hit->size() != 1 || !(*hit)[0]) return nullptr;
    const Declaration* alias = (*hit)[0];
    if ((alias->kind != DeclKind::Type && alias->kind != DeclKind::TypeAlias)
        || !alias->ast_node || alias->is_dependent) {
        return nullptr;
    }
    const Node* target = nullptr;
    if (alias->ast_node->kind == NodeKind::UsingAliasDecl
        && alias->ast_node->children.size() >= 2) {
        target = alias->ast_node->children[1].get();
    } else if (alias->ast_node->kind == NodeKind::TypedefDecl
               && !alias->ast_node->children.empty()) {
        target = alias->ast_node->children[0].get();
    }
    if (!target || target->kind != NodeKind::DecltypeExpr) return nullptr;
    NodePtr denoted = infer_decltype_type(*target, st, nullptr, registry);
    if (!denoted || c6f4b_any_dependent(*denoted)
        || type_contains_auto_anchor(*denoted)) {
        return nullptr;
    }
    std::function<bool(const Node&)> has_decltype = [&](const Node& n) {
        if (n.kind == NodeKind::DecltypeExpr) return true;
        for (const auto& c : n.children) {
            if (c && has_decltype(*c)) return true;
        }
        return false;
    };
    if (has_decltype(*denoted)) return nullptr;
    return denoted;
}

// The operand type `t` with its leaf (under reference / cv / pointer)
// answered by `instance_member_alias_decltype`, or null.
NodePtr answer_instance_member_alias_leaf(const Node& t, SymbolTable& st,
                                          const Scope* scope,
                                          const InstanceRegistry* registry) {
    const Node* leaf = &t;
    for (int peel = 0; peel < 8; ++peel) {
        if ((leaf->kind != NodeKind::ReferenceType
             && leaf->kind != NodeKind::QualifiedType
             && leaf->kind != NodeKind::PointerType)
            || leaf->children.empty() || !leaf->children[0]) {
            break;
        }
        leaf = leaf->children[0].get();
    }
    if (leaf->kind != NodeKind::QualifiedName
        && leaf->kind != NodeKind::TemplateId) {
        return nullptr;
    }
    NodePtr answer =
        instance_member_alias_decltype(*leaf, st, scope, registry, 0);
    if (!answer) return nullptr;
    if (leaf == &t) return answer;
    // Under a wrapper, a reference answer would need collapsing
    // ([dcl.ref]/6); left to the spelling.
    if (answer->kind == NodeKind::ReferenceType) return nullptr;
    NodePtr out = deep_copy(t);
    Node* slot = out.get();
    while (slot->children[0].get() != nullptr
           && (slot->children[0]->kind == NodeKind::ReferenceType
               || slot->children[0]->kind == NodeKind::QualifiedType
               || slot->children[0]->kind == NodeKind::PointerType)) {
        slot = slot->children[0].get();
    }
    answer->start_loc = slot->children[0]->start_loc;
    answer->end_loc = slot->children[0]->end_loc;
    slot->children[0] = std::move(answer);
    return out;
}

// An operand whose type is a `decltype` — written as the variable's
// declared type (`decltype(q::S{}) b;`), or reached through plain
// aliases (`using V1 = decltype(std::string{}); V1 a;`), a member alias
// or an alias template's reduction — has the type that `decltype`
// denotes ([dcl.type.decltype]/1). Left as the specifier, the operator
// site read it as no class: `a != "x"` lost `std::operator!=` and
// lowered to a built-in compare (silently true; a trap for a user
// struct), while the lowering — which does evaluate the specifier —
// gave `a` its class type. Every `decltype` reached is answered —
// through reference / cv wrappers, through aliases whose targets carry
// their own wrappers (`using CDM = const DM;`), and again inside an
// answer (`decltype(cd)` for `const DM cd;` answers `const DM`, whose
// `DM` is itself a `decltype`) — each read in the scope of the alias
// that names it (its operand was written there), the wrappers kept: cv
// over a reference answer is dropped ([dcl.ref]/1) and a reference to
// a reference collapses ([dcl.ref]/6). Null when no `decltype` is
// reached or one has no concrete answer: the caller keeps its type.
NodePtr answer_operand_decltype_leaf(const Node& t, SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry,
                                     int depth) {
    if (depth > 16) return nullptr;
    if (t.kind == NodeKind::ReferenceType || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType || t.kind == NodeKind::ArrayType) {
        if (t.children.empty() || !t.children[0]) return nullptr;
        NodePtr inner = answer_operand_decltype_leaf(*t.children[0], st,
                                                     scope, registry,
                                                     depth + 1);
        if (!inner) return nullptr;
        if (inner->kind == NodeKind::ReferenceType) {
            if (t.kind == NodeKind::QualifiedType) return inner;
            if (t.kind != NodeKind::ReferenceType) return nullptr;
            const bool rvalue = t.punct_id == PunctuatorId::LogicalAnd
                                && inner->punct_id == PunctuatorId::LogicalAnd;
            inner->punct_id = rvalue ? PunctuatorId::LogicalAnd
                                     : PunctuatorId::Amp;
            return inner;
        }
        NodePtr out = deep_copy(t);
        inner->start_loc = out->children[0]->start_loc;
        inner->end_loc = out->children[0]->end_loc;
        out->children[0] = std::move(inner);
        return out;
    }
    if (t.kind == NodeKind::DecltypeExpr) {
        if (t.is_dependent || tree_has_dependent_name_ref(t)) return nullptr;
        NodePtr answer = infer_decltype_type(t, st, scope, registry);
        if (!answer || answer->kind == NodeKind::DecltypeExpr
            || type_contains_auto_anchor(*answer)
            || tree_has_dependent_name_ref(*answer)) {
            return nullptr;
        }
        if (NodePtr again = answer_operand_decltype_leaf(*answer, st, scope,
                                                         registry,
                                                         depth + 1)) {
            return again;
        }
        return answer;
    }
    if (t.kind == NodeKind::NameRef || t.kind == NodeKind::QualifiedName) {
        const Declaration* d = t.resolved_decl;
        if (!d && t.kind == NodeKind::QualifiedName && !t.children.empty()
            && t.children.back()) {
            d = t.children.back()->resolved_decl;
        }
        if (!d || !d->ast_node) return nullptr;
        const Node* tgt = ast_helpers::alias_target_of(*d->ast_node);
        if (!tgt) return nullptr;
        return answer_operand_decltype_leaf(
            *tgt, st, d->owning_scope ? d->owning_scope : scope, registry,
            depth + 1);
    }
    return nullptr;
}

NodePtr infer_operand_type_core(const Node& expr,
                                SymbolTable& st,
                                const Scope* scope,
                                const InstanceRegistry* registry);

}  // namespace

NodePtr infer_operand_type(const Node& expr,
                           SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry) {
    NodePtr t = infer_operand_type_core(expr, st, scope, registry);
    if (!t) return t;
    if (NodePtr answered = answer_operand_decltype_leaf(*t, st, scope,
                                                        registry)) {
        return answered;
    }
    return t;
}

namespace {

NodePtr infer_operand_type_core(const Node& expr,
                                SymbolTable& st,
                                const Scope* scope,
                                const InstanceRegistry* registry) {
    NodePtr t = infer_type(expr, st, scope, registry);
    if (!t) return t;
    // #2586 / #2593 — an OPERAND's type is the expression's: a class
    // member access (`cs.n`, `r.buf`, `p->buf`, a bare member name in a
    // const member function) carries its object's cv ([expr.ref]/6.2),
    // which `infer_type` — the DECLARED type, what an unparenthesised
    // `decltype` needs — leaves off. `h(cs.n)` picked `h(int&)` over
    // `h(const int&)`, `g(cs.buf)` `g(char*)` over `g(const char*)`.
    t = qualify_member_expression_type(
        std::move(t), expr,
        DecltypeCategoryContext{&st, scope, registry});
    if (!t) return t;
    if (operand_type_spells_alias_template(*t)
        || operand_leaf_spells_template_id_member(*t)) {
        if (NodePtr answered =
                answer_instance_member_alias_leaf(*t, st, scope, registry)) {
            return answered;
        }
    }
    if (operand_type_spells_alias_template(*t)) {
        reduce_inferred_operand_type(t, st);
        return t;
    }
    // w118 r3 (#2136) — a member alias of a template-id that IS the
    // operand's type (its leaf, under reference / cv / pointer) is
    // answered by the type it names ([dcl.typedef]/2) when that type is
    // FUNDAMENTAL or a name PINNED to its declaration: `fun(dv<T>())`
    // with `dv<long>()` pinned is typed by the substituted
    // `arr<long>::type` = `long&&` (`S2&&` for a class `S2`) — left
    // opaque, `fun(char)` won by source order and `at<X, …>` recursed
    // forever (#2136's hang). Everything else keeps the written
    // spelling (the doc above, deduce.h): a member alias NESTED in a
    // template argument (`std::move_iterator<std::vector<int>::
    // iterator>`) or one whose reduction is a fresh, unpinned class
    // TEMPLATE-ID (`std::vector<int>::reverse_iterator` →
    // `reverse_iterator<…>`). Pinned template heads are now accepted:
    // the class reader follows their declaring namespace and deduction
    // compares their primary declarations. Unpinned heads would have
    // to re-find by spelling — round 2 reduced every `Head<Args>::
    // member` here and every `<=>` / `==` over those lost its candidate
    // (tests/std/iterator/move_iterator_spaceship).
    if (operand_leaf_spells_template_id_member(*t)) {
        NodePtr r = deep_copy(*t);
        reduce_inferred_operand_type(r, st);
        const Node* leaf = r.get();
        for (int peel = 0; leaf && peel < 8; ++peel) {
            if (leaf->kind != NodeKind::ReferenceType
                && leaf->kind != NodeKind::QualifiedType
                && leaf->kind != NodeKind::PointerType) {
                break;
            }
            leaf = leaf->children.empty() ? nullptr : leaf->children[0].get();
        }
        if (!leaf) return t;
        if (leaf->kind == NodeKind::BuiltinType) return r;
        // A template-id whose head retains its declaration is equally
        // resolvable: the class reader retries its owning namespace.
        // Keep an unpinned reduction opaque, as before.
        if (leaf->kind == NodeKind::TemplateId && !leaf->children.empty()
            && leaf->children[0] && class_template_primary(*leaf->children[0]))
            return r;
        if (leaf->kind == NodeKind::NameRef
            || leaf->kind == NodeKind::QualifiedName) {
            const Declaration* d = leaf->resolved_decl;
            if (!d && leaf->kind == NodeKind::QualifiedName
                && !leaf->children.empty() && leaf->children.back()) {
                d = leaf->children.back()->resolved_decl;
            }
            if (d && d->kind == DeclKind::Type) return r;
        }
    }
    return t;
}

}  // namespace

const Node* infer_type_memo(const Node& expr, SymbolTable& st,
                            const Scope* scope,
                            const InstanceRegistry* registry,
                            NodePtr& hold) {
    OperandTypeMemo* m = t_operand_type_memo;
    if (!m || !canonical::spell_state_quiescent()) {
        hold = infer_operand_type(expr, st, scope, registry);
        return hold.get();
    }
    // An index loop, not a range-for: under VERIFY the recompute below can
    // recurse into this memo (a CallExpr arm → associated_entities →
    // infer_type_memo) and push_back into `m->entries`, which would leave a
    // range-for's reference dangling on reallocation (time7 review, N2).
    for (std::size_t i = 0; i < m->entries.size(); ++i) {
        const OperandTypeMemoEntry& e = m->entries[i];
        if (e.serial != expr.serial || e.scope != scope
            || e.registry != registry) {
            continue;
        }
        if (operand_type_memo_verify()) {
            const Node* const remembered = m->entries[i].type.get();
            NodePtr again = infer_operand_type(expr, st, scope, registry);
            if (!same_inferred_type(again.get(), remembered)) {
                std::fprintf(stderr,
                             "internal error: time7 operand-type memo "
                             "disagrees on node serial %llu at %zu:%zu\n",
                             static_cast<unsigned long long>(expr.serial),
                             static_cast<std::size_t>(expr.start_loc.line),
                             static_cast<std::size_t>(
                                 expr.start_loc.column));
                std::abort();
            }
            return m->entries[i].type.get();
        }
        return e.type.get();
    }
    const std::uint64_t events = canonical::spell_event_count();
    const std::uint64_t gen = m->gen;
    NodePtr t = infer_operand_type(expr, st, scope, registry);
    // An answer whose computation did something observable, or that
    // invalidated the memo underneath us, is not remembered.
    if (canonical::spell_event_count() != events
        || t_operand_type_memo != m || m->gen != gen) {
        hold = std::move(t);
        return hold.get();
    }
    const Node* p = t.get();
    m->entries.push_back({expr.serial, scope, registry, std::move(t)});
    return p;
}

// c6-r2 (#1657) — see deduce.h. The innermost template-parameter list
// whose template-template parameters the ttp arm of `deduce_pattern`
// checks an argument template against.
namespace {
thread_local const Node* t_ttp_param_list = nullptr;
// The packs a call gives elements of explicitly, `f<int>(…)`; null outside
// the deduction of a call. A pack deduced follows its explicit elements.
thread_local const SubstitutionPackMap* t_explicit_packs = nullptr;
struct ExplicitPacksScope {
    const SubstitutionPackMap* prev;
    explicit ExplicitPacksScope(const SubstitutionPackMap* packs) : prev(t_explicit_packs) {
        t_explicit_packs = packs;
    }
    ~ExplicitPacksScope() { t_explicit_packs = prev; }
    ExplicitPacksScope(const ExplicitPacksScope&) = delete;
    ExplicitPacksScope& operator=(const ExplicitPacksScope&) = delete;
};

// `elements` are what one argument deduces for the pack `name`; another one
// that did has the same ([temp.deduct.type]/2): `R(P<A*...>, A...)`.
bool bind_deduced_pack(SubstitutionPackMap& packs, std::string_view name,
                       const std::vector<const Node*>& elements, bool in_call,
                       const target::TargetInfo& ti) {
    const std::vector<const Node*>* given = nullptr;   // the explicit elements
    if (in_call && t_explicit_packs) {
        const auto e = t_explicit_packs->find(name);
        if (e != t_explicit_packs->end()) given = &e->second;
    }
    const std::size_t first = given ? given->size() : 0;
    const auto [it, fresh] = packs.emplace(name, elements);
    if (fresh) return true;
    std::vector<const Node*>& bound = it->second;
    if (given && bound.size() == first) {
        bound.insert(bound.end(), elements.begin(), elements.end());
        return true;
    }
    if (bound.size() != first + elements.size()) return false;
    for (std::size_t j = 0; j < elements.size(); ++j) {
        const Node* had = bound[first + j];
        if (!had || !elements[j] || !same_deduction(name, *had, *elements[j], ti)) return false;
    }
    return true;
}
thread_local SymbolTable* t_ttp_symbols = nullptr;
}  // namespace

bool same_deduction(std::string_view name, const Node& a, const Node& b,
                    const target::TargetInfo& ti) {
    if (types_equal_with_identity(a, b, ti) || same_canonical_type(a, b, ti)) return true;
    if (t_ttp_param_list)
        for (const auto& p : t_ttp_param_list->children)
            if (p && ast_helpers::template_param_name(*p) == name)
                return canonical::same_nttp_argument(a, b, *p, ti);
    return false;
}

TtpParamListScope::TtpParamListScope(const Node* template_param_list, SymbolTable* symbols)
    : prev_(t_ttp_param_list), prev_symbols_(t_ttp_symbols) {
    t_ttp_param_list = template_param_list;
    t_ttp_symbols = symbols;
}

TtpParamListScope::~TtpParamListScope() {
    t_ttp_param_list = prev_;
    t_ttp_symbols = prev_symbols_;
}

namespace {

// What `match_nttp_slot_type` compares: `NttpLiteralType` with the types a
// literal of it cannot have.
constexpr int kNttpFloating = 5;   // detail: FloatKind
constexpr int kNttpPointer = 6;    // detail: the form alone, see below
constexpr int kNttpNullptr = 7;

std::optional<semantics::NttpLiteralType> nttp_type_class(const Node& type,
                                                          const target::TargetInfo& ti) {
    if (const auto k = canonical::integral_type_of_binding(&type, ti))
        return semantics::NttpLiteralType{3, static_cast<std::uint32_t>(*k)};
    if (const Declaration* e = canonical::enumeration_of_binding(&type, ti))
        return semantics::NttpLiteralType{4, 0, e};
    const Node* t = ast_helpers::peel_cv(&type);
    if (!t) return std::nullopt;
    if ((t->kind == NodeKind::PointerType || t->kind == NodeKind::MemberPointerType)
        && !t->children.empty()) {
        const Node* to = t->children[0].get();
        const bool member = t->kind == NodeKind::MemberPointerType;
        const bool function = to && to->kind == NodeKind::FunctionType;
        return semantics::NttpLiteralType{kNttpPointer,
                                          (member ? 2u : 0u) + (function ? 1u : 0u)};
    }
    if (t->kind == NodeKind::BuiltinType) {
        if (const auto k = semantics::float_kind_of(*t, ti))
            return semantics::NttpLiteralType{kNttpFloating, static_cast<std::uint32_t>(*k)};
    }
    return std::nullopt;
}

// The type `auto` is deduced as from the template argument `arg`
// ([dcl.type.auto.deduct]); null when it is not certain.
NodePtr placeholder_nttp_type(const Node& arg, const target::TargetInfo& ti) {
    if (arg.kind == NodeKind::FloatLit) {
        const auto k = semantics::floating_literal_kind_of(arg, ti);
        return k ? semantics::float_kind_type_node(*k, arg) : nullptr;
    }
    if (const auto t = semantics::nttp_literal_type(arg, ti)) {
        if (t->category == 3) {
            return semantics::int_kind_type_node(static_cast<target::IntKind>(t->detail), arg);
        }
        if (t->category == 4 && t->enumeration) {
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = t->enumeration->name;
            name->resolved_decl = t->enumeration;
            name->start_loc = arg.start_loc;
            name->end_loc = arg.end_loc;
            return name;
        }
        return nullptr;
    }
    const bool address = arg.kind == NodeKind::UnaryOp && arg.punct_id == PunctuatorId::Amp;
    if (!t_ttp_symbols || (!address && arg.kind != NodeKind::NameRef
                           && arg.kind != NodeKind::QualifiedName)) {
        return nullptr;
    }
    NodePtr t = infer_operand_type(arg, *t_ttp_symbols, nullptr);
    if (t && t->kind == NodeKind::FunctionType) {
        auto pointer = std::make_unique<Node>();
        pointer->kind = NodeKind::PointerType;
        pointer->start_loc = arg.start_loc;
        pointer->end_loc = arg.end_loc;
        pointer->children.push_back(std::move(t));
        t = std::move(pointer);
    }
    return t;
}

// Are `a` and `b`, the types of a non-type parameter and of its argument, provably two
// types? Read level by level through pointers, member pointers, references, functions and
// aliases down to arithmetic types and classes; anything else proves nothing.
bool provably_two_types(const Node& a, const Node& b, const target::TargetInfo& ti, bool top = true, int depth = 0) {
    if (depth > 16 || !t_ttp_symbols) return false;
    const auto reach = [&](const Node& t, unsigned& cv) -> const Node* {
        const Node* n = &t;
        for (int hop = 0; n && hop < 16; ++hop) {
            if (n->kind == NodeKind::QualifiedType && !n->children.empty()) {
                cv |= n->keyword_id == KeywordId::Const ? 1u : n->keyword_id == KeywordId::Volatile ? 2u : 0u;
                n = n->children[0].get();
                continue;
            }
            if (n->kind != NodeKind::NameRef && n->kind != NodeKind::QualifiedName) return n;
            const Node* const next = peel_type_alias_chain(n, *t_ttp_symbols, nullptr, t_ttp_symbols->instance_registry());
            if (!next || next == n) return n;
            n = next;
        }
        return n;
    };
    unsigned cv_a = 0, cv_b = 0;
    const Node* const x = reach(a, cv_a);
    const Node* const y = reach(b, cv_b);
    if (!x || !y) return false;
    if (!top && cv_a != cv_b) return true;
    const auto class_of = [](const Node& n) -> const Declaration* {
        const Declaration* d = n.resolved_decl;
        if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children.back())
            d = n.children.back()->resolved_decl;
        return n.kind != NodeKind::TemplateId && d && d->kind == DeclKind::Type && !d->is_template && d->ast_node
                && (d->ast_node->kind == NodeKind::ClassDecl || d->ast_node->kind == NodeKind::EnumDecl) ? d : nullptr;
    };
    const auto shape = [&](const Node& n) {
        switch (n.kind) {
        case NodeKind::PointerType: return 1;
        case NodeKind::MemberPointerType: return 2;
        case NodeKind::ReferenceType: return n.punct_id == PunctuatorId::Amp ? 3 : 4;
        case NodeKind::FunctionType: return 5;
        case NodeKind::BuiltinType: return n.keyword_id == KeywordId::Auto || n.keyword_id == KeywordId::Decltype ? 0 : 6;
        case NodeKind::DecltypeExpr:   // `decltype(nullptr)`
            return !n.children.empty() && n.children[0] && n.children[0]->kind == NodeKind::NullPtrLit ? 8 : 0;
        default: break;
        }
        return class_of(n) ? 7 : 0;
    };
    const int form = shape(*x);
    if (form == 0 || shape(*y) == 0) return false;
    if (form != shape(*y)) return true;
    if (form == 6) {
        const auto i = canonical::integral_type_of_binding(x, ti), j = canonical::integral_type_of_binding(y, ti);
        const auto f = semantics::float_kind_of(*x, ti), g = semantics::float_kind_of(*y, ti);
        return (i && j && *i != *j) || (f && g && *f != *g) || (i && g) || (f && j)
            || (x->keyword_id == KeywordId::Void) != (y->keyword_id == KeywordId::Void);
    }
    const auto two_classes = [&](const Node& c, const Node& d) {
        return class_of(c) && class_of(d) && class_of(c)->name != class_of(d)->name;
    };
    if (form == 7) return two_classes(*x, *y);
    if (form == 8) return false;
    const auto parts = [&](std::size_t i, bool with_cv) {
        return i < x->children.size() && i < y->children.size() && x->children[i] && y->children[i]
            && provably_two_types(*x->children[i], *y->children[i], ti, !with_cv, depth + 1);
    };
    if (form != 5) return parts(0, true) || (form == 2 && x->children.size() == 2 && y->children.size() == 2
                                             && two_classes(*x->children[1], *y->children[1]));
    if (parts(0, true)) return true;
    const auto parameters = [](const Node& f, std::vector<const Node*>& out) {
        for (const auto& c : f.children) {
            if (!c || c->kind != NodeKind::ParamList) continue;
            for (const auto& p : c->children) {
                if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty() || !p->children[0]) return false;
                out.push_back(p->children[0].get());
            }
            if (out.size() == 1 && out[0]->kind == NodeKind::BuiltinType && out[0]->keyword_id == KeywordId::Void) out.clear();
            return true;
        }
        return false;
    };
    std::vector<const Node*> p, q;
    if (!parameters(*x, p) || !parameters(*y, q)) return false;
    if (p.size() != q.size()) return true;
    for (std::size_t i = 0; i < p.size(); ++i)
        if (provably_two_types(*p[i], *q[i], ti, true, depth + 1)) return true;
    return false;
}

bool names_unbound(const Node& n, const std::unordered_set<std::string_view>& names,
                   const SubstitutionMap& mapping, const SubstitutionPackMap* packs) {
    if (n.kind == NodeKind::NameRef && names.count(n.text) && !mapping.count(n.text)
        && !(packs && packs->count(n.text))) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && names_unbound(*c, names, mapping, packs)) return true;
    }
    return false;
}

}  // namespace

bool match_nttp_slot_type(const Node& pattern, const Node* slot_params,
                          const std::vector<const Node*>& args, std::size_t index,
                          const std::unordered_set<std::string_view>& names,
                          SubstitutionMap& mapping, std::vector<NodePtr>& owned_storage,
                          const target::TargetInfo& ti, SubstitutionPackMap* pack_mapping) {
    if (pattern.kind != NodeKind::NameRef || !t_ttp_param_list || !slot_params
        || slot_params->children.empty() || index >= args.size() || !args[index]) {
        return true;
    }
    const Node* own = nullptr;
    for (const auto& p : t_ttp_param_list->children) {
        if (p && p->kind == NodeKind::TemplateNonTypeParam
            && ast_helpers::template_param_name(*p) == pattern.text) {
            own = p.get();
        }
    }
    const std::size_t at = std::min(index, slot_params->children.size() - 1);
    const Node* slot = slot_params->children[at].get();
    if (!own || own->children.empty() || !own->children[0] || !slot
        || slot->kind != NodeKind::TemplateNonTypeParam || slot->children.empty()
        || !slot->children[0] || (at != index && !slot->is_pack)) {
        return true;
    }
    const Node& expected = *own->children[0];
    const Node* actual = nullptr;
    NodePtr deduced;
    const std::size_t earlier = canonical::nttp_param_type_index(slot, slot_params);
    if (earlier < args.size()) {
        actual = args[earlier];
    } else if (semantics::nttp_identity_of_param(*slot) == semantics::NttpIdentity::TypedValue) {
        const Node& arg = *args[index];
        if (arg.kind == NodeKind::NullPtrLit) {
            const auto e = nttp_type_class(expected, ti);
            return !e || e->category == kNttpNullptr;
        }
        deduced = placeholder_nttp_type(arg, ti);
        actual = deduced.get();
    } else {
        actual = slot->children[0].get();
        const Node& arg = *args[index];
        const Node* const referent = actual->kind == NodeKind::ReferenceType && !actual->children.empty()
            ? actual->children[0].get() : nullptr;
        if (t_ttp_symbols && referent && referent->kind == NodeKind::BuiltinType && ast_helpers::is_auto_builtin(*referent)
            && (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName)) {
            // `auto& V`: a reference to what the argument names.
            NodePtr named = infer_operand_type(arg, *t_ttp_symbols, nullptr);
            if (!named) return true;
            deduced = std::make_unique<Node>();
            deduced->kind = NodeKind::ReferenceType;
            deduced->punct_id = actual->punct_id;
            deduced->start_loc = arg.start_loc;
            deduced->end_loc = arg.end_loc;
            deduced->children.push_back(std::move(named));
            actual = deduced.get();
        }
    }
    if (!actual) return true;
    if (names_unbound(expected, names, mapping, pack_mapping)) {
        // [temp.deduct.type]/17: `template<class T, T V> struct P<V>`
        // deduces `T` from the argument's type.
        const bool ok = deduce_pattern_public(expected, *actual, names, mapping, owned_storage, ti,
                                              /*strict_partial_spec=*/true, pack_mapping);
        if (deduced) owned_storage.push_back(std::move(deduced));
        return ok;
    }
    const auto e = nttp_type_class(expected, ti);
    const auto a = nttp_type_class(*actual, ti);
    return (!e || !a || *e == *a) && !provably_two_types(expected, *actual, ti);
}

namespace {

// The template-template parameter named `name` in the current
// `TtpParamListScope` list, or null (no list, or not declared there).
const Node* current_ttp_named(std::string_view name) {
    const Node* list = t_ttp_param_list;
    if (!list || list->kind != NodeKind::TemplateParamList) return nullptr;
    for (const auto& p : list->children) {
        if (p && p->kind == NodeKind::TemplateTemplateParam
            && ast_helpers::template_param_name(*p) == name) {
            return p.get();
        }
    }
    return nullptr;
}

// The KIND of a template parameter, as [temp.arg.template]/3 compares
// it: a type, a non-type or a template parameter (0 = none of those).
int template_param_kind(const Node* p) {
    if (!p) return 0;
    switch (p->kind) {
        case NodeKind::TemplateTypeParam: return 1;
        case NodeKind::TemplateNonTypeParam: return 2;
        case NodeKind::TemplateTemplateParam: return 3;
        default: return 0;
    }
}

// [temp.arg.template]/3 — does the argument template whose parameter
// list is `a_list` FIT the template-template parameter whose own
// parameter list is `p_list`? Position by position the KINDS must
// agree (type / non-type / template; an NTTP slot never matches a type
// slot, so `std::array` = `template<class, size_t>` never binds a
// `template<class, class...> class`); a pack in P absorbs every
// remaining parameter of A of its kind, a pack in A every remaining
// parameter of P of its kind; parameters of A left over after P must
// each have a default (P0522 — `template<class> class` accepts
// `template<class T, class A = D<T>>`; the deduction then still has to
// match the DEFAULT-COMPLETED list, see the arm). NTTP types and the
// parameter lists of nested template parameters are not compared.
bool argument_template_fits_ttp(const Node& p_list, const Node& a_list) {
    const auto& P = p_list.children;
    const auto& A = a_list.children;
    std::size_t i = 0, j = 0;
    while (i < P.size()) {
        const int pk = template_param_kind(P[i].get());
        if (pk == 0) return false;
        if (P[i]->is_pack) {
            if (i + 1 != P.size()) return false;
            for (; j < A.size(); ++j) {
                if (template_param_kind(A[j].get()) != pk) return false;
            }
            return true;
        }
        if (j >= A.size()) return false;
        if (template_param_kind(A[j].get()) != pk) return false;
        if (A[j]->is_pack) {
            if (j + 1 != A.size()) return false;
            for (++i; i < P.size(); ++i) {
                if (template_param_kind(P[i].get()) != pk) return false;
            }
            return true;
        }
        ++i;
        ++j;
    }
    for (; j < A.size(); ++j) {
        if (!A[j] || !ast_helpers::template_param_default(*A[j])) return false;
    }
    return true;
}

}  // namespace

namespace {
// w59-r2 (#1515) — [temp.deduct.call]/4.3: when the (reference- and
// cv-stripped, or pointed-to) parameter type P is a class template
// specialization and the argument's class is DERIVED from one,
// deduction uses that base. The per-call loop of
// `deduce_template_args` names the ONE top-level P node here, with the
// lookup context the base walk needs; `deduce_pattern` consults it only
// for that node, so a TemplateId nested in a template argument list
// (`vector<B<T>>` against `vector<D<int>>`) never walks bases.
struct DerivedBaseCtx {
    const Node* pattern = nullptr;
    SymbolTable* st = nullptr;
    const Scope* scope = nullptr;
};
thread_local const DerivedBaseCtx* t_derived_base_ctx = nullptr;

class DerivedBaseCtxScope {
public:
    explicit DerivedBaseCtxScope(const DerivedBaseCtx* c)
        : prev_(t_derived_base_ctx) { t_derived_base_ctx = c; }
    ~DerivedBaseCtxScope() { t_derived_base_ctx = prev_; }
    DerivedBaseCtxScope(const DerivedBaseCtxScope&) = delete;
    DerivedBaseCtxScope& operator=(const DerivedBaseCtxScope&) = delete;
private:
    const DerivedBaseCtx* prev_;
};

// The node [temp.deduct.call]/4.3 may match against a base: P after
// peeling one reference and cv, or the pointee of a (cv) pointer P.
const Node* derived_base_top_pattern(const Node* p) {
    auto peel_cv = [](const Node* n) {
        while (n && n->kind == NodeKind::QualifiedType
               && !n->children.empty() && n->children[0]) {
            n = n->children[0].get();
        }
        return n;
    };
    if (p && p->kind == NodeKind::ReferenceType && !p->children.empty()) {
        p = p->children[0].get();
    }
    p = peel_cv(p);
    if (p && p->kind == NodeKind::PointerType && !p->children.empty()) {
        p = peel_cv(p->children[0].get());
    }
    return (p && p->kind == NodeKind::TemplateId) ? p : nullptr;
}

bool deduce_from_derived_base(
        const Node& pattern, const Node& arg, const Node& arg_as_written,
        const std::unordered_set<std::string_view>& type_param_names,
        SubstitutionMap& mapping, std::vector<NodePtr>& owned_storage,
        SubstitutionPackMap* pack_mapping, const target::TargetInfo& ti);

// Does `n` denote cpplet's `size_t` — whether spelled `unsigned long`,
// reached through a `size_t` / `size_type` alias chain, or bottoming
// out in `decltype(sizeof(0))`? `size_t` is a non-deduced concrete
// parameter shape (`span(It, size_type)`); without recognising this
// type identity, deduction structurally compares the alias's
// `decltype` AST against an `unsigned long` argument and fails, so the
// `(It, size_type)` ctor drops out and only `(It, End)` survives — the
// pointer-subtraction overload. Mirrors lower_type's CB-93 chase in
// the deduction layer. CB-143.
bool denotes_size_t(const Node& n, const target::TargetInfo& ti) {
    const Node* u = unwrap_alias(&n);
    if (!u) return false;
    if (is_sizeof_decltype(*u)) return true;
    const std::optional<target::IntKind> k = semantics::int_kind_of(*u);
    return k && *k == ti.size_type;
}

// Is `n` a builtin arithmetic type (integral or floating), reached
// through any alias chain? `decltype(sizeof(0))` counts — that is how
// `size_t` bottoms out. `void` does not.
bool denotes_arithmetic(const Node& n) {
    const Node* u = unwrap_alias(&n);
    if (!u) return false;
    if (is_sizeof_decltype(*u)) return true;
    if (u->kind != NodeKind::BuiltinType) return false;
    switch (u->keyword_id) {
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
            return true;
        default:
            return false;
    }
}

// The resolver-pinned Declaration behind a type-name leaf, if any. The
// pin lands on the QualifiedName itself when the whole path resolves;
// the trailing NameRef may stay unpinned (its bare name is ambiguous
// outside the qualified context), so fall back to it.
const Declaration* pinned_leaf_decl(const Node& n) {
    if (n.kind == NodeKind::NameRef) return n.resolved_decl;
    if (n.kind == NodeKind::QualifiedName) {
        if (n.resolved_decl) return n.resolved_decl;
        if (!n.children.empty() && n.children.back()) {
            return n.children.back()->resolved_decl;
        }
    }
    return nullptr;
}

// Does this qualified-name pattern name a DEPENDENT type — `typename
// T::type` / `typename Cls<T>::type` — i.e. a genuine non-deduced
// context ([temp.deduct.type]/5)? A concrete path such as `ns::Foo`
// is not: it names one specific type and has to be matched like any
// other concrete type. Treating it as a wildcard made every partial
// specialization written with a qualified argument match every
// argument (#351).
//
// Deliberately conservative: a template-parameter name anywhere in the
// path, an `is_dependent` mark, or an unresolved leaf all count as
// dependent, so anything we cannot prove concrete keeps the historical
// wildcard behaviour.
bool qualified_pattern_is_dependent(
    const Node& n,
    const std::unordered_set<std::string_view>& type_param_names) {
    if (n.is_dependent) return true;
    if (deducible_parameter_name(n, type_param_names)) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && qualified_pattern_is_dependent(*c, type_param_names)) {
            return true;
        }
    }
    return false;
}

// Can deduction from an argument bind a template parameter through `n`? Not
// when every mention of one is in a non-deduced context ([temp.deduct.type]/5):
// the scope of a qualified name, a `decltype`, or the like behind an alias
// template, as in `basic_format_string<char, type_identity_t<Args>...>`. A form
// this walk does not know counts as one that can.
bool can_deduce_through(const Node& n, const std::unordered_set<std::string_view>& type_param_names) {
    switch (n.kind) {
        case NodeKind::DecltypeExpr:
            return false;
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (n.children[i] && qualified_pattern_is_dependent(*n.children[i], type_param_names)) return false;
            return !n.children.empty() && n.children.back() && can_deduce_through(*n.children.back(), type_param_names);
        case NodeKind::TemplateId:
            if (const Declaration* const alias = alias_template_head_decl(n))
                if (const NodePtr type = expand_alias_template_pattern(n, *alias))
                    return can_deduce_through(*type, type_param_names);
            break;
        default:
            if (deducible_parameter_name(n, type_param_names)) return true;
            break;
    }
    for (const auto& c : n.children)
        if (c && can_deduce_through(*c, type_param_names)) return true;
    return false;
}

// True when `n` occupies a NON-DEDUCED context per [temp.deduct.type]/5
// and therefore binds no template parameter: a dependent qualified name
// (`typename E<sizeof(T) == 1>::type` — the nested-name-specifier bullet)
// or a dependent decltype-specifier. Peels leading cv so `const typename
// E<...>::type` answers the same. This is the SAME wildcard test the two
// legs at the bottom of `deduce_pattern` apply to a bare pattern; it is
// factored out here so a DECORATED pattern (`P*`) can ask about its
// pointee. #975.
bool is_non_deduced_context(
    const Node& n,
    const std::unordered_set<std::string_view>& type_param_names) {
    const Node* probe = &n;
    while (probe && probe->kind == NodeKind::QualifiedType
           && !probe->children.empty() && probe->children[0]) {
        probe = probe->children[0].get();
    }
    if (!probe) return false;
    if (probe->kind != NodeKind::QualifiedName
        && probe->kind != NodeKind::DecltypeExpr) {
        return false;
    }
    return qualified_pattern_is_dependent(*probe, type_param_names);
}

// The argument `arg` with ONE top-level cv-qualifier `kw` removed, or
// nullptr when `arg`'s top-level cv-qualifier-seq does not contain it.
//
// A cv-qualifier-seq is a SET ([dcl.type.cv]/1: "const volatile" and
// "volatile const" name the same type), but the AST stores it as a
// chain of QualifiedType nodes in SPELLING order: `const volatile int`
// is `QualifiedType(const, QualifiedType(volatile, int))` while
// `volatile const int` / `int const volatile` nest the other way. A
// matcher that compares only the outermost node therefore lets the
// order decide whether `X<volatile const int>` matches a
// `X<const volatile T>` partial specialisation — it silently picked
// `X<volatile T>` (with `T = const int`) instead. This helper finds `kw`
// anywhere in the top-level chain, so `deduce_pattern`'s cv arm peels
// the qualifier the PATTERN names whatever its position in the
// argument. The common case — `kw` outermost — returns the child
// itself, untouched; otherwise the chain above `kw` is rebuilt (each
// wrapper a payload copy of the original) over a copy of what lies
// below it, kept alive in `owned_storage`.
//
// The chain may also continue THROUGH an alias: `using S1 = const B<int>;
// using S2 = const S1;` makes `S2` the chain `const (S1)`, whose second
// link is only visible once `S1` is unwrapped. So the walk looks through
// a type alias it meets in the chain, and once it has found `kw` it
// drops a second `kw` reached that way too — [dcl.type.cv]/1: a
// redundant cv-qualifier introduced through a typedef-name is ignored,
// so `const S1` IS `const B<int>` and `const T` against it deduces
// `T = B<int>` (wave d13 residue: `S2 a; a != "x"` with a
// `const std::string` alias found no `operator!=` template). An alias
// that hides no further qualifier is kept as spelled.
static const Node* strip_top_level_cv(const Node& arg, KeywordId kw,
                                      std::vector<NodePtr>& owned_storage) {
    std::vector<const Node*> above;  // cv nodes outside `kw`, outermost first
    const Node* q = &arg;
    for (int hop = 0; q && hop < 16; ++hop) {
        if (const Node* u = unwrap_alias(q); u && u != q) {
            q = u;
            continue;
        }
        if (q->kind != NodeKind::QualifiedType || q->children.empty()
            || !q->children[0]
            || (q->keyword_id != KeywordId::Const
                && q->keyword_id != KeywordId::Volatile)) {
            break;
        }
        if (q->keyword_id == kw) {
            const Node* below = q->children[0].get();
            if (const Node* again = strip_top_level_cv(*below, kw,
                                                       owned_storage)) {
                below = again;
            }
            if (above.empty()) return below;
            NodePtr out = deep_copy(*below);
            for (std::size_t k = above.size(); k-- > 0;) {
                // The rebuilt wrapper is a copy of the original one, so it
                // carries its whole payload (#472) — `is_dependent` and
                // every other NodePayload field, not just kind / keyword.
                auto w = std::make_unique<Node>();
                copy_node_payload(*w, *above[k]);
                w->children.push_back(std::move(out));
                out = std::move(w);
            }
            owned_storage.push_back(std::move(out));
            return owned_storage.back().get();
        }
        above.push_back(q);
        q = q->children[0].get();
    }
    return nullptr;
}

// #3268 — see deduce.h `strict_wildcard_accept_count`.
long g_strict_wildcard_accepts = 0;

// The condition of `T(U) noexcept(E)` whose value is not known yet; a function
// type with a decided one has the flag instead.
static const Node* undecided_noexcept_condition(const Node& function_type) {
    for (const auto& c : function_type.children)
        if (c && c->kind == NodeKind::NoexceptSpec && c->children.size() == 1)
            return c->children[0].get();
    return nullptr;
}

// `P<Bs*...>`, `R(pair<A, B>...)`: every argument `given` is matched with the pattern
// `element` of the expansion and gives one element to each of its packs.
bool deduce_expansion(const Node& element, const std::vector<const Node*>& given,
                      const std::unordered_set<std::string_view>& type_param_names, SubstitutionMap& mapping,
                      std::vector<NodePtr>& owned_storage, const target::TargetInfo& ti, bool strict_partial_spec,
                      SubstitutionPackMap& pack_mapping);

// Recursively match a parameter-type *pattern* against an inferred
// argument type, populating `mapping` whenever a template parameter
// appears in the pattern. Supported shapes:
//   - bare `T`            : T = arg
//   - `T*`                : arg must be PointerType; recurse into pointee
//   - `T&`                : reference parameter binds to any arg; recurse
//                           into the referent (no reference-collapsing
//                           subtleties for slice 8)
//   - `const T` / qualified: strip const from arg if present, recurse
//   - non-template type   : structural equality required
//
// Returns true on success. Falsifies on shape mismatch or inconsistent
// repeated deduction of the same parameter. `owned_storage` keeps any
// freshly-allocated subtrees referenced from `mapping` alive for the
// caller's substitute step.
bool deduce_pattern(const Node& pattern,
                     const Node& arg_in,
                     const std::unordered_set<std::string_view>& type_param_names,
                     SubstitutionMap& mapping,
                     std::vector<NodePtr>& owned_storage, const target::TargetInfo& ti,
                     bool arg_is_lvalue = false,
                     bool strict_partial_spec = false,
                     bool under_reference = false,
                     SubstitutionPackMap* pack_mapping = nullptr) {
    // Peel non-template using-aliases on the arg side ONLY when the
    // pattern needs structural matching (TemplateId / PointerType /
    // ReferenceType / QualifiedType / ArrayType / FunctionType).
    // Without this a `const S<T>&` pattern fails to match a `ns::IntS`
    // argument (where `using IntS = S<int>;`) because the
    // TemplateId-vs-TemplateId branch requires the arg to be a literal
    // TemplateId — and `infer_type` returns the QualifiedName that
    // *names* the alias, not the alias's target.
    //
    // Don't peel for the bare-T branch: a bare-T pattern is the
    // canonical "deduce-anything" position, and we want the deduced
    // T to retain whichever name spelling the user wrote at the call
    // site. Peeling there would substitute `T = long long` for a
    // `T = int64_t` argument and then `types_equal` later compares
    // `S<int64_t, ratio<1>>` (peeled outer-alias arg) against
    // `S<long long, ratio<1>>` (substituted param) and fails on the
    // inner-arg kind mismatch. Skip in `strict_partial_spec` mode for
    // the same partial-spec literal-shape reason as before.
    const bool pattern_is_structural =
        pattern.kind == NodeKind::TemplateId
        || pattern.kind == NodeKind::PointerType
        || pattern.kind == NodeKind::ReferenceType
        || pattern.kind == NodeKind::QualifiedType
        || pattern.kind == NodeKind::ArrayType
        || pattern.kind == NodeKind::FunctionType
        || pattern.kind == NodeKind::MemberPointerType;
    const Node* peeled_arg = (strict_partial_spec || !pattern_is_structural)
                                 ? &arg_in
                                 : unwrap_alias(&arg_in);
    // `typename Id<const C&>::type&`, what `get<1>(t)` returns for a tuple of references: a reference to a
    // type that is one already is one reference ([dcl.ref]/6).
    if (!strict_partial_spec && pattern_is_structural && t_derived_base_ctx && t_derived_base_ctx->st
        && peeled_arg->kind == NodeKind::ReferenceType && !peeled_arg->children.empty() && peeled_arg->children[0]
        && (peeled_arg->children[0]->kind == NodeKind::ReferenceType
            || peeled_arg->children[0]->kind == NodeKind::QualifiedName
            || peeled_arg->children[0]->kind == NodeKind::TemplateId)) {
        if (NodePtr one = collapsed_reference_argument(*peeled_arg, *t_derived_base_ctx->st)) {
            peeled_arg = one.get();
            owned_storage.push_back(std::move(one));
        }
    }
    const Node& arg = *peeled_arg;
    // [temp.deduct.type]/9, partial-ordering leg: an argument that was
    // originally a pack expansion (`Bs...` of `P<Bs...>`, reached as
    // one slot of an argument list) is matched only by a pack
    // expansion. A non-pack pattern slot — a bare `A` included — fails
    // instead of binding `A` to the whole expansion, which would make
    // `P<A>` "absorb" `P<Bs...>` and tie a pack specialisation with a
    // strictly more specialised one. The pack side itself is consumed
    // by the TemplateId / FunctionType pack arms below, never here.
    if (strict_partial_spec
        && arg.kind == NodeKind::PackExpansion
        && pattern.kind != NodeKind::PackExpansion) {
        return false;
    }
    // Bare-T: pattern is a NameRef whose text names a template type-
    // parameter. Record (or consistency-check) against `arg`.
    if (deducible_parameter_name(pattern, type_param_names)) {
        auto it = mapping.find(pattern.text);
        if (it == mapping.end()) {
            // [temp.deduct.call]/4: function-to-pointer decay applies
            // when matching a bare-T pattern. `infer_type` returns
            // bare `FunctionType(ret, params)` for a free-function
            // NameRef (to support `auto fp = freefunc;` decay in
            // `resolve_auto`); in template-deduction context we wrap
            // it in PointerType so the deduced T is `R(*)(Args)`
            // instead of `R(Args)`. Same idea for array-to-pointer.
            //
            // Suppress the decay when the outer pattern is a
            // reference type (`const T&`, `T&&`, etc.) per
            // [temp.deduct.call]/2 — a reference param prevents
            // array / function decay on the argument. CB-56:
            // without this gate, `template<class C> size(const C&
            // c)` against `int arr[5]` deduces C = `int*` (the
            // decayed pointer), then the partial-ordering tie-
            // break against `template<class T, size_t N>
            // size(const T(&)[N])` doesn't see the original array
            // shape and picks the generic overload — whose
            // `c.size()` body then fails on a non-class arg.
            if (!strict_partial_spec
                && !under_reference
                && (arg.kind == NodeKind::FunctionType
                     || arg.kind == NodeKind::ArrayType)) {
                auto decayed = std::make_unique<Node>();
                decayed->kind = NodeKind::PointerType;
                decayed->start_loc = arg.start_loc;
                decayed->end_loc = arg.end_loc;
                if (arg.kind == NodeKind::ArrayType
                    && !arg.children.empty()
                    && arg.children[0]) {
                    decayed->children.push_back(deep_copy(*arg.children[0]));
                } else {
                    decayed->children.push_back(deep_copy(arg));
                }
                owned_storage.push_back(std::move(decayed));
                mapping[pattern.text] = owned_storage.back().get();
                return true;
            }
            owned_storage.push_back(deep_copy(arg));
            mapping[pattern.text] = owned_storage.back().get();
            return true;
        }
        // Strict partial-spec deduction (`select_specialization`) keeps
        // the literal-equality check because the picker compares spec
        // arg-shape against spec arg-shape — implicit conversions
        // don't apply. The regular function-call path (where the
        // mapping may have been pre-seeded by explicit template args
        // like `f<long>(7)`) is more permissive: a `long` binding can
        // legally accept an `int` arg, with the conversion-rank phase
        // doing the actual compatibility check on the param type. So
        // we leave the binding in place and return true here.
        if (strict_partial_spec) {
            // #2128 — "the same type" is CANONICAL identity, not
            // structure: `is_same<T, T>` matched against
            // `<C<long>, C<long, int>>` (`template<class T, class A =
            // int> struct C`) binds T twice to ONE type spelled with
            // and without its defaulted argument ([temp.arg]/9) — and
            // when the trait is folded straight from the specialisations
            // nothing ever default-filled either node. The matcher asks
            // through the ONE predicate for the question
            // (`same_canonical_type`, overload.cpp #1385 — named shapes
            // only, both sides must spell, nothing dependent; it
            // completes the defaults itself).
            // #2209 — equal syntax can carry different nominal types inside
            // a synthesized function signature. Use the same pin-aware veto
            // as conversion ranking before accepting structural equality.
            return same_deduction(pattern.text, *it->second, arg, ti);
        }
        return true;
    }

    // T* — arg must also be a PointerType (or an ArrayType that
    // decays to a pointer in function-call context — standard
    // [conv.array]). When deducing `T*` against `arg_t[N]`, peel
    // the array shape and recurse against the element type.
    // The pointee of `P*` is matched structurally ([temp.deduct.type]),
    // so the array / function decay [temp.deduct.call]/2 applies to
    // the ARGUMENT never reaches it: every recursion below passes
    // `under_reference` (the flag that suppresses the bare-T decay),
    // as the `M C::*` arm does. It used to pass false, and `F*` against
    // `int(*)(int)` bound F to the pointee `int(int)` re-decayed to
    // `int(*)(int)` (wave-d10 residue): `apply(F* f)` called with `&sq`
    // instantiated `apply<int(int)*>` with a parameter of type
    // `int(**)(int)`; `T*` against `int[2][3]` bound T to `int*`
    // instead of `int[3]`.
    if (pattern.kind == NodeKind::PointerType) {
        if (pattern.children.empty()) return false;
        if (arg.kind == NodeKind::PointerType) {
            if (arg.children.empty()) return false;
            return deduce_pattern(*pattern.children[0], *arg.children[0],
                                   type_param_names, mapping, owned_storage, ti,
                                   /*arg_is_lvalue=*/false, strict_partial_spec,
                                   /*under_reference=*/true, pack_mapping);
        }
        // Array-to-pointer decay only applies in function-call
        // deduction; partial-spec mode requires a literal pointer. A
        // reference parameter (`T*&`) takes the array as it is
        // ([temp.deduct.call]/2).
        if (!strict_partial_spec && !under_reference && arg.kind == NodeKind::ArrayType) {
            if (arg.children.empty()) return false;
            return deduce_pattern(*pattern.children[0], *arg.children[0],
                                   type_param_names, mapping, owned_storage, ti,
                                   false, strict_partial_spec, true, pack_mapping);
        }
        // CB-142 — function-to-pointer decay per [conv.fctptr].
        // A function-name lvalue (`f` where `int f(int)`) gets
        // `infer_type` = FunctionType, but the param pattern is
        // typically `PointerType(FunctionType(...))`. Match by
        // recursing into the pointee against the arg's bare
        // FunctionType — a `FunctionType` pointee, or a bare `F`
        // (`template <class F> void g(F*)` called with `sq` deduces
        // F = `int(int)`). Same standard-mandated decay shape as
        // array-to-pointer; only applies in call-side deduction,
        // never partial-ordering.
        if (!strict_partial_spec && !under_reference && arg.kind == NodeKind::FunctionType
            && pattern.children[0]
            && (pattern.children[0]->kind == NodeKind::FunctionType
                || deducible_parameter_name(*pattern.children[0],
                                            type_param_names))) {
            return deduce_pattern(*pattern.children[0], arg,
                                   type_param_names, mapping, owned_storage, ti,
                                   false, strict_partial_spec, true, pack_mapping);
        }
        // #975 — the pointee is a NON-DEDUCED context
        // (`typename E<sizeof(T) == 1>::type*`, `decltype(&T::foo)*`),
        // so this whole `P*` binds no template parameter and cannot
        // constrain deduction at all ([temp.deduct.type]/5). The bare
        // QualifiedName / DecltypeExpr patterns are already accepted as
        // wildcards further down for exactly that reason; the same
        // position wearing a `*` must be too. Without this a `nullptr`
        // argument — whose `infer_type` is `BuiltinType(Nullptr)`, not a
        // PointerType — failed the shape check above and the ONLY
        // candidate was dropped BEFORE the conversion ranker (which
        // ranks `nullptr` → `T*` fine) ever saw it, leaving the call a
        // "call target unresolved" Placeholder. A real pointer / array /
        // function argument still takes the structural legs above, so
        // this only ever fires where the shape was going to be rejected.
        // Call-side only: partial-ordering and partial-spec selection
        // compare literal shapes and must keep failing.
        if (!strict_partial_spec
            && is_non_deduced_context(*pattern.children[0],
                                       type_param_names)) {
            return true;
        }
        return false;
    }

    // `M C::*` — pointer-to-member pattern ([temp.deduct.type]/8's
    // `T T::*` / `T Class::*` forms). Children are (pointee, class
    // qualifier); deduce each against the argument's matching slot.
    // The pointee is a `FunctionType` for a member-FUNCTION pointer,
    // so the recursion must suppress function-to-pointer decay —
    // `M` in `M C::*` binds to `int(int)`, never to `int(*)(int)`.
    // Without this leg the whole shape was undeducible, which is why
    // [func.invoke]'s member arms could not be written as a function
    // template at all (#856).
    if (pattern.kind == NodeKind::MemberPointerType) {
        if (pattern.children.size() < 2
            || !pattern.children[0] || !pattern.children[1]) return false;
        if (arg.kind != NodeKind::MemberPointerType) return false;
        if (arg.children.size() < 2
            || !arg.children[0] || !arg.children[1]) return false;
        if (!deduce_pattern(*pattern.children[0], *arg.children[0],
                             type_param_names, mapping, owned_storage, ti,
                             /*arg_is_lvalue=*/false, strict_partial_spec,
                             /*under_reference=*/true, pack_mapping)) {
            return false;
        }
        // The class qualifier is a plain type name — no decay to
        // suppress, so it takes the default `under_reference`.
        return deduce_pattern(*pattern.children[1], *arg.children[1],
                               type_param_names, mapping, owned_storage, ti,
                               /*arg_is_lvalue=*/false, strict_partial_spec,
                               /*under_reference=*/false, pack_mapping);
    }

    // `T[N]` — array pattern. Standard reference-binding rule for
    // `T (&)[N]` is what makes this work without decay: an array
    // lvalue binds to an array-reference parameter and the
    // pattern's size slot deduces `N` (an NTTP). Pattern's size
    // can be a NameRef-of-NTTP (deduce against the arg's
    // IntegerLit size) or an IntegerLit (must match the arg's).
    if (pattern.kind == NodeKind::ArrayType) {
        if (arg.kind != NodeKind::ArrayType) return false;
        if (pattern.children.empty() || arg.children.empty()) return false;
        // Element type, matched structurally as a pointee is: `T (&)[N]`
        // against `int[2][3]` binds T to `int[3]`.
        if (!deduce_pattern(*pattern.children[0], *arg.children[0],
                             type_param_names, mapping, owned_storage, ti,
                             /*arg_is_lvalue=*/false, strict_partial_spec,
                             /*under_reference=*/true, pack_mapping)) {
            return false;
        }
        // In strict partial-spec mode, an unbounded pattern (`T[]`)
        // must only match an unbounded arg (`T[]`) — never a bounded
        // one (`T[3]`). Per [temp.deduct.partial], the array-extent
        // shape is part of the spec's pattern. Without this check, an
        // `extent<T[], 0>` partial spec would absorb `extent<T[N], 0>`
        // for any concrete `T[3]`, leaving the more-specialised
        // bounded form unable to dominate at partial-ordering time.
        // CB-50.
        if (strict_partial_spec) {
            const bool pattern_has_size = pattern.children.size() >= 2;
            const bool arg_has_size = arg.children.size() >= 2;
            if (pattern_has_size != arg_has_size) return false;
        }
        // Size slot (optional in source; required for size deduction).
        if (pattern.children.size() < 2) return true;
        const Node& size_pattern = *pattern.children[1];
        // #2585 — the argument's bound is a converted constant
        // expression ([dcl.array]/1), so `int a[N]` with `N` a named
        // constant (a constexpr variable, an enumerator, `sizeof(x)`,
        // a `static const` member) has the bound N's VALUE, exactly as
        // `int a[4]` does. Fold it once here, outside strict mode
        // (there a NameRef bound is a partial-ordering opaque, CB-50;
        // an expression, the `6 - 1` of `A<6>` with `template <int L>
        // using A = int[L - 1]`, has its value there too, #2664),
        // so both legs below compare values; a bound that does not
        // fold is left as written and keeps failing as before.
        const Node* folded_bound = nullptr;
        if (arg.children.size() >= 2 && arg.children[1]
            && arg.children[1]->kind != NodeKind::IntegerLit
            && (!strict_partial_spec
                || (arg.children[1]->kind != NodeKind::NameRef
                    && !tree_has_dependent_name_ref(*arg.children[1])))) {
            if (const auto v = semantics::nttp_value(*arg.children[1], ti)) {
                auto lit = std::make_unique<Node>();
                lit->kind = NodeKind::IntegerLit;
                lit->int_value = *v;
                lit->start_loc = arg.children[1]->start_loc;
                lit->end_loc = arg.children[1]->end_loc;
                owned_storage.push_back(std::move(lit));
                folded_bound = owned_storage.back().get();
            }
        }
        if (deducible_parameter_name(size_pattern, type_param_names)) {
            if (arg.children.size() < 2) return false;
            const Node& size_arg = folded_bound ? *folded_bound
                                                : *arg.children[1];
            // In strict partial-spec mode the arg's size slot may be a
            // synthesised opaque NameRef (representing another spec's
            // NTTP treated as a unique unknown). The standard's
            // partial-ordering rule has us bind the NTTP to the opaque
            // and keep going so the relative subsumption check still
            // works. Outside strict mode the size must be a concrete
            // IntegerLit. CB-50.
            if (size_arg.kind != NodeKind::IntegerLit) {
                if (!strict_partial_spec) return false;
                if (size_arg.kind != NodeKind::NameRef) return false;
                auto it_opaque = mapping.find(size_pattern.text);
                if (it_opaque == mapping.end()) {
                    owned_storage.push_back(deep_copy(size_arg));
                    mapping[size_pattern.text] = owned_storage.back().get();
                    return true;
                }
                return it_opaque->second->kind == NodeKind::NameRef
                        && it_opaque->second->text == size_arg.text;
            }
            auto it = mapping.find(size_pattern.text);
            if (it == mapping.end()) {
                owned_storage.push_back(deep_copy(size_arg));
                mapping[size_pattern.text] = owned_storage.back().get();
                return true;
            }
            // Consistency check — repeated deduction must match.
            return it->second->kind == NodeKind::IntegerLit
                    && it->second->int_value == size_arg.int_value;
        }
        if (size_pattern.kind == NodeKind::IntegerLit) {
            if (arg.children.size() < 2) return false;
            const Node& size_arg = folded_bound ? *folded_bound
                                                : *arg.children[1];
            return size_arg.kind == NodeKind::IntegerLit
                    && size_arg.int_value == size_pattern.int_value;
        }
        return true;
    }

    // T& / T&& — reference parameter. Two distinct cases:
    //
    //   * lvalue ref `T&` (pattern.punct_id == Amp): binds to any
    //     argument; recurse into the referent against the arg
    //     unchanged (stripping a leading `const` if present).
    //
    //   * rvalue ref `T&&` (pattern.punct_id == LogicalAnd) — this is
    //     a *forwarding reference* when the inner pattern is a
    //     deducible template type parameter. Standard
    //     [temp.deduct.call]/3: if the call arg is an lvalue,
    //     T deduces to `arg_type &`; the resulting `T& &&` collapses
    //     to `T&` (per [dcl.ref]). If the arg is an rvalue, T
    //     deduces to the bare arg type. The collapse is applied here
    //     directly — we bind `T = arg` for rvalues and
    //     `T = ReferenceType<arg>` for lvalues, and the substitute
    //     step naturally produces the right param type via reference-
    //     collapsing on the resulting `T& &&`.
    if (pattern.kind == NodeKind::ReferenceType) {
        if (pattern.children.empty()) return false;
        // Partial-specialisation deduction ([temp.deduct.partial]):
        // the spec arg is a literal template argument that may itself
        // be a reference type. `T&` against `int&` (or `T&&` against
        // `int&&`) requires structural match — peel both sides.
        // Mismatched reference kinds — or pattern wanting a reference
        // and arg being a value — should fail.
        if (strict_partial_spec) {
            if (arg.kind != NodeKind::ReferenceType) return false;
            if (pattern.punct_id != arg.punct_id) return false;
            if (arg.children.empty()) return false;
            return deduce_pattern(*pattern.children[0], *arg.children[0],
                                   type_param_names, mapping, owned_storage, ti,
                                   arg_is_lvalue, strict_partial_spec,
                                   /*under_reference=*/false, pack_mapping);
        }
        std::vector<NodePtr> fwd_storage;
        const Node* fwd_param = nullptr;
        classify_reference_param(pattern, type_param_names, fwd_storage,
                                 &fwd_param);
        if (fwd_param) {
            const Node& inner = *fwd_param;
            // Build the bound type. lvalue arg → wrap in
            // ReferenceType(arg); rvalue arg → just arg.
            //
            // CB-204: when the caller-side arg has REFERENCE type
            // (e.g. `infer_type` returned the declared type of a
            // `vector<int>&` variable, which is itself a
            // ReferenceType node), peel that outer reference first.
            // The arg's value category drives the deduction via
            // `arg_is_lvalue`; the declared reference-ness is
            // absorbed by P's reference binding per
            // [temp.deduct.call]/3. Without this peel, T binds to
            // `Ref(Ref(vector<int>))` instead of `vector<int>&`,
            // and the resulting instance never matches the
            // overload-set's expected `T&&` shape — the call's
            // operator() resolution returns a degenerate iterator
            // at interpret time.
            const Node* arg_for_bound = &arg;
            if (arg.kind == NodeKind::ReferenceType
                && !arg.children.empty()
                && arg.children[0]) {
                arg_for_bound = arg.children[0].get();
            }
            NodePtr bound;
            if (arg_is_lvalue) {
                auto rt = std::make_unique<Node>();
                rt->kind = NodeKind::ReferenceType;
                rt->punct_id = PunctuatorId::Amp;
                rt->start_loc = arg.start_loc;
                rt->end_loc = arg.end_loc;
                rt->children.push_back(deep_copy(*arg_for_bound));
                bound = std::move(rt);
            } else {
                bound = deep_copy(*arg_for_bound);
            }
            auto it = mapping.find(inner.text);
            if (it == mapping.end()) {
                owned_storage.push_back(std::move(bound));
                mapping[inner.text] = owned_storage.back().get();
                return true;
            }
            return types_equal(*it->second, *bound);
        }
        // Plain lvalue reference (or non-deducible-T `&&`) against a
        // const arg. Two spec-mandated shapes ([temp.deduct.call]/3):
        //   - `T&` with a BARE deducible referent: the arg's const is
        //     part of the deduced type — `f(T&)` on `const int` gives
        //     `T = const int` (issue #345; stripping here silently
        //     dropped const-correctness on the bound reference).
        //   - anything else (`const T&`, `T*&`, concrete referents):
        //     strip the leading `const` and recurse — the pattern
        //     side absorbs or rejects it in its own branch.
        // Mark `under_reference` so any inner bare-T branch skips the
        // array/function decay — the outer reference param prevents
        // the decay per [temp.deduct.call]/2.
        //
        // #3100: a cv-QUALIFIED referent (`const T&`, `volatile T&`,
        // `const volatile T&`) is not "anything else": the cv arm below
        // peels exactly the qualifiers the pattern names, wherever they
        // sit in the argument's chain, and the rest stays in `T`
        // ([temp.deduct.call]/3, [temp.deduct.type]/8). Stripping the
        // argument's outer `const` here first lost it whenever the
        // pattern did not name it: `volatile T&` against `const volatile
        // int` deduced `T = int` (no viable `k`) instead of `const int`.
        const Node* ref_referent = pattern.children[0].get();
        const bool referent_is_cv =
            ref_referent && ref_referent->kind == NodeKind::QualifiedType
            && (ref_referent->keyword_id == KeywordId::Const
                || ref_referent->keyword_id == KeywordId::Volatile);
        if (!referent_is_cv
            && arg.kind == NodeKind::QualifiedType
            && arg.keyword_id == KeywordId::Const
            && !arg.children.empty()) {
            const Node* referent = pattern.children[0].get();
            if (referent && deducible_parameter_name(*referent, type_param_names)) {
                return deduce_pattern(*referent, arg,
                                       type_param_names, mapping, owned_storage, ti,
                                       arg_is_lvalue, strict_partial_spec,
                                       /*under_reference=*/true, pack_mapping);
            }
            return deduce_pattern(*pattern.children[0], *arg.children[0],
                                   type_param_names, mapping, owned_storage, ti,
                                   arg_is_lvalue, strict_partial_spec,
                                   /*under_reference=*/true, pack_mapping);
        }
        // If the arg is itself a reference type (`Wrap&` deduced from
        // `auto& x = w;` or returned by a chain of methods), peel
        // that wrapper too. Per [temp.deduct.call]/3 the call arg's
        // reference-ness is absorbed by P's reference binding and
        // shouldn't participate in the deduced-type comparison: a
        // `Wrap&` pattern against a `Wrap&` arg should still bind T
        // to `Wrap` (the referent), not leave the pattern's inner
        // `Wrap` comparing against the arg's still-ref-wrapped
        // `Wrap&`. CB-74 / structured_binding_tuple_like: the
        // desugar's `__sb_tl_K` local is auto-deduced as `Wrap&`
        // (auto-ref binding through to the source type), and a
        // subsequent `get<0>(__sb_tl_K)` deduction otherwise gave
        // `Wrap` (pattern inner) vs `Wrap&` (arg) → kRankIncompat.
        if (arg.kind == NodeKind::ReferenceType
            && !arg.children.empty()
            && arg.children[0]) {
            return deduce_pattern(*pattern.children[0], *arg.children[0],
                                   type_param_names, mapping, owned_storage, ti,
                                   /*arg_is_lvalue=*/true,
                                   strict_partial_spec,
                                   /*under_reference=*/true, pack_mapping);
        }
        return deduce_pattern(*pattern.children[0], arg,
                               type_param_names, mapping, owned_storage, ti,
                               arg_is_lvalue, strict_partial_spec,
                               /*under_reference=*/true, pack_mapping);
    }

    // `const T` / `volatile T` — strip the matching qualifier from
    // both sides. Symmetric on Const and Volatile so partial specs
    // like `remove_volatile<volatile T>` match against `volatile int`
    // the same way `remove_const<const T>` matches against `const int`.
    if (pattern.kind == NodeKind::QualifiedType
        && (pattern.keyword_id == KeywordId::Const
            || pattern.keyword_id == KeywordId::Volatile)) {
        if (pattern.children.empty()) return false;
        // The qualifier may sit anywhere in the argument's top-level
        // cv chain — `volatile const int` against `const volatile T`
        // — because a cv-qualifier-seq is a set, not an order.
        if (const Node* rest = strip_top_level_cv(arg, pattern.keyword_id,
                                                  owned_storage)) {
            return deduce_pattern(*pattern.children[0], *rest,
                                   type_param_names, mapping, owned_storage, ti,
                                   /*arg_is_lvalue=*/false, strict_partial_spec,
                                   under_reference, pack_mapping);
        }
        // [basic.type.qualifier]/2: cv on an array applies to the
        // element type, not the array itself. So `Array(QualifiedConst
        // (T), N)` is interchangeable with `QualifiedConst(Array(T,
        // N))`. Partial-ordering (`std::size(const T (&)[N])` vs
        // `std::size(const C&)`) needs to see the cv as top-level so
        // `const C&` can absorb `const T (&)[N]` — the C deduction
        // binds against the un-cv'd `Array(T_opaque, N_opaque)`.
        //
        // #3043 — through every array level: substitution now keeps cv
        // on the ELEMENT (`const C` with C = `int[2][3]` is
        // `const int[2][3]`, an array of arrays of const int), so
        // `remove_cv<const T>` must find the qualifier under both
        // bounds; and anywhere in the element's cv chain, as
        // `strip_top_level_cv` does at the top.
        if (arg.kind == NodeKind::ArrayType) {
            std::function<NodePtr(const Node&)> strip_elem =
                [&](const Node& a) -> NodePtr {
                if (a.kind != NodeKind::ArrayType || a.children.empty()
                    || !a.children[0]) {
                    return nullptr;
                }
                NodePtr elem;
                if (a.children[0]->kind == NodeKind::ArrayType) {
                    elem = strip_elem(*a.children[0]);
                } else if (const Node* rest = strip_top_level_cv(
                               *a.children[0], pattern.keyword_id,
                               owned_storage)) {
                    elem = deep_copy(*rest);
                }
                if (!elem) return nullptr;
                auto stripped = std::make_unique<Node>();
                stripped->kind = NodeKind::ArrayType;
                stripped->start_loc = a.start_loc;
                stripped->end_loc = a.end_loc;
                stripped->children.push_back(std::move(elem));
                for (std::size_t k = 1; k < a.children.size(); ++k) {
                    if (a.children[k]) {
                        stripped->children.push_back(deep_copy(*a.children[k]));
                    }
                }
                return stripped;
            };
            if (NodePtr stripped = strip_elem(arg)) {
                owned_storage.push_back(std::move(stripped));
                return deduce_pattern(*pattern.children[0],
                                       *owned_storage.back(),
                                       type_param_names, mapping, owned_storage, ti,
                                       /*arg_is_lvalue=*/false, strict_partial_spec,
                                       under_reference, pack_mapping);
            }
        }
        // Partial-spec mode: a `const T` / `volatile T` pattern
        // requires the arg to be top-level qualified the same way.
        // Without this, `is_const<int>` would match a `<const T>`
        // partial spec via pattern.children[0] deducing T=int.
        if (strict_partial_spec) return false;
        return deduce_pattern(*pattern.children[0], arg,
                               type_param_names, mapping, owned_storage, ti,
                               /*arg_is_lvalue=*/false, strict_partial_spec,
                               under_reference, pack_mapping);
    }

    // `Ret(Args)` / pointer-to-function shape — `T(U)` patterns
    // per [temp.deduct.type]/8: T deduces from the return slot,
    // each parameter Arg from the corresponding slot. cpplet
    // typically sees these wrapped in PointerType (`Ret (*fp)(Args)`
    // parses as `PointerType(FunctionType(...))`) — the PointerType
    // branch above peels the outer pointer first, so we land here
    // against the inner FunctionType.
    if (pattern.kind == NodeKind::FunctionType
        && arg.kind == NodeKind::FunctionType
        && pattern.children.size() >= 2 && arg.children.size() >= 2) {
        // #1983 r2 — a member function type's cv / ref qualifiers are
        // part of the type ([dcl.fct]/1) and nothing deduces them
        // ([temp.deduct.type]/8 lists no form that does): `R (C::*)()
        // const` matches only a const member, `R (C::*)()` only a
        // non-const one. Same carriers as `types_equal`.
        {
            const bool pc = pattern.keyword_id == KeywordId::Const;
            const bool ac = arg.keyword_id == KeywordId::Const;
            auto ref_of = [](const Node& n) {
                return (n.punct_id == PunctuatorId::Amp
                        || n.punct_id == PunctuatorId::LogicalAnd)
                           ? n.punct_id : PunctuatorId::Invalid;
            };
            if (pc != ac
                || pattern.is_volatile_method != arg.is_volatile_method
                || ref_of(pattern) != ref_of(arg)) {
                return false;
            }
            // A class-template argument is matched EXACTLY
            // ([temp.class.spec.match]/2), and `noexcept` is part of
            // the function type ([dcl.fct]/1): `K<R (C::*)() const>`
            // must not absorb `int (M::*)() const noexcept`. A call
            // argument keeps [conv.fctptr]'s noexcept-dropping
            // conversion, so the check is partial-spec only.
            // `K<T(U) noexcept(E)>` deduces `E` ([temp.deduct.type]/8), also
            // from the condition of another specialisation when the two are
            // ordered; that one is no match for a pattern without a condition.
            if (strict_partial_spec) {
                const Node* const pattern_cond = undecided_noexcept_condition(pattern);
                const Node* const arg_cond = undecided_noexcept_condition(arg);
                if (pattern_cond && deducible_parameter_name(*pattern_cond, type_param_names)) {
                    NodePtr value;
                    if (arg_cond) {
                        value = deep_copy(*arg_cond);
                    } else {
                        value = std::make_unique<Node>();
                        value->kind = NodeKind::BoolLit;
                        value->keyword_id = arg.is_noexcept ? KeywordId::True : KeywordId::False;
                        value->int_value = arg.is_noexcept ? 1 : 0;
                        value->start_loc = arg.start_loc;
                        value->end_loc = arg.end_loc;
                    }
                    const auto bound = mapping.find(pattern_cond->text);
                    if (bound != mapping.end()
                        && !same_deduction(pattern_cond->text, *bound->second, *value, ti)) return false;
                    if (bound == mapping.end()) {
                        owned_storage.push_back(std::move(value));
                        mapping[pattern_cond->text] = owned_storage.back().get();
                    }
                } else if (!pattern_cond != !arg_cond
                           || pattern.is_noexcept != arg.is_noexcept) {
                    return false;
                }
            }
        }
        if (!deduce_pattern(*pattern.children[0], *arg.children[0],
                             type_param_names, mapping, owned_storage, ti,
                             /*arg_is_lvalue=*/false, strict_partial_spec,
                             /*under_reference=*/false, pack_mapping)) {
            return false;
        }
        const Node& p_params = *pattern.children[1];
        const Node& a_params = *arg.children[1];
        if (p_params.kind != NodeKind::ParamList
            || a_params.kind != NodeKind::ParamList) return false;
        // [dcl.fct]/3 — a trailing C-style `...` is part of the
        // parameter-type-list, and nothing deduces it
        // ([temp.deduct.type]/8): `R(*)(...)` matches only a variadic
        // function type, `R(*)()` / `R(*)(A...)` only a non-variadic
        // one. The marker is a `VariadicEllipsis` sibling of the
        // ParamDecls, so it is compared here and left out of the
        // positional walks below (they read ParamDecls only).
        std::vector<const Node*> p_list;
        std::vector<const Node*> a_list;
        bool p_ellipsis = false;
        bool a_ellipsis = false;
        for (const auto& c : p_params.children) {
            if (c && c->kind == NodeKind::VariadicEllipsis) p_ellipsis = true;
            else p_list.push_back(c.get());
        }
        for (const auto& c : a_params.children) {
            if (c && c->kind == NodeKind::VariadicEllipsis) a_ellipsis = true;
            else a_list.push_back(c.get());
        }
        if (p_ellipsis != a_ellipsis) return false;
        const std::size_t pn = p_list.size();
        const std::size_t an = a_list.size();
        const auto adjusted_parameter = [](const Node& source) -> NodePtr {
            const Node* t = &source;
            std::vector<KeywordId> array_cv;
            for (int depth = 0; depth < 32; ++depth) {
                if (const Node* alias = value_category::alias_hop_through_pin(t)) {
                    t = alias;
                    continue;
                }
                if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
                    array_cv.push_back(t->keyword_id);
                    t = t->children[0].get();
                    continue;
                }
                break;
            }
            // [dcl.fct]/5 adjusts these parameter types before the
            // function type participates in deduction. References keep
            // their referent's qualifiers and array extent intact.
            if ((t->kind == NodeKind::ArrayType && !t->children.empty())
                || t->kind == NodeKind::FunctionType) {
                auto ptr = std::make_unique<Node>();
                ptr->kind = NodeKind::PointerType;
                ptr->start_loc = t->start_loc;
                ptr->end_loc = t->end_loc;
                auto pointee = deep_copy(t->kind == NodeKind::ArrayType ? *t->children[0] : *t);
                if (t->kind == NodeKind::ArrayType) {
                    for (KeywordId cv : array_cv) {
                        auto q = std::make_unique<Node>();
                        q->kind = NodeKind::QualifiedType;
                        q->keyword_id = cv;
                        q->children.push_back(std::move(pointee));
                        pointee = std::move(q);
                    }
                }
                ptr->children.push_back(std::move(pointee));
                return ptr;
            }
            return deep_copy(*t);
        };
        const auto deduce_parameter = [&](const Node& p, const Node& a) {
            auto pt = adjusted_parameter(p);
            auto at = adjusted_parameter(a);
            const Node* pp = pt.get();
            const Node* ap = at.get();
            owned_storage.push_back(std::move(pt));
            owned_storage.push_back(std::move(at));
            return deduce_pattern(*pp, *ap, type_param_names, mapping,
                                  owned_storage, ti, false, strict_partial_spec,
                                  false, pack_mapping);
        };
        // Helper: the pack name if a ParamDecl's type is a trailing
        // `PackExpansion(NameRef PackName)` (`Args...`); empty otherwise.
        auto param_pack_name = [](const Node* pd) -> std::string_view {
            if (!pd || pd->kind != NodeKind::ParamDecl
                || pd->children.empty() || !pd->children[0]) return {};
            const Node* t = pd->children[0].get();
            if (t->kind == NodeKind::PackExpansion
                && !t->children.empty() && t->children[0]
                && t->children[0]->kind == NodeKind::NameRef) {
                return t->children[0]->text;
            }
            // `param-list`'s CB-104 shape: the PackExpansion unwrapped,
            // the ParamDecl marked `is_pack` — what a list that ALSO
            // carries a C-style `...` folds to (`R(*)(A..., ...)`).
            if (pd->is_pack && t->kind == NodeKind::NameRef) return t->text;
            return {};
        };
        // Trailing function-parameter pack: `R(Head..., Pack...)`. The
        // leading params match positionally; the pack absorbs the
        // remaining arg params. CB-172 — `function<R(Args...)>` partial
        // spec vs `function<int(int)>`. Without this, the strict
        // arity + element-wise loop treated `Args...` as one param and
        // `deduce_pattern(PackExpansion, int)` fell through to
        // `types_equal`, so the variadic spec never matched and the
        // instantiator fell back to the (empty) primary.
        const std::string_view tail_pack =
            pn > 0 ? param_pack_name(p_list[pn - 1])
                   : std::string_view{};
        // `R(P*...)`: the pattern of the last parameter.
        const Node* tail_pattern = nullptr;
        if (const Node* last = pn > 0 ? p_list[pn - 1] : nullptr;
            last && tail_pack.empty() && last->kind == NodeKind::ParamDecl && !last->children.empty()) {
            tail_pattern = last->children[0].get();
            if (tail_pattern && tail_pattern->kind == NodeKind::PackExpansion && !tail_pattern->children.empty())
                tail_pattern = tail_pattern->children[0].get();
            else if (!last->is_pack)
                tail_pattern = nullptr;
        }
        if ((!tail_pack.empty() || tail_pattern) && pack_mapping && pn - 1 <= an) {
            for (std::size_t k = 0; k + 1 < pn; ++k) {
                const Node* pp = p_list[k];
                const Node* ap = a_list[k];
                if (!pp || !ap || pp->kind != NodeKind::ParamDecl
                    || ap->kind != NodeKind::ParamDecl
                    || pp->children.empty() || ap->children.empty()) {
                    return false;
                }
                if (!deduce_parameter(*pp->children[0], *ap->children[0])) {
                    return false;
                }
            }
            std::vector<const Node*> elements;
            for (std::size_t k = pn - 1; k < an; ++k) {
                const Node* ap = a_list[k];
                if (!ap || ap->kind != NodeKind::ParamDecl
                    || ap->children.empty() || !ap->children[0]) return false;
                owned_storage.push_back(adjusted_parameter(*ap->children[0]));
                elements.push_back(owned_storage.back().get());
            }
            if (tail_pattern)
                return deduce_expansion(*tail_pattern, elements, type_param_names, mapping, owned_storage, ti,
                                        strict_partial_spec, *pack_mapping);
            return bind_deduced_pack(*pack_mapping, tail_pack, elements, !strict_partial_spec, ti);
        }
        if (pn != an) return false;
        for (std::size_t k = 0; k < pn; ++k) {
            const Node* pp = p_list[k];
            const Node* ap = a_list[k];
            if (!pp || !ap) return false;
            if (pp->kind != NodeKind::ParamDecl
                || ap->kind != NodeKind::ParamDecl) return false;
            if (pp->children.empty() || ap->children.empty()) return false;
            if (!deduce_parameter(*pp->children[0], *ap->children[0])) {
                return false;
            }
        }
        return true;
    }

    // `Cls<P1, P2, …>` pattern against `Cls<A1, A2, …>` arg — deduce
    // each parameter from the corresponding position. Required for
    // function-template params whose type wraps a class template
    // (`template<class It> void f(counted_iterator<It> x);`) being
    // called with a class-typed prvalue (`f(counted_iterator<int*>{p, 5})`).
    // Heads must match by leaf-name; cpplet's parser uses both the
    // bare `NameRef` head and the qualified `QualifiedName(..., NameRef)`
    // head depending on whether the source qualified the type
    // (`counted_iterator<…>` vs `std::counted_iterator<…>`).
    // [temp.deduct.call]/4.3 — a NON-template class argument derived
    // from a specialization of P's template (`struct X : B<char>` for
    // `B<T>&`); the TemplateId-vs-TemplateId arm below covers a derived
    // class template (w59-r2).
    if (pattern.kind == NodeKind::TemplateId && !strict_partial_spec
        && (arg.kind == NodeKind::NameRef
            || arg.kind == NodeKind::QualifiedName)
        && t_derived_base_ctx && t_derived_base_ctx->pattern == &pattern
        && deduce_from_derived_base(pattern, arg, arg_in, type_param_names, mapping,
                                    owned_storage, pack_mapping, ti)) {
        return true;
    }
    if (pattern.kind == NodeKind::TemplateId
        && arg.kind == NodeKind::TemplateId
        && pattern.children.size() >= 2
        && arg.children.size() >= 2) {
        auto leaf_name = [](const Node& head) -> std::string_view {
            if (head.kind == NodeKind::NameRef) return head.text;
            if (head.kind == NodeKind::QualifiedName
                && !head.children.empty()
                && head.children.back()
                && head.children.back()->kind == NodeKind::NameRef) {
                return head.children.back()->text;
            }
            return {};
        };
        const std::string_view p_name = leaf_name(*pattern.children[0]);
        const std::string_view a_name = leaf_name(*arg.children[0]);
        const Declaration* pattern_primary = class_template_primary(*pattern.children[0]);
        const Declaration* argument_primary = class_template_primary(*arg.children[0]);
        // An alias template may have the name of the class template it stands for: `pmr::basic_string<char>`
        // is `std::basic_string` with another allocator, and its arguments are not that class's.
        const bool distinct_primaries = (pattern_primary && argument_primary
                                         && pattern_primary != argument_primary
                                         && pattern_primary->ast_node != argument_primary->ast_node)
            || (pattern_primary && template_id_names_alias_template(arg))
            || (argument_primary && template_id_names_alias_template(pattern));

        // Template-template parameter head ([temp.deduct.type]/9):
        // `C<T>` against a `Holder<int>` argument deduces C = Holder
        // *and* T = int. The head names a template parameter, so it
        // can never match the argument's head by name — bind it to
        // the argument's template-name node and fall through to the
        // positional argument deduction below. Only reachable when
        // the caller registered the template-template param in
        // `type_param_names` (the per-call path does; partial
        // ordering deliberately doesn't). #683.
        const bool head_is_template_param =
            deducible_parameter_name(*pattern.children[0], type_param_names);
        // The argument whose list the positional deduction below reads:
        // the arg itself, or — under a template-template parameter
        // head — its DEFAULT-COMPLETED copy.
        const Node* arg_list_owner = &arg;
        if (head_is_template_param) {
            if (a_name.empty()) return false;
            // c6-r3 (#1657) — the ttp is bound to the class template
            // the argument DENOTES, never to the head as spelled. An
            // alias-template-id argument is transparent ([temp.alias]/2:
            // `AV<int>` IS `V2<int>`): expand it through the ONE alias
            // expander the pattern side uses and deduce against the
            // target. A head that still names no class template the
            // arm can read — an alias the expander cannot reduce, a
            // member template reached through a qualifier
            // (`Outer<char>::In<int>`, whose defaults are spelled in
            // the instance's arguments) — REFUSES the binding: binding
            // the spelling would let one type pick two specialisations.
            {
                const Node& ahead = *arg.children[0];
                const Declaration* ad = ahead.resolved_decl;
                if (!ad && ahead.kind == NodeKind::QualifiedName
                    && !ahead.children.empty() && ahead.children.back()) {
                    ad = ahead.children.back()->resolved_decl;
                }
                if (ad && ad->ast_node
                    && ad->ast_node->kind == NodeKind::UsingAliasDecl
                    && ad->template_decl_node) {
                    static thread_local int alias_depth = 0;
                    if (alias_depth >= 16) return false;
                    NodePtr expanded = expand_alias_template_pattern(arg, *ad);
                    if (!expanded || expanded->kind != NodeKind::TemplateId) {
                        return false;
                    }
                    ++alias_depth;
                    const bool ok = deduce_pattern(
                        pattern, *expanded, type_param_names, mapping,
                        owned_storage, ti, arg_is_lvalue, strict_partial_spec,
                        under_reference, pack_mapping);
                    --alias_depth;
                    owned_storage.push_back(std::move(expanded));
                    return ok;
                }
                // A head that is itself a template PARAMETER (partial
                // ordering deduces one spec's pattern from another's:
                // `Tm<U, int>` with `Tm` the other spec's ttp) or an
                // unpinned bare name keeps the as-spelled binding.
                if (!class_template_primary(ahead)
                    && (ahead.kind == NodeKind::QualifiedName
                        || (ad && ad->kind != DeclKind::TemplateParam))) {
                    return false;
                }
            }
            // c6-r2 (#1657) — [temp.arg.template]/3: the argument
            // template must FIT the ttp's own parameter list before it
            // can be bound (`template<class, class...> class Tm` vs
            // `Arr<class, int N>` → no binding). Checked when the
            // caller's `TtpParamListScope` declares this ttp and the
            // argument's head is pinned to a class template.
            if (const Node* ttp = current_ttp_named(p_name)) {
                const Declaration* aprim =
                    class_template_primary(*arg.children[0]);
                const Node* p_list =
                    !ttp->children.empty() ? ttp->children[0].get() : nullptr;
                const Node* a_list =
                    aprim && !aprim->template_decl_node->children.empty()
                        ? aprim->template_decl_node->children[0].get()
                        : nullptr;
                if (p_list && a_list
                    && p_list->kind == NodeKind::TemplateParamList
                    && a_list->kind == NodeKind::TemplateParamList
                    && !argument_template_fits_ttp(*p_list, *a_list)) {
                    return false;
                }
            }
            // [temp.deduct.type]/9 deduces `Tm<T, Rest...>` against the
            // argument's COMPLETE list ([temp.arg]/9): `V<int>` and
            // `V<int, D<int>>` are one type and one list, and a pack
            // carries the defaulted tail (`Rest...` over `M<int, long>`
            // with two defaults is four long, not two). The ONE
            // completer (specialize.cpp `fill_defaulted_args`).
            if (NodePtr completed = complete_defaulted_template_args(arg, ti)) {
                arg_list_owner = completed.get();
                owned_storage.push_back(std::move(completed));
            }
            auto it = mapping.find(p_name);
            if (it == mapping.end()) {
                owned_storage.push_back(deep_copy(*arg.children[0]));
                mapping[p_name] = owned_storage.back().get();
            } else if (!it->second || leaf_name(*it->second) != a_name) {
                return false;
            }
        } else if (p_name.empty() || p_name != a_name || distinct_primaries) {
            // The pattern head may be an ALIAS template whose target
            // names the arg's class (`index_sequence<I...>` =
            // `integer_sequence<size_t, I...>` vs an
            // `integer_sequence<...>` arg) — expand one level and
            // retry before giving up (#352).
            const Node& head = *pattern.children[0];
            const Declaration* hd = head.resolved_decl;
            if (!hd && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back()) {
                hd = head.children.back()->resolved_decl;
            }
            if (hd && hd->ast_node
                && hd->ast_node->kind == NodeKind::UsingAliasDecl
                && hd->template_decl_node) {
                if (NodePtr expanded =
                        expand_alias_template_pattern(pattern, *hd)) {
                    const bool ok = deduce_pattern(
                        *expanded, arg, type_param_names, mapping,
                        owned_storage, ti, arg_is_lvalue, strict_partial_spec,
                        under_reference, pack_mapping);
                    owned_storage.push_back(std::move(expanded));
                    if (ok) return true;
                }
            }
            // #2067 — the ARGUMENT's head may be an alias TEMPLATE
            // whose target is a member typedef of a class template:
            // `std::move(u)` has the type `remove_reference_t<
            // unique_ptr<D>&>&&`, and `[temp.alias]/2` makes that id
            // the class it denotes. The one-level expander above
            // yields `typename remove_reference<…>::type` (no
            // TemplateId), so `template<class U, class E> f(
            // unique_ptr<U, E>&&)` never deduced from `std::move(x)`
            // and a converting move ctor template was never a
            // candidate (a silent bitwise copy took its place).
            // Reduce the argument through the ONE reducer the
            // registry key and `lower_type` use
            // (`try_reduce_alias_template_id`, ≤ 8 hops) and deduce
            // against the class it names. Needs the SymbolTable the
            // per-call loop publishes; one-sided — only a deduction
            // that was about to FAIL is retried.
            if (!strict_partial_spec && t_derived_base_ctx
                && t_derived_base_ctx->st) {
                const Node& ahead = *arg.children[0];
                const Declaration* ad = ahead.resolved_decl;
                if (!ad && ahead.kind == NodeKind::QualifiedName
                    && !ahead.children.empty() && ahead.children.back()) {
                    ad = ahead.children.back()->resolved_decl;
                }
                if (ad && ad->ast_node
                    && ad->ast_node->kind == NodeKind::UsingAliasDecl
                    && ad->template_decl_node) {
                    NodePtr reduced;
                    const Node* cur = &arg;
                    for (int hop = 0; hop < 8 && cur
                         && cur->kind == NodeKind::TemplateId; ++hop) {
                        NodePtr r = try_reduce_alias_template_id(
                            *cur, *t_derived_base_ctx->st);
                        if (!r) break;
                        reduced = std::move(r);
                        cur = reduced.get();
                    }
                    if (reduced && reduced->kind != NodeKind::ReferenceType
                        && reduced->kind != NodeKind::QualifiedType) {
                        static thread_local int reduce_depth = 0;
                        if (reduce_depth < 16) {
                            ++reduce_depth;
                            const bool ok = deduce_pattern(
                                pattern, *reduced, type_param_names,
                                mapping, owned_storage, ti, arg_is_lvalue,
                                strict_partial_spec, under_reference,
                                pack_mapping);
                            --reduce_depth;
                            owned_storage.push_back(std::move(reduced));
                            if (ok) return true;
                        }
                    }
                }
            }
            // [temp.deduct.call]/4.3 — the argument's class may be
            // DERIVED from a specialization of P's template (w59-r2).
            if (!strict_partial_spec
                && deduce_from_derived_base(pattern, arg, arg_in, type_param_names,
                                            mapping, owned_storage,
                                            pack_mapping, ti)) {
                return true;
            }
            return false;
        }
        const Node& p_args = *pattern.children[1];
        if (arg_list_owner->children.size() < 2
            || !arg_list_owner->children[1]) return false;
        const Node& a_args = *arg_list_owner->children[1];
        if (p_args.kind != NodeKind::TemplateArgList
            || a_args.kind != NodeKind::TemplateArgList) return false;
        // CB-144 — variadic class-template head deduction:
        // `tuple<Types...>` pattern against `tuple<int, double,
        // char>` arg. When the pattern's last template-arg is a
        // `PackExpansion(NameRef pack-name)`, the leading non-pack
        // pattern slots match arg slots positionally; remaining arg
        // slots accumulate into the pack mapping for substitution
        // later. Requires `pack_mapping` to be supplied by the
        // outer deduction (function-template-arg deduction does so).
        // Without a pack the strict arity check below applies.
        const std::size_t pn = p_args.children.size();
        const std::size_t an = a_args.children.size();
        const Declaration* primary = class_template_primary(*pattern.children[0]);
        const Node* primary_params = primary && primary->template_decl_node
            && !primary->template_decl_node->children.empty()
            ? primary->template_decl_node->children[0].get() : nullptr;
        // Under a template template parameter's name the argument's template
        // declares the slots.
        const Node* slot_params = primary_params;
        if (!slot_params) {
            const Declaration* given = class_template_primary(*arg_list_owner->children[0]);
            if (given && given->template_decl_node && !given->template_decl_node->children.empty())
                slot_params = given->template_decl_node->children[0].get();
        }
        auto slot_type_fits = [&](const Node& pattern_slot, std::size_t k) {
            if (pattern_slot.kind != NodeKind::NameRef || !slot_params) return true;
            std::vector<const Node*> list;
            for (const auto& a : a_args.children) list.push_back(a.get());
            return match_nttp_slot_type(pattern_slot, slot_params, list, k, type_param_names,
                                        mapping, owned_storage, ti, pack_mapping);
        };
        auto match_slot = [&](std::size_t k) {
            const Node* pp = p_args.children[k].get();
            const Node* ap = a_args.children[k].get();
            if (!pp || !ap || !slot_type_fits(*pp, k)) return false;
            // A default such as N = sizeof(T) is a non-deduced value:
            // compare it after substituting the earlier type bindings.
            // Fixed-type parameters compare values; placeholder NTTPs
            // retain their distinct typed-identity rules (#2163): the
            // spelling the registry key gives each side.
            if (primary_params && k < primary_params->children.size()
                && primary_params->children[k]
                && primary_params->children[k]->kind == NodeKind::TemplateNonTypeParam
                && !(deducible_parameter_name(*pp, type_param_names))) {
                const Node& param = *primary_params->children[k];
                const bool by_value = semantics::nttp_identity_of_param(param)
                                      == semantics::NttpIdentity::Value;
                auto sub = pack_mapping ? substitute(*pp, mapping, *pack_mapping, ti)
                                        : substitute(*pp, mapping, ti);
                if (!by_value && sub.ok && sub.tree && !tree_has_dependent_name_ref(*sub.tree)) {
                    // `integral_constant<T, 1>` against `<int, 1u>`: `T V` has the
                    // type given for `T`.
                    const std::size_t t = canonical::nttp_param_type_index(&param, primary_params);
                    const Node* const type = t < k ? a_args.children[t].get() : nullptr;
                    std::string ps, as;
                    if (canonical::spell_nttp_argument(*sub.tree, param, ps, ti, type)
                        && canonical::spell_nttp_argument(*ap, param, as, ti, type)) return ps == as;
                }
                if (by_value && sub.ok && sub.tree) {
                    const auto pv = semantics::nttp_value(*sub.tree, ti);
                    const auto av = semantics::nttp_value(*ap, ti);
                    if (pv && av) return *pv == *av;
                }
                // `S<T, In<sizeof(Bx<T>)>>` against `S<U*, In<sizeof(Bx<U*>)>>`
                // ([temp.func.order]): one expression once `T` is `U*`.
                if (strict_partial_spec && sub.ok && sub.tree && types_equal_with_identity(*sub.tree, *ap, ti))
                    return true;
            }
            // A template argument is matched as a TYPE
            // ([temp.deduct.type]/8 `TT<T>`): the array / function decay
            // of [temp.deduct.call]/2 belongs to the call ARGUMENT and
            // never reaches a slot of its template-argument list, so the
            // slot passes `under_reference` (the flag that suppresses
            // the bare-T decay), as the `P*` and `M C::*` arms do. It
            // passed false, and `box<T>` against `box<int[]>` bound T to
            // `int*`: the substituted parameter `box<int*>` ranked
            // incompatible, `f(const box<T>&)` lost to `f(...)`, and an
            // `operator==(const up<T, D>&, nullptr_t)` was never a
            // candidate for `up<int[]>` (#3038 round 2).
            if (deduce_pattern(*pp, *ap, type_param_names, mapping,
                               owned_storage, ti, false,
                               strict_partial_spec,
                               /*under_reference=*/true, pack_mapping)) return true;
            // `Str<char, T>` against `Str<ct>`, where `ct` is a member of an instance that ends in an alias
            // template (`iterator_traits<const char*>::value_type`): the registry key reads what it names.
            return !strict_partial_spec && same_canonical_type(*pp, *ap, ti);
        };
        const bool pattern_tail_is_pack = pn > 0
            && p_args.children[pn - 1]
            && p_args.children[pn - 1]->kind == NodeKind::PackExpansion
            && !p_args.children[pn - 1]->children.empty()
            && p_args.children[pn - 1]->children[0]
            && p_args.children[pn - 1]->children[0]->kind == NodeKind::NameRef;
        if (pattern_tail_is_pack && pack_mapping && pn - 1 <= an) {
            // Match leading slots positionally.
            for (std::size_t k = 0; k + 1 < pn; ++k) {
                if (!match_slot(k)) return false;
            }
            for (std::size_t k = pn - 1; k < an; ++k) {
                if (!slot_type_fits(*p_args.children[pn - 1]->children[0], k)) return false;
            }
            // Accumulate the rest into the pack name. Deep-copy each
            // arg slot into owned_storage so the pointers we store
            // outlive the caller's stack-local `inferred` NodePtr
            // (which is destroyed on the next loop iteration in
            // deduce_template_args). Without this the pack_mapping
            // entries dangle and substitute reads garbage memory.
            const std::string_view pack_name =
                p_args.children[pn - 1]->children[0]->text;
            // CB-223: when the SAME pack appears in more than one
            // parameter type (`f(const X<T...>&, const Y<T...>&)`), the
            // first parameter already filled `slot`. A second match must
            // CONSISTENCY-CHECK against that binding, not append onto it
            // (appending doubled `T...` to `int,int,int,int` and the
            // call instantiated nothing). Mirrors the bare-T param's
            // already-bound check.
            std::vector<const Node*> elements;
            for (std::size_t k = pn - 1; k < an; ++k) {
                if (!a_args.children[k]) return false;
                owned_storage.push_back(deep_copy(*a_args.children[k]));
                elements.push_back(owned_storage.back().get());
            }
            return bind_deduced_pack(*pack_mapping, pack_name, elements, !strict_partial_spec, ti);
        }
        // `P<Bs*...>`, `P<pair<A, B>...>`.
        if (pn > 0 && pack_mapping && pn - 1 <= an && p_args.children[pn - 1]
            && p_args.children[pn - 1]->kind == NodeKind::PackExpansion
            && !p_args.children[pn - 1]->children.empty()
            && p_args.children[pn - 1]->children[0]) {
            for (std::size_t k = 0; k + 1 < pn; ++k) {
                if (!match_slot(k)) return false;
            }
            std::vector<const Node*> rest;
            for (std::size_t k = pn - 1; k < an; ++k) rest.push_back(a_args.children[k].get());
            return deduce_expansion(*p_args.children[pn - 1]->children[0], rest, type_param_names, mapping,
                                    owned_storage, ti, strict_partial_spec, *pack_mapping);
        }
        if (pn != an) {
            // #2128 — [temp.arg]/9: a template-id's omitted trailing
            // arguments ARE its defaults, so `C<T>` (P) against
            // `C<long, int>` (A, `template<class T, class A = int>`) is
            // `C<T, int>` against `C<long, int>`, not an arity mismatch.
            // The short side is completed by the ONE completer
            // (specialize.cpp `fill_defaulted_args`, which the partial-
            // spec matcher and the template-template arm above already
            // use): the PATTERN with the deducible names opaque — a
            // default that merely SPELLS one of them is not completed,
            // exactly the partial-spec rule — and a dependent default
            // (`A = T*`) arrives substituted with the pattern's own
            // argument, so it is a deduced context like any written one.
            // A completed argument may leave zero arguments for a
            // pattern's trailing pack (#2167).
            NodePtr p_full;
            NodePtr a_full;
            if (pn < an) {
                p_full = complete_defaulted_template_args(pattern,
                                                          &type_param_names, ti);
            } else {
                a_full = complete_defaulted_template_args(*arg_list_owner, ti);
            }
            const Node& p2 = p_full ? *p_full : pattern;
            const Node& a2 = a_full ? *a_full : *arg_list_owner;
            if ((!p_full && !a_full) || p2.children.size() < 2
                || a2.children.size() < 2 || !p2.children[1]
                || !a2.children[1]
                || (p2.children[1]->children.size()
                        != a2.children[1]->children.size()
                    && !(pattern_tail_is_pack && pack_mapping
                         && p2.children[1]->children.size() - 1
                                <= a2.children[1]->children.size()))) {
                return false;
            }
            const bool ok = deduce_pattern(p2, a2, type_param_names, mapping,
                                           owned_storage, ti, arg_is_lvalue,
                                           strict_partial_spec,
                                           under_reference, pack_mapping);
            if (p_full) owned_storage.push_back(std::move(p_full));
            if (a_full) owned_storage.push_back(std::move(a_full));
            return ok;
        }
        for (std::size_t k = 0; k < pn; ++k) {
            if (!match_slot(k)) return false;
        }
        return true;
    }

    // Alias-template TemplateId pattern: `remove_reference_t<T>&`
    // and friends. cpplet doesn't materialise the underlying
    // class instance (`remove_reference<int>`) eagerly, so we
    // can't resolve `typename ::type` at deduce time — but we
    // also can't reject the candidate: that would make every
    // `std::forward<T>(x)` / `my_forward<T>(x)` call dispatch
    // fail at the picker. Accept the pattern as a wildcard
    // match here; downstream `rank_template_candidate` runs
    // `conversion_rank` against the substituted pattern, which
    // already has the alias-template peel + fallback that
    // landed for CB-10 / CB-11. The post-deduction rank step is
    // the one that actually ranks the candidates.
    if (pattern.kind == NodeKind::TemplateId
        && pattern.children.size() >= 2
        && pattern.children[0]) {
        const Node& head = *pattern.children[0];
        const Declaration* head_decl = nullptr;
        if (head.kind == NodeKind::NameRef) {
            head_decl = head.resolved_decl;
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty()
                   && head.children.back()) {
            head_decl = head.resolved_decl;
            if (!head_decl) {
                head_decl = head.children.back()->resolved_decl;
            }
        }
        if (head_decl && head_decl->ast_node
            && head_decl->ast_node->kind == NodeKind::UsingAliasDecl
            && head_decl->template_decl_node) {
            // The id is the type it stands for ([temp.alias]/2), so the target
            // decides (#352); an alias the expander cannot read accepts anything.
            if (NodePtr expanded = expand_alias_template_pattern(pattern, *head_decl)) {
                const Node& target = *expanded;
                owned_storage.push_back(std::move(expanded));
                return deduce_pattern(target, arg, type_param_names, mapping, owned_storage, ti,
                                      arg_is_lvalue, strict_partial_spec, under_reference, pack_mapping);
            }
            if (strict_partial_spec) ++g_strict_wildcard_accepts;
            return true;
        }
    }
    // Non-deducible context: `typename Cls<T>::member` /
    // `typename T::member` in a function-parameter type. Per
    // [temp.deduct.type]/5, names like these don't participate in
    // template-argument deduction — they're "non-deduced contexts".
    // Failing the whole candidate when we hit one would reject
    // perfectly viable calls (`std::next(it, 3)` whose second
    // param is `typename iterator_traits<InputIt>::difference_type`).
    // Accept the position as a wildcard; the post-deduction
    // `rank_template_candidate` substitutes and `conversion_rank`
    // does the actual compatibility check on the resolved type.
    // CB-55.
    //
    // Partial ordering and partial-specialization matching
    // (`strict_partial_spec`) have no such downstream rank step — the
    // wildcard IS the answer there — so a pattern we can prove
    // concrete (`ns::Foo`: no dependent name in the path, resolver pin
    // present) falls through to the structural / same-declaration
    // checks below instead. #351.
    if (pattern.kind == NodeKind::QualifiedName) {
        const bool concrete = strict_partial_spec
            && !qualified_pattern_is_dependent(pattern, type_param_names)
            && pinned_leaf_decl(pattern) != nullptr;
        if (!concrete) {
            if (strict_partial_spec) ++g_strict_wildcard_accepts;
            return true;
        }
    }
    // #746 — a `decltype-specifier` is a non-deduced context by the
    // same [temp.deduct.type]/5 bullet as the qualified name above,
    // and the detection idiom is written with it:
    //   template<class T> struct HasGo<T, decltype(void(&T::go))> {};
    // Deduction binds nothing inside the parentheses, so the position
    // has to be accepted as a wildcard — falling through to the
    // structural checks compared a `DecltypeExpr` pattern against the
    // `void` the caller actually wrote and rejected the spec outright,
    // which is why the trait was constant-FALSE rather than merely
    // over-eager. Only when the operand is dependent: a concrete
    // `decltype(e)` pattern names one fixed type and keeps its
    // structural comparison (#893's `K<decltype(y)>` rows).
    // What stops this wildcard from matching everything is the
    // post-match gate in specialize.cpp: the members the operand
    // spells off a deduced binding must exist.
    if (pattern.kind == NodeKind::DecltypeExpr
        && qualified_pattern_is_dependent(pattern, type_param_names)) {
        if (strict_partial_spec) ++g_strict_wildcard_accepts;
        return true;
    }
    // Non-template-param NameRef pattern that names a `using` /
    // `typedef` alias to a structural type — peel the alias and
    // recurse so e.g. a class-scope `using It = T*;` declared
    // alongside `template<class In> insert(It pos, In first, In
    // last)` deduces from `int*` arg by unwrapping `It` to `int*`
    // and recursing against the PointerType pattern. Without this,
    // the candidate's first param ranks as kRankIncompat and the
    // picker drops the only viable overload. CB-105.
    // #3267 — the SAME namespace-scope alias on both sides (`X<T, S>`
    // against `X<int, S>`, or the inner `I` of `D<I>` against `D<I>`,
    // with `using S = D<I>; using I = long;`) is one type by
    // identity. The peel below unwraps only the PATTERN, so it compared
    // `D<I>` against the NAME `S` (and `long` against the name `I`)
    // structurally and missed — the identity check after it was never
    // reached.
    // `std::ostream` on both sides is the same case: its leaf holds the pin.
    const auto is_name = [](const Node& n) {
        return n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName;
    };
    const Declaration* const named = is_name(pattern) && is_name(arg) ? pinned_leaf_decl(pattern) : nullptr;
    if (named && named == pinned_leaf_decl(arg)
        && named->ast_node
        && (named->ast_node->kind == NodeKind::UsingAliasDecl
            || named->ast_node->kind == NodeKind::TypedefDecl)
        && named->owning_scope
        && (named->owning_scope->kind == ScopeKind::Namespace
            || named->owning_scope->kind == ScopeKind::Global)
        && !deducible_parameter_name(pattern, type_param_names)) {
        return true;
    }
    if (pattern.kind == NodeKind::NameRef
        || pattern.kind == NodeKind::QualifiedName) {
        const Node* peeled = unwrap_alias_step(&pattern);
        if (peeled && peeled != &pattern) {
            return deduce_pattern(*peeled, arg,
                                   type_param_names, mapping, owned_storage, ti,
                                   arg_is_lvalue, strict_partial_spec,
                                   under_reference);
        }
    }
    // CB-131: pattern and arg are non-template name references —
    // accept the match when both resolve to the same Declaration.
    // Lets a namespace-scope template parameter typed `byte`
    // (`namespace ns { template<class I> I to_integer(byte b); }`)
    // accept a call-site arg of type `ns::byte`: the param-type's
    // NameRef carries the EnumDecl pin, the arg's inferred type
    // is a QualifiedName whose leaf carries the same pin. Without
    // this check the picker falls through to literal-kind
    // `types_equal` and rejects every same-name-different-spelling
    // pair (NameRef vs QualifiedName).
    if ((pattern.kind == NodeKind::NameRef
          || pattern.kind == NodeKind::QualifiedName)
        && (arg.kind == NodeKind::NameRef
             || arg.kind == NodeKind::QualifiedName)) {
        const Declaration* pd = pinned_leaf_decl(pattern);
        const Declaration* ad = pinned_leaf_decl(arg);
        // wave d20 F13 — a member of a class-template INSTANCE
        // (`V<int>::it`) pins its leaf to the PRIMARY's member, which
        // every instance shares: `V<long>::it` is the same declaration
        // and a different type. Two such names are one type only when
        // their template-id qualifiers are one key.
        auto instance_head = [](const Node& n) -> const Node* {
            if (n.kind != NodeKind::QualifiedName || n.children.size() < 2)
                return nullptr;
            const Node* h = n.children[n.children.size() - 2].get();
            return h && h->kind == NodeKind::TemplateId ? h : nullptr;
        };
        const Node* ph = instance_head(pattern);
        const Node* ah = instance_head(arg);
        bool heads_differ = false;
        if (ph && ah) {
            std::string pk, ak;
            heads_differ =
                canonical::spell(*ph, canonical::registry_key(ti), pk,
                                 canonical::Pos::Arg)
                && canonical::spell(*ah, canonical::registry_key(ti), ak,
                                    canonical::Pos::Arg)
                && pk.find("<expr>") == std::string::npos
                && ak.find("<expr>") == std::string::npos
                && pk != ak;
        }
        // Only a member CLASS differs per instance; a member alias may
        // name one type for every instance (`using size_type = long;`).
        const bool same_member_class =
            pd && ad && (pd == ad || (pd->ast_node && pd->ast_node == ad->ast_node))
            && pd->kind == DeclKind::Type && pd->ast_node
            && pd->ast_node->kind == NodeKind::ClassDecl;
        const bool instances_differ = heads_differ && same_member_class;
        if (pd && ad && !instances_differ) {
            if (pd == ad) return true;
            if (pd->ast_node && pd->ast_node == ad->ast_node) return true;
        }
        if (strict_partial_spec && instances_differ) return false;
        // #1598 (point 2) / #3267 — a class named on one side and an
        // ALIAS of it on the other (`a::D` against `AD` with `using AD
        // = a::D;`) is one type ([dcl.typedef]/2). The peel above
        // unwraps only the PATTERN, so partial ordering of
        // `X<T, a::D>` against `X<T*, AD>` deduced one direction and
        // not the other, read the pair as unordered, and fell to the
        // primary. Both sides read to the class their alias chains end
        // on (`peel_alias_target`'s terminal class name); the same
        // namespace-scope class or enumeration declaration is a match.
        if (!instances_differ) {
            auto terminal = [](const Node& n) -> const Declaration* {
                auto named_type = [](const Declaration* d) {
                    return d && d->ast_node
                           && (d->ast_node->kind == NodeKind::ClassDecl
                               || d->ast_node->kind == NodeKind::EnumDecl)
                           && d->owning_scope
                           && (d->owning_scope->kind == ScopeKind::Namespace
                               || d->owning_scope->kind == ScopeKind::Global);
                };
                const Declaration* d = pinned_leaf_decl(n);
                if (named_type(d)) return d;
                const Node* t = canonical::peel_alias_target(n);
                if (!t || (t->kind != NodeKind::NameRef
                           && t->kind != NodeKind::QualifiedName)) {
                    return nullptr;
                }
                d = pinned_leaf_decl(*t);
                return named_type(d) ? d : nullptr;
            };
            const Declaration* tp = terminal(pattern);
            if (tp && tp == terminal(arg)
                && !deducible_parameter_name(pattern, type_param_names)) {
                return true;
            }
        }
    }
    // `size_t`-family equivalence: a concrete `size_t` / `size_type`
    // parameter (which resolves through `using size_t =
    // decltype(sizeof(0))`) matches an `unsigned long` argument. These
    // are the same type; without this a `(It, size_type)` ctor fails to
    // deduce against a builtin-typed count. CB-143.
    if (denotes_size_t(pattern, ti) && denotes_size_t(arg, ti)) return true;
    // A non-deduced parameter position of builtin arithmetic type is
    // not a deduction constraint at all — [temp.deduct.call]/4 only
    // requires the argument to be *convertible* there, and every
    // arithmetic type converts to every other. Requiring structural
    // equality dropped `span<T>(It, size_type)` for an `int` count, so
    // only the `(It, End)` sentinel ctor stayed viable and `span<int>
    // s(arr, 5)` evaluated `5 - arr` (#269). CB-143 above covered just
    // the size_t/`unsigned long` pair of this same rule.
    //
    // NOT in `strict_partial_spec` mode: partial ordering
    // ([temp.func.order]/4) and partial-specialization matching treat
    // the other side's parameters as unique synthesized types and need
    // exact identity, which is what makes `(It, size_type)` come out
    // more specialised than `(It, End)` once both deduce.
    if (!strict_partial_spec
        && denotes_arithmetic(pattern) && denotes_arithmetic(arg)) {
        return true;
    }
    // #1561 (wave d20) — two names spelled alike may name DIFFERENT
    // classes: `template<class T> struct X<T, ::D>` against the request
    // `X<int, D>` whose filled default `D` is `a::D` (the template's
    // own namespace). `types_equal` below compares the written text
    // (`D` = `D`), so `a::X<int>` was built from that partial
    // specialisation. Both pinned and not the same declaration (the
    // CB-131 check above): when their registry keys — the identity
    // spelling, aliases peeled, namespace-qualified at an argument
    // position — are both spellable and differ, they are different
    // types ([temp.type]/1). Partial-specialisation matching and
    // partial ordering only, the exact-identity legs.
    if (strict_partial_spec
        && (pattern.kind == NodeKind::NameRef
            || pattern.kind == NodeKind::QualifiedName)
        && (arg.kind == NodeKind::NameRef
            || arg.kind == NodeKind::QualifiedName)
        && pinned_leaf_decl(pattern) && pinned_leaf_decl(arg)) {
        std::string ps, as;
        auto spelled = [](const std::string& x) {
            return !x.empty() && x.find("<expr>") == std::string::npos
                && x.find(canonical::kAliasDepthExceeded) == std::string::npos;
        };
        if (canonical::spell(pattern, canonical::registry_key(ti), ps,
                             canonical::Pos::Arg)
            && canonical::spell(arg, canonical::registry_key(ti), as,
                                canonical::Pos::Arg)
            && spelled(ps) && spelled(as) && ps != as) {
            return false;
        }
    }
    // Pattern is a non-template type — match must be structural.
    return types_equal_with_identity(pattern, arg, ti);
}

bool deduce_expansion(const Node& element, const std::vector<const Node*>& given,
                      const std::unordered_set<std::string_view>& type_param_names, SubstitutionMap& mapping,
                      std::vector<NodePtr>& owned_storage, const target::TargetInfo& ti, bool strict_partial_spec,
                      SubstitutionPackMap& pack_mapping) {
    std::vector<std::string_view> packs;
    if (t_ttp_param_list) packs = expanded_packs(*t_ttp_param_list, element);
    if (packs.empty()) {   // ordering: the names nothing has bound
        const std::function<void(const Node&)> collect = [&](const Node& n) {
            if (n.kind == NodeKind::PackExpansion) return;
            if (n.kind == NodeKind::NameRef && type_param_names.count(n.text)
                && !mapping.count(n.text)
                && std::find(packs.begin(), packs.end(), n.text) == packs.end())
                packs.push_back(n.text);
            for (const auto& c : n.children) if (c) collect(*c);
        };
        collect(element);
    }
    if (packs.empty()) return false;
    std::vector<std::vector<const Node*>> elements(packs.size());
    for (const Node* one_given : given) {
        if (one_given && one_given->kind == NodeKind::PackExpansion && !one_given->children.empty())
            one_given = one_given->children[0].get();
        if (!one_given) return false;
        SubstitutionMap one = mapping;
        SubstitutionPackMap nested;
        for (std::string_view name : packs) one.erase(name);
        if (!deduce_pattern(element, *one_given, type_param_names, one, owned_storage, ti,
                            false, strict_partial_spec, /*under_reference=*/true, &nested)
            || !nested.empty()) return false;
        for (std::size_t p = 0; p < packs.size(); ++p) {
            const auto it = one.find(packs[p]);
            if (it == one.end() || !it->second) return false;
            owned_storage.push_back(deep_copy(*it->second));
            elements[p].push_back(owned_storage.back().get());
            one.erase(it);
        }
        mapping = std::move(one);
    }
    for (std::size_t p = 0; p < packs.size(); ++p)
        if (!bind_deduced_pack(pack_mapping, packs[p], elements[p], !strict_partial_spec, ti)) return false;
    return true;
}



// w59-r2 (#1515) — see `DerivedBaseCtx`. Walks the argument class's
// bases (recursively, through the INSTANCE's substituted base
// specifiers) for specializations of P's class template, deduces P
// against each distinct one and succeeds only when EXACTLY ONE does
// ([temp.deduct.call]/5: more than one possible deduced A is a
// deduction failure).
bool deduce_from_derived_base(
        const Node& pattern, const Node& arg, const Node& arg_as_written,
        const std::unordered_set<std::string_view>& type_param_names,
        SubstitutionMap& mapping, std::vector<NodePtr>& owned_storage,
        SubstitutionPackMap* pack_mapping, const target::TargetInfo& ti) {
    const DerivedBaseCtx* ctx = t_derived_base_ctx;
    if (!ctx || ctx->pattern != &pattern || !ctx->st) return false;
    if (pattern.kind != NodeKind::TemplateId || pattern.children.empty()
        || !pattern.children[0]) {
        return false;
    }
    // A template-parameter head (`C<T>`, #683) has no class to walk to.
    if (deducible_parameter_name(*pattern.children[0], type_param_names)) {
        return false;
    }
    const Declaration* p_prim = class_template_primary(*pattern.children[0]);
    if (!p_prim) return false;
    SymbolTable& st = *ctx->st;
    const Declaration* cls =
        resolve_class_decl_for_type(&arg, st, ctx->scope, nullptr);
    // The argument as WRITTEN (an alias name, `std::ofstream`) carries
    // the pin whose own scope names the class it stands for.
    if (!cls && &arg_as_written != &arg) {
        cls = resolve_class_decl_for_type(&arg_as_written, st, ctx->scope,
                                          nullptr);
    }
    // A class-template INSTANCE is filed in its primary's owning scope,
    // which the call site's scope need not see unqualified (`std::` from
    // a user `main`): ask there too.
    if (!cls && arg.kind == NodeKind::TemplateId && !arg.children.empty()
        && arg.children[0]) {
        if (const Declaration* a_prim =
                class_template_primary(*arg.children[0])) {
            if (a_prim->owning_scope && a_prim->owning_scope != ctx->scope) {
                cls = resolve_class_decl_for_type(&arg, st,
                                                  a_prim->owning_scope,
                                                  nullptr);
            }
        }
    }
    if (!cls || cls->template_decl_node) return false;
    std::vector<const Node*> found;
    std::vector<const Declaration*> found_decls;
    std::vector<NodePtr> walk_storage;
    std::function<void(const Declaration&, int)> walk =
        [&](const Declaration& c, int depth) {
            if (depth > 8 || !c.ast_node
                || c.ast_node->kind != NodeKind::ClassDecl) {
                return;
            }
            const Scope* inner =
                c.introduced_scope ? c.introduced_scope : ctx->scope;
            auto visit = [&](const Node& bs) {
                if (bs.children.empty() || !bs.children[0]) return;
                const Node* bt = strip_wrappers_and_aliases(
                    bs.children[0].get(), st, inner, nullptr);
                // `: base_t<T>`, an alias template.
                for (int hop = 0; hop < 8 && bt && bt->kind == NodeKind::TemplateId; ++hop) {
                    NodePtr named = try_reduce_alias_template_id(*bt, st);
                    if (!named) break;
                    walk_storage.push_back(std::move(named));
                    bt = strip_wrappers_and_aliases(walk_storage.back().get(), st, inner, nullptr);
                }
                if (!bt) return;
                const Declaration* bcls =
                    resolve_class_decl_for_type(bt, st, inner, nullptr);
                if (!bcls && !walk_storage.empty() && bt->kind == NodeKind::TemplateId)
                    bcls = class_instance_for_type(*bt, st, inner, st.instance_registry());
                if (bt->kind == NodeKind::TemplateId && !bt->children.empty()
                    && bt->children[0]
                    && class_template_primary(*bt->children[0]) == p_prim) {
                    const bool dup = bcls
                        && std::find(found_decls.begin(), found_decls.end(),
                                     bcls) != found_decls.end();
                    if (!dup) {
                        found.push_back(bt);
                        found_decls.push_back(bcls);
                    }
                }
                if (bcls && bcls != &c) walk(*bcls, depth + 1);
            };
            for (const auto& ch : c.ast_node->children) {
                if (!ch) continue;
                if (ch->kind == NodeKind::BaseSpec) {
                    visit(*ch);
                } else if (ch->kind == NodeKind::BaseSpecList) {
                    for (const auto& bs : ch->children) {
                        if (bs && bs->kind == NodeKind::BaseSpec) visit(*bs);
                    }
                }
            }
        };
    walk(*cls, 0);
    if (found.empty()) return false;
    // No nested base walk while deducing against a base.
    DerivedBaseCtxScope off(nullptr);
    int hits = 0;
    SubstitutionMap hit_mapping;
    SubstitutionPackMap hit_pack;
    std::vector<NodePtr> hit_storage;
    for (const Node* bt : found) {
        SubstitutionMap m = mapping;
        SubstitutionPackMap pm;
        if (pack_mapping) pm = *pack_mapping;
        std::vector<NodePtr> storage;
        if (!deduce_pattern(pattern, *bt, type_param_names, m, storage, ti,
                            /*arg_is_lvalue=*/false,
                            /*strict_partial_spec=*/false,
                            /*under_reference=*/false,
                            pack_mapping ? &pm : nullptr)) {
            continue;
        }
        if (++hits > 1) return false;
        hit_mapping = std::move(m);
        hit_pack = std::move(pm);
        hit_storage = std::move(storage);
    }
    if (hits != 1) return false;
    mapping = std::move(hit_mapping);
    if (pack_mapping) *pack_mapping = std::move(hit_pack);
    for (auto& n : hit_storage) owned_storage.push_back(std::move(n));
    for (auto& n : walk_storage) owned_storage.push_back(std::move(n));
    return true;
}


}  // namespace


// Declared in deduce.h, which carries the rule and the scope note.
NodePtr undecayed_string_literal_arg(const Node& arg,
                                      const Node& param_type) {
    const Node* const lit = string_literal_operand(arg);
    if (!lit) return nullptr;
    // `T (&)[N]` — written (`const T (&)[N]`, cv on the element) or
    // substituted (`const char (&)[6]`). Anything else keeps the
    // decayed pointer; see the header for why a bare `const T&` is
    // deliberately excluded.
    if (param_type.kind != NodeKind::ReferenceType
        || param_type.children.empty()) {
        return nullptr;
    }
    const Node* inner = param_type.children[0].get();
    while (inner && inner->kind == NodeKind::QualifiedType
           && !inner->children.empty()) {
        inner = inner->children[0].get();
    }
    if (!inner || inner->kind != NodeKind::ArrayType) return nullptr;
    return string_literal_array_type(*lit);
}

// The type of the string literal `arg` itself, before any decay:
// `const charT[N]` ([lex.string]/6-10).
NodePtr string_literal_array_type(const Node& arg) {
    // The encoding prefix is stashed on `keyword_id`; `text` holds the
    // lex-decoded bytes (escapes resolved, adjacent literals
    // concatenated), so the element count is bytes / code-unit width.
    // Same mapping as the IR's StringConst case (lower_expr.cpp).
    KeywordId elem_kw = arg.keyword_id;
    std::size_t unit_bytes = 1;
    switch (elem_kw) {
        case KeywordId::WCharT:
        case KeywordId::Char32T: unit_bytes = 4; break;
        case KeywordId::Char16T: unit_bytes = 2; break;
        case KeywordId::Char8T:  unit_bytes = 1; break;
        default: elem_kw = KeywordId::Char; unit_bytes = 1; break;
    }
    auto cv = std::make_unique<Node>();
    cv->kind = NodeKind::QualifiedType;
    cv->keyword_id = KeywordId::Const;
    cv->start_loc = arg.start_loc;
    cv->end_loc = arg.end_loc;
    cv->children.push_back(make_builtin(elem_kw, arg));

    auto size = std::make_unique<Node>();
    size->kind = NodeKind::IntegerLit;
    size->start_loc = arg.start_loc;
    size->end_loc = arg.end_loc;
    size->int_value =
        static_cast<std::int64_t>(arg.text.size() / unit_bytes) + 1;

    auto arr = std::make_unique<Node>();
    arr->kind = NodeKind::ArrayType;
    arr->start_loc = arg.start_loc;
    arr->end_loc = arg.end_loc;
    arr->children.push_back(std::move(cv));
    arr->children.push_back(std::move(size));
    return arr;
}

// See deduce.h.
const Node* string_literal_operand(const Node& e) {
    switch (e.kind) {
    case NodeKind::StringLit:
        return e.ud_suffix.empty() ? &e : nullptr;
    case NodeKind::CommaExpr:
        if (value_category::is_overloaded_comma(e)) return nullptr;
        [[fallthrough]];
    case NodeKind::ParenExpr:
        return e.children.empty() || !e.children.back() ? nullptr
            : string_literal_operand(*e.children.back());
    case NodeKind::TernaryExpr: {
        if (e.children.size() != 3 || !e.children[1] || !e.children[2]) return nullptr;
        const Node* const a = string_literal_operand(*e.children[1]);
        const Node* const b = a ? string_literal_operand(*e.children[2]) : nullptr;
        return b && types_equal(*string_literal_array_type(*a), *string_literal_array_type(*b))
            ? a : nullptr;
    }
    default:
        return nullptr;
    }
}

// #3134 — see deduce.h.
NodePtr string_literal_lvalue_type(const Node& e) {
    const Node* const lit = string_literal_operand(e);
    if (!lit) return nullptr;
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = PunctuatorId::Amp;
    ref->start_loc = lit->start_loc;
    ref->end_loc = lit->end_loc;
    ref->children.push_back(string_literal_array_type(*lit));
    return ref;
}

// [temp.deduct.call]/2 argument-type adjustment, applied ONCE at the
// top level of each function parameter / argument pair before
// structural deduction. When the parameter P is NOT a reference type:
// if the argument A is a reference type, the referenced type is used,
// and then A's top-level cv-qualifiers are ignored. So a by-value
// parameter `T p` called with an `int&` / `const int&` lvalue deduces
// `T = int`, not `int&` (which would silently turn the by-value param
// into a reference aliasing the caller's object, and report the wrong
// sizeof(T)). The adjustment is top-level only — nested template
// arguments such as `reference_wrapper<const int>` keep their cv, so
// `cref(reference_wrapper<const int>)` still deduces `T = const int`.
//
// Reference parameters are returned unchanged apart from the
// string-literal un-decay (`undecayed_string_literal_arg`, documented
// in deduce.h); their deduce_pattern branch performs the
// reference-collapsing / cv handling.
//
// #3114 — with `type_param_names` (the template's own parameters), a
// FORWARDING reference `T&&` and an lvalue reference to a bare,
// possibly cv-qualified parameter (`T&`, `const T&`) un-decay a string
// literal too: the literal is an LVALUE of type `const charT[N]`
// ([expr.prim.literal]/1, [lex.string]/6), so `T&&` deduces
// `T = const charT (&)[N]`, `T&` deduces `T = const charT[N]` and
// `const T&` deduces `T = charT[N]` ([temp.deduct.call]/3; a reference
// P suppresses the decay, /2). The decayed `const charT*` deduced a
// non-reference `T` for `T&&` and a `const charT*&` parameter, which no
// literal binds, for `T&`; and un-decaying `T&` alone left `o12(T&)` /
// `o12(const T&)` binding two different types, so the pair was decided
// by the binding instead of by partial ordering (which takes
// `const T&`). The caller reads the lvalue off the result
// (`literal_is_array_lvalue`).
static NodePtr adjust_arg_for_param(
        const Node& arg, NodePtr inferred, const Node* param_type,
        SymbolTable& st, const Scope* scope,
        const std::unordered_set<std::string_view>* type_param_names = nullptr) {
    if (param_type && param_type->kind == NodeKind::ReferenceType) {
        if (NodePtr undecayed =
                undecayed_string_literal_arg(arg, *param_type)) {
            return undecayed;
        }
        const Node* const lit = type_param_names ? string_literal_operand(arg) : nullptr;
        if (lit) {
            std::vector<NodePtr> storage;
            const Node* fwd = nullptr;
            const ReferenceParamKind k = classify_reference_param(
                *param_type, *type_param_names, storage, &fwd);
            const Node* referent = param_type->children.empty()
                ? nullptr : param_type->children[0].get();
            while (referent && referent->kind == NodeKind::QualifiedType
                   && (referent->keyword_id == KeywordId::Const
                       || referent->keyword_id == KeywordId::Volatile)
                   && !referent->children.empty()) {
                referent = referent->children[0].get();
            }
            const bool bare_lvalue_ref =
                k == ReferenceParamKind::LValue && referent
                && deducible_parameter_name(*referent, *type_param_names);
            const bool pointer_ref = referent && referent->kind == NodeKind::PointerType;
            if ((k == ReferenceParamKind::Forwarding && fwd)
                || bare_lvalue_ref || pointer_ref) {
                return string_literal_array_type(*lit);
            }
        }
        return inferred;
    }
    if (!inferred) return inferred;
    // [temp.deduct.call]/2.1 — P is not a reference here, so an ARRAY
    // argument is replaced by the pointer its array-to-pointer
    // conversion yields, and only other types lose their top-level cv
    // (/2.3). deduce_pattern decays a spelled `ArrayType`; an array
    // named through an ALIAS (`using CA = const int[3]`, `const A3`
    // with `using A3 = int[3]`, a typedef) reached it as the alias, so
    // a by-value `T` deduced the array alias and the top-level cv strip
    // below turned `const A3` into `A3`. cv on an array type is its
    // elements' ([basic.type.qualifier]/3), so the cv met on the way
    // wraps the pointee: `const A3` decays to `const int*`.
    {
        const Node* a = inferred.get();
        std::vector<KeywordId> cv;
        // The `const` of `T* const p` is no pattern for the elements' one.
        bool through = param_type && param_type->kind == NodeKind::QualifiedType;
        for (int i = 0; i < 16 && a; ++i) {
            if (a->kind == NodeKind::QualifiedType
                && (a->keyword_id == KeywordId::Const
                    || a->keyword_id == KeywordId::Volatile)
                && a->children.size() == 1 && a->children[0]) {
                cv.push_back(a->keyword_id);
                a = a->children[0].get();
                through = true;
                continue;
            }
            if (a->kind != NodeKind::NameRef
                && a->kind != NodeKind::QualifiedName) break;
            const Node* u = unwrap_alias_step(a);
            if (u == a && a->kind == NodeKind::NameRef)
                u = peel_alias_by_name(a, st, scope);
            if (!u || u == a) break;
            a = u;
            through = true;
        }
        if (through && a && a->kind == NodeKind::ArrayType
            && !a->children.empty() && a->children[0]) {
            NodePtr elem = deep_copy(*a->children[0]);
            for (auto it = cv.rbegin(); it != cv.rend(); ++it) {
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = *it;
                q->start_loc = arg.start_loc;
                q->end_loc = arg.end_loc;
                q->children.push_back(std::move(elem));
                elem = std::move(q);
            }
            auto decayed = std::make_unique<Node>();
            decayed->kind = NodeKind::PointerType;
            decayed->start_loc = arg.start_loc;
            decayed->end_loc = arg.end_loc;
            decayed->children.push_back(std::move(elem));
            return decayed;
        }
    }
    // #949 — the argument's reference may be spelled through an ALIAS
    // (`using reference = T&;`, which is what `std::vector::front()`
    // returns), and then `inferred` is a NameRef: the ReferenceType
    // test below misses it, `T` deduces as `Frame&`, and a by-value
    // parameter silently becomes a reference aliasing the caller's
    // object — loudly enough here that the P2748 validator rejected
    // `return x;` in the instantiated body.
    //
    // The chase only DECIDES. If the alias bottoms out in a reference
    // the referenced type is used, per [temp.deduct.call]/2; otherwise
    // the argument keeps its own spelling, because an alias to a
    // non-reference names the same type and the as-written name is
    // what every downstream key expects (cb105).
    if (inferred->kind == NodeKind::NameRef
        || inferred->kind == NodeKind::QualifiedName) {
        const Node* probe = inferred.get();
        for (int i = 0; i < 8 && probe; ++i) {
            if (probe->kind != NodeKind::NameRef
                && probe->kind != NodeKind::QualifiedName) break;
            const Node* next = unwrap_alias(probe);
            if (next == probe && probe->kind == NodeKind::NameRef) {
                next = peel_alias_by_name(probe, st, scope);
            }
            if (!next || next == probe) break;
            probe = next;
        }
        if (probe && probe != inferred.get()
            && probe->kind == NodeKind::ReferenceType
            && !probe->children.empty() && probe->children[0]) {
            inferred = deep_copy(*probe->children[0]);
        } else if (probe && probe != inferred.get()
                   && probe->kind == NodeKind::QualifiedType
                   && (probe->keyword_id == KeywordId::Const
                       || probe->keyword_id == KeywordId::Volatile)
                   && !probe->children.empty() && probe->children[0]) {
            // #3101: an alias to a cv-qualified type (`using CI = const
            // int; CI d; vv(d)`) carries top-level cv too, and those are
            // ignored like a spelled one's — the cv strip below then
            // peels them off the alias's target.
            inferred = deep_copy(*probe);
        }
    }
    if (inferred->kind == NodeKind::ReferenceType
        && !inferred->children.empty() && inferred->children[0]) {
        inferred = deep_copy(*inferred->children[0]);
    }
    // ALL of A's top-level cv-qualifiers are ignored, and the AST keeps a
    // cv-qualifier-seq as a QualifiedType CHAIN (one node per keyword,
    // spelling order — see `strip_top_level_cv`): `const volatile int`
    // is two nodes deep. #3101: peeling one node left `T = volatile int`
    // (or `const int` for `volatile const int`).
    // The chain may continue through an alias to a cv-qualified type
    // (`const S1` with `using S1 = const B<int>;`, a redundant `const`,
    // [dcl.type.cv]/1): its cv is top-level too, so the walk looks
    // through such an alias; one that names an unqualified type is kept
    // as spelled.
    if (inferred && inferred->kind == NodeKind::QualifiedType
        && !inferred->children.empty() && inferred->children[0]) {
        const Node* q = inferred.get();
        for (int i = 0; i < 32 && q; ++i) {
            if (q->kind == NodeKind::QualifiedType && !q->children.empty()
                && q->children[0]) {
                q = q->children[0].get();
                continue;
            }
            if (q->kind != NodeKind::NameRef
                && q->kind != NodeKind::QualifiedName) break;
            const Node* u = unwrap_alias(q);
            if (u == q && q->kind == NodeKind::NameRef) {
                u = peel_alias_by_name(q, st, scope);
            }
            if (!u || u == q || u->kind != NodeKind::QualifiedType
                || (u->keyword_id != KeywordId::Const
                    && u->keyword_id != KeywordId::Volatile)) {
                break;
            }
            q = u;
        }
        inferred = deep_copy(*q);
    }
    return inferred;
}

// #3160 — [dcl.fct]/5: a parameter declared with an array or function
// declarator HAS the adjusted type — `T a[3]` (and `T a[]`) is `T*`,
// `R g(A)` is `R (*)(A)` — and call deduction matches that P against
// the argument ([temp.deduct.call]/1-2). The written `ArrayType` kept
// its bound, so `t(loc)` with `int loc[10]` compared 3 against 10 and
// `t(p)` with `int* p` met an array pattern: nothing deduced. Null when
// the written type is neither (a reference to an array keeps its array:
// `T (&a)[N]` deduces N). A cv-qualified alias of an array is left as
// written. Declared in deduce.h.
NodePtr adjusted_parameter_pattern(const Node& written) {
    NodePtr pointee;
    if (written.kind == NodeKind::ArrayType && !written.children.empty()
        && written.children[0]) {
        pointee = deep_copy(*written.children[0]);
    } else if (written.kind == NodeKind::FunctionType) {
        pointee = deep_copy(written);
    } else {
        return nullptr;
    }
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = written.start_loc;
    ptr->end_loc = written.end_loc;
    ptr->children.push_back(std::move(pointee));
    return ptr;
}

// #3114 — a string literal whose adjusted argument type is its own
// ARRAY (`adjust_arg_for_param` un-decayed it for a reference P) is an
// lvalue ([expr.prim.literal]/1). Decayed, it is the pointer prvalue the
// array-to-pointer conversion yields, and the shape rule's answer stands.
static bool literal_is_array_lvalue(const Node& arg, const Node* adjusted) {
    return adjusted && adjusted->kind == NodeKind::ArrayType && string_literal_operand(arg);
}

// c2-r2 — [expr.type] / [over.match.viable]: an expression of type
// `void` (a `(void)` cast, a call of a void function) initialises NO
// parameter — there is no implicit conversion sequence from it — so a
// call argument of type cv `void` makes deduction FAIL for every
// parameter, deducible or not ([temp.deduct.general]/11: a type that
// would make a parameter `void` is a deduction failure). Without this,
// `template<class T> int operator,(T, C)` deduced `T = void` from
// `(void)0, c` and filed a function with a `void` parameter, silently
// beating the built-in comma the `(void)` idiom exists to select.
// `void*` is a PointerType and stays an ordinary argument.
static bool arg_type_is_void(const Node* t) {
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t && t->kind == NodeKind::BuiltinType
        && t->keyword_id == KeywordId::Void;
}

// The names deduction binds for the template-parameter list `params`
// — THE set `deduce_template_args` deduces against, so every question
// "is this name a template parameter of the template being deduced"
// gets one answer. A type parameter (`class U` / `typename U`), an
// NTTP — which is also how a TYPE-CONSTRAINT parameter parses
// (`template<std::convertible_to<T> U>`, `template<C U>`: a
// TemplateNonTypeParam whose type slot names the concept,
// [temp.param]/2) — and a template template parameter (#683). Pack
// names go to `packs` as well. #2067 round 2: `reference_param_kind`
// collected type parameters only, so `U&&` over a constrained `U`
// read as a plain rvalue reference and refused an lvalue.
static void collect_deducible_param_names(
        const Node& params,
        std::unordered_set<std::string_view>& names,
        std::unordered_set<std::string_view>* packs) {
    for (const auto& p : params.children) {
        if (!p) continue;
        if (p->kind == NodeKind::TemplateTypeParam) {
            if (p->children.empty() || !p->children[0]) continue;
            if (p->children[0]->kind != NodeKind::NameRef) continue;
            const std::string_view nm = p->children[0]->text;
            names.insert(nm);
            if (p->is_pack && packs) packs->insert(nm);
        } else if (p->kind == NodeKind::TemplateNonTypeParam
                   || p->kind == NodeKind::TemplateTemplateParam) {
            // (type-or-param-list, NameRef [, default]) — the name lives
            // in the second slot for both (#487). An NTTP pack (`int...
            // I`, index_sequence's `size_t... I`) binds through
            // pack_mapping like a type pack (#352 root); registering a
            // template template parameter is what lets `f(C<T>)` deduce
            // C from the argument's template name (#683).
            if (p->children.size() < 2 || !p->children[1]) continue;
            if (p->children[1]->kind != NodeKind::NameRef) continue;
            names.insert(p->children[1]->text);
            if (p->is_pack && packs) packs->insert(p->children[1]->text);
        }
    }
}

// Declared in deduce.h (w59-r3/r4, #1515).
ReferenceParamKind reference_param_kind(const Node* template_decl,
                                        const Node& param_type) {
    std::unordered_set<std::string_view> names;
    if (template_decl && template_decl->kind == NodeKind::TemplateDecl
        && !template_decl->children.empty() && template_decl->children[0]
        && template_decl->children[0]->kind == NodeKind::TemplateParamList) {
        collect_deducible_param_names(*template_decl->children[0], names,
                                      nullptr);
    }
    std::vector<NodePtr> storage;
    return classify_reference_param(param_type, names, storage, nullptr);
}

namespace {

// #2141 R2 — a type with NO associated entity ([basic.lookup.argdep]/2:
// a fundamental type, and pointers / references / arrays / cv of one).
// Anything else — a class, an enum, a template-id, an unanswered or
// unknown type — may bring an associated namespace or class.
bool type_provably_has_no_associated_entities(const Node* t) {
    while (t) {
        switch (t->kind) {
        case NodeKind::BuiltinType:
            return true;
        case NodeKind::ReferenceType:
        case NodeKind::PointerType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        default:
            return false;
        }
    }
    return false;
}

// #2141 R2 — can a call or an operator in this `decltype` operand find
// a candidate by argument-dependent lookup? A dependent name in a
// template is looked up at the DEFINITION and, by ADL, at the point of
// INSTANTIATION ([temp.dep.candidate]); an answer read from the
// definition scope alone misses the second half (`char f(...);` at the
// definition, `long N::f(N::S)` found only by ADL). One-sided: the
// answer is "no" only when every unqualified call's arguments and every
// operator's operands have a PROVABLY fundamental type; a qualified
// callee (`E::fun(…)`, `EF<T>::fun(…)`), a member call and a call with
// no argument do no ADL ([basic.lookup.argdep]/1–2), and their
// arguments are walked like everything else.
bool decltype_operand_may_use_adl(const Node& n, SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry) {
    auto may_associate = [&](const Node& a) {
        NodePtr t = infer_type(a, st, scope, registry);
        return !type_provably_has_no_associated_entities(t.get());
    };
    if (n.kind == NodeKind::CallExpr && n.children.size() >= 2
        && n.children[0] && n.children[1]) {
        const Node& callee = *n.children[0];
        const Node* name = callee.kind == NodeKind::NameRef ? &callee
            : callee.kind == NodeKind::TemplateId && !callee.children.empty()
                ? callee.children[0].get() : nullptr;
        if (name && name->kind == NodeKind::NameRef
            && !is_global_qualified_name(callee)) {
            LookupRequest req;
            req.path = {name->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            if (lookup_declared_before(st, req, name->tu_order).found_any()) {   // #2612
                for (const auto& a : n.children[1]->children) {
                    if (a && may_associate(*a)) {
                        // Enabling a formerly deferred default needs a proof
                        // of usable parameter initialization as well as the
                        // full ordinary+ADL selection. Unknown stays deferred.
                        UnevaluatedPick pick = pick_unevaluated_call(st, callee,
                            const_cast<Scope*>(scope), *n.children[1], true);
                        if (!pick.return_type) return true;
                        break;
                    }
                }
            }
        }
    }
    // Calls use the full ordinary+ADL unevaluated picker. Only operator
    // shapes whose shared selection is still undecided need this guard.
    if (n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp
               || n.kind == NodeKind::PostfixUnaryOp
               || n.kind == NodeKind::CommaExpr
               || n.kind == NodeKind::FoldExpr) {
        // Every expression whose operator function may be a NON-member,
        // i.e. found by ADL ([over.match.oper]/2–3): a binary operator
        // (compound assignment included), a prefix unary one, a postfix
        // `++` / `--` (`operator++(S&, int)`), the comma operator, and a
        // fold, which expands to binary ones. `=`, `[]`, `()` and `->`
        // must be members ([over.ass] [over.sub] [over.call] [over.ref]),
        // `?:` and `.` are not overloadable, `new` / `delete` look in the
        // class and then the global scope only ([expr.new]/12), and
        // `co_await` cannot appear in an unevaluated operand
        // ([expr.await]/2) — none of them reaches a candidate by ADL.
        //
        // w118 r4 — one exception, computed rather than assumed: a
        // prefix / postfix / binary operator whose candidate set is
        // provably MEMBER-ONLY (`unevaluated_member_operator_type`: no
        // non-member `operator@` by unqualified lookup at the
        // definition, none by ADL over the operands' associated
        // entities — the set at the point of instantiation, which is
        // HERE — and a member the ranker picks) has nothing ADL could
        // add, and the definition-scope answer below is that member's.
        bool associates = false;
        for (const auto& a : n.children) {
            if (a && may_associate(*a)) { associates = true; break; }
        }
        if (associates) {
            if (n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp
                || n.kind == NodeKind::PostfixUnaryOp) {
                UnevaluatedOperandScope unevaluated(scope);
                if (!unevaluated_member_operator_type(n, st, scope,
                                                      registry)) {
                    return true;
                }
            } else {
                return true;
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && decltype_operand_may_use_adl(*c, st, scope, registry)) {
            return true;
        }
    }
    return false;
}

}  // namespace

// w118 r4 (#2136) — see deduce.h. The body is #2141's named-default
// block, moved here unchanged so the UNNAMED parameter's key synthesis
// (instantiate.cpp `synth_template_id`) asks the same rule: before, an
// unnamed `class = decltype(dv<T&>()++)` reached the scope-less key
// speller with its calls unbound and nothing answered it.
NodePtr substitute_template_param_default(const Node& default_node,
                                          const Node& template_decl,
                                          const SubstitutionMap& mapping,
                                          const SubstitutionPackMap& pack_mapping,
                                          SymbolTable& st) {
    SubstitutionResult sr = substitute(default_node, mapping, pack_mapping, st.target_info());
    if (!sr.ok || !sr.tree) return nullptr;
    // #2141 — a call in the default's `decltype` operand
    // (`class X = decltype(E::fun(dv<T>()))`) is bound at the
    // template's DEFINITION, exactly as the substituted body of an
    // alias template is (instantiate.cpp
    // `try_reduce_alias_template_id_impl`): left unbound, `dv<float>()`
    // reads as a functional cast to a class `dv<float>` and the default
    // keyed `g<float, dv<float>>`.
    const Scope* def_scope = st.scope_for(&template_decl);
    if (!def_scope) {
        if (const Node* wrapped = template_wrapped_decl(template_decl)) {
            def_scope = st.scope_for(wrapped);
        }
    }
    if (def_scope) {
        bind_zero_arg_calls_at_definition(*sr.tree, def_scope, st);
    }
    // Operators whose complete candidate set is still unknown retain
    // the conservative refusal. Calls use ordinary lookup plus ADL in
    // the shared unevaluated picker (#2184).
    if (def_scope
        && decltype_operand_may_use_adl(*sr.tree, st, def_scope,
                                        st.instance_registry())) {
        SubstitutionResult fresh =
            substitute(default_node, mapping, pack_mapping, st.target_info());
        if (fresh.ok && fresh.tree) return std::move(fresh.tree);
    }
    // ... and the classes its `decltype` operands need complete are
    // requested (`decltype(E<T>::fun(dv<T>()))` names `E<float>`, which
    // nothing else instantiates).
    request_decltype_operand_classes(*sr.tree, st);
    // A default that IS a `decltype` denotes the type its operand
    // computes ([dcl.type.decltype]/1); answer it here, from the
    // template's definition scope, where a qualified call through a
    // class-template-id (`E<float>::fun(dv<float>())`) can be looked up
    // — the key speller's reduction runs scope-less and cannot, and the
    // instance was refused as having no identity. Unanswered (the class
    // not instantiated yet, see the request above) the default stays a
    // `decltype`.
    if (def_scope && sr.tree->kind == NodeKind::DecltypeExpr
        && !tree_has_dependent_name_ref(*sr.tree)) {
        if (NodePtr ty = infer_decltype_type(*sr.tree, st, def_scope,
                                             st.instance_registry())) {
            std::string probe;
            if (!tree_has_dependent_name_ref(*ty)
                && canonical::spell(*ty, probe, st.target_info()) && !probe.empty()) {
                sr.tree = std::move(ty);
            }
        }
    }
    return std::move(sr.tree);
}

// `f<int>`, `&f<int>`: one function where the arguments say which.
static bool names_template_id(const Node& e) {
    const Node* x = &e;
    while ((x->kind == NodeKind::ParenExpr || x->kind == NodeKind::UnaryOp) && x->children.size() == 1 && x->children[0])
        x = x->children[0].get();
    return x->kind == NodeKind::TemplateId;
}

bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           std::vector<NodePtr>& owned_storage) {
    SubstitutionPackMap discard;
    return deduce_template_args(template_decl, call_args, st, scope,
                                 out_mapping, discard, owned_storage);
}

bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           SubstitutionPackMap& out_pack_mapping,
                           std::vector<NodePtr>& owned_storage,
                           bool ignore_non_deduced_params,
                           bool* braced_non_deduced_failure) {
    if (braced_non_deduced_failure) *braced_non_deduced_failure = false;
    if (template_decl.kind != NodeKind::TemplateDecl) return false;
    if (template_decl.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return false;
    const Node& wrapped = *wrapped_p;
    if (params.kind != NodeKind::TemplateParamList) return false;
    // c6-r2 — the ttp arm's [temp.arg.template]/3 fit check reads
    // this template's template-template parameters.
    TtpParamListScope ttp_scope(&params, &st);
    // FuncDef / FuncDecl: ParamList lives at children[2] (after the
    // return type and the name). CtorDef / CtorDecl: ParamList lives
    // at children[1] (after the name; no return type slot). CB-72 —
    // member-template ctor deduction goes through here too.
    std::size_t pl_idx = SIZE_MAX;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 3) pl_idx = 2;
    } else if (wrapped.kind == NodeKind::CtorDef
               || wrapped.kind == NodeKind::CtorDecl) {
        if (wrapped.children.size() >= 2) pl_idx = 1;
    } else {
        // Class templates can't be deduced from a call.
        return false;
    }
    if (pl_idx == SIZE_MAX) return false;
    const Node& param_list = *wrapped.children[pl_idx];
    if (param_list.kind != NodeKind::ParamList) return false;

    std::vector<const Node*> param_decls;
    // A trailing C-style `...` ([dcl.fct]) lifts the upper arity
    // bound: the extra args are matched by the ellipsis and, per
    // [temp.deduct.call]/1, take no part in deduction. Without this
    // the `f(int)` / `f(...)` SFINAE-detection idiom left its
    // fallback arm undeducible, so a call that legitimately fell
    // through to it resolved to nothing at all. #681.
    bool c_ellipsis = false;
    for (const auto& c : param_list.children) {
        if (c->kind == NodeKind::ParamDecl) param_decls.push_back(c.get());
        else if (c->kind == NodeKind::VariadicEllipsis) c_ellipsis = true;
    }
    if (call_args.kind != NodeKind::ArgList) return false;

    // Locate the (at most one) function parameter pack. Multiple
    // packs in the same function-param-list are ill-formed per the
    // standard, so we reject that case. Mid-list pack position is
    // supported: head params before the pack are matched against
    // the first N args, tail params after the pack against the
    // last K args, the pack absorbs the middle.
    std::size_t pack_param_idx = SIZE_MAX;
    for (std::size_t i = 0; i < param_decls.size(); ++i) {
        if (param_decls[i]->is_pack) {
            if (pack_param_idx != SIZE_MAX) return false;  // 2+ packs
            pack_param_idx = i;
        }
    }
    const std::size_t head_count = (pack_param_idx == SIZE_MAX)
        ? param_decls.size() : pack_param_idx;
    const std::size_t tail_count = (pack_param_idx == SIZE_MAX)
        ? 0 : (param_decls.size() - pack_param_idx - 1);
    if (pack_param_idx == SIZE_MAX) {
        // Trailing defaulted params (`T f(A, B, C = C{})`) let the
        // caller pass fewer args than the template declares. Per
        // [temp.deduct.call]/4 deduction operates only on the supplied
        // arg/param pairs — the trailing default-init params don't
        // participate in deduction at all.
        std::size_t trailing_defaults = 0;
        for (auto it = param_decls.rbegin(); it != param_decls.rend(); ++it) {
            if ((*it)->children.size() >= 3) ++trailing_defaults;
            else break;
        }
        const std::size_t min_args = param_decls.size() - trailing_defaults;
        if (call_args.children.size() < min_args
            || (!c_ellipsis
                && call_args.children.size() > param_decls.size())) {
            return false;
        }
    } else {
        if (call_args.children.size() < head_count + tail_count) return false;
    }

    // Collect the deducible names AND the template-pack names
    // (`collect_deducible_param_names` — the one collector
    // `reference_param_kind` shares). Non-type template parameters
    // join the set unconditionally: `template<int N> operator&(const
    // B<N>&, const B<N>&)` must deduce `N` from a `B<8>` arg via the
    // TemplateId-vs-TemplateId branch, and for a pure-NTTP template an
    // empty set left `B<N>` unresolved at rank time (CB-45 leftover).
    std::unordered_set<std::string_view> type_param_names;
    std::unordered_set<std::string_view> pack_template_names;
    collect_deducible_param_names(params, type_param_names,
                                  &pack_template_names);
    // No TemplateTypeParam to deduce. Two reasons we still proceed
    // rather than bail: (1) the template may carry NTTPs that the
    // caller pre-seeded in `out_mapping` via explicit template args
    // (`f<0>(x)`); (2) deduction has nothing to find anyway — the
    // mapping is complete or trivially empty. The caller's rank
    // loop does the actual type-match work; deduction's job here
    // is just to ensure every required name has a binding before
    // substitution runs.
    if (type_param_names.empty()) return true;

    // [temp.deduct.call]/4 — "if a parameter type contains no
    // template-parameters that participate in template argument
    // deduction, ... the parameter is not used to determine the
    // deduced values". Such a parameter is matched by ORDINARY
    // implicit conversion at the call, exactly like a non-template
    // function's parameter, which includes a user-defined converting
    // constructor.
    //
    // Without this gate, `deduce_pattern` bottoms out in
    // `types_equal(param, arg)` for a non-dependent parameter and a
    // single mismatch there fails the WHOLE deduction, so the
    // candidate never becomes viable and the call lowers to a
    // Placeholder. That is the function-template half of #516 —
    // e.g. `deque::insert(const_iterator, InputIt, InputIt)` called
    // with `d.begin()`, where `iterator -> const_iterator` is a
    // converting-ctor conversion on a parameter deduction must not
    // even look at. The convertibility check is not lost: the
    // caller's rank loop (`rank_template_candidate`'s `rank_pos`,
    // overload.cpp) still runs `conversion_rank(..., allow_udc)` on
    // every position and rejects the candidate if any is incompat.
    auto mentions_deducible = [&](const Node& t) {
        // Conservative over-approximation: any NameRef anywhere in
        // the parameter's type tree whose text names a deducible
        // template parameter keeps the position in deduction.
        auto walk = [&](auto&& self, const Node& n) -> bool {
            if (deducible_parameter_name(n, type_param_names)) return true;
            for (const auto& c : n.children) {
                if (c && self(self, *c)) return true;
            }
            return false;
        };
        return walk(walk, t);
    };
    // [temp.arg.explicit]/7, [temp.deduct.call]/4: a parameter whose type
    // mentions no deducible template parameter takes no part in
    // deduction — the argument only has to CONVERT to it, a user-defined
    // conversion included. The structural match below (`deduce_pattern`)
    // accepts identity and arithmetic only, so `template<class U> B(U,
    // Z)` with `Z(int)` refused `B b(2.5, 8)` and every caller that
    // reads deduction as its viability filter (the IR constructor
    // pickers — see `ignore_non_deduced_params` in deduce.h) lost the
    // candidate. Asked only after that match fails, and answered by the
    // one `is_convertible` user-defined leg (`user_conversion_exists`:
    // a non-explicit converting constructor of the parameter's class or
    // conversion function of the argument's, a deleted or ambiguous best
    // refusing), so a candidate whose parameter the argument cannot
    // reach stays out.
    const Scope* param_scope = st.scope_for(&template_decl);
    if (!param_scope) param_scope = scope;
    auto non_deduced_conversion = [&](const Node& param_type, const Node& arg_type, bool arg_is_lvalue,
                                      const Node& arg) {
        if (mentions_deducible(param_type)) return false;
        const Node* p = &param_type;
        bool p_ref = false, p_rvalue = false, p_const = false;
        if (p->kind == NodeKind::ReferenceType && !p->children.empty()
            && p->children[0]) {
            p_ref = true;
            p_rvalue = p->punct_id == PunctuatorId::LogicalAnd;
            p = p->children[0].get();
        }
        while (p->kind == NodeKind::QualifiedType && !p->children.empty()
               && p->children[0]) {
            if (p->keyword_id == KeywordId::Const) p_const = true;
            p = p->children[0].get();
        }
        const Node* a = &arg_type;
        bool a_const = false;
        if (a->kind == NodeKind::ReferenceType && !a->children.empty()
            && a->children[0]) {
            a = a->children[0].get();
        }
        while (a->kind == NodeKind::QualifiedType && !a->children.empty()
               && a->children[0]) {
            if (a->keyword_id == KeywordId::Const) a_const = true;
            a = a->children[0].get();
        }
        auto class_decl_of = [&](const Node& ty) -> const Declaration* {
            if (ty.kind == NodeKind::BuiltinType
                || ty.kind == NodeKind::PointerType
                || ty.kind == NodeKind::MemberPointerType) {
                return nullptr;
            }
            const Declaration* d = resolve_class_decl_for_type(
                &ty, st, scope, st.instance_registry());
            if (!d || d->kind != DeclKind::Type || !d->ast_node
                || d->ast_node->kind != NodeKind::ClassDecl) {
                return nullptr;
            }
            return d;
        };
        const Declaration* to_cls = class_decl_of(*p);
        const Declaration* from_cls = class_decl_of(*a);
        // `nullptr` at `int*`, `int*` at `const void*`: a standard conversion.
        const auto converts = [&](const Node& type, refbind::Category category) {
            return argument_standard_rank(type, param_type, category, st, scope, param_scope) >= 0;
        };
        if (!to_cls && !from_cls) {
            if (converts(arg_type, arg_is_lvalue ? refbind::Category::LValue : refbind::Category::PRValue)) return true;
            if (!ast_helpers::is_zero_literal(arg)) return false;
            const NodePtr null = make_builtin(KeywordId::Nullptr, arg);
            return converts(*null, refbind::Category::PRValue);
        }
        // The standard derived-to-base conversion ([over.best.ics]/6) —
        // a `Z2 : Z` argument at a `Z` / `const Z&` parameter — under
        // the reference-binding rules of [dcl.init.ref]/5: an rvalue
        // reference binds no lvalue, a non-const lvalue reference no
        // rvalue and no const object.
        if (to_cls && from_cls && to_cls != from_cls
            && semantics::derived_to_base_convertible(from_cls, to_cls)) {
            if (!p_ref) return true;
            if (p_rvalue) return !arg_is_lvalue;
            return p_const || (arg_is_lvalue && !a_const);
        }
        // A non-const lvalue reference binds no converted temporary
        // ([dcl.init.ref]/5.2): only a conversion function returning an
        // lvalue reference reaches it.
        return user_conversion_exists(*a, from_cls, *p, to_cls, st, scope,
                                      arg_is_lvalue, a_const,
                                      /*to_lvalue_ref=*/p_ref && !p_rvalue
                                          && !p_const);
    };

    // [temp.deduct.call]/1: a braced list has no expression type.
    // Nonempty std::initializer_list<P> parameters deduce P separately
    // against every element; other list arguments are non-deduced.
    // Keep the preseeded (explicit) bindings distinct from deductions:
    // explicit T permits conversions, deduced T must agree element-wise.
    const bool has_braced_argument = std::any_of(
        call_args.children.begin(), call_args.children.end(),
        [](const NodePtr& arg) { return arg && arg->kind == NodeKind::InitList; });
    const SubstitutionMap explicit_mapping = out_mapping;
    auto merge_deductions = [&](const SubstitutionMap& mapping) {
        for (const auto& binding : mapping) {
            if (explicit_mapping.count(binding.first)) continue;
            auto prior = out_mapping.find(binding.first);
            if (prior != out_mapping.end()
                && !same_deduction(binding.first, *prior->second, *binding.second, st.target_info()))
                return false;
            out_mapping[binding.first] = binding.second;
        }
        return true;
    };
    // The same model for a template parameter PACK ([temp.deduct.type]/2,
    // [temp.deduct.call]/1): every P/A pair that names the pack deduces
    // it from the explicit prefix alone, and two pairs must deduce the
    // SAME sequence. The pack used to live in ONE map that every pair
    // appended to, so `call(R (C::*)(A...), C&, A... a)` deduced `A`
    // from the member pointer, then the function parameter pack took
    // those two entries for an explicit prefix and appended two more:
    // `A = {int, int, int, int}`, and `call(&M::f, m, 40, 2)` had no
    // candidate (#2005, #1349).
    //
    // A deduced sequence is FULL — it starts at the pack's first
    // position and follows the explicit prefix — and the caller trims
    // the entries that stand for the K explicit positions
    // (overload.cpp, [temp.arg.explicit]/9), so two sequences are
    // compared from position K of the deduced part on.
    const SubstitutionPackMap explicit_packs = out_pack_mapping;
    const ExplicitPacksScope explicit_scope(&explicit_packs);
    std::unordered_set<std::string_view> deduced_pack_names;
    auto merge_pack_deductions = [&](const SubstitutionPackMap& position) {
        for (const auto& [name, seq] : position) {
            auto eit = explicit_packs.find(name);
            const std::size_t k =
                eit == explicit_packs.end() ? 0 : eit->second.size();
            const bool deduced_here = seq.size() > k
                || (k == 0 && eit == explicit_packs.end());
            if (!deduced_here) continue;
            auto& out = out_pack_mapping[name];
            if (deduced_pack_names.insert(name).second) {
                out = seq;
                continue;
            }
            if (out.size() != seq.size()) return false;
            for (std::size_t j = std::min(2 * k, seq.size()); j < seq.size(); ++j) {
                if (!out[j] || !seq[j]) return false;
                if (!same_deduction(name, *out[j], *seq[j], st.target_info())) return false;
            }
        }
        return true;
    };
    std::unordered_set<std::string_view> non_deduced_list_names;
    std::unordered_set<std::string_view> other_deduction_names;
    auto remember_names = [&](auto&& self, const Node& n,
                              std::unordered_set<std::string_view>& names) -> void {
        if (!has_braced_argument || !braced_non_deduced_failure) return;
        if (deducible_parameter_name(n, type_param_names))
            names.insert(n.text);
        for (const auto& child : n.children) if (child) self(self, *child, names);
    };
    auto list_element_pattern = [&](const Node& parameter,
                                    const Node** core) -> const Node* {
        *core = nullptr;
        const Node* p = &parameter;
        for (unsigned depth = 0; p && depth < 32; ++depth) {
            const Node* alias = peel_type_alias_chain(
                p, st, param_scope, st.instance_registry());
            if (alias != p) { p = alias; continue; }
            if ((p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)
                && !p->children.empty()) {
                p = p->children[0].get();
                continue;
            }
            if (const Declaration* ad = alias_template_head_decl(*p)) {
                NodePtr expanded = expand_alias_template_pattern(*p, *ad);
                if (!expanded) return nullptr;
                p = expanded.get();
                owned_storage.push_back(std::move(expanded));
                continue;
            }
            *core = p;
            const Node* tid = p;
            if (tid->kind == NodeKind::QualifiedName && !tid->children.empty())
                tid = tid->children.back().get();
            if (!tid || tid->kind != NodeKind::TemplateId
                || tid->children.size() != 2 || !tid->children[0]
                || !tid->children[1] || tid->children[1]->children.size() != 1)
                return nullptr;
            const Node& head = *tid->children[0];
            const Declaration* decl = head.resolved_decl;
            if (!decl && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back())
                decl = head.children.back()->resolved_decl;
            if (!decl) {
                LookupRequest req;
                req.from_scope = const_cast<Scope*>(param_scope);
                req.kind = LookupKind::Ordinary;
                if (head.kind == NodeKind::NameRef) req.path = {head.text};
                else if (head.kind == NodeKind::QualifiedName) {
                    for (const auto& part : head.children) {
                        if (!part || part->kind != NodeKind::NameRef) return nullptr;
                        req.path.push_back(part->text);
                    }
                } else return nullptr;
                apply_global_qualifier(st, head, req);
                LookupResult res = lookup(st, req);
                if (!res.is_ambiguous && res.candidates.size() == 1)
                    decl = res.candidates.front();
            }
            return is_std_initializer_list_template(decl, st)
                ? tid->children[1]->children[0].get() : nullptr;
        }
        return nullptr;
    };
    std::function<bool(const Node&, const Node&)> deduce_list;
    deduce_list = [&](const Node& parameter, const Node& list) {
        const Node* core = nullptr;
        const Node* element = list_element_pattern(parameter, &core);
        // #2631 — [temp.deduct.call]/1, the array leg: P' [N] (or a
        // reference to it) against a NON-EMPTY list deduces P' from
        // every element, like `initializer_list<P'>`, and a deducible
        // N from the number of elements: `f(const T (&)[N])` called as
        // `f({1, 2, 3})` is T = int, N = 3.
        if (!element && core && core->kind == NodeKind::ArrayType
            && !core->children.empty() && core->children[0]
            && !list.children.empty()) {
            element = core->children[0].get();
            if (core->children.size() >= 2 && core->children[1]
                && deducible_parameter_name(*core->children[1],
                                            type_param_names)) {
                const std::string_view bound = core->children[1]->text;
                const auto count =
                    static_cast<std::int64_t>(list.children.size());
                auto prior = out_mapping.find(bound);
                if (prior != out_mapping.end()) {
                    if (explicit_mapping.count(bound) == 0
                        && (prior->second->kind != NodeKind::IntegerLit
                            || prior->second->int_value != count))
                        return false;
                } else {
                    auto size = std::make_unique<Node>();
                    size->kind = NodeKind::IntegerLit;
                    size->start_loc = list.start_loc;
                    size->end_loc = list.end_loc;
                    size->int_value = count;
                    owned_storage.push_back(std::move(size));
                    out_mapping[bound] = owned_storage.back().get();
                }
                remember_names(remember_names, *core->children[1],
                               other_deduction_names);
            }
        }
        if (!element) {
            // Only the known bare-T shape is a diagnostic proof. A
            // failed alias/array/pattern lookup may be a modelling gap.
            if (core && deducible_parameter_name(*core, type_param_names))
                non_deduced_list_names.insert(core->text);
            else
                remember_names(remember_names, parameter, other_deduction_names);
            return true;
        }
        if (list.children.empty()) {
            remember_names(remember_names, *element, non_deduced_list_names);
            return true;
        }
        for (const auto& arg : list.children) {
            if (!arg) return false;
            if (arg->kind == NodeKind::InitList) {
                if (!deduce_list(*element, *arg)) return false;
                continue;
            }
            NodePtr inferred = infer_operand_type(*arg, st, scope);
            if (!inferred || arg_type_is_void(inferred.get())) return false;
            const bool lvalue =
                arg_is_lvalue_for_deduction(*arg, *inferred, st, scope);
            inferred = adjust_arg_for_param(*arg, std::move(inferred), element,
                                            st, scope);
            remember_names(remember_names, *element, other_deduction_names);
            SubstitutionMap element_mapping = explicit_mapping;
            SubstitutionPackMap element_packs = explicit_packs;
            const DerivedBaseCtx ctx{derived_base_top_pattern(element), &st, scope};
            DerivedBaseCtxScope derived_scope(&ctx);
            if (!deduce_pattern(*element, *inferred, type_param_names,
                    element_mapping, owned_storage, st.target_info(), lvalue, false, false,
                    &element_packs)) return false;
            if (!merge_deductions(element_mapping)) return false;
            if (!merge_pack_deductions(element_packs)) return false;
        }
        return true;
    };
    // Each argument deduces independently. Only explicitly supplied
    // template arguments permit conversion; earlier deductions must
    // agree by type identity, just as list elements do (#2267).

    // [temp.arg.explicit]/7: a parameter whose template parameters are all given
    // explicitly takes no part in deduction; the ranker judges the conversion of
    // its argument (`pick<long>(nullptr)` with `T*`).
    auto all_given_explicitly = [&](const Node& type) {
        bool names_one = false;
        const auto given = [&](const auto& self, const Node& t) -> bool {
            if (t.kind == NodeKind::NameRef && type_param_names.count(t.text)) {
                names_one = true;
                return explicit_mapping.count(t.text) != 0;
            }
            for (const auto& c : t.children)
                if (c && !self(self, *c)) return false;
            return true;
        };
        return given(given, type) && names_one;
    };
    // [temp.deduct.call]/3: the top-level cv of a parameter is ignored: `const T` and an
    // array of const, which it would match with an array for `T`.
    const auto without_top_level_cv = [](const Node& type) -> const Node& {
        const Node* t = &type;
        while (t->kind == NodeKind::QualifiedType && !t->children.empty() && t->children[0]
               && (t->keyword_id == KeywordId::Const || t->keyword_id == KeywordId::Volatile))
            t = t->children[0].get();
        return *t;
    };
    // Head-position deduction: params [0, head_count) vs args
    // [0, head_count). When the caller supplied fewer args than there
    // are head params (trailing-defaults path), only deduce on the
    // overlap; the missing positions don't participate per
    // [temp.deduct.call]/4.
    const std::size_t deduce_head =
        std::min(head_count, call_args.children.size());
    for (std::size_t i = 0; i < deduce_head; ++i) {
        const Node& pd = *param_decls[i];
        if (pd.children.empty()) continue;
        if (ignore_non_deduced_params && !mentions_deducible(*pd.children[0]))
            continue;

        if (call_args.children[i]->kind == NodeKind::InitList) {
            if (!deduce_list(*pd.children[0], *call_args.children[i]))
                return false;
            continue;
        }
        const NodePtr adjusted_p = adjusted_parameter_pattern(*pd.children[0]);
        const Node& param_type = without_top_level_cv(adjusted_p ? *adjusted_p : *pd.children[0]);

        remember_names(remember_names, param_type, other_deduction_names);
        // L7 (#2049) — the argument's type for deduction is the ONE
        // operand typing (`infer_operand_type`), the same answer the
        // operator's class-operand check and the post-deduction
        // ranker read: a call through a member alias of a
        // specialization (`reverse_iterator<const string_view*>::
        // operator*`, declared `reference` = `typename
        // iterator_traits<It>::reference`) is typed by the type that
        // alias denotes (`const string_view&`, [dcl.typedef]/2), not
        // by its unreduced `iterator_traits<…>::reference` spelling —
        // against which `basic_string_view<C, T>` deduced nothing, so
        // `*s.rbegin() != "zz"` lost its `operator==` and lowered to a
        // built-in Ne on the class value.
        NodePtr inferred = infer_operand_type(*call_args.children[i], st, scope);
        // [temp.deduct.call]/6: with a function template among them, or several that fit, a
        // non-deduced context.
        bool with_template = false;
        if (names_overload_set(*call_args.children[i], st, scope, &with_template)
            && (!inferred || (with_template && !names_template_id(*call_args.children[i])))) continue;
        if (!inferred) return false;
        if (arg_type_is_void(inferred.get())) return false;
        bool arg_is_lvalue =
            arg_is_lvalue_for_deduction(*call_args.children[i], *inferred,
                                        st, scope);
        // d15 — [expr.type]/2: a prvalue of cv-qualified non-class,
        // non-array type has the unqualified type, so `dd(mki())` with
        // `CI mki();` (`using CI = const int;`) deduces `T = int` for
        // `dd(T&&)`, and `f(T&)` cannot bind it. The ranker binds the
        // same answer (`non_class_prvalue_type`).
        if (!arg_is_lvalue
            && argument_value_category(*call_args.children[i],
                                       inferred.get(), st, scope)
                   == refbind::Category::PRValue) {
            if (NodePtr adj = non_class_prvalue_type(*inferred, st, scope))
                inferred = std::move(adj);
        }
        inferred = adjust_arg_for_param(
            *call_args.children[i], std::move(inferred), &param_type,
            st, scope, &type_param_names);
        if (literal_is_array_lvalue(*call_args.children[i], inferred.get())) {
            arg_is_lvalue = true;
        }
        const DerivedBaseCtx derived_ctx{
            derived_base_top_pattern(&param_type), &st, scope};
        DerivedBaseCtxScope derived_scope(&derived_ctx);
        SubstitutionMap position_mapping = explicit_mapping;
        SubstitutionPackMap position_packs = explicit_packs;
        if (!deduce_pattern(param_type, *inferred, type_param_names,
                             position_mapping, owned_storage, st.target_info(), arg_is_lvalue,
                             /*strict_partial_spec=*/false,
                             /*under_reference=*/false,
                             &position_packs)
            || !merge_deductions(position_mapping)
            || !merge_pack_deductions(position_packs)) {
            // [temp.deduct.call]/4: a parameter that names template parameters
            // in non-deduced contexts alone takes no part either; the ranker
            // judges the conversion once the others are deduced.
            if (non_deduced_conversion(param_type, *inferred, arg_is_lvalue, *call_args.children[i])
                || all_given_explicitly(param_type)
                || (mentions_deducible(param_type) && !can_deduce_through(param_type, type_param_names))) {
                continue;
            }
            return false;
        }
    }

    // Tail-position deduction: params [pack_idx+1, end) vs args
    // [args.size()-tail_count, args.size()).
    if (tail_count > 0) {
        const std::size_t tail_arg_base =
            call_args.children.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            const Node& pd = *param_decls[pack_param_idx + 1 + k];
            if (pd.children.empty()) continue;
            if (ignore_non_deduced_params && !mentions_deducible(*pd.children[0]))
                continue;

            if (call_args.children[tail_arg_base + k]->kind == NodeKind::InitList) {
                if (!deduce_list(*pd.children[0],
                                 *call_args.children[tail_arg_base + k]))
                    return false;
                continue;
            }
            const NodePtr adjusted_p = adjusted_parameter_pattern(*pd.children[0]);
            const Node& param_type = without_top_level_cv(adjusted_p ? *adjusted_p : *pd.children[0]);

            remember_names(remember_names, param_type, other_deduction_names);
            NodePtr inferred =
                infer_operand_type(*call_args.children[tail_arg_base + k], st, scope);
            if (!inferred) return false;
            if (arg_type_is_void(inferred.get())) return false;
            inferred = adjust_arg_for_param(
                *call_args.children[tail_arg_base + k], std::move(inferred),
                &param_type, st, scope);
            const DerivedBaseCtx derived_ctx{
                derived_base_top_pattern(&param_type), &st, scope};
            DerivedBaseCtxScope derived_scope(&derived_ctx);
            SubstitutionMap position_mapping = explicit_mapping;
            SubstitutionPackMap position_packs = explicit_packs;
            if (!deduce_pattern(param_type, *inferred, type_param_names,
                                 position_mapping, owned_storage, st.target_info(),
                                 /*arg_is_lvalue=*/false,
                                 /*strict_partial_spec=*/false,
                                 /*under_reference=*/false,
                                 &position_packs)
                || !merge_deductions(position_mapping)
                || !merge_pack_deductions(position_packs)) {
                const Node& targ = *call_args.children[tail_arg_base + k];
                if (non_deduced_conversion(
                        param_type, *inferred,
                        arg_is_lvalue_for_deduction(targ, *inferred, st,
                                                    scope), targ)
                    || (mentions_deducible(param_type) && !can_deduce_through(param_type, type_param_names))) {
                    continue;
                }
                return false;
            }
        }
    }

    // #2813 — [temp.deduct.call]/1: for a trailing function parameter
    // pack, deduction is performed for each remaining argument against
    // the type P of its declarator-id, whatever P is — `const S<T>&...`
    // and `P<T, U>&...` as much as `T&&...`. The loop below reads only
    // the pack's NAME under reference / cv / pointer wrappers, and any
    // other pattern made the whole call undeducible. A COMPOUND pattern
    // deduces every argument the way a non-pack parameter of type P
    // would (`deduce_pattern`, derived-to-base included); each pack the
    // pattern names takes that argument's binding as its next element,
    // and a non-pack parameter it names is merged like any other pair.
    bool compound_pack_done = false;
    if (pack_param_idx != SIZE_MAX && !param_decls[pack_param_idx]->children.empty()
        && param_decls[pack_param_idx]->children[0]) {
        const Node& pattern = *param_decls[pack_param_idx]->children[0];
        const Node* core = &pattern;
        while ((core->kind == NodeKind::ReferenceType
                || core->kind == NodeKind::QualifiedType
                || core->kind == NodeKind::PointerType)
               && !core->children.empty() && core->children[0]) {
            core = core->children[0].get();
        }
        if (core->kind != NodeKind::NameRef) {
            // The packs the pattern expands: names of template parameter
            // packs outside any nested expansion (an inner `Us...`
            // expands on its own).
            std::vector<std::string_view> names;
            auto collect = [&](auto&& self, const Node& n) -> void {
                if (n.kind == NodeKind::PackExpansion) return;
                if (n.kind == NodeKind::NameRef && pack_template_names.count(n.text)
                    && std::find(names.begin(), names.end(), n.text) == names.end()) {
                    names.push_back(n.text);
                }
                for (const auto& c : n.children) if (c) self(self, *c);
            };
            collect(collect, pattern);
            if (names.empty()) return false;
            SubstitutionPackMap sequences;
            for (std::string_view nm : names) {
                auto eit = explicit_packs.find(nm);
                sequences[nm] = eit == explicit_packs.end()
                    ? std::vector<const Node*>{} : eit->second;
            }
            const std::size_t pack_end = call_args.children.size() - tail_count;
            for (std::size_t i = head_count; i < pack_end; ++i) {
                const std::size_t slot = i - head_count;
                // [temp.arg.explicit]/6: a position every pack of the
                // pattern was given explicitly for is not deduced; the
                // ranker checks its conversion against the substituted
                // parameter.
                SubstitutionMap element_mapping = explicit_mapping;
                bool all_explicit = true;
                for (std::string_view nm : names) {
                    auto eit = explicit_packs.find(nm);
                    if (eit != explicit_packs.end() && slot < eit->second.size())
                        element_mapping[nm] = eit->second[slot];
                    else
                        all_explicit = false;
                }
                if (all_explicit) {
                    for (std::string_view nm : names)
                        sequences[nm].push_back(element_mapping[nm]);
                    continue;
                }
                const Node& call_arg = *call_args.children[i];
                if (call_arg.kind == NodeKind::InitList) {
                    if (braced_non_deduced_failure) {
                        bool other = false;
                        for (std::string_view nm : names)
                            other = other || other_deduction_names.count(nm);
                        if (!other) *braced_non_deduced_failure = true;
                    }
                    return false;
                }
                NodePtr inferred = infer_operand_type(call_arg, st, scope);
                if (!inferred || arg_type_is_void(inferred.get())) return false;
                bool elem_is_lvalue =
                    arg_is_lvalue_for_deduction(call_arg, *inferred, st, scope);
                inferred = adjust_arg_for_param(call_arg, std::move(inferred),
                                                &pattern, st, scope,
                                                &type_param_names);
                if (literal_is_array_lvalue(call_arg, inferred.get()))
                    elem_is_lvalue = true;
                const Node* arg_type = inferred.get();
                owned_storage.push_back(std::move(inferred));
                const DerivedBaseCtx derived_ctx{
                    derived_base_top_pattern(&pattern), &st, scope};
                DerivedBaseCtxScope derived_scope(&derived_ctx);
                if (!deduce_pattern(pattern, *arg_type, type_param_names,
                                    element_mapping, owned_storage,
                                    st.target_info(), elem_is_lvalue,
                                    /*strict_partial_spec=*/false,
                                    /*under_reference=*/false, nullptr)) {
                    return false;
                }
                for (std::string_view nm : names) {
                    auto bound = element_mapping.find(nm);
                    if (bound == element_mapping.end() || !bound->second) return false;
                    sequences[nm].push_back(bound->second);
                    element_mapping.erase(bound);
                }
                if (!merge_deductions(element_mapping)) return false;
            }
            if (head_count < pack_end) {
                if (!merge_pack_deductions(sequences)) return false;
            } else {
                for (std::string_view nm : names) out_pack_mapping[nm];
            }
            compound_pack_done = true;
        }
    }

    // Pack deduction. The pack-param's type is a bare NameRef
    // pointing to a template pack name (`Args... args`). Args
    // between head and tail bind into the pack's element list.
    if (pack_param_idx != SIZE_MAX && !compound_pack_done) {
        const Node& pd = *param_decls[pack_param_idx];
        if (pd.children.empty()) return false;
        // Accept both `Args... args` (bare NameRef param type) and
        // `Args&&... args` / `Args&... args` (forwarding /
        // lvalue-reference pack). For the reference forms, peel the
        // outer `ReferenceType` to land on the inner pack template
        // name. A forwarding-ref pack (`Args&&...` with the bare pack
        // name as referent) additionally takes the per-element
        // [temp.deduct.call]/3 rule below — the same `T = T&` for an
        // lvalue arg / `T = T` for an rvalue that the scalar `T&&`
        // branch of `deduce_pattern` applies (#353).
        // Peel reference + cv wrappers to reach the pack's template
        // name: `Args...` (bare NameRef), `Args&&...` / `Args&...`
        // (ReferenceType), and `const Args&...` — which lands on a
        // `QualifiedType const` INSIDE the reference, so a single
        // ReferenceType peel leaves a QualifiedType, not a NameRef, and
        // the `!= NameRef` check below would reject the whole call.
        const Node* pack_param_type = pd.children[0].get();
        bool pack_via_ref = false;
        bool pack_via_pointer = false;
        while (pack_param_type
               && (pack_param_type->kind == NodeKind::ReferenceType
                   || pack_param_type->kind == NodeKind::QualifiedType
                   || pack_param_type->kind == NodeKind::PointerType)
               && !pack_param_type->children.empty()) {
            if (pack_param_type->kind == NodeKind::ReferenceType) {
                pack_via_ref = true;
            }
            if (pack_param_type->kind == NodeKind::PointerType) pack_via_pointer = true;
            pack_param_type = pack_param_type->children[0].get();
        }
        if (!pack_param_type
            || pack_param_type->kind != NodeKind::NameRef) return false;
        const std::string_view pack_name = pack_param_type->text;
        if (!pack_template_names.count(pack_name)) return false;
        // Forwarding-reference pack: the written type is exactly
        // `Args&&...` — an rvalue `ReferenceType` directly over the
        // pack's template name. `const Args&...` and `Args&...` are
        // NOT forwarding references and keep the plain binding.
        const Node& written_pack_type = *pd.children[0];
        const bool pack_is_forwarding_ref =
            written_pack_type.kind == NodeKind::ReferenceType
            && written_pack_type.punct_id == PunctuatorId::LogicalAnd
            && !written_pack_type.children.empty()
            && written_pack_type.children[0].get() == pack_param_type;

        // The pack deduces into its own sequence, seeded with the
        // explicit prefix only, and is merged like every other P/A pair:
        // a pack an earlier parameter already deduced (`R (*)(A...)`
        // before `A... a`) is CHECKED against it, never appended to.
        auto explicit_it = explicit_packs.find(pack_name);
        std::vector<const Node*> pack_list =
            explicit_it == explicit_packs.end()
                ? std::vector<const Node*>{} : explicit_it->second;
        const std::size_t explicit_pack_size = pack_list.size();
        const std::size_t pack_end =
            call_args.children.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            const Node& call_arg = *call_args.children[i];
            if (call_arg.kind == NodeKind::InitList) {
                const std::size_t slot = i - head_count;
                if (slot >= explicit_pack_size) {
                    if (braced_non_deduced_failure
                        && !other_deduction_names.count(pack_name))
                        *braced_non_deduced_failure = true;
                    return false;
                }
                pack_list.push_back(pack_list[slot]);
                continue;
            }
            NodePtr inferred = infer_operand_type(call_arg, st, scope);
            if (!inferred) return false;
            if (arg_type_is_void(inferred.get())) return false;
            bool elem_is_lvalue =
                arg_is_lvalue_for_deduction(call_arg, *inferred, st, scope);
            // `pd.children[0]` is the pack's written parameter type —
            // `Args...` / `Args&&...` / `const Args&...`. Its referent
            // is always the pack's template NameRef, never an array
            // pattern, so only #3114's un-decay fires here: `Args&&...`
            // and `Args&...` see a string literal as the lvalue array it
            // is; `const Args&...` keeps the arg type as-is and the bare
            // form takes the by-value adjustment, exactly as before.
            inferred = adjust_arg_for_param(call_arg, std::move(inferred),
                                            pd.children[0].get(), st, scope,
                                            &type_param_names);
            if (literal_is_array_lvalue(call_arg, inferred.get())) {
                elem_is_lvalue = true;
            }
            if (pack_via_pointer) {
                // Ts*&... deduces the pointee Ts, not the whole C*
                // argument. Use the ordinary structural deduction for
                // each element. The overload ranker checks binding
                // against the expanded concrete parameter afterward.
                SubstitutionMap element_mapping;
                if (!deduce_pattern(written_pack_type, *inferred,
                        type_param_names, element_mapping, owned_storage,
                        st.target_info(), elem_is_lvalue, false, false, nullptr))
                    return false;
                auto bound = element_mapping.find(pack_name);
                if (bound == element_mapping.end() || !bound->second) return false;
                auto element = deep_copy(*bound->second);
                owned_storage.push_back(std::move(element));
                pack_list.push_back(owned_storage.back().get());
                continue;
            }
            if (pack_is_forwarding_ref && inferred) {
                // [temp.deduct.call]/3, per element: an lvalue argument
                // binds `Args_i = arg&` (`arg& &&` collapses to `arg&`
                // at substitution); an rvalue binds the bare type. The
                // declared reference-ness of the arg itself is absorbed
                // by P's reference binding, so peel it first — mirrors
                // the CB-204 peel in the scalar `T&&` branch. Without
                // this every element deduced bare, so a
                // `static_cast<Args&&>(args)...` forward turned every
                // lvalue into an rvalue.
                const Node* arg_for_bound = inferred.get();
                if (arg_for_bound->kind == NodeKind::ReferenceType
                    && !arg_for_bound->children.empty()
                    && arg_for_bound->children[0]) {
                    arg_for_bound = arg_for_bound->children[0].get();
                }
                NodePtr bound;
                if (elem_is_lvalue) {
                    auto rt = std::make_unique<Node>();
                    rt->kind = NodeKind::ReferenceType;
                    rt->punct_id = PunctuatorId::Amp;
                    rt->start_loc = arg_for_bound->start_loc;
                    rt->end_loc = arg_for_bound->end_loc;
                    rt->children.push_back(deep_copy(*arg_for_bound));
                    bound = std::move(rt);
                } else {
                    bound = deep_copy(*arg_for_bound);
                }
                inferred = std::move(bound);
            }
            if (!pack_is_forwarding_ref) {
                // [expr.type]/1: the type of an expression is no reference. And the cv the pattern
                // writes is not deduced again: `T` of `const T&...` is `int` for a `const int`.
                if (inferred->kind == NodeKind::ReferenceType && !inferred->children.empty()
                    && inferred->children[0]) inferred = deep_copy(*inferred->children[0]);
                const Node* w = &written_pack_type;
                if (w->kind == NodeKind::ReferenceType) w = w->children[0].get();
                for (; w->kind == NodeKind::QualifiedType && !w->children.empty() && w->children[0];
                     w = w->children[0].get()) {
                    if (inferred->kind == NodeKind::QualifiedType && inferred->keyword_id == w->keyword_id
                        && !inferred->children.empty() && inferred->children[0])
                        inferred = deep_copy(*inferred->children[0]);
                }
                // [temp.deduct.call]/2.2: `f` at a `T...` that is no reference is a pointer.
                if (!pack_via_ref && inferred->kind == NodeKind::FunctionType) {
                    auto pointer = std::make_unique<Node>();
                    pointer->kind = NodeKind::PointerType;
                    pointer->start_loc = call_arg.start_loc;
                    pointer->end_loc = call_arg.end_loc;
                    pointer->children.push_back(std::move(inferred));
                    inferred = std::move(pointer);
                }
            }
            owned_storage.push_back(std::move(inferred));
            pack_list.push_back(owned_storage.back().get());
        }
        // [temp.deduct.call]/1: deduction is performed for each
        // remaining argument; with none, this parameter deduces nothing
        // and the pack keeps what another pair (or #2631 below) binds.
        if (head_count < pack_end) {
            SubstitutionPackMap position_packs;
            position_packs[pack_name] = std::move(pack_list);
            if (!merge_pack_deductions(position_packs)) return false;
        } else {
            out_pack_mapping[pack_name];
        }
    }

    // #2631 — [temp.arg.explicit]/4: a template parameter pack not
    // otherwise deduced is deduced as an EMPTY sequence. Bind it so,
    // explicitly: left unbound, `sizeof...(U)` in the template's
    // constraint stayed unsubstituted, the constraint read as
    // undecided (= satisfied), and a pack that appears only under a
    // braced argument's non-deduced parameter (`tuple(const
    // tuple<U...>&)` for `tuple<A> t{{4}}`) instantiated `tuple<>` with
    // `sizeof...(U) == sizeof...(T)` unchecked.
    for (std::string_view nm : pack_template_names) {
        if (out_mapping.count(nm) || out_pack_mapping.count(nm)) continue;
        out_pack_mapping[nm];
    }

    // Default-template-arg fallback per [temp.param]/14: a template
    // parameter with a default can be left unbound by both explicit
    // template args and deduction, in which case the default supplies
    // the value. Walk the template's parameter list and, for any name
    // still missing from `out_mapping`, plug in the param's default
    // child if it has one. Done before the "must be covered" check so
    // `f(1, 2)` against `template<class A, class B, class C = D>` can
    // ride a default `C = D` without the caller spelling it out.
    //
    // #349: the default is a *pattern* in terms of the template's own
    // parameters (`class A = allocator<T>`), so it must be substituted
    // through the bindings deduced so far before it goes into the
    // mapping — otherwise `f(1)` against `template<class T,
    // class U = Wrap<T>>` binds U to a still-dependent `Wrap<T>` and
    // the instance is keyed/lowered as `f<int, Wrap<T>>`. Params are
    // walked in declaration order, so a default may also name an
    // earlier parameter that this very loop just defaulted.
    const auto references_bound_param = [&](const Node& n) {
        bool found = false;
        std::function<void(const Node&)> walk = [&](const Node& cur) {
            if (found) return;
            if (cur.kind == NodeKind::NameRef && cur.is_dependent
                && (out_mapping.count(cur.text)
                    || out_pack_mapping.count(cur.text))) {
                found = true;
                return;
            }
            for (const auto& c : cur.children) {
                if (c) walk(*c);
            }
        };
        walk(n);
        return found;
    };
    for (std::size_t pi = 0; pi < params.children.size(); ++pi) {
        const auto& p = params.children[pi];
        if (!p) continue;
        const Node* name_node = ast_helpers::template_param_name_node(*p);
        const Node* default_node = ast_helpers::template_param_default(*p);
        if (!name_node) continue;
        if (out_mapping.count(name_node->text)) continue;
        if (!default_node) continue;
        NodePtr filled;
        if (references_bound_param(*default_node)) {
            // #2141 / w118 r4 — the ONE substituted-default rule
            // (`substitute_template_param_default`, shared with the
            // unnamed parameter's key synthesis in instantiate.cpp).
            filled = substitute_template_param_default(
                *default_node, template_decl, out_mapping,
                out_pack_mapping, st);
        }
        // #2874 — a non-type default is a VALUE in the key
        // (instantiate.h `fold_deduced_nttp_default`).
        if (p->kind == NodeKind::TemplateNonTypeParam) {
            if (NodePtr value = fold_deduced_nttp_default(
                    filled ? *filled : *default_node, params, pi,
                    out_mapping, st)) {
                filled = std::move(value);
            }
        }
        if (filled) {
            owned_storage.push_back(std::move(filled));
            out_mapping[name_node->text] = owned_storage.back().get();
            continue;
        }
        out_mapping[name_node->text] = default_node;
    }
    // All non-pack type params must be covered. Pack params may be
    // empty (zero-arg pack expansion is legal C++).
    bool complete = true;
    for (std::string_view nm : type_param_names) {
        if (pack_template_names.count(nm) || out_mapping.count(nm)) continue;
        complete = false;
        if (braced_non_deduced_failure && non_deduced_list_names.count(nm)
            && !other_deduction_names.count(nm))
            *braced_non_deduced_failure = true;
    }
    return complete;
}

bool alias_decls_equivalent(const Node& a, const Node& b) {
    const Node* ta = ast_helpers::alias_target_of(a);
    const Node* tb = ast_helpers::alias_target_of(b);
    if (!ta || !tb) return false;
    return types_equal(*ta, *tb);
}

// The `const` and `volatile` of a parameter are no part of the function's type
// ([dcl.fct]/5). `adjust_function_type_parameters` removes them where the type
// is spelled out. Not those of a name that stands for an array type, whose
// elements they qualify.
static const Node* parameter_type_in_function_type(const Node* t) {
    const Node* of = t;
    while (of->kind == NodeKind::QualifiedType && of->children.size() == 1 && of->children[0])
        of = of->children[0].get();
    const Node* name = of;
    for (int hops = 0; hops < 16; ++hops) {
        while ((name->kind == NodeKind::QualifiedName || name->kind == NodeKind::TemplateId)
               && !name->resolved_decl && !name->children.empty() && name->children[0])
            name = (name->kind == NodeKind::TemplateId ? name->children.front() : name->children.back()).get();
        const Declaration* d = name->resolved_decl;
        if (!d) return name->kind == NodeKind::ArrayType ? t : of;
        if (d->kind != DeclKind::TypeAlias) return of;
        name = d->is_template || !d->ast_node ? nullptr : ast_helpers::alias_target_of(*d->ast_node);
        if (!name) return t;
    }
    return t;
}

// [dcl.fct]/5 — do `a` and `b`, two parameters of function types, give one
// type? Top-level cv is no part of it, an array and a function are pointers.
static bool parameter_types_equal(const Node& a, const Node& b) {
    const auto slot = [](const Node& p) -> const Node* {
        const Node* t = p.kind == NodeKind::ParamDecl && !p.children.empty()
            ? p.children[0].get() : &p;
        return t ? parameter_type_in_function_type(t) : nullptr;
    };
    if (a.is_pack != b.is_pack || (a.kind == NodeKind::ParamDecl) != (b.kind == NodeKind::ParamDecl))
        return false;
    const Node* x = slot(a);
    const Node* y = slot(b);
    if (!x || !y) return x == y;
    // The type a pointer parameter points to, null for any other.
    const auto pointee = [](const Node& t) -> const Node* {
        return (t.kind == NodeKind::PointerType || t.kind == NodeKind::ArrayType)
                && !t.children.empty() ? t.children[0].get()
            : t.kind == NodeKind::FunctionType ? &t : nullptr;
    };
    if (x->kind != y->kind || x->kind == NodeKind::ArrayType) {
        const Node* px = pointee(*x);
        const Node* py = pointee(*y);
        return px && py && types_equal(*px, *py);
    }
    return types_equal(*x, *y);
}

bool types_equal(const Node& a, const Node& b) {
    if (a.kind != b.kind) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.text != b.text) return false;
    if (a.kind == NodeKind::BuiltinType
            ? builtin_identity_modifiers(a.keyword_id, a.type_modifiers)
                  != builtin_identity_modifiers(b.keyword_id, b.type_modifiers)
            : a.type_modifiers != b.type_modifiers) {
        return false;
    }
    // Literal NTTPs inside a type carry their value in `int_value` /
    // `float_value` rather than in `text` (the lexer leaves text
    // empty for synthesised lits and substitution copies the payload
    // straight from the bound arg). Without comparing the value,
    // `is_same_v<X<2>, X<4>>` would collapse to true.
    if (a.kind == NodeKind::IntegerLit
        && a.int_value != b.int_value) return false;
    if (a.kind == NodeKind::FloatLit
        && !semantics::same_float_literal_value(a, b)) return false;   // #2300 T5
    // `noexcept` is part of the function type per [dcl.fct]/13.
    // Without this, an overload picker can't distinguish a fn-ptr to
    // a noexcept function from one to a non-noexcept function with
    // the same signature.
    if (a.kind == NodeKind::FunctionType
        && a.is_noexcept != b.is_noexcept) return false;
    // #1983 — so is a member function type's `volatile` ([dcl.fct]/1;
    // `const` and the ref-qualifier ride `keyword_id` / `punct_id`,
    // compared above).
    if (a.kind == NodeKind::FunctionType
        && a.is_volatile_method != b.is_volatile_method) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node& x = *a.children[i];
        const Node& y = *b.children[i];
        if (a.kind == NodeKind::FunctionType && x.kind == NodeKind::ParamList
            && y.kind == NodeKind::ParamList) {
            if (x.children.size() != y.children.size()) return false;
            for (std::size_t k = 0; k < x.children.size(); ++k)
                if (!parameter_types_equal(*x.children[k], *y.children[k])) return false;
            continue;
        }
        if (!types_equal(x, y)) return false;
    }
    return true;
}

// w12-r2 — see deduce.h. [expr.cond]/4: two glvalue arms make an
// lvalue conditional only when they have the SAME type, cv aside; for
// NON-class types nothing else can make one arm bind directly to the
// other's type (/4.1 needs a class conversion or a cv difference). So
// the answer is "different" only when both arms are typed, both peeled
// types are provably non-class (a builtin, a pointer / member pointer,
// an array, a function, or a name pinned to an ENUMERATION), and the
// canonical registry-key speller — the one "two spellings, one type"
// engine, aliases peeled at any depth — spells them differently.
// Everything else (an untyped arm, a class, an unspellable node)
// answers false: the caller's previous reading stands.
bool ternary_arm_types_provably_differ(const Node& ternary, SymbolTable& st) {
    if (ternary.kind != NodeKind::TernaryExpr || ternary.children.size() < 3
        || !ternary.children[1] || !ternary.children[2]) {
        return false;
    }
    const Node& a = *ternary.children[1];
    const Node& b = *ternary.children[2];
    // #1853 — a throw arm is not a result arm ([expr.cond]/2.1) and never
    // differs, as `value_category::ternary_arms_provably_differ_in_type`
    // already reads it; asked directly (resolve_auto.cpp), it compared
    // the other arm's type against `void`.
    if (a.kind == NodeKind::ThrowExpr || b.kind == NodeKind::ThrowExpr) return false;
    auto scope_of = [&](const Node& n) -> const Scope* {
        if (const Scope* sc = st.scope_for(&n)) return sc;
        return st.scope_for(&ternary);
    };
    NodePtr ta = infer_type(a, st, scope_of(a));
    NodePtr tb = infer_type(b, st, scope_of(b));
    if (!ta || !tb) return false;
    if (value_category::cv_qualifiers_incomparable(ta.get(), tb.get())
        || conditional_of_two_scalar_types(ta.get(), tb.get(), st, scope_of(ternary))) return true;

    auto peel = [](const Node* t) {
        while (t && (t->kind == NodeKind::ReferenceType
                     || t->kind == NodeKind::QualifiedType)
               && !t->children.empty() && t->children[0]) {
            t = t->children[0].get();
        }
        return t;
    };
    const Node* pa = peel(ta.get());
    const Node* pb = peel(tb.get());
    if (!pa || !pb) return false;
    if (pa->kind == NodeKind::ArrayType && pb->kind == NodeKind::ArrayType) {
        const ArrayPair pair = array_pair(*pa, 0, *pb, 0, st, scope_of(a), st.instance_registry());
        if (pair == ArrayPair::First || pair == ArrayPair::Second) return false;
    }
    auto provably_non_class = [](const Node& t) {
        switch (t.kind) {
            case NodeKind::BuiltinType:
            case NodeKind::PointerType:
            case NodeKind::MemberPointerType:
            case NodeKind::ArrayType:
            case NodeKind::FunctionType:
                return true;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                const Declaration* d = t.resolved_decl;
                if (!d && t.kind == NodeKind::QualifiedName
                    && !t.children.empty() && t.children.back()) {
                    d = t.children.back()->resolved_decl;
                }
                return d && d->ast_node
                       && d->ast_node->kind == NodeKind::EnumDecl;
            }
            default:
                return false;
        }
    };
    // #2374: syntactically lvalue operands can produce a class prvalue
    // through a converting constructor or a by-value conversion function.
    // Preserve reference-returning conversions and leave unknown picks alone.
    if (!same_canonical_type(*pa, *pb, st.target_info())) {
        const Declaration* ac = class_decl_for_type(*pa, st, scope_of(a), st.instance_registry());
        const Declaration* bc = class_decl_for_type(*pb, st, scope_of(b), st.instance_registry());
        // A class and its base: the reference binds the derived object ([expr.cond]/4.1),
        // whatever constructors the base has.
        if (const ConditionalConversion to = conditional_conversion(ternary, *ta, *tb, st, scope_of(ternary)); to.arm)
            return to.type->kind != NodeKind::ReferenceType;
        if ((ac && (bc || provably_non_class(*pb))) || (bc && provably_non_class(*pa))) {
            const Declaration* ab = nullptr;
            const Declaration* ba = nullptr;
            const bool to_b = user_conversion_exists(*ta, ac, *tb, bc, st, scope_of(a),
                true, value_category::is_const_qualified_type(ta.get()), false, false, &ab);
            const bool to_a = user_conversion_exists(*tb, bc, *ta, ac, st, scope_of(b),
                true, value_category::is_const_qualified_type(tb.get()), false, false, &ba);
            const Declaration* conversion = to_b != to_a ? (to_b ? ab : ba) : nullptr;
            if (conversion && conversion->ast_node) {
                const Node& fn = *conversion->ast_node;
                if (semantics::is_ctor_node(fn)) return true;
                // Only an lvalue the conversion yields is bound by the
                // reference to the lvalue arm's type; `operator A&&()` gives
                // the prvalue form of /4.3.
                if (!fn.children.empty() && fn.children[0]) {
                    const auto yields = value_category::return_type_category(fn.children[0].get());
                    if (yields == value_category::OpCallCategory::PRValue
                        || yields == value_category::OpCallCategory::XValue) return true;
                }
            }
        }
    }
    if (!provably_non_class(*pa) || !provably_non_class(*pb)) return false;
    if (types_equal(*pa, *pb)) return false;
    std::string sa;
    std::string sb;
    if (!canonical::spell(*pa, sa, st.target_info()) || sa.empty()) return false;
    if (!canonical::spell(*pb, sb, st.target_info()) || sb.empty()) return false;
    auto unspellable = [](const std::string& s) {
        return s.find("<expr>") != std::string::npos
               || s.find(canonical::kAliasDepthExceeded) != std::string::npos;
    };
    if (unspellable(sa) || unspellable(sb)) return false;
    return sa != sb;
}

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

}  // namespace

namespace {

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

}  // namespace

namespace {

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
                           bool pack_elements_ranked = true) {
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
                                           const target::TargetInfo& ti) {
    return partial_order(a, b, SIZE_MAX, ti, true) == PartialOrder::AMore;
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

// #3268 — see deduce.h.
long strict_wildcard_accept_count() { return g_strict_wildcard_accepts; }
void add_strict_wildcard_accepts(long n) { g_strict_wildcard_accepts += n; }

bool deduce_pattern_public(
    const Node& pattern,
    const Node& arg,
    const std::unordered_set<std::string_view>& type_param_names,
    SubstitutionMap& out_mapping,
    std::vector<NodePtr>& owned_storage,
    const target::TargetInfo& ti,
    bool strict_partial_spec,
    SubstitutionPackMap* out_pack_mapping,
    bool arg_is_lvalue) {
    return deduce_pattern(pattern, arg, type_param_names,
                           out_mapping, owned_storage, ti,
                           arg_is_lvalue,
                           strict_partial_spec,
                           /*under_reference=*/false,
                           out_pack_mapping);
}

namespace keydbg {
// #1049 A7 — the AS-REGISTERED contract (#405: never peel an alias,
// the key must match the filed string verbatim), exported for the
// CPPLET_DBG_KEYS miss explainer and nothing else. The speller itself
// stays private to this TU.
bool spell_as_registered(const Node& n, bool strip_defaults,
                         std::string& out, const target::TargetInfo& ti) {
    return spell_instance_key(n, KeyPath::Leaf, strip_defaults, out, ti);
}
}  // namespace keydbg
