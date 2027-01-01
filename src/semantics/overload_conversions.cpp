// Overload resolution: the rank of a standard conversion sequence (`conversion_rank`, `rank_args_vec`)
// and the value category of an argument.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"

namespace overload_internal {
namespace {

// Sub-ranks for the pointer-conversion tie-breaks of [over.ics.rank].
// Arithmetic conversions have no signedness or numeric-family preference.
constexpr int kSubConvPointerToVoid  = 3;  // `T* → void*`
constexpr int kSubConvBoolean        = 4;  // `T* / member pointer → bool`

// [over.ics.rank]/3.2.6 — two conversion sequences that are
// indistinguishable except for the cv-qualification of the type the
// reference binds to (or the pointer points at) are ordered: the LESS
// cv-qualified referent wins. The identity arms already say this
// (kRankExact for the same cv, kRankCvAdjust when it differs); the
// derived-to-base arms said nothing, so `g(B&)` and `g(const B&)` both
// answered a flat kRankConversion for a non-const `D` argument, tied,
// and DECLARATION ORDER decided the call (#1442). One tick inside the
// Conversion band — it never combines with the numeric sub-ranks above
// (a class argument is not an arithmetic one), so its sharing a value
// with another conversion sub-rank cannot make two different conversions
// compare equal. Charged once per EXTRA qualifier, so the widest value
// it can reach is 2 (`const volatile`) — still inside the band.
constexpr int kSubConvMoreCvQualifiedReferent = 1;

// Sub-rank offset within `kRankCvAdjust` for the function-pointer
// noexcept-stripping conversion ([conv.fctptr]/1). A pointer to a
// noexcept function converts to a pointer to a same-signature
// non-noexcept function — at the same rank cluster as a qualification
// adjustment, but slightly worse than exact so an overload taking the
// noexcept fn-ptr type wins the tie ([over.ics.rank]/3.4.3).
constexpr int kSubCvFnPtrDropNoexcept = 1;
// ... and for a qualification adjustment after an array-to-pointer
// conversion: worse than any binding of a reference to the array.
constexpr int kSubCvArrayDecay = 2;

// The reference-binding tie-break needs each argument's value category
// ([over.ics.rank]); it calls `value_category::is_lvalue_expr_shape`
// directly (the local `is_lvalue_arg` wrapper over it went away in
// #1052 D1). Shared with deduce.cpp's forwarding-reference deduction —
// see value_category.h. The CallExpr case is CB-72's
// (`cref(t.get())` with `T& get()` must be an lvalue so the deleted
// `cref(const T&&)` sibling loses) and the cast case is #404's
// (`static_cast<T&>(x)` must not pick `g(T&&)`).

// True iff `t` is an integer builtin: every kind the ONE mapping
// (`semantics::int_kind_of`, builtin_kinds.h) names — bool, the character
// types (`wchar_t`, `char8_t`, `char16_t`, `char32_t` included: T2,
// #2300), short, int, long, long long. Float / Double return false.
bool is_integer_builtin(const Node& t) {
    return semantics::int_kind_of(t).has_value();
}

bool is_numeric_builtin(const Node& t) {
    if (is_integer_builtin(t)) return true;
    if (t.kind != NodeKind::BuiltinType) return false;
    return semantics::is_floating_type_keyword(t.keyword_id);
}

}  // namespace

bool is_bool_builtin(const Node& t) {
    return t.kind == NodeKind::BuiltinType
        && t.keyword_id == KeywordId::Bool;
}

namespace {

bool is_void_builtin(const Node& t) {
    return t.kind == NodeKind::BuiltinType
        && t.keyword_id == KeywordId::Void;
}

// True iff (arg → param) is an *integral promotion* under
// [conv.prom] — the only widenings that rank as "promotion" in the C++
// standard: `param` is the ONE promotion rule's answer for `arg`
// (`semantics::promoted_int_kind`, T2 #2300) and `arg` is not already
// promoted. So bool / char / short → `int`, `char32_t` → `unsigned int`,
// `wchar_t` / `char16_t` → `int` on x86 — the first of int, unsigned
// int, long, … that holds every value, by the TARGET's widths. Other
// widenings within the integer family (int → long, char → unsigned int)
// are integral *conversions* (#333: `f(int)` vs `f(unsigned)` on a char
// argument must not tie).
bool is_integral_promotion(const Node& arg, const Node& param, const target::TargetInfo& ti) {
    const std::optional<target::IntKind> a = semantics::int_kind_of(arg);
    const std::optional<target::IntKind> p = semantics::int_kind_of(param);
    if (!a || !p || *a == *p) return false;
    return semantics::promoted_int_kind(*a, ti)
        == *p;
}

// True iff (arg → param) is a *floating promotion* under
// [conv.fpprom]: float → plain `double` (no `long`).
bool is_floating_promotion(const Node& arg, const Node& param) {
    if (arg.kind != NodeKind::BuiltinType
        || param.kind != NodeKind::BuiltinType) return false;
    if (arg.keyword_id != KeywordId::Float) return false;
    if (param.keyword_id != KeywordId::Double) return false;
    return (param.type_modifiers & kTypeModLong) == 0;
}

}  // namespace

const Node& strip_const(const Node& t) {
    if (t.kind == NodeKind::QualifiedType
        && t.keyword_id == KeywordId::Const
        && !t.children.empty()) {
        return *t.children[0];
    }
    return t;
}

// Collect the cv-qualifiers sitting directly on `t`, after peeling
// at most one leading `ReferenceType` (an argument spelled `const
// int&` qualifies its referent, not the reference).
unsigned top_cv_quals(const Node& t) {
    const Node* x = &t;
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    unsigned q = 0;
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        if (x->keyword_id == KeywordId::Const)    q |= kCvConst;
        if (x->keyword_id == KeywordId::Volatile) q |= kCvVolatile;
        x = x->children[0].get();
    }
    return q;
}

namespace {

// [over.ics.rank]/3.2.6 as a sub-rank tick — the derived-to-base twin
// of the identity arms' kRankExact-vs-kRankCvAdjust split, and the ONE
// place that rule is stated for a conversion-band binding (#1052: one
// predicate, both arms). Charged when the PARAMETER's referent is
// strictly more cv-qualified than the argument's, which is exactly
// "the two bindings differ only in cv and mine is the more qualified
// one": `const B&` binding a non-const `D` is a worse sequence than
// `B&` binding it.
//
// The opposite direction is deliberately NOT a tick. Through a
// reference it is not a worse binding but an invalid one, and the
// reference branch's [dcl.init.ref]/5 guard has already returned
// kRankIncompat before this arm runs; through a BY-VALUE parameter the
// top-level cv is not part of the signature at all ([dcl.fct]/5), so a
// `const D` argument sliced into a `B` parameter must keep its plain
// kRankConversion. `volatile` rides along because `top_cv_quals`
// tracks both bits — the same datum, from the same helper, that the
// [dcl.init.ref]/5 guard and the [conv.qual] pointer guard read. One
// tick PER extra qualifier, so `const B&` (one) beats `const volatile
// B&` (two) for a plain `D` while two INCOMPARABLE signatures (`const
// B&` vs `volatile B&`, which clang calls ambiguous) still tie and
// keep the historical first-declared pick. Whether a `volatile`
// ARGUMENT reaches here carrying its qualifier at all is #1443's
// question, not this helper's: the [dcl.init.ref]/5 guard lets a
// `volatile D` lvalue bind `const B&` on base and on this patch alike
// (run/local/1442p/vol2.in), and widening that is deliberately left
// to #1443.
int cv_tick_for_referent(const Node& arg_type, const Node& param_type) {
    unsigned extra = top_cv_quals(param_type) & ~top_cv_quals(arg_type);
    int ticks = 0;
    for (; extra; extra &= extra - 1) ++ticks;
    return ticks * kSubConvMoreCvQualifiedReferent;
}

// How many base class subobjects of type `base` a `derived` has, a base that
// is a template's specialization included; `virt` is set for a virtual one.
int count_base_paths(const Declaration* derived, const Declaration* base,
                     SymbolTable& st, bool& virt, int depth) {
    if (depth > 32) return 0;
    const auto bases = concrete_member_bases(derived, st, st.instance_registry());
    const auto facts = semantics::base_specifier_facts(derived);
    int paths = 0;
    for (std::size_t i = 0; i < bases.size() && paths < 2; ++i) {
        if (!bases[i]) continue;
        const int n = bases[i] == base ? 1 : count_base_paths(bases[i], base, st, virt, depth + 1);
        if (n && i < facts.size() && facts[i].is_virtual) virt = true;
        paths += n;
    }
    return paths;
}

// [conv.mem]/2: is `base` an unambiguous, non-virtual base of `derived`?
bool one_nonvirtual_base_path(const Declaration* derived, const Declaration* base,
                              SymbolTable& st) {
    bool virt = false;
    return count_base_paths(derived, base, st, virt, 0) == 1 && !virt;
}

}  // namespace

// Is `base` a base of `derived`, one that is a template's specialization or
// named by a template parameter included?
bool class_derives(const Declaration* derived, const Declaration* base, SymbolTable& st) {
    bool virt = false;
    return is_derived_from(derived, base) || count_base_paths(derived, base, st, virt, 0) > 0;
}

bool names_function_type(const Node& t, SymbolTable& st, const Scope* scope) {
    const Node* x = peel_type_alias_chain(ast_helpers::peel_cv(&t), st, scope,
                                          st.instance_registry());
    if (x) x = ast_helpers::peel_cv(x);
    return x && x->kind == NodeKind::FunctionType;
}

// True when `t` names a type concrete enough to reject on. Dependent
// or unresolved referents are ranked optimistically pre-substitution
// (see the `concrete_pointee` guard in the reference branch), so the
// cv-direction checks must skip them or template candidates that
// would deduce `T = const int` get thrown away.
bool is_concrete_referent(const Node& t) {
    const Node* x = &t;
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return false;
    if (x->kind == NodeKind::BuiltinType) return true;
    // #2767 — a POINTER is as concrete as what it points to, and
    // [dcl.init.ref]/5's cv rule applies to it identically: an `int*
    // const` xvalue (`return p;` of a const pointer local, P2266, or a
    // `static_cast<int* const&&>(p)`) must not bind `int*&&`. Without
    // this arm the cv guard skipped every pointer referent and the
    // `&&` overload won. The pointee's own cv is the pointer's
    // VALUE's, not the referent's top level, so it is peeled by the
    // recursive call exactly like the referent's.
    const auto concrete_pointee = [](const Node& t) {
        const Node* const p = ast_helpers::peel_cv(&t);
        return p->kind == NodeKind::FunctionType || p->kind == NodeKind::ArrayType
            ? !tree_has_dependent_name_ref(*p) : is_concrete_referent(*p);
    };
    if (x->kind == NodeKind::PointerType && !x->children.empty()
        && x->children[0]) {
        return concrete_pointee(*x->children[0]);
    }
    if (x->kind == NodeKind::MemberPointerType && x->children.size() == 2
        && x->children[0] && x->children[1]) {
        return is_concrete_referent(*x->children[1]) && concrete_pointee(*x->children[0]);
    }
    // #1385 — a class-template SPECIALISATION is as concrete a referent
    // as a plain class once its arguments are, and [dcl.init.ref]/5
    // applies to it identically: `const vector<int>` must not bind
    // `vector<int>&`. Before #1385 this arm was missing, and what
    // rejected the non-const overload instead was the STRUCTURAL
    // inequality of two spellings of one type (`n::pair<int, int>` vs
    // the bare `pair<int, int>` written inside `n`) — an accident, not
    // a rule. Teaching the ranker that those two spellings ARE one
    // type (`same_canonical_type`) removed the accident and
    // `at<0>(pair&)` tied with `at<0>(const pair&)`
    // (tree_interp/explicit_template_args_callee), so the rule has to
    // be stated. An ALIAS-template id is deliberately NOT one: its
    // cv-qualification lives in the target it stands for, so
    // `top_cv_quals` reads 0 for `remove_reference_t<const int&>` and
    // the guard would reject `std::forward`'s own parameter
    // (tree_interp/alias_template_param). A still-DEPENDENT
    // specialisation keeps the historical penalty-not-reject
    // behaviour, exactly as the dependent-NameRef arm below does.
    if (x->kind == NodeKind::TemplateId && !x->children.empty()) {
        const Node* h = x->children[0].get();
        if (h && h->kind == NodeKind::QualifiedName && !h->children.empty()) {
            h = h->children.back().get();
        }
        if (!h || h->kind != NodeKind::NameRef) return false;
        if (const Declaration* hd = h->resolved_decl) {
            const Node* dn = hd->ast_node;
            if (dn && dn->kind == NodeKind::TemplateDecl) {
                dn = template_wrapped_decl(*dn);
            }
            if (dn && (dn->kind == NodeKind::UsingAliasDecl
                       || dn->kind == NodeKind::TypedefDecl)) {
                return false;
            }
        }
        return !tree_has_dependent_name_ref(*x);
    }
    // S6 review — a QUALIFIED class / enum name (`q::X`, a nested
    // `O::I`) is as concrete as the bare one. Without this arm the
    // [dcl.init.ref]/5 cv guard skipped `const q::X` against the
    // synthesized `q::X&&` and `ref_binding` answered Direct: the
    // implicit MOVE assignment ran for `a = std::move(b)` with `b` const.
    if (x->kind == NodeKind::QualifiedName && !x->children.empty()) {
        if (x->is_dependent || tree_has_dependent_name_ref(*x)) return false;
        const Declaration* d = x->resolved_decl;
        const Node* leaf = x->children.back().get();
        if (!d && leaf && leaf->kind == NodeKind::NameRef) {
            d = leaf->resolved_decl;
        }
        return d && d->kind == DeclKind::Type;
    }
    return x->kind == NodeKind::NameRef && !x->is_dependent
           && x->resolved_decl && x->resolved_decl->kind == DeclKind::Type;
}

// A copy of the array type `t` without the cv of its element, which is the
// array's own too ([basic.type.qualifier]/3) and goes to `cv`. Null when `t`
// spells no array of a concrete element.
NodePtr array_without_cv(const Node& t, unsigned& cv, SymbolTable& st, const Scope* scope) {
    cv = 0;
    const Node* array = &t;
    for (int hop = 0; array && array->kind != NodeKind::ArrayType; ++hop) {
        cv |= top_cv_quals(*array);
        const Node* next = peel_type_alias_chain(ast_helpers::peel_cv(array), st, scope,
                                                 st.instance_registry());
        if (!next || next == array || hop > 16) return nullptr;
        array = next;
    }
    if (!array) return nullptr;
    NodePtr out = deep_copy(*array);
    NodePtr* at = &out;
    while (*at && ((*at)->kind == NodeKind::ArrayType || (*at)->kind == NodeKind::QualifiedType)
           && !(*at)->children.empty()) {
        if ((*at)->kind == NodeKind::ArrayType) {
            at = &(*at)->children[0];
            continue;
        }
        cv |= top_cv_quals(**at);
        NodePtr inner = std::move((*at)->children[0]);
        *at = std::move(inner);
    }
    return *at && is_concrete_referent(**at) ? std::move(out) : nullptr;
}

// #1223 — does the source class `cls_scope` declare a NON-explicit
// conversion function that YIELDS `target` ([over.match.copy]/1.2,
// [over.match.conv]/1: one returning "reference to cv X" yields X)?
// Asked BY NAME, and every name is spelled by the ONE conversion-name
// speller `spell_conversion_target` (ast.cpp), the same one
// `scope_builder` files the key under. This used to be a hand-rolled
// `conversion_op_name` that answered `{}` for every target but a bare
// NameRef / BuiltinType (a TemplateId, a pointer target was never
// probed), and it found `operator W&` only because that function used
// to FILE under `operator W` — the key collision #1223 removed. Now
// that the key carries the declarator, the reference / const forms that
// yield the same `target` are probed explicitly. The `const ` prefix is
// not tried on a POINTER target: `const char*` names a different
// pointer type, not a const-qualified `char*`.
bool class_converts_to_by_name(const Scope& cls_scope, const Node& target,
                               SymbolTable& st) {
    std::string spelled;
    if (!spell_conversion_target(target, spelled)) return false;
    static const char* const kForms[][2] = {
        {"", ""}, {"", "&"}, {"", "&&"},
        {"const ", ""}, {"const ", "&"}, {"const ", "&&"},
    };
    for (const auto& form : kForms) {
        if (form[0][0] && target.kind == NodeKind::PointerType) continue;
        std::string name = "operator ";
        name += form[0];
        name += spelled;
        name += form[1];
        if (const auto* hit = cls_scope.find_direct(st.intern(name))) {
            for (const Declaration* d : *hit) {
                if (d->kind != DeclKind::Function) continue;
                if (d->is_explicit) continue;
                return true;
            }
        }
    }
    return false;
}

// The type a `decltype(e)` type-specifier denotes ([dcl.type.decltype]/1), when
// the authority answers with a value; null otherwise and for any other type.
NodePtr type_a_decltype_denotes(const Node& t, SymbolTable& st, const Scope* scope) {
    if (t.kind != NodeKind::DecltypeExpr || t.is_dependent) return nullptr;
    NodePtr r = infer_decltype_type(t, st, scope);
    if (!r || r->kind == NodeKind::DecltypeExpr || decltype_answer_not_yet_a_value(t, r.get()))
        return nullptr;
    return r;
}

namespace {

// Is a parameter type a REFERENCE once its aliases are read — `XRR` with
// `using XRR = X&&`, `const LR` over `using LR = B&` (a cv applied to a
// reference through an alias is dropped, [dcl.ref]/1) — and is it an
// rvalue reference after [dcl.ref]/6 collapsing (`using R2 = LR&&` is an
// lvalue reference)? Hops only what `alias_target_type` reads, a cv
// wrapper and a reference's referent; anything else ends the walk, and a
// type that never reaches a ReferenceType answers "not a reference".
struct AliasedRefShape {
    bool is_ref = false;
    bool is_rvalue = false;
};
AliasedRefShape aliased_reference_shape(const Node& t, SymbolTable& st,
                                        const Scope* scope) {
    AliasedRefShape s;
    bool all_rvalue = true;
    const Node* cur = &t;
    for (int hop = 0; cur && hop < 16; ++hop) {
        if (cur->kind == NodeKind::QualifiedType) {
            cur = cur->children.empty() ? nullptr : cur->children[0].get();
            continue;
        }
        if (cur->kind == NodeKind::ReferenceType) {
            s.is_ref = true;
            all_rvalue = all_rvalue && cur->punct_id == PunctuatorId::LogicalAnd;
            cur = cur->children.empty() ? nullptr : cur->children[0].get();
            continue;
        }
        if (const Node* const meant = type_behind_alias_template(*cur, st)) {   // `Id<X&>`
            cur = meant;
            continue;
        }
        if (cur->kind != NodeKind::NameRef && cur->kind != NodeKind::QualifiedName) {
            break;
        }
        const Node* next = alias_target_type(*cur, st, scope);
        if (!next || next == cur) break;
        cur = next;
    }
    s.is_rvalue = s.is_ref && all_rvalue;
    return s;
}

}  // namespace

// `OR&&` and `const OR` with `using OR = O&` are `O&` ([dcl.ref]/1, /6): the type of a
// reference to an alias of a reference, or of such an alias with a cv, or null when `t` is none.
NodePtr collapsed_reference(const Node& t, SymbolTable& st, const Scope* scope) {
    const bool cv = t.kind == NodeKind::QualifiedType;
    if ((!cv && t.kind != NodeKind::ReferenceType) || t.children.empty() || !t.children[0]) return nullptr;
    const Node* cur = ast_helpers::peel_cv(t.children[0].get());
    // `const ref_t<T>&` with `template <class T> using ref_t = typename X<T>::type;`.
    if (cur && cur->kind == NodeKind::TemplateId && !cur->children.empty() && cur->children[0]) {
        const Node& head = *cur->children[0];
        const Declaration* const alias = head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back()
            ? head.children.back()->resolved_decl : head.resolved_decl;
        NodePtr named = alias && alias->kind == DeclKind::TypeAlias ? collapsed_reference_argument(t, st, scope) : nullptr;
        return named && named->kind == NodeKind::ReferenceType ? std::move(named) : nullptr;
    }
    const auto names_alias = [](const Node& n) {
        const Declaration* d = n.resolved_decl;
        if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children.back())
            d = n.children.back()->resolved_decl;
        return (n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName)
            && !(d && d->ast_node
                 && (d->ast_node->kind == NodeKind::ClassDecl || d->ast_node->kind == NodeKind::EnumDecl));
    };
    if (!cur || !names_alias(*cur) || !aliased_reference_shape(*cur, st, scope).is_ref) return nullptr;
    bool rvalue = cv || t.punct_id == PunctuatorId::LogicalAnd;
    for (int hop = 0; cur && hop < 16; ++hop) {
        cur = ast_helpers::peel_cv(cur);
        const Node* next = cur->kind == NodeKind::ReferenceType
            ? (cur->children.empty() ? nullptr : cur->children[0].get())
            : cur->kind == NodeKind::TemplateId ? type_behind_alias_template(*cur, st) : alias_target_type(*cur, st, scope);
        if (cur->kind == NodeKind::ReferenceType) {
            rvalue = rvalue && cur->punct_id == PunctuatorId::LogicalAnd;
            if (!next || aliased_reference_shape(*next, st, scope).is_ref) { cur = next; continue; }
            auto out = std::make_unique<Node>();
            out->kind = NodeKind::ReferenceType;
            out->punct_id = rvalue ? PunctuatorId::LogicalAnd : PunctuatorId::Amp;
            out->start_loc = t.start_loc;
            out->end_loc = t.end_loc;
            out->children.push_back(deep_copy(*next));
            return out;
        }
        if (next == cur) return nullptr;
        cur = next;
    }
    return nullptr;
}

NodePtr add_cv_wrappers(NodePtr out, unsigned q) {
    for (unsigned bit : {kCvVolatile, kCvConst}) {
        if ((q & bit) == 0) continue;
        auto w = std::make_unique<Node>();
        w->kind = NodeKind::QualifiedType;
        w->keyword_id =
            bit == kCvConst ? KeywordId::Const : KeywordId::Volatile;
        w->start_loc = out->start_loc;
        w->end_loc = out->end_loc;
        w->children.push_back(std::move(out));
        out = std::move(w);
    }
    return out;
}

// #3147 / #3146 — the ARGUMENT's cv as a reference binding must read it
// ([dcl.init.ref]/5), when part of it lives inside an alias: `CI` with
// `using CI = const int;`, `const VI` with `using VI = volatile int;`
// (cv-qualifiers on an alias combine with the alias's own, [dcl.type.cv]
// /1), `CR` with `using CR = const B&;`. `top_cv_quals` reads only the
// qualifiers written on the node itself, so the reference branch handed
// `refbind::ref_binding` a cv of 0 (or the outer level's alone) and
// `int&` bound a `const int` lvalue. Walks the cv wrappers and the alias
// hops `alias_target_type` reads, through at most one reference (whose
// own cv is dropped, [dcl.ref]/1 — the referent's is what counts), and
// answers the concrete type the chain ends at wrapped in EVERY qualifier
// met on the way. Null — the caller keeps the written node — when no
// alias was crossed, when the walk found no qualifier the written node
// lacks, or when the end of the chain is not a concrete referent (a
// dependent `const T` keeps the historical answer). The PARAMETER's
// referent is read the same way (`CS&` with `using CS = const S;` is
// `const S&`), so the two sides of the binding are compared alike; there
// a reference in the chain declines (`R&&` over `using R = int&` is a
// collapsed `int&`, not an rvalue reference).
NodePtr alias_cv_exposed_type(const Node& arg_type, SymbolTable& st,
                              const Scope* scope, bool through_reference) {
    unsigned q = 0;
    bool saw_alias = false;
    bool saw_ref = false;
    const Node* cur = &arg_type;
    for (int hop = 0; cur && hop < 16; ++hop) {
        if (cur->kind == NodeKind::QualifiedType && !cur->children.empty()
            && cur->children[0]
            && (cur->keyword_id == KeywordId::Const
                || cur->keyword_id == KeywordId::Volatile)) {
            q |= cur->keyword_id == KeywordId::Const ? kCvConst
                                                     : kCvVolatile;
            cur = cur->children[0].get();
            continue;
        }
        if (cur->kind == NodeKind::ReferenceType) {
            if (!through_reference || saw_ref || cur->children.empty()
                || !cur->children[0]) {
                return nullptr;
            }
            saw_ref = true;
            q = 0;
            cur = cur->children[0].get();
            continue;
        }
        if (cur->kind != NodeKind::NameRef
            && cur->kind != NodeKind::QualifiedName) {
            break;
        }
        const Node* next = alias_target_type(*cur, st, scope);
        if (!next || next == cur) break;
        saw_alias = true;
        cur = next;
    }
    if (!cur || !saw_alias) return nullptr;
    if ((q & ~top_cv_quals(arg_type)) == 0) return nullptr;
    if (!is_concrete_referent(*cur)) return nullptr;
    return add_cv_wrappers(deep_copy(*cur), q);
}

NodePtr reference_to(NodePtr referent, PunctuatorId form, const Node& at) {
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::ReferenceType;
    out->punct_id = form;
    out->start_loc = at.start_loc;
    out->end_loc = at.end_loc;
    out->children.push_back(std::move(referent));
    return out;
}

// `const S&` for a parameter `CS&`; null as above.
NodePtr alias_cv_exposed_reference(const Node& p, SymbolTable& st, const Scope* scope) {
    NodePtr referent = alias_cv_exposed_type(*p.children[0], st, scope, false);
    return referent ? reference_to(std::move(referent), p.punct_id, p) : nullptr;
}

// [expr.type]/2 — "If a prvalue initially has the type cv T, where T is
// a cv-unqualified non-class, non-array type, the type of the
// expression is adjusted to T prior to any further analysis." The
// unqualified type `t` stands for when it is such a prvalue's type
// (`const int` from `const int f();`, `static_cast<const int>(3)`,
// `CI(3)` with `using CI = const int;`, a `const E` of an enumeration):
// the cv wrappers, the aliases and the `decltype`s are peeled, and the end is
// a builtin, pointer, pointer-to-member or enumeration type. Null for
// anything else — no cv met, a class (whose prvalue keeps its cv), an
// array, or an end that is not concrete.
NodePtr prvalue_cv_adjusted_type(const Node& t, SymbolTable& st,
                                 const Scope* scope) {
    bool saw_cv = false;
    bool is_enum = false;
    const Node* cur = &t;
    NodePtr denoted;   // by the last `decltype(e)` met
    for (int hop = 0; cur && hop < 16; ++hop) {
        if (cur->kind == NodeKind::DecltypeExpr) {
            NodePtr type = infer_decltype_type(*cur, st, scope, st.instance_registry());
            if (!type || type->kind == NodeKind::DecltypeExpr) return nullptr;
            denoted = std::move(type);
            cur = denoted.get();
            continue;
        }
        if (cur->kind == NodeKind::QualifiedType && !cur->children.empty()
            && cur->children[0]
            && (cur->keyword_id == KeywordId::Const
                || cur->keyword_id == KeywordId::Volatile)) {
            saw_cv = true;
            cur = cur->children[0].get();
            continue;
        }
        if (cur->kind != NodeKind::NameRef
            && cur->kind != NodeKind::QualifiedName) {
            break;
        }
        const Declaration* d = cur->resolved_decl;
        if (!d && cur->kind == NodeKind::QualifiedName
            && !cur->children.empty() && cur->children.back()) {
            d = cur->children.back()->resolved_decl;
        }
        if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
            is_enum = true;   // non-class: keep its name
            break;
        }
        const Node* next = alias_target_type(*cur, st, scope);
        if (!next || next == cur) return nullptr;
        cur = next;
    }
    if (!cur || !saw_cv) return nullptr;
    if (!is_enum && cur->kind != NodeKind::BuiltinType
        && cur->kind != NodeKind::PointerType
        && cur->kind != NodeKind::MemberPointerType) {
        return nullptr;
    }
    return deep_copy(*cur);
}

namespace {

// [conv.qual] for a pointer whose pointee is a pointer itself, or an array of
// pointers: only a type that differs in cv alone is reached, a level gains cv
// where every level above it is `const`. Fewer added qualifiers rank better
// ([over.ics.rank]/3.2.5). No value for a pointer to anything else and where
// the two types cannot be compared.
std::optional<int> nested_pointer_rank(const Node& from, const Node& to, SymbolTable& st,
                                       const Scope* scope, const Scope* param_scope) {
    if (!param_scope) param_scope = scope;
    if (tree_has_dependent_name_ref(from) || tree_has_dependent_name_ref(to)) return std::nullopt;
    const auto bare = [&](const Node* t, const Scope* at, unsigned& cv) -> const Node* {
        cv = 0;
        for (int hop = 0; t && hop < 16; ++hop) {
            cv |= top_cv_quals(*t);
            const Node* next = peel_type_alias_chain(ast_helpers::peel_cv(t), st, at,
                                                     st.instance_registry());
            if (!next || next == t) return next;
            t = next;
        }
        return t;
    };
    const auto extent = [&](const Node& array) {
        return array.children.size() > 1 && array.children[1]
            ? semantics::nttp_value(*array.children[1], st.target_info()) : std::nullopt;
    };
    const auto compound = [](const Node& t) {
        return t.kind == NodeKind::PointerType || t.kind == NodeKind::MemberPointerType
            || t.kind == NodeKind::ArrayType;
    };
    const Node* a = from.children[0].get();
    const Node* p = to.children[0].get();
    bool nested = false, valid = true, const_so_far = true;
    int added = 0;
    const auto undecided = [&]() {
        return nested && !valid ? std::optional<int>(kRankIncompat) : std::nullopt;
    };
    for (int level = 0; level < 16; ++level) {
        unsigned ca = 0, cp = 0;
        a = bare(a, scope, ca);
        p = bare(p, param_scope, cp);
        while (a && p && a->kind == NodeKind::ArrayType && p->kind == NodeKind::ArrayType) {
            const auto na = extent(*a), np = extent(*p);
            if (!na || !np) return undecided();
            if (*na != *np) return kRankIncompat;
            unsigned ea = 0, ep = 0;
            a = bare(a->children[0].get(), scope, ea);
            p = bare(p->children[0].get(), param_scope, ep);
            ca |= ea;
            cp |= ep;
        }
        if (!a || !p) return undecided();
        if ((ca & ~cp) != 0 || (ca != cp && !const_so_far)) valid = false;
        const_so_far = const_so_far && (cp & kCvConst) != 0;
        for (unsigned bit : {kCvConst, kCvVolatile}) added += (cp & ~ca & bit) != 0;
        if (a->kind == p->kind
            && (a->kind == NodeKind::PointerType || a->kind == NodeKind::MemberPointerType)) {
            nested = true;
            if (a->kind == NodeKind::MemberPointerType) {
                if (a->children.size() != 2 || p->children.size() != 2) return undecided();
                const Declaration* const ac =
                    class_instance_for_type(*a->children[1], st, scope, st.instance_registry());
                const Declaration* const pc = class_instance_for_type(
                    *p->children[1], st, param_scope, st.instance_registry());
                if (!ac || !pc) return undecided();
                if (ac != pc)
                    return ac->template_decl_node || pc->template_decl_node
                        ? undecided() : std::optional<int>(kRankIncompat);
            }
            a = a->children[0].get();
            p = p->children[0].get();
            continue;
        }
        const auto known = [](const Node& t) {
            return is_concrete_referent(t)
                && (t.kind != NodeKind::BuiltinType
                    || (t.keyword_id != KeywordId::Auto && t.keyword_id != KeywordId::Decltype));
        };
        if (compound(*a) || compound(*p)) {
            const auto shaped = [&](const Node& t) {
                return compound(t) || t.kind == NodeKind::FunctionType || known(t);
            };
            return shaped(*a) && shaped(*p) ? std::optional<int>(kRankIncompat) : undecided();
        }
        // [conv.fctptr] is for the pointer itself: `int (**)(int) noexcept` is no `int (**)(int)`.
        if (nested && a->kind == NodeKind::FunctionType && p->kind == NodeKind::FunctionType
            && a->is_noexcept != p->is_noexcept) return kRankIncompat;
        if (!nested) return std::nullopt;
        bool same = types_equal_with_identity(*a, *p, st.target_info()) || same_pinned_type(*a, *p)
            || same_canonical_type(*a, *p, st.target_info());
        if (!same) {
            if (!known(*a) || !known(*p)) return undecided();
            if (a->kind == NodeKind::BuiltinType && p->kind == NodeKind::BuiltinType) {
                same = conversion_rank(*a, *p, st, scope, param_scope, /*allow_udc=*/false,
                                       refbind::Category::Unknown) == kRankExact;
                if (!same) return kRankIncompat;
            } else {
                const Declaration* const ac =
                    class_instance_for_type(*a, st, scope, st.instance_registry());
                const Declaration* const pc =
                    class_instance_for_type(*p, st, param_scope, st.instance_registry());
                if (!ac || !pc || ac->template_decl_node || pc->template_decl_node)
                    return undecided();
                if (ac != pc) return kRankIncompat;
            }
        }
        if (!valid) return kRankIncompat;
        return added == 0 ? kRankExact : kRankCvAdjust + std::min(added - 1, 4);
    }
    return std::nullopt;
}

}  // namespace

int conversion_rank(const Node& arg_type, const Node& param_type,
                     SymbolTable& st, const Scope* scope,
                     const Scope* param_scope,
                     bool allow_udc,
                     refbind::Category arg_cat) {
    if (const NodePtr ref = collapsed_reference(param_type, st, param_scope ? param_scope : scope))
        return conversion_rank(arg_type, *ref, st, scope, param_scope, allow_udc, arg_cat);
    const bool arg_is_lvalue = arg_cat == refbind::Category::LValue;
    // #816 — the identity shortcut must not outrank the reference
    // BINDING rule. A named rvalue-reference parameter has DECLARED
    // type `T&&` but is an LVALUE ([expr.prim.id.unqual]/2: "the
    // expression is an lvalue if the entity is ... a variable"), so
    // inside `void mid(T&& u)` the argument `u` in `take(u)` infers
    // as `T&&` and `types_equal` handed the `take(T&&)` candidate
    // kRankExact — beating its `take(const T&)` sibling, which only
    // ever reaches kRankCvAdjust. [dcl.init.ref]/5 says the opposite:
    // an rvalue reference binds only to an rvalue, so the const-lvalue
    // overload is the one that must win. That mis-rank is precisely
    // why `template<class U> void store(U&& u){ vec.push_back(u); }`
    // — a deliberate COPY — silently moved, hollowing out an object
    // the caller still owns.
    //
    // Identical SPELLING is not a legal binding; skip the two identity
    // returns for this pair and let the `p.kind == ReferenceType`
    // branch below decide it ([dcl.init.ref]/5.4.4, through
    // `refbind::ref_binding`). Deliberately narrow: only an argument
    // the caller PROVES an lvalue (`arg_cat == LValue`, computed by the
    // ranking entry points through `arg_category`) takes the detour,
    // and the arg's inferred type equals an `&&` param spelling
    // essentially only for a named rvalue-ref variable — an xvalue
    // argument (`std::move(x)`, `static_cast<T&&>(x)`, a prvalue call)
    // is not an lvalue and keeps its kRankExact. The lvalue-vs-`T&&`
    // pairs that already fell through to the branch below (a plain
    // `int x` against `T&&`) were decided there before this guard
    // existed, so their ranks are unchanged.
    // The same pair with the `&&` spelled through an alias (`using XRR =
    // X&&; f(XRR)`, a named `XRR x` argument): identical spellings again,
    // and again not a binding.
    const bool rvalue_ref_param_vs_lvalue_arg =
        arg_is_lvalue
        && ((param_type.kind == NodeKind::ReferenceType
             && param_type.punct_id == PunctuatorId::LogicalAnd)
            || ((param_type.kind == NodeKind::NameRef
                 || param_type.kind == NodeKind::QualifiedName)
                && aliased_reference_shape(param_type, st,
                       param_scope ? param_scope : scope).is_rvalue));
    if (!rvalue_ref_param_vs_lvalue_arg) {
        // #1454 — structural equality is not type identity when the
        // two spellings pin to different classes (same leaf name, two
        // namespaces).
        if (types_equal_with_identity(arg_type, param_type, st.target_info())) {
            return kRankExact;
        }
        if (same_pinned_type(arg_type, param_type)) return kRankExact;
        // #1385 — one type, two spellings (see `same_canonical_type`).
        if (same_canonical_type(arg_type, param_type, st.target_info())) return kRankExact;
    }
    if (const Node* ra = reduce_structural_alias(arg_type)) {
        return conversion_rank(*ra, param_type, st, scope, param_scope,
                                allow_udc, arg_cat);
    }
    if (const Node* rp = reduce_structural_alias(param_type)) {
        return conversion_rank(arg_type, *rp, st, scope, param_scope,
                                allow_udc, arg_cat);
    }
    if (const NodePtr arr = array_with_element_cv(arg_type, st, scope))
        return conversion_rank(*arr, param_type, st, scope, param_scope, allow_udc, arg_cat);
    if (const NodePtr arr = array_with_element_cv(param_type, st, param_scope ? param_scope : scope))
        return conversion_rank(arg_type, *arr, st, scope, param_scope, allow_udc, arg_cat);
    // H6 (corpus c5rv-b) — a `decltype(e)` type-specifier denotes the
    // type the ONE decltype authority answers ([dcl.type.decltype]/1),
    // and is ranked as that type. No arm read it: `f(decltype(K0))`
    // (and `f(decltype(i0))` with `int i0`) was never viable, and the
    // by-name fallback happened to pick it only while every sibling was
    // non-viable too — so once an enum argument ranked through its
    // promotion, `f(int)` won over the exact-match `f(decltype(K0))`.
    // Only a TOP-LEVEL DecltypeExpr whose answer is a value
    // (`decltype_answer_not_yet_a_value`: a type-dependent operand
    // answers nothing, an early unpinned-call answer declines); the
    // `sizeof` / `nullptr` terminators of `alias_target_type` are
    // reached first by their own arms below and answer the same type.
    {
        if (NodePtr ra = type_a_decltype_denotes(arg_type, st, scope)) {
            return conversion_rank(*ra, param_type, st, scope, param_scope,
                                    allow_udc, arg_cat);
        }
        if (NodePtr rp = type_a_decltype_denotes(param_type, st, param_scope ? param_scope : scope)) {
            return conversion_rank(arg_type, *rp, st, scope, param_scope,
                                    allow_udc, arg_cat);
        }
    }
    // #1443 — ALL top-level cv, `volatile` included and in any nesting
    // (`const volatile D` is `QualifiedType const (QualifiedType
    // volatile D)`): `strip_const` peels one `const` only, so a
    // `volatile` class operand reached no class arm below at all and
    // `g(volatile B&)` / `g(const volatile B&)` were BOTH non-viable
    // for a `const volatile D` — the call stayed unpinned and the
    // by-name rescue took the first, cv-dropping, declaration. The
    // qualification DIRECTION is still the reference branch's
    // [dcl.init.ref]/5 guard, which reads both bits (`top_cv_quals`).
    auto strip_top_cv_all = [](const Node& t) -> const Node& {
        const Node* x = &t;
        while (x->kind == NodeKind::QualifiedType && !x->children.empty()
               && x->children[0]
               && (x->keyword_id == KeywordId::Const
                   || x->keyword_id == KeywordId::Volatile)) {
            x = x->children[0].get();
        }
        return *x;
    };
    const Node& a = strip_top_cv_all(arg_type);
    const Node& p = strip_top_cv_all(param_type);
    if ((&a != &arg_type || &p != &param_type)
        && ((types_equal_with_identity(a, p, st.target_info()))   // #1454
            || same_pinned_type(a, p)
            // #1385 — one type, two spellings (see
            // `same_canonical_type`). The qualification DIRECTION is
            // enforced by the reference branch's [dcl.init.ref]/5
            // guard, which `is_concrete_referent` now answers for a
            // concrete class-template specialisation too.
            || same_canonical_type(a, p, st.target_info()))) {
        return kRankCvAdjust;
    }
    // Side-channel alias peel — runs only when the surface
    // structural comparison didn't accept the pair. Peels one
    // level of `using` / `typedef` on either side and re-enters
    // `conversion_rank` once per peeled side. Depth-guarded so
    // chained aliases (`size_type` → `__detail::alloc_size_type
    // <A>::type` → `A::size_type` → `size_t` → `unsigned long`)
    // unroll without cycles. The peel is intentionally
    // conservative — it only progresses when `alias_target_type`
    // returns a different kind/spelling or the actual target of
    // a pinned alias declaration.
    static thread_local int peel_depth = 0;
    auto progressed = [&st](const Node& before, const Node& after) {
        if (before.kind != after.kind) return true;
        // An alias-to-alias hop can preserve canonical spelling while
        // still exposing a cv/ref wrapper needed by conversion ranking.
        // EEE -> EE -> const E must not stop just because both aliases
        // already spell `const E`. The existing depth guard bounds cycles.
        if (before.resolved_decl && before.resolved_decl->ast_node
            && ast_helpers::alias_target_of(*before.resolved_decl->ast_node)
                   == &after && &before != &after) return true;
        std::string s1, s2;
        spell_tid_canonical(before, s1, st.target_info());
        spell_tid_canonical(after, s2, st.target_info());
        return s1 != s2;
    };
    // At the last level a chain of plain aliases is followed to its end.
    const auto rest_of_chain = [&](const Node* t) {
        for (int hop = 0; peel_depth == 5 && hop < 64; ++hop) {
            const Declaration* d = t->resolved_decl;
            const Node* next = d && !d->is_template && d->ast_node && t->kind == NodeKind::NameRef
                ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (!next) break;
            t = next;
        }
        return t;
    };
    if (peel_depth < 6) {
        if (const Node* peeled_a =
                alias_target_type(arg_type, st, scope)) {
            peeled_a = rest_of_chain(peeled_a);
            if (progressed(arg_type, *peeled_a)) {
                ++peel_depth;
                int r = conversion_rank(*peeled_a, param_type, st, scope,
                                          param_scope, allow_udc, arg_cat);
                --peel_depth;
                if (r != kRankIncompat) return r;
            }
        }
        if (const Node* peeled_p =
                alias_target_type(param_type, st,
                                    param_scope ? param_scope : scope)) {
            peeled_p = rest_of_chain(peeled_p);
            if (progressed(param_type, *peeled_p)) {
                ++peel_depth;
                int r = conversion_rank(arg_type, *peeled_p, st, scope,
                                          param_scope, allow_udc, arg_cat);
                --peel_depth;
                if (r != kRankIncompat) return r;
                // A parameter whose alias names a REFERENCE (`using XRR =
                // X&&`, `using CR = const B&`) is decided by the
                // reference binding alone ([dcl.init.ref]/5), as the
                // written `X&&` is: the arms below compare the two NAMES
                // and read through the alias to its class, reference and
                // all, so the `X&&` that refused the lvalue `X` above
                // came back kRankExact there (`int f(XRR)` beat
                // `f(const X&)` for `X a; f(a)`, and `X& operator=(XRR)`
                // took `b = a`).
                if (aliased_reference_shape(*peeled_p, st,
                        param_scope ? param_scope : scope).is_ref) {
                    return r;
                }
            }
        }
        // Same peel, but fed the cv-STRIPPED node. `alias_target_type`
        // only recognises a bare NameRef / QualifiedName, so a
        // cv-qualified alias (`const S&` parameter over `using S =
        // Str`) reaches the peels above wrapped in a `QualifiedType`
        // and neither of them fires — the candidate then scores
        // kRankIncompat and `x == y` on two `const S&` parameters
        // silently degrades to a bitwise BinaryOp on structs (#267,
        // the `equal_to<string>` shape). The unqualified spellings
        // already worked, which is why only the const-reference form
        // was broken.
        //
        // GATE (the a8bd5e4 lesson): these stripped-side re-ranks
        // compare the peeled node against the OTHER side's full
        // spelling — cv/ref information is asymmetrically lost. That
        // is sound only for proving IDENTITY through an alias
        // (Exact / CvAdjust), never for enabling a conversion: the
        // peel turned `seconds` (NameRef) into `duration<…>`
        // (TemplateId), whose shape-mismatch comparison against
        // `const weekday&` fell into the lenient kRankConversion
        // fallback — and chrono's weekday operator- won the pick for
        // two duration operands (the reverted first landing broke
        // the whole chrono/duration_* std cluster this way). An
        // alias peel may reveal that two spellings name one type; it
        // must not manufacture a conversion path.
        if (&a != &arg_type) {
            if (const Node* peeled_a = alias_target_type(a, st, scope)) {
                if (progressed(a, *peeled_a)) {
                    // Wave d13 residue — against a REFERENCE parameter
                    // the argument's top-level cv is what the binding
                    // decides on ([dcl.init.ref]/5): re-rank the peeled
                    // type WITH it (`const Str` over `using Str = BS`
                    // is `const BS`), or `BS&` scored kRankExact for a
                    // `const BS` lvalue and beat `const BS&`.
                    NodePtr cv_peeled;
                    if (param_type.kind == NodeKind::ReferenceType) {
                        cv_peeled = deep_copy(*peeled_a);
                        std::vector<KeywordId> quals;
                        for (const Node* x = &arg_type; x != &a;
                             x = x->children[0].get()) {
                            quals.push_back(x->keyword_id);
                        }
                        for (auto q = quals.rbegin(); q != quals.rend();
                             ++q) {
                            auto w = std::make_unique<Node>();
                            w->kind = NodeKind::QualifiedType;
                            w->keyword_id = *q;
                            w->start_loc = cv_peeled->start_loc;
                            w->end_loc = cv_peeled->end_loc;
                            w->children.push_back(std::move(cv_peeled));
                            cv_peeled = std::move(w);
                        }
                    }
                    ++peel_depth;
                    int r = conversion_rank(cv_peeled ? *cv_peeled
                                                      : *peeled_a,
                                              param_type, st, scope,
                                              param_scope, allow_udc,
                                              arg_cat);
                    --peel_depth;
                    if (r != kRankIncompat && r < kRankConversion) return r;
                    // #1283 — ONE exception to the gate above, and it
                    // is not a leniency: `strip_const` peeled exactly
                    // the ARGUMENT's TOP-LEVEL const (that is what
                    // `&a != &arg_type` means), and a BY-VALUE
                    // parameter copy-initialises from the argument,
                    // which drops precisely that qualifier
                    // ([dcl.init]/(16.6.2); a prvalue of non-class
                    // type is cv-unqualified, [expr.type]/2). So for
                    // a FUNDAMENTAL peeled type against a non-
                    // reference parameter NOTHING is lost and the
                    // full conversion ladder is legal — the gate's
                    // chrono lesson is about a CLASS shape whose
                    // mismatch falls into the lenient
                    // kRankConversion fallback, and both extra
                    // conditions keep that shape out.
                    //
                    // Without this, `const std::uint8_t k = …;
                    // a[k]` found NO viable `array<T,N>::operator[]
                    // (size_type)` — `unsigned char` → `unsigned
                    // long` is an integral CONVERSION, exactly the
                    // rank the gate refuses — so the SubscriptExpr
                    // was never pinned, `infer_type` answered null
                    // and `auto& v = a[k]` stayed the bare `auto`
                    // anchor, i.e. `(Reference ?)`: the half-type
                    // #1283 is about. cpplet's own
                    // `ChildList::insert / erase_tomb /
                    // refresh_kind` are that shape.
                    if (r != kRankIncompat
                        && peeled_a->kind == NodeKind::BuiltinType
                        && param_type.kind != NodeKind::ReferenceType) {
                        return r;
                    }
                }
            }
        }
        if (&p != &param_type) {
            if (const Node* peeled_p =
                    alias_target_type(p, st,
                                        param_scope ? param_scope : scope)) {
                if (progressed(p, *peeled_p)) {
                    ++peel_depth;
                    int r = conversion_rank(arg_type, *peeled_p, st, scope,
                                              param_scope, allow_udc,
                                              arg_cat);
                    --peel_depth;
                    if (r != kRankIncompat && r < kRankConversion) return r;
                }
            }
        }
        // Alias-template TemplateId peel: `remove_reference_t<int&>`
        // resolves to the alias body `typename
        // remove_reference<int&>::type` after binding the alias's
        // template params. `alias_target_type` only handles plain
        // NameRef / QualifiedName aliases; this branch covers the
        // TemplateId case so `conversion_rank` can compare
        // `remove_reference_t<T>&&` against a concrete `int&&` /
        // `int&` param (the std::move return-type shape).
        // Substituted result is owned locally — pass through as
        // `const Node&` to the recursive call.
        auto try_alias_template_expand =
            [&st](const Node& t) -> NodePtr {
            if (t.kind != NodeKind::TemplateId) return nullptr;
            if (t.children.size() < 2) return nullptr;
            const Node& head = *t.children[0];
            // Accept both `NameRef alias_template` and
            // `QualifiedName ns::alias_template` heads — the
            // resolved_decl pin lives on the leaf NameRef in the
            // QualifiedName case.
            const Declaration* d = nullptr;
            if (head.kind == NodeKind::NameRef) {
                d = head.resolved_decl;
            } else if (head.kind == NodeKind::QualifiedName
                       && !head.children.empty()
                       && head.children.back()) {
                d = head.resolved_decl;
                if (!d) d = head.children.back()->resolved_decl;
            }
            if (!d || !d->ast_node) return nullptr;
            if (d->ast_node->kind != NodeKind::UsingAliasDecl) return nullptr;
            if (!d->template_decl_node) return nullptr;
            const Node& tdecl = *d->template_decl_node;
            if (tdecl.kind != NodeKind::TemplateDecl
                || tdecl.children.size() < 2) return nullptr;
            const Node& ad = *d->ast_node;
            if (ad.children.size() < 2 || !ad.children[1]) return nullptr;
            const Node& aparams = *tdecl.children[0];
            const Node& aargs = *t.children[1];
            if (aparams.kind != NodeKind::TemplateParamList
                || aargs.kind != NodeKind::TemplateArgList) return nullptr;
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            for (std::size_t k = 0; k < aparams.children.size(); ++k) {
                const Node& p = *aparams.children[k];
                const Node* nm_node = nullptr;
                if (p.kind == NodeKind::TemplateTypeParam
                    && !p.children.empty()
                    && p.children[0]->kind == NodeKind::NameRef) {
                    nm_node = p.children[0].get();
                } else if (p.kind == NodeKind::TemplateNonTypeParam
                           && p.children.size() >= 2
                           && p.children[1]->kind == NodeKind::NameRef) {
                    nm_node = p.children[1].get();
                }
                if (!nm_node) continue;
                // A pack alias-param (`size_t... I`) binds ALL
                // remaining args as a pack — scalar zip would map
                // only the first element and leave the body's
                // `I...` unexpanded (unspellable shape, #462).
                if (p.is_pack) {
                    std::vector<const Node*>& elems =
                        pack_mapping[nm_node->text];
                    for (std::size_t j = k; j < aargs.children.size();
                         ++j) {
                        elems.push_back(aargs.children[j].get());
                    }
                    break;
                }
                if (k >= aargs.children.size()) break;
                mapping[nm_node->text] = aargs.children[k].get();
            }
            (void)st;
            SubstitutionResult sr =
                substitute(*ad.children[1], mapping, pack_mapping, st.target_info());
            return (sr.ok && sr.tree) ? std::move(sr.tree) : nullptr;
        };
        // Alias-template TemplateId expansion: if either side is a
        // TemplateId pointing at a `using`-template (e.g.
        // `remove_reference_t<int&>` → body `typename
        // remove_reference<int&>::type`), substitute the body once
        // and recurse. When the recursion can't fully resolve the
        // body either (the underlying class instance like
        // `remove_reference<int&>` may not be materialised — cpplet
        // doesn't yet eagerly instantiate templates referenced
        // only through alias bodies), fall back to a conversion-
        // rank tier rather than kRankIncompat: that keeps the
        // candidate viable so the ref-binding penalty above can
        // drive `std::move`-style xvalue / lvalue overload
        // selection cleanly.
        // After a SUCCESSFUL alias expansion, the recursion's
        // kRankIncompat verdict is trustworthy when BOTH compared
        // shapes are fully concrete (no dependent nodes, every
        // NameRef resolved to a non-TemplateParam) — softening it
        // to kRankConversion kept a previously materialised
        // function-template instance viable for EVERY later call
        // with different pack args, and the specialization
        // tie-break then reused it (#352 pack-instance reuse). The
        // softening remains for unresolvable shapes (`typename
        // C<T>::type` bodies whose class instance isn't
        // materialised).
        // NOTE: deliberately ignores the cached `is_dependent` flag —
        // substituted instance trees inherit it verbatim from the
        // dependent primary (see instantiate_keys.cpp's fully-concrete
        // helper); concreteness is re-derived from live
        // `resolved_decl` pins instead. TID HEADS are exempt from
        // the resolution requirement (an intrinsic rewrite like
        // __make_integer_seq creates fresh, never-re-pinned head
        // NameRefs) — distinctness is judged on the ARG LISTS.
        std::function<bool(const Node&)> concrete_shape =
            [&](const Node& n) -> bool {
            if (n.kind == NodeKind::NameRef) {
                if (!n.resolved_decl) return false;
                if (n.resolved_decl->kind == DeclKind::TemplateParam) {
                    return false;
                }
            }
            // gc — a qualified name pinned as a WHOLE (`q::M ->
            // M@…`, the shape the resolver leaves on a written
            // `q::M` argument and every copy of it) carries its pin
            // on the QualifiedName, never on its leaf NameRef; the
            // leaf is resolved by that pin. Only the qualifier
            // components still need their own. Without this a
            // reduction to a namespace-scope class (`std::monostate`)
            // read as "not concrete" and fell into the softening
            // below, so `f(param_t<q::M>)` outranked `f(Box)`.
            if (n.kind == NodeKind::QualifiedName && n.resolved_decl
                && n.resolved_decl->kind != DeclKind::TemplateParam
                && !n.children.empty() && n.children.back()
                && n.children.back()->kind == NodeKind::NameRef
                && !n.children.back()->resolved_decl) {
                for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
                    if (n.children[i] && !concrete_shape(*n.children[i])) {
                        return false;
                    }
                }
                return true;
            }
            for (const auto& c : n.children) {
                if (c && !concrete_shape(*c)) return false;
            }
            return true;
        };
        auto tid_leaf_text = [](const Node& t) -> std::string_view {
            if (t.kind != NodeKind::TemplateId || t.children.empty()
                || !t.children[0]) return {};
            const Node* h = t.children[0].get();
            if (h->kind == NodeKind::QualifiedName && !h->children.empty()
                && h->children.back()) h = h->children.back().get();
            return h->kind == NodeKind::NameRef ? h->text
                                                : std::string_view{};
        };
        auto tid_args_concrete = [&](const Node& t) -> bool {
            if (t.kind != NodeKind::TemplateId || t.children.size() < 2
                || !t.children[1]) return false;
            for (const auto& c : t.children[1]->children) {
                if (c && !concrete_shape(*c)) return false;
            }
            return true;
        };
        // Same-head concrete template-ids with different (strip-
        // filled) arg spellings are DISTINCT types ([temp.type]) —
        // the incompat verdict is trustworthy, don't soften it.
        auto distinct_concrete_tids = [&](const Node& x,
                                          const Node& y) -> bool {
            const std::string_view hx = tid_leaf_text(x);
            if (hx.empty() || hx != tid_leaf_text(y)) return false;
            if (!tid_args_concrete(x) || !tid_args_concrete(y)) {
                return false;
            }
            std::string sx, sy;
            if (!spell_tid_canonical_arg_strip_filled(x, sx, st.target_info())
                || !spell_tid_canonical_arg_strip_filled(y, sy, st.target_info())) {
                return false;
            }
            return sx != sy;
        };
        // #2172 — an alias-template-id the ONE alias-reduction walker
        // (`try_reduce_alias_template_id`, instantiate.h — the
        // walker keys and lowering already use) reduces to a
        // CONCRETE type is ranked as that type, and its verdict is
        // final, Incompat included. The private one-layer expansion
        // below substitutes the alias body and nothing more, so an
        // alias whose body goes through a class-template
        // specialisation pick (`cond_t<B, nofun<I>, T>` =
        // `typename cond<B, nofun<I>, T>::type`, std's
        // `conditional_t`) left `cond<…>::type` unresolved, the
        // recursion answered Incompat, the softening made EVERY such
        // parameter a kRankConversion — and two overloads differing
        // only through the alias tied, the first declared winning:
        // `funset<long, char, long>::fun(7L)` over
        // `fun(fp_t<S, 0, T0>)` / `fun(fp_t<S, 1, T1>)` picked
        // `fun(nofun<0>)`. Outside a template the
        // `fold_variable_templates` STEP writes the same reduction
        // into the parameter's AST, so the ranker saw `nofun<0>` /
        // `long` and was right; an instance member's signature keeps
        // the substituted alias-template-id, and this is where the
        // two now agree. A null / dependent / non-progressing answer
        // leaves the expansion below exactly as before — and so does a
        // walk through an UNDECIDED specialisation pick (an NTTP
        // argument the evaluate-first pick could not make a value:
        // `cond_t<sm<T>::value, …>` over an `integral_constant`-style
        // base, an `enum { value }` trait, a constexpr call), whose
        // primary answer is a guess, not a verdict
        // (`try_reduce_alias_template_id_decided`, instantiate.h).
        auto reduce_alias_template_id =
            [&](const Node& t) -> NodePtr {
            if (t.kind != NodeKind::TemplateId) return nullptr;
            NodePtr r = try_reduce_alias_template_id_decided(t, st);
            if (!r || !concrete_shape(*r) || !progressed(t, *r)) {
                return nullptr;
            }
            return r;
        };
        if (NodePtr arg_reduced = reduce_alias_template_id(arg_type)) {
            ++peel_depth;
            int r = conversion_rank(*arg_reduced, param_type, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            return r;
        }
        if (NodePtr param_reduced = reduce_alias_template_id(param_type)) {
            ++peel_depth;
            int r = conversion_rank(arg_type, *param_reduced, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            return r;
        }
        // The same reduction under a cv-qualifier (`const
        // remove_reference_t<T>&`'s referent, a `const fp_t<…>`
        // parameter) is fed the cv-STRIPPED node and held to the
        // stripped-side GATE above: it may prove that the two
        // spellings name one type (Exact → kRankCvAdjust, the answer
        // the strip_const identity arm at the top gives), never
        // enable a conversion.
        if (&p != &param_type) {
            if (NodePtr param_reduced = reduce_alias_template_id(p)) {
                ++peel_depth;
                int r = conversion_rank(arg_type, *param_reduced, st, scope,
                                          param_scope, allow_udc,
                                          arg_cat);
                --peel_depth;
                if (r == kRankExact) return kRankCvAdjust;
                if (r != kRankIncompat && r < kRankConversion) return r;
            }
        }
        if (NodePtr arg_expanded = try_alias_template_expand(arg_type)) {
            ++peel_depth;
            int r = conversion_rank(*arg_expanded, param_type, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            if (r != kRankIncompat) return r;
            if (distinct_concrete_tids(*arg_expanded, param_type)) {
                return kRankIncompat;
            }
            return kRankConversion;
        }
        if (NodePtr param_expanded = try_alias_template_expand(param_type)) {
            ++peel_depth;
            int r = conversion_rank(arg_type, *param_expanded, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            if (r != kRankIncompat) return r;
            if (distinct_concrete_tids(arg_type, *param_expanded)) {
                return kRankIncompat;
            }
            return kRankConversion;
        }
    }
    // Different spellings, same type: resolve both names through their
    // scope and compare Declarations. Handles the ADL pattern where the
    // function param-type `Foo` and the caller's arg-type `ns::Foo`
    // refer to the same class.
    if ((a.kind == NodeKind::NameRef || a.kind == NodeKind::QualifiedName)
        && (p.kind == NodeKind::NameRef || p.kind == NodeKind::QualifiedName)) {
        // Augmented class-Decl resolver. The plain `resolve_class_decl`
        // (a) rejects QualifiedNames with a TemplateId component, and
        // (b) returns the first non-Type hit found by ordinary lookup
        // when an inner scope holds a same-named ctor / variable. Two
        // tiered fallbacks handle the CB-81 nested-class shape:
        //
        // (a) QualifiedName head includes a TemplateId
        //     (`outer<int>::iter`): `resolve_qname_member` walks the
        //     TemplateId's canonical instance and looks the leaf up
        //     inside it.
        // (b) NameRef whose ordinary lookup misses the Type
        //     (`iter` from inside `iter`'s own member body): walk
        //     the scope chain manually for Type / TypeAlias hits,
        //     honouring the [class.pre]/3 injected class name.
        const Declaration* da = resolve_class_decl(a, st, scope);
        const Declaration* dp = resolve_class_decl(p, st, param_scope ? param_scope : scope);
        // #1454 — the walk below answers by TEXT, from the CALLER's
        // scope. For a bare `Match` substituted out of
        // `optional<b_logic::Match>` (the argument node was written
        // inside `namespace b_logic`) it answers with whatever `Match`
        // is visible at the CALL SITE: nothing when the only `Match`es
        // live in namespaces, but `::Match` FOR BOTH SIDES the moment a
        // global `Match` exists — so `da == dp` fired and two unrelated
        // classes became ONE type at kRankExact. That is how an
        // already-materialised `commit<a_logic::Match>` swallowed every
        // `commit(b_logic::Match&)` call (the second instance was never
        // requested; silently, when the two layouts agree).
        //
        // The nodes' OWN pins are the resolver's answer, computed in the
        // scope where each name was WRITTEN, so they VETO the walk when
        // they name two different classes. Only a veto — the walk stays
        // in charge otherwise, because the pins legitimately differ for
        // ONE type (a forward declaration beside its definition;
        // reflection's `info`, the shape this arm was written for), and
        // an unpinned side (the CB-81 injected-class-name walk below)
        // vetoes nothing. Two disagreeing pins are therefore not enough
        // on their own: the veto also needs the registry-key speller to
        // PROVE two types (#1394's `provably_different_canonical_type`),
        // so a class reached through two Declarations of the SAME entity
        // keeps its historical kRankExact.
        const Declaration* pin_a = pinned_type_decl(a);
        const Declaration* pin_p = pinned_type_decl(p);
        const bool pins_veto =
            pin_a && pin_p && pin_a->ast_node && pin_p->ast_node
            && pin_a->ast_node != pin_p->ast_node
            && provably_different_canonical_type(a, p, st.target_info());
        // CB-81 fallback: when one side is a `QualifiedName` whose
        // path contains a `TemplateId` component
        // (`outer<int>::iter`), `resolve_class_decl` can't walk it
        // and returns null. `resolve_qname_member` handles the
        // TemplateId head's canonical-instance lookup and reaches
        // the nested-class Decl. Track whether the QualifiedName
        // side resolved via this fallback so we can pair it with
        // an injected-class-name NameRef on the other side without
        // affecting independent NameRef-vs-NameRef comparisons
        // (e.g. reflection's `info` shape where both sides
        // resolve via the normal `resolve_class_decl` path).
        bool da_via_qmember = false;
        bool dp_via_qmember = false;
        if (!da && a.kind == NodeKind::QualifiedName) {
            bool has_tid = false;
            for (const auto& c : a.children) {
                if (c && c->kind == NodeKind::TemplateId) {
                    has_tid = true; break;
                }
            }
            if (has_tid) {
                da = resolve_qname_member(a, st, scope);
                if (da) da_via_qmember = true;
            }
        }
        if (!dp && p.kind == NodeKind::QualifiedName) {
            bool has_tid = false;
            for (const auto& c : p.children) {
                if (c && c->kind == NodeKind::TemplateId) {
                    has_tid = true; break;
                }
            }
            if (has_tid) {
                dp = resolve_qname_member(p, st,
                    param_scope ? param_scope : scope);
                if (dp) dp_via_qmember = true;
            }
        }
        auto inject_lookup = [&](const Node& t,
                                  const Scope* s) -> const Declaration* {
            if (t.kind != NodeKind::NameRef || !s) return nullptr;
            const std::string_view nm = t.text;
            for (const Scope* sc = s; sc; sc = sc->parent) {
                if (sc->kind == ScopeKind::Class
                    && sc->owning_decl
                    && sc->owning_decl->name == nm
                    && sc->owning_decl->kind == DeclKind::Type) {
                    return sc->owning_decl;
                }
            }
            return nullptr;
        };
        // Only apply the injected-class-name NameRef fallback when
        // the OTHER side resolved specifically via the
        // TemplateId-aware `resolve_qname_member` path. CB-81.
        if (!da && a.kind == NodeKind::NameRef && dp_via_qmember) {
            da = inject_lookup(a, scope);
        }
        if (!dp && p.kind == NodeKind::NameRef && da_via_qmember) {
            dp = inject_lookup(p, param_scope ? param_scope : scope);
        }
        if (da && dp && da->ast_node && da->ast_node == dp->ast_node
            && !pins_veto) {                                    // #1454
            // Same canonical class type reached via different spellings
            // (one side is `QualifiedName ns::A`, the other `NameRef A`,
            // or one comes from `resolve_qname_member`'s injected
            // class-name path). When the original arg / param had the
            // same cv-qualifiers, this is an Exact match — the spelling
            // difference is purely a parse-shape artifact, not a type
            // difference. Only charge `kRankCvAdjust` when there's an
            // actual cv-difference between the original arg and param.
            // Without this distinction, `T(A&)` and `T(const A&)` both
            // ranked `kRankCvAdjust` for a `QualifiedName(ns, A)` arg
            // (both reached the `da == dp` path), tied at rank 10, and
            // the picker fell through partial ordering to pick first-
            // viable — making qualified-name calls silently route to
            // the wrong overload. CB-200.
            const bool arg_has_const =
                arg_type.kind == NodeKind::QualifiedType
                && arg_type.keyword_id == KeywordId::Const;
            const bool param_has_const =
                param_type.kind == NodeKind::QualifiedType
                && param_type.keyword_id == KeywordId::Const;
            if (arg_has_const == param_has_const) return kRankExact;
            return kRankCvAdjust;
        }
        // B5 — derived-to-base. Passing a `Derived` value where the
        // param expects `Base` (or any further-base) is a standard
        // conversion. Sub-ranks (private-base, multiple-base
        // ambiguity, virtual bases) are deferred — for our purposes
        // any reachable base is acceptable. The cv tick is
        // [over.ics.rank]/3.2.6 (#1442): `g(B&)` and `g(const B&)` are
        // both derived-to-base for a non-const `D`, and without it they
        // tie and declaration order picks.
        // (`Declaration::bases` has the primary template for `Visits<T>`: what
        // only its specialization derives from, `class_derives` finds.)
        if (da && dp && (is_derived_from(da, dp)
                         || (!da->bases.empty() && class_derives(da, dp, st)))) {
            return kRankConversion + cv_tick_for_referent(arg_type,
                                                           param_type);
        }
        // #2509 review 11 — either side spelled through an ALIAS
        // (`using BA = B; f(const BA&)` from a `D : B`): `resolve_class_
        // decl` answers with the alias's Declaration, which derives from
        // nothing, and the pair read Incompat. The alias-peeling reader
        // (deduce_types.cpp `class_decl_for_type`) names the class itself.
        {
            auto as_class = [&](const Declaration* d, const Node& t,
                                const Scope* s) -> const Declaration* {
                if (d && d->ast_node
                    && d->ast_node->kind == NodeKind::ClassDecl)
                    return d;
                const Declaration* c =
                    class_decl_for_type(t, st, s, st.instance_registry());
                return c && c->ast_node
                               && c->ast_node->kind == NodeKind::ClassDecl
                           ? c : nullptr;
            };
            const Declaration* ca = as_class(da, a, scope);
            const Declaration* cp =
                as_class(dp, p, param_scope ? param_scope : scope);
            if (ca && cp && (ca != da || cp != dp)) {
                if (ca == cp) {
                    const bool arg_has_const =
                        arg_type.kind == NodeKind::QualifiedType
                        && arg_type.keyword_id == KeywordId::Const;
                    const bool param_has_const =
                        param_type.kind == NodeKind::QualifiedType
                        && param_type.keyword_id == KeywordId::Const;
                    return arg_has_const == param_has_const ? kRankExact
                                                            : kRankCvAdjust;
                }
                if (is_derived_from(ca, cp) || (!ca->bases.empty() && class_derives(ca, cp, st)))
                    return kRankConversion + cv_tick_for_referent(arg_type,
                                                                   param_type);
            }
            // A class-template-INSTANCE base spelled through an alias
            // (`using TBI = TB<int>; f(const TBI&)` from `D : TB<int>`):
            // the bases record the primary (CB-211), so the spelled-base
            // reader the TemplateId arms use answers, over the alias's
            // own TemplateId.
            if (ca && dp && dp != cp && p.kind != NodeKind::TemplateId) {
                const Node* pt = peel_type_alias_chain(
                    &p, st, param_scope ? param_scope : scope,
                    st.instance_registry());
                std::unordered_set<const Declaration*> seen;
                if (pt && pt != &p && pt->kind == NodeKind::TemplateId
                    && derives_from_spelled_base(ca, *pt, st, 0, seen))
                    return kRankConversion + cv_tick_for_referent(arg_type,
                                                                   param_type);
            }
        }
        // Derived-to-base where the BASE param type couldn't be
        // resolved: a constructor/destructor named like the class
        // (`~Base` once `Base` is polymorphic) shadows the injected
        // class-name in the param's lookup scope, so `dp` is null.
        // Fall back to matching the param's spelling against the arg
        // class's transitive base names. Narrow by construction —
        // only fires when `da` actually has a base so spelled, so an
        // unrelated `T == T` whose `dp` merely failed to resolve
        // (e.g. `std::meta::info`, no bases) is untouched. CB-167:
        // makes `D{} == D{}` dispatch the inherited `Base::operator==`
        // even when `Base` has a `virtual ~Base()`.
        if (da && !dp && p.kind == NodeKind::NameRef && !da->bases.empty()) {
            std::vector<const Declaration*> stack(da->bases.begin(),
                                                   da->bases.end());
            std::unordered_set<const Declaration*> seen;
            while (!stack.empty()) {
                const Declaration* b = stack.back();
                stack.pop_back();
                if (!b || !seen.insert(b).second) continue;
                if (b->name == p.text) {
                    return kRankConversion
                        + cv_tick_for_referent(arg_type, param_type);
                }
                for (Declaration* bb : b->bases) stack.push_back(bb);
            }
        }
    }
    // Injected class name: inside the primary's body the bare
    // `vector` in `vector& operator=(const vector& x)` denotes
    // `vector<T, Allocator>`. When `try_member_operator` picks
    // among the primary's operator= overloads against a concrete
    // arg `vector<int, allocator<int>>`, we'd compare TemplateId
    // (arg) vs NameRef (param) and miss. Treat the names as
    // matching when both resolve to the same class-template
    // primary. CB-40.
    if ((a.kind == NodeKind::TemplateId && p.kind == NodeKind::NameRef)
        || (a.kind == NodeKind::NameRef && p.kind == NodeKind::TemplateId)) {
        const Node& tid = (a.kind == NodeKind::TemplateId) ? a : p;
        const Node& nref = (a.kind == NodeKind::NameRef) ? a : p;
        if (!tid.children.empty() && tid.children[0]) {
            const Node& tid_head = *tid.children[0];
            if (tid_head.kind == NodeKind::NameRef
                || tid_head.kind == NodeKind::QualifiedName) {
                const Scope* tid_sc =
                    (&tid == &a) ? scope
                                  : (param_scope ? param_scope : scope);
                const Scope* nref_sc =
                    (&nref == &a) ? scope
                                   : (param_scope ? param_scope : scope);
                const Declaration* d_tid = template_id_identity(
                    tid, resolve_class_decl(tid_head, st, tid_sc));
                const Declaration* d_nref =
                    resolve_class_decl(nref, st, nref_sc);
                if (!d_nref && nref.resolved_decl
                    && (nref.resolved_decl->kind == DeclKind::Type
                        || nref.resolved_decl->kind == DeclKind::TypeAlias)) {
                    d_nref = nref.resolved_decl;
                }
                // Injected class name fallback: the bare `vector`
                // inside primary's body resolves to the enclosing
                // class itself. Walk up `nref_sc` looking for a
                // class scope whose owning_decl matches d_tid.
                // A template PARAMETER is never the injected class
                // name — `T` inside `template<class T> class C`
                // names T, not `C`. Without this guard the walk
                // below matched the enclosing class anyway (it only
                // asks "is some enclosing scope d_tid's class?",
                // never "does this name spell it?"), so a concrete
                // member `C& operator+=(T)` scored Exact against
                // ANY `C<X>` argument and out-ranked the member
                // template `operator+=(const C<X>&)` that actually
                // matches it. CB-107 / #108.
                if (!d_nref && d_tid && d_tid->ast_node) {
                    for (const Scope* s = nref_sc; s; s = s->parent) {
                        if (s->kind == ScopeKind::Class
                            && s->owning_decl
                            && s->owning_decl->name == nref.text
                            && s->owning_decl->ast_node
                                == d_tid->ast_node) {
                            d_nref = s->owning_decl;
                            break;
                        }
                    }
                }
                if (d_tid && d_nref && d_tid->ast_node
                    && d_tid->ast_node == d_nref->ast_node) {
                    const bool arg_has_const =
                        (arg_type.kind == NodeKind::QualifiedType
                         && arg_type.keyword_id == KeywordId::Const);
                    const bool param_has_const =
                        (param_type.kind == NodeKind::QualifiedType
                         && param_type.keyword_id == KeywordId::Const);
                    return arg_has_const == param_has_const
                            ? kRankExact : kRankCvAdjust;
                }
            }
        }
    }
    // TemplateId comparison: `ns::Cls<Args>` arg vs `Cls<Args>` param.
    // After param-side substitution the head spellings often differ
    // (qualified on the arg side, unqualified on the param side), but
    // both resolve to the same primary template Declaration and the
    // arg lists structurally match. Without this branch ADL'd templated
    // `operator==(const Cls<T>&, const Cls<T>&)` ranks Incompat against
    // its own deduction site.
    if (a.kind == NodeKind::TemplateId && p.kind == NodeKind::TemplateId
        && a.children.size() >= 2 && p.children.size() >= 2) {
        auto head_decl = [&](const Node& tid, const Scope* sc) -> const Declaration* {
            const Node& head = *tid.children[0];
            if (head.kind != NodeKind::NameRef
                && head.kind != NodeKind::QualifiedName) return nullptr;
            if (const Declaration* d = resolve_class_decl(head, st, sc)) {
                return template_id_identity(tid, d);
            }
            // #794 — `resolve_class_decl` is a NAME lookup from `sc`,
            // so a head whose spelling isn't visible unqualified at
            // that scope resolves to nothing even when the resolver
            // already pinned it. The canonical producer of such a head
            // is `infer_type`'s braced-init-list case (deduce_expressions.cpp): it
            // SYNTHESIZES `initializer_list<E>` with a bare NameRef
            // head and pins it to `std::initializer_list` precisely so
            // consumers don't have to see the name unqualified (#495).
            // Without this fallback the pin was dropped here, the
            // branch bailed, and `f({1,2,3})` against a
            // `std::initializer_list<T>` parameter ranked Incompat —
            // no instance, Placeholder at run time. Deduction itself
            // had already succeeded; only this identity check failed.
            // One-sided: fires only where the lookup found NOTHING, and
            // the arg-list comparison below still has to agree, so a
            // pin can never merge two different specialisations.
            const Declaration* pinned = head.resolved_decl;
            if (!pinned && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back()) {
                pinned = head.children.back()->resolved_decl;
            }
            if (pinned && (pinned->kind == DeclKind::Type
                           || pinned->kind == DeclKind::TypeAlias)) {
                return pinned;
            }
            return nullptr;
        };
        const Declaration* da = head_decl(a, scope);
        const Declaration* dp = head_decl(p, param_scope ? param_scope : scope);
        // Compare two TemplateArgLists allowing one side to be
        // shorter when the primary template has defaults for the
        // missing trailing positions. Substitute primary's
        // earlier params (`allocator<T>` → `allocator<int>` once
        // T=int is bound at position 0) so the filled-in defaults
        // are concrete before structural comparison. Without
        // this, `vector<int>` (user-side, allocator defaulted)
        // mismatches `vector<int, allocator<int>>` (substituted
        // param) and copy-assign / member-call dispatch rejects
        // every candidate whose param carries the fully-spelled
        // form. CB-40.
        //
        // This IS the "identity through default template arguments"
        // criterion #364 asks for (`string_view` →
        // `basic_string_view<char>` vs a parameter spelled
        // `basic_string_view<char, char_traits<char>>`), and every
        // one of its four conditions is load-bearing against SILENT
        // OVER-MERGE — dropping any of them makes two distinct types
        // compare equal and no existing test would notice:
        //   (a) both heads must resolve to the SAME primary, by
        //       pointer identity of the decl (`da->ast_node ==
        //       dp->ast_node` at the call site below), never by name;
        //   (b) the shorter list must be a PREFIX — positions are
        //       compared element-wise, not as a set;
        //   (c) each extra trailing argument must equal the
        //       primary's OWN default for that position AFTER
        //       substituting the earlier bindings, so `char_traits
        //       <CharT>` with CharT=char has to come out as
        //       `char_traits<char>` and a non-default trailing
        //       argument (`View<char, Other>`) can never match;
        //   (d) the comparison is structural (`types_equal`) and
        //       every step that cannot be answered structurally —
        //       no `template_decl_node`, no default at that
        //       position, a substitution that fails — returns
        //       false, i.e. "not identical", never "probably".
        // Behavioural canary for both directions:
        // tests/unit/tree_interp/template_default_arg_identity.in.
        auto args_equal_with_defaults = [&](const Node& la,
                                              const Node& lp,
                                              const Declaration* primary) -> bool {
            if (la.kind != NodeKind::TemplateArgList
                || lp.kind != NodeKind::TemplateArgList) return false;
            // Quick path — already equal structurally.
            if (types_equal_with_identity(la, lp, st.target_info())) return true;
            const Node* tdecl = (primary && primary->template_decl_node)
                ? primary->template_decl_node.get() : nullptr;
            const Node* params_list = nullptr;
            if (tdecl && tdecl->kind == NodeKind::TemplateDecl
                && !tdecl->children.empty()
                && tdecl->children[0]
                && tdecl->children[0]->kind == NodeKind::TemplateParamList) {
                params_list = tdecl->children[0].get();
            }
            if (!params_list) return false;
            // Build the longer-side mapping (primary param name →
            // bound arg) up to the position of the shorter side's
            // entries. For positions where the shorter side has
            // nothing, take primary's default and substitute via
            // the mapping built so far.
            const Node* longer = la.children.size() >= lp.children.size()
                ? &la : &lp;
            const Node* shorter = (longer == &la) ? &lp : &la;
            // `longer` must have at least as many args as primary
            // has params; otherwise no fill makes sense.
            if (longer->children.size() > params_list->children.size()) {
                return false;
            }
            // Build mapping from primary param names to longer's
            // args. Used both for default-fill and for the shorter-
            // side fill below.
            SubstitutionMap mapping;
            std::vector<NodePtr> storage;
            auto bind_param = [&](std::size_t i, const Node* bound) {
                if (i >= params_list->children.size()) return;
                const Node& pp = *params_list->children[i];
                if (pp.kind != NodeKind::TemplateTypeParam
                    && pp.kind != NodeKind::TemplateNonTypeParam) return;
                const std::string_view nm =
                    ast_helpers::template_param_name(pp);
                if (!nm.empty()) mapping[nm] = bound;
            };
            for (std::size_t i = 0; i < longer->children.size(); ++i) {
                bind_param(i, longer->children[i].get());
            }
            // Synthesise the shorter side's "as-if defaults
            // filled" args and compare position-by-position. Each
            // tail default gets substituted with the mapping so
            // `allocator<T>` becomes `allocator<int>` etc.
            const std::size_t cmp_n = longer->children.size();
            for (std::size_t i = 0; i < cmp_n; ++i) {
                const Node* short_arg = i < shorter->children.size()
                    ? shorter->children[i].get() : nullptr;
                const Node* long_arg = longer->children[i].get();
                if (!short_arg) {
                    // Pull primary's default at position i, then
                    // substitute via mapping.
                    if (i >= params_list->children.size()) return false;
                    const Node& pp = *params_list->children[i];
                    const Node* default_node =
                        ast_helpers::template_param_default(pp);
                    if (!default_node) return false;
                    SubstitutionResult sr =
                        substitute(*default_node, mapping, st.target_info());
                    if (!sr.ok || !sr.tree) return false;
                    if (!types_equal_with_identity(*sr.tree, *long_arg, st.target_info())) {
                        storage.push_back(std::move(sr.tree));
                        return false;
                    }
                    storage.push_back(std::move(sr.tree));
                } else {
                    if (!types_equal_with_identity(*short_arg, *long_arg, st.target_info())) return false;
                }
            }
            return true;
        };
        // `kind K = kind_of<I, S>::value`: the argument that is not written has a value to compute.
        const auto equal_with_computed_defaults = [&] {
            const bool a_shorter = a.children[1]->children.size() < p.children[1]->children.size();
            if (!a_shorter && a.children[1]->children.size() == p.children[1]->children.size()) return false;
            NodePtr full = complete_defaulted_template_args(a_shorter ? a : p, st.target_info());
            return full && semantics::evaluate_nttp_args_for_key_in(*full, st)
                && types_equal_with_identity(*full->children[1], *(a_shorter ? p : a).children[1], st.target_info());
        };
        if (da && dp && da->ast_node && da->ast_node == dp->ast_node
            && a.children[1] && p.children[1]
            && (args_equal_with_defaults(*a.children[1], *p.children[1], da) || equal_with_computed_defaults())) {
            // Distinguish exact match from cv-adjust match: if the
            // OUTER types (before strip_const) agree on top-level
            // const-ness, this is an exact match. Otherwise charge
            // the cv-adjust tick so a `const T&` overload doesn't
            // tie with `T&` on a non-const lvalue arg.
            const bool arg_has_const =
                (arg_type.kind == NodeKind::QualifiedType
                 && arg_type.keyword_id == KeywordId::Const);
            const bool param_has_const =
                (param_type.kind == NodeKind::QualifiedType
                 && param_type.keyword_id == KeywordId::Const);
            return arg_has_const == param_has_const ? kRankExact
                                                     : kRankCvAdjust;
        }
    }
    // #1396 — derived-to-base where either side is a class-template
    // specialisation, the case the B5 arm above cannot reach (see
    // `derives_from_spelled_base`). Runs AFTER both TemplateId
    // identity arms so an exact / cv-adjust match is never downgraded
    // to a conversion, and only when at least one side is a TemplateId
    // — a plain NameRef-vs-NameRef pair is B5's, unchanged.
    // [dcl.init.ref]/5 is NOT re-stated here: the reference branch
    // below already rejects a const argument against a non-const
    // referent before it ever asks for this rank, which is precisely
    // what makes `g(const B<int>&)` the only viable candidate for a
    // `const D` once the conversion itself is modelled at all.
    if ((a.kind == NodeKind::TemplateId || p.kind == NodeKind::TemplateId)
        && (a.kind == NodeKind::TemplateId || a.kind == NodeKind::NameRef
            || a.kind == NodeKind::QualifiedName)
        && (p.kind == NodeKind::TemplateId || p.kind == NodeKind::NameRef
            || p.kind == NodeKind::QualifiedName)) {
        const Declaration* da = class_decl_of_type(a, st, scope);
        // `const P& t` with `using P = D;`: an alias derives from nothing, the class behind it does.
        if (!da || !da->ast_node || da->ast_node->kind != NodeKind::ClassDecl)
            if (const Declaration* const cls = class_decl_for_type(a, st, scope, st.instance_registry())) da = cls;
        if (da) {
            std::unordered_set<const Declaration*> seen;
            if (derives_from_spelled_base(da, p, st, 0, seen)) {
                // The same [over.ics.rank]/3.2.6 tick the non-template
                // B5 arm charges (#1442) — the template twin ties the
                // same way without it.
                return kRankConversion + cv_tick_for_referent(arg_type,
                                                               param_type);
            }
        }
    }
    if (a.kind == NodeKind::PointerType && p.kind == NodeKind::PointerType
        && !a.children.empty() && !p.children.empty()) {
        // `T* → void*` per [conv.ptr]/2 is a standard pointer
        // conversion. Ranks at Conversion with a dedicated sub-rank
        // worse than ordinary derived-to-base pointer conversions
        // but better than boolean conversion. Stripping const so a
        // `const T*` arg ranks the same against `void*` (only the
        // pointee identity matters for this sub-rank decision).
        const Node& a_pointee = strip_const(*a.children[0]);
        const Node& p_pointee = strip_const(*p.children[0]);
        if (is_void_builtin(*ast_helpers::peel_cv(&p_pointee))
            && !is_void_builtin(*ast_helpers::peel_cv(&a_pointee))) {
            // [conv.ptr]/2 is about a pointer to an OBJECT type.
            if (names_function_type(a_pointee, st, scope)) return kRankIncompat;
            // #885 — [conv.ptr]/2 converts "pointer to cv T" to
            // "pointer to cv void" with the SAME cv: the stripping above
            // is for the identity test only, and a `const S*` reaching
            // `void*` drops a qualifier, which no standard conversion
            // does ([conv.qual] only ADDS). Read as written; an alias
            // pointee answers 0 bits and keeps the conversion.
            if ((top_cv_quals(*a.children[0]) & ~top_cv_quals(*p.children[0]))
                != 0) {
                return kRankIncompat;
            }
            return kRankConversion + kSubConvPointerToVoid;
        }
        // Function-pointer compare: `R(*)(Args) [noexcept]` requires
        // signature-identical pointee; noexcept asymmetry is the only
        // [conv.fctptr] allowed conversion.
        if (a_pointee.kind == NodeKind::FunctionType
            && p_pointee.kind == NodeKind::FunctionType) {
            // Signature identity includes parameter adjustments.
            if (same_function_signature(a_pointee, p_pointee, st.target_info())) {
                if (a_pointee.is_noexcept == p_pointee.is_noexcept) {
                    return kRankExact;
                }
                // Allowed direction: noexcept arg → non-noexcept param.
                if (a_pointee.is_noexcept && !p_pointee.is_noexcept) {
                    return kRankCvAdjust + kSubCvFnPtrDropNoexcept;
                }
                // Reverse (non-noexcept → noexcept) is not a valid
                // standard conversion per [conv.fctptr]/1.
                return kRankIncompat;
            }
            return kRankIncompat;
        }
        if (const std::optional<int> nested = nested_pointer_rank(a, p, st, scope, param_scope))
            return *nested;
        // [conv.ptr]: object-pointer conversions are limited to
        // cv-qualification adjustment, derived→base, and T*→void*.
        // For BUILTIN pointees, a keyword/modifier mismatch is NOT
        // convertible — `int*` must not rank viable for `long*` by
        // recursing into an int→long numeric conversion (#335).
        // Class pointees keep the recursion (derived→base ranks
        // there); a void pointee falls through so T*→void* keeps
        // whatever handling the recursion has.
        {
            auto strip_cv = [](const Node* x) {
                while (x && x->kind == NodeKind::QualifiedType
                       && !x->children.empty()) {
                    x = x->children[0].get();
                }
                return x;
            };
            const Node* ab = strip_cv(a.children[0].get());
            const Node* pb = strip_cv(p.children[0].get());
            if (ab && pb
                && ab->kind == NodeKind::BuiltinType
                && pb->kind == NodeKind::BuiltinType
                && pb->keyword_id != KeywordId::Void
                && !(ab->keyword_id == pb->keyword_id
                      && builtin_identity_modifiers(ab->keyword_id,
                                                    ab->type_modifiers)
                             == builtin_identity_modifiers(
                                    pb->keyword_id, pb->type_modifiers))) {
                return kRankIncompat;
            }
        }
        // [conv.qual]: a qualification conversion may only ADD
        // cv-qualifiers to the pointee. `const int* → int*` drops
        // one, which is not a conversion at all — but the pointee
        // recursion lands on `conversion_rank`'s symmetric
        // strip_const branch and scores it `kRankCvAdjust`, making
        // the candidate viable and letting it beat correct
        // overloads (#337). Reject the const-removing direction;
        // only for concrete pointees, since a dependent pointee is
        // ranked before substitution.
        {
            const Node& a_pointee = *a.children[0];
            const Node& p_pointee = *p.children[0];
            unsigned ca = 0, cp = 0;
            const NodePtr aa = array_without_cv(a_pointee, ca, st, scope);
            const NodePtr pa = aa ? array_without_cv(p_pointee, cp, st, param_scope ? param_scope : scope) : nullptr;
            if (aa && pa) {
                if ((ca & ~cp) != 0) return kRankIncompat;
                if (same_canonical_type(*aa, *pa, st.target_info())) {
                    return ca == cp ? kRankExact
                         : (cp & ~ca) == (kCvConst | kCvVolatile) ? kRankCvAdjust + 1
                         : kRankCvAdjust;
                }
            }
            if ((top_cv_quals(a_pointee) & ~top_cv_quals(p_pointee)) != 0
                && is_concrete_referent(a_pointee)
                && is_concrete_referent(p_pointee)) {
                return kRankIncompat;
            }
            // #2172 — the ADDING direction is a qualification
            // adjustment, Exact Match rank ([conv.qual],
            // [over.ics.scs]/3), for `volatile` as for `const`. The
            // recursion below reaches the symmetric `strip_const` arm,
            // which peels ONE `const` only, so `int* → volatile int*`
            // / `const volatile int*` fell to the lenient fallback and
            // tied with — or lost to — a boolean conversion (`k(&iv)`
            // picked `k(bool)`). One level only: the pointees must be
            // the same type once their OWN top-level cv is peeled
            // (`int*` → `const int**` keeps the recursion).
            if (is_concrete_referent(a_pointee)
                && is_concrete_referent(p_pointee)) {
                auto strip_top_cv = [](const Node& x) -> const Node& {
                    const Node* y = &x;
                    while (y->kind == NodeKind::QualifiedType
                           && !y->children.empty() && y->children[0]) {
                        y = y->children[0].get();
                    }
                    return *y;
                };
                const Node& au = strip_top_cv(a_pointee);
                const Node& pu = strip_top_cv(p_pointee);
                if ((types_equal_with_identity(au, pu, st.target_info()))
                    || same_pinned_type(au, pu)) {
                    // [over.ics.rank]/3.2.5: of two such adjustments
                    // the one adding a proper subset of the other's
                    // qualifiers is better — `int* → const int*` (or
                    // `volatile int*`) beats `const volatile int*`;
                    // adding one qualifier keeps the historical
                    // kRankCvAdjust exactly.
                    const unsigned added = top_cv_quals(p_pointee)
                                           & ~top_cv_quals(a_pointee);
                    if (added == 0) return kRankExact;
                    return added == (kCvConst | kCvVolatile)
                               ? kRankCvAdjust + 1 : kRankCvAdjust;
                }
            }
        }
        return conversion_rank(*a.children[0], *p.children[0],
                                st, scope, param_scope, /*allow_udc=*/false,
                                refbind::Category::Unknown);   // pointees
    }
    // [conv.mem]: member pointers convert in the opposite direction to
    // object pointers. Preserve the member type; only cv addition and
    // function-pointer noexcept removal may accompany the owner conversion.
    if (a.kind == NodeKind::MemberPointerType && p.kind == NodeKind::MemberPointerType
        && a.children.size() == 2 && p.children.size() == 2) {
        const Node& am = *a.children[0];
        const Node& pm = *p.children[0];
        if ((top_cv_quals(am) & ~top_cv_quals(pm)) != 0) return kRankIncompat;
        const Node* au = ast_helpers::peel_cv(&am);
        const Node* pu = ast_helpers::peel_cv(&pm);
        if (!au || !pu) return kRankIncompat;
        unsigned ca = 0, cp = 0;
        const NodePtr aa = array_without_cv(am, ca, st, scope);
        const NodePtr pa = aa ? array_without_cv(pm, cp, st, param_scope ? param_scope : scope) : nullptr;
        if (aa && pa) {
            if ((ca & ~cp) != 0) return kRankIncompat;
            au = aa.get();
            pu = pa.get();
        }
        const bool same_member = same_canonical_type(*au, *pu, st.target_info());
        const bool fn_conversion = au->kind == NodeKind::FunctionType
            && pu->kind == NodeKind::FunctionType
            && same_function_signature(*au, *pu, st.target_info())
            && au->is_noexcept && !pu->is_noexcept;
        if (!same_member && !fn_conversion
            && nested_pointer_rank(a, p, st, scope, param_scope).value_or(kRankIncompat) == kRankIncompat)
            return kRankIncompat;
        const Declaration* base = class_instance_for_type(*a.children[1], st, scope, st.instance_registry());
        const Declaration* derived = class_instance_for_type(*p.children[1], st,
            param_scope ? param_scope : scope, st.instance_registry());
        if (base && derived && base == derived) return kRankCvAdjust;
        // `&D::f` of a function of a template base names the template, not
        // its specialization.
        const bool derives = base && derived
            && (base->template_decl_node
                    ? is_derived_from(derived, base)
                          && !semantics::base_provably_virtual(derived, base)
                    : one_nonvirtual_base_path(derived, base, st));
        if (derives
            && !base_access_provably_invalid(derived, base, scope))
            return kRankConversion;
        return kRankIncompat;
    }
    // Function-to-pointer decay: bare function arg `f` (typed as
    // `FunctionType`) matches a `PointerType<FunctionType>` param
    // per [conv.func]. Standard ranks this as Exact Match. The pointee
    // may name its function type through an alias (`typedef int
    // Fn(int); Fn* arr[2] = {inc, q};`), which is read as written; a cv
    // applied to it through the alias is ignored ([dcl.fct]/9).
    const Node* p_pointee_fn = nullptr;
    if (a.kind == NodeKind::FunctionType && p.kind == NodeKind::PointerType
        && !p.children.empty() && p.children[0]) {
        p_pointee_fn = p.children[0].get();
        for (int hop = 0; hop < 16 && p_pointee_fn
                 && (p_pointee_fn->kind == NodeKind::NameRef
                     || p_pointee_fn->kind == NodeKind::QualifiedName
                     || p_pointee_fn->kind == NodeKind::QualifiedType);
             ++hop) {
            if (p_pointee_fn->kind == NodeKind::QualifiedType) {
                p_pointee_fn = p_pointee_fn->children.empty()
                    ? nullptr : p_pointee_fn->children[0].get();
                continue;
            }
            const Node* next = alias_target_type(*p_pointee_fn, st,
                                                 param_scope ? param_scope : scope);
            if (!next || next == p_pointee_fn) break;
            p_pointee_fn = next;
        }
    }
    if (p_pointee_fn && p_pointee_fn->kind == NodeKind::FunctionType) {
        const Node& a_fn = a;
        const Node& p_fn = *p_pointee_fn;
        if (same_function_signature(a_fn, p_fn, st.target_info())) {
            if (a_fn.is_noexcept == p_fn.is_noexcept) return kRankExact;
            if (a_fn.is_noexcept && !p_fn.is_noexcept) {
                return kRankCvAdjust + kSubCvFnPtrDropNoexcept;
            }
            return kRankIncompat;
        }
    }
    // `int (&)(int)` binds a function that is `noexcept` ([dcl.init.ref]/4), and that is the identity ([over.ics.ref]/1).
    // A parameter `int f(int)` is a pointer.
    if (a.kind == NodeKind::FunctionType && p.kind == NodeKind::FunctionType && a.is_noexcept && !p.is_noexcept
        && same_function_signature(a, p, st.target_info()))
        return param_type.kind == NodeKind::ReferenceType ? kRankExact : kRankCvAdjust + kSubCvFnPtrDropNoexcept;
    // [conv.func], then [conv.ptr]/2 or [conv.bool]: a function's address is
    // no `void*`, and it converts to `bool` as every pointer does.
    if (a.kind == NodeKind::FunctionType) {
        if (p.kind == NodeKind::PointerType && !p.children.empty() && p.children[0]
            && is_void_builtin(*ast_helpers::peel_cv(p.children[0].get()))) {
            return kRankIncompat;
        }
        // Not a function template's: a target type selects its specialization.
        if (is_bool_builtin(p) && !tree_has_dependent_name_ref(a))
            return kRankConversion + kSubConvBoolean;
    }
    // Array-to-pointer decay: `T[N]` argument matches a `T*` param
    // via the lvalue transformation from [conv.array]. Standard
    // ranks this as Exact Match per [over.ics.scs].
    if (a.kind == NodeKind::ArrayType && p.kind == NodeKind::PointerType
        && !a.children.empty() && !p.children.empty()) {
        Node decayed;
        decayed.kind = NodeKind::PointerType;
        decayed.start_loc = a.start_loc;
        decayed.children.push_back(deep_copy(*a.children[0]));
        const int rank = conversion_rank(decayed, p, st, scope, param_scope, allow_udc,
                                         refbind::Category::Unknown);
        // A reference to the array binds without a conversion, whatever cv it
        // adds ([over.ics.rank]/3.2.1): `const T (&)[N]` before `const T*`.
        return rank >= kRankCvAdjust && rank < kRankPromotion ? rank + kSubCvArrayDecay : rank;
    }
    // ArrayType-vs-ArrayType same-extent comparison with element-cv
    // adjust. Reaches here under a reference-binding parent (`const T
    // (&)[N]` substituted vs `int[5]` arg lvalue): element types
    // differ only by a `const` on the param side. Recurse into element
    // types so the cv-adjust is charged uniformly with non-array
    // ref-binding (`const T&` from `T` lvalue). Both sides must have
    // the same extent (or one be incomplete) per [conv.qual]/3.
    if (a.kind == NodeKind::ArrayType && p.kind == NodeKind::ArrayType
        && !a.children.empty() && !p.children.empty()) {
        const bool a_has_size = a.children.size() >= 2;
        const bool p_has_size = p.children.size() >= 2;
        if (a_has_size && p_has_size) {
            const Node& a_sz = *a.children[1];
            const Node& p_sz = *p.children[1];
            if (a_sz.kind == NodeKind::IntegerLit
                && p_sz.kind == NodeKind::IntegerLit
                && a_sz.int_value != p_sz.int_value) {
                return kRankIncompat;
            }
        }
        return conversion_rank(*a.children[0], *p.children[0],
                                st, scope, param_scope, /*allow_udc=*/false,
                                refbind::Category::Unknown);   // pointees
    }
    // `nullptr` → `T*` / `T (C::*)` per [conv.ptr]/1 and [conv.mem]/1
    // is a standard conversion. `infer_type` synthesises the
    // `BuiltinType(Nullptr)` sentinel for NullPtrLit args; match
    // that here and rank at Conversion's best sub-band — null
    // pointer constants are intentionally cheap so `f(T*)` wins
    // over `f(int)` etc. on `f(nullptr)` calls.
    if (a.kind == NodeKind::BuiltinType
        && a.keyword_id == KeywordId::Nullptr
        && (p.kind == NodeKind::PointerType
             || p.kind == NodeKind::MemberPointerType)) {
        return kRankConversion;
    }
    // Only pointer / member-pointer to bool has the boolean-conversion
    // penalty. Arithmetic-to-bool ties other arithmetic conversions.
    // #3114 — an ARRAY argument reaches `bool` the same way, through its
    // [conv.array] decay ([conv.bool]: one standard conversion sequence,
    // an lvalue transformation then the boolean conversion), so
    // `o7(static_cast<A&&>(a))` for a forwarded literal takes `o7(bool)`
    // over `o7(std::string)`, as `o7("ab")` does.
    if (is_bool_builtin(p)
        && (a.kind == NodeKind::PointerType
             || a.kind == NodeKind::MemberPointerType
             || a.kind == NodeKind::ArrayType)) {
        return kRankConversion + kSubConvBoolean;
    }
    if (p.kind == NodeKind::ReferenceType && !p.children.empty()) {
        // Reference binding: [dcl.init.ref]/5 is ONE predicate,
        // `refbind::ref_binding` (semantics/ref_binding.h), and this arm
        // only maps its verdict onto the rank ladder:
        //   * Direct / ViaTemporary — the referent conversion's rank;
        //   * NotViable — rejected (refbind S3: no forbidden binding
        //     stays viable at a finite penalty any more);
        //   * Unknown — the historical answer, verbatim (where the old
        //     rule distrusted the binding, `kSubRefBindInvalid` on it).
        // The arg type is passed UN-stripped: top-level const on the
        // argument is meaningful when binding a reference — including a
        // const an alias hides, on either side (#3147 / #3146,
        // `alias_cv_exposed_type`).
        //
        // A PRVALUE of non-class, non-array type has no cv at all
        // ([expr.type]/2): `pr(mki())` with `const int mki();` (or `CI
        // mki();`, `using CI = const int;`), `pr(static_cast<CI>(3))`
        // and `pr(CI(3))` bind `pr(int&&)` over `pr(const int&)`, as
        // `pr(3)` does (`prvalue_cv_adjusted_type`).
        NodePtr exposed =
            arg_cat == refbind::Category::PRValue
                ? prvalue_cv_adjusted_type(arg_type, st, scope)
                : nullptr;
        if (!exposed) exposed = alias_cv_exposed_type(arg_type, st, scope, true);
        const Node& bind_arg = exposed ? *exposed : arg_type;
        const NodePtr exposed_p =
            alias_cv_exposed_reference(p, st, param_scope ? param_scope : scope);
        const refbind::Result bound = refbind::ref_binding(
            bind_arg, top_cv_quals(bind_arg),
            arg_cat, exposed_p ? *exposed_p : p, st, scope, param_scope,
            allow_udc);
        switch (bound.verdict) {
        case refbind::Verdict::Direct:
        case refbind::Verdict::ViaTemporary:
        case refbind::Verdict::Unknown:
            return bound.rank;
        case refbind::Verdict::NotViable:
            break;
        }
        return kRankIncompat;
    }
    // Peel a single ReferenceType wrapper off the arg side too. With M4
    // structured-binding reference semantics, a `auto& [a, b] = arr;`
    // binding's `a` carries `ReferenceType(T)`; matching it against a
    // by-value param `f(T)` requires the implicit lvalue-to-rvalue
    // adjustment that this peel models. Mirrors the param-side peel
    // above; cv-tracking sub-ranks are deferred.
    if (a.kind == NodeKind::ReferenceType && !a.children.empty()) {
        // `param_type` is not a reference here (the arm above returned): the
        // category chooses the conversion function only.
        return conversion_rank(*a.children[0], param_type,
                                st, scope, param_scope, allow_udc, arg_cat);
    }
    // H6 (#2123 #1739) — an argument of UNSCOPED enumeration type
    // against a non-enumeration parameter: [conv.prom]/3-4 + [conv.integral]
    // / [conv.fpint] / [conv.bool]. The enum converts exactly as its
    // underlying type does, with the identity step read as a PROMOTION:
    //  * no fixed underlying type — `enum_promotion_type` answers the
    //    first of int / unsigned / long holding every value of the
    //    range, which IS the [conv.prom]/3 promoted type (not the
    //    storage type, #2314): to it a promotion, to any other
    //    arithmetic type what that type's own conversion is;
    //  * a fixed underlying type U (/4) — to U a promotion, to U's own
    //    promoted type (`unsigned char` → `int`) a promotion one tick
    //    worse ([over.ics.rank]/4.2: the conversion to U is better),
    //    otherwise U's conversion.
    // Before this no arm read an enum argument at an arithmetic
    // parameter at all: `F(c)` with `F(int)` / `F(...)` took the
    // ellipsis, and `f(UC)` with `f(int)` / `f(long)` had no viable
    // candidate. A SCOPED enum has no implicit conversion ([conv.prom]
    // names unscoped ones only) and keeps the arms below. Only a
    // STANDARD conversion of U is taken (the user-defined leg stays the
    // enum's own, below), and an enum whose values do not fold has no
    // answer (no guessed `int`). The enum is read through cv and
    // aliases by the same reader the operator candidates use.
    if (const Declaration* ed = enum_decl_of_type_node(&a, false, st, scope);
        ed && ed->ast_node && ed->ast_node->kind == NodeKind::EnumDecl
        && ed->ast_node->keyword_id != KeywordId::Class
        && ed->ast_node->keyword_id != KeywordId::Struct
        && !enum_decl_of_type_node(&p, false, st,
                                   param_scope ? param_scope : scope)) {
        NodePtr storage;
        const Node* u = semantics::enum_promotion_type(*ed->ast_node, storage, st.target_info());
        if (u) {
            const bool fixed =
                ast_helpers::enum_decl_parts(*ed->ast_node).base != nullptr;
            const Scope* u_scope = ed->owning_scope ? ed->owning_scope : scope;
            const int r = conversion_rank(*u, param_type, st, u_scope,
                                          param_scope, /*allow_udc=*/false,
                                          refbind::Category::Unknown);
            if (r != kRankIncompat && r < kRankUserConversion) {
                if (r < kRankPromotion) return kRankPromotion;
                if (r < kRankConversion) {
                    return fixed ? kRankPromotion + 1 : r;
                }
                return r;
            }
        }
    }
    if (is_numeric_builtin(a) && is_numeric_builtin(p)) {
        if (is_integral_promotion(a, p, st.target_info()) || is_floating_promotion(a, p)) {
            return kRankPromotion;
        }
        // [over.ics.rank]: int -> long, unsigned long, double and bool
        // are all Conversion rank. Their destination widths, signs or
        // numeric families do not order otherwise indistinguishable ICSs
        // -- except a FLOATING argument's (/4.3): to the floating type of
        // its own conversion rank is better than to any other arithmetic
        // type. (/4.3.2's subrank leg never decides on a described
        // target: no format has three floating types.)
        const target::TargetInfo& ti = st.target_info();
        if (const std::optional<target::FloatKind> fa =
                semantics::float_kind_of(a, ti)) {
            const std::optional<target::FloatKind> fp =
                semantics::float_kind_of(p, ti);
            if (!fp || !semantics::equal_floating_conversion_rank(*fa, *fp, ti)) {
                return kRankConversion + kSubConvFloatingOtherRank;
            }
        }
        return kRankConversion;
    }
    // User-defined conversion. Suppressed when we're already inside
    // a UDC computation (no chains of user conversions allowed —
    // standard conversion + UDC + standard conversion is fine, but
    // UDC + UDC is not).
    if (allow_udc) {
        if (arg_cat != refbind::Category::Unknown) {
            const Declaration* from = refbind::class_of(a, st, scope);
            const Declaration* to = refbind::class_of(p, st,
                param_scope ? param_scope : scope);
            return user_conversion_exists(a, from, p, to, st, scope,
                arg_cat == refbind::Category::LValue,
                (top_cv_quals(arg_type) & kCvConst) != 0, false, false,
                nullptr, /*ranking=*/true) ? kRankUserConversion : kRankIncompat;
        }
        int udc = user_defined_conversion(a, p, st, scope);
        // Retry from the PARAMETER's own scope. A parameter typed with
        // a class nested in the candidate's class (`const_iterator`
        // inside `forward_list<T>`) is spelled there, not at the call
        // site, so the call-site lookup above cannot see it and the
        // converting constructor is missed. Concrete candidates reach
        // this with the two scopes already coinciding; template
        // candidates do not. #516.
        if (udc == kRankIncompat && param_scope && param_scope != scope) {
            udc = user_defined_conversion(a, p, st, param_scope);
        }
        if (udc != kRankIncompat) return udc;
    }
    return kRankIncompat;
}

// #1818 — a BY-VALUE parameter is copy-initialised from the argument:
// the lvalue-to-rvalue conversion drops the argument's top-level cv
// ([conv.lval]/1 for a non-class type; for a class, [over.best.ics]/6:
// "any difference in top-level cv-qualification is subsumed by the
// initialization itself and does not constitute a conversion"), and the
// parameter's own top-level cv is not part of the function type
// ([dcl.fct]/5). `conversion_rank`'s symmetric cv-strip arm charged the
// pair kRankCvAdjust, so `f(X)` lost to `template<class C> f(C&)`
// (`C = const X`, Exact) for a `const X` lvalue. Called at the TOP of an
// argument's ranking only — the reference and pointer arms recurse with
// referents, where the cv difference IS the question. Only when the
// parameter is PROVABLY not a reference (`type_provably_non_reference`:
// a dependent spelling or an alias to `E&` answers false and keeps the
// historical path), and never through an array (cv on an array is the
// element's, and the decayed pointer keeps it).
//
// The argument keeps its cv where the parameter is of a class and the argument is not of it nor of one
// derived from it: a conversion function is called for that object, and a
// constructor of the parameter's class binds a reference to it (`D(T&)` with `T` = `const short`).
void by_value_param_views(const Node*& arg, const Node*& param, SymbolTable& st,
                          const Scope* scope, const Scope* param_scope) {
    if (!value_category::type_provably_non_reference(param)) return;
    auto peel_cv = [](const Node* x) {
        while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()
               && x->children[0]
               && (x->keyword_id == KeywordId::Const
                   || x->keyword_id == KeywordId::Volatile)) {
            x = x->children[0].get();
        }
        return x;
    };
    // `using A = const E;`: the cv is behind the alias.
    auto peel_aliased_cv = [&](const Node* x) {
        const Node* const own = peel_cv(x);
        const Node* t = own;
        for (int hop = 0; t && hop < 64; ++hop) {
            const Declaration* d = t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName
                ? t->resolved_decl : nullptr;
            const Node* next = d && !d->is_template && !d->is_dependent && d->ast_node
                ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (!next) break;
            t = peel_cv(next);
            if (t != next) return t;
        }
        return own;
    };
    const Node* a = arg;
    if (a->kind == NodeKind::ReferenceType && !a->children.empty()
        && a->children[0]) {
        a = a->children[0].get();
    }
    const Node* a2 = peel_aliased_cv(a);
    const Node* p2 = peel_aliased_cv(param);
    if (!a2 || !p2 || a2->kind == NodeKind::ArrayType
        || p2->kind == NodeKind::ArrayType
        || a2->kind == NodeKind::FunctionType) {
        return;
    }
    param = p2;
    const auto class_at = [&](const Node& t, const Scope* at) -> const Declaration* {
        const Declaration* const d = refbind::class_of(t, st, at);
        return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl ? d : nullptr;
    };
    const Declaration* const from = a2 == a ? nullptr : class_at(*a2, scope);
    const Declaration* const to = a2 == a ? nullptr : class_at(*p2, param_scope);
    const bool converts = to ? from != to && !(from && is_derived_from(from, to))
                             : from && names_scalar_type(p2, st, param_scope, /*enums=*/true);
    arg = converts ? a : a2;
}

namespace {

// The direct base of `cls` whose constructors the using-declaration `ud`
// names, or null: its qualifier is the base's name, an alias of it, or its
// injected-class-name (`using basic_string::basic_string;` with a base
// `std::string`). `Lowerer::inherited_ctor_base` is the IR's reader.
const Declaration* inherited_ctor_base_class(const Declaration& cls, const Node& ud,
                                             const Scope* body, SymbolTable& st) {
    const Node* path = ud.children.empty() ? nullptr : ud.children[0].get();
    if (!path || path->kind != NodeKind::QualifiedName || path->children.size() < 2)
        return nullptr;
    NodePtr prefix = deep_copy(*path);
    prefix->children.pop_back();
    prefix->resolved_decl = nullptr;   // the constructor
    const Node* qualifier = prefix->children.size() == 1 ? prefix->children[0].get()
                                                         : prefix.get();
    if (!qualifier) return nullptr;
    const Node* const last = prefix->children.back().get();
    const InstanceRegistry* registry = st.instance_registry();
    const Declaration* named = class_instance_for_type(*qualifier, st, body, registry);
    // `using std::string::string;`: nothing has looked for an alias behind the name of a namespace.
    if (!named && qualifier->kind == NodeKind::QualifiedName) {
        LookupRequest request;
        for (const NodePtr& part : qualifier->children) request.path.push_back(part ? part->text : std::string_view());
        request.from_scope = const_cast<Scope*>(body);
        request.kind = LookupKind::Ordinary;
        const LookupResult hit = lookup(st, request);
        const Declaration* const d = !hit.is_ambiguous && hit.candidates.size() == 1 ? hit.candidates[0] : nullptr;
        const Node* const target = d && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target) named = class_instance_for_type(*target, st, d->owning_scope, registry);
    }
    const Declaration* found = nullptr;
    for (const Declaration* base : concrete_member_bases(&cls, st, registry)) {
        if (!base || base->template_decl_node) continue;
        if (base == named) return base;
        std::string_view leaf = base->name;   // `n::A<int>`
        leaf = leaf.substr(0, leaf.find('<'));
        if (const std::size_t colons = leaf.rfind("::"); colons != std::string_view::npos)
            leaf.remove_prefix(colons + 2);
        if ((named && !named->template_decl_node)
            || !last || last->kind != NodeKind::NameRef || leaf != last->text)
            continue;
        if (found) return nullptr;
        found = base;
    }
    return found;
}

// Adds the constructors `cls` inherits that `body` holds no entry for: the
// scope builder files the ones the named base itself declares, not those the
// base inherits (`struct M : A { using A::A; }; struct G : M { using M::M;
// };`), nor those of a base named through an alias. False when a base is
// not found.
bool add_inherited_constructors(std::vector<const Declaration*>& out,
                                const Declaration& cls, const Scope* body,
                                SymbolTable& st, int depth) {
    const Node* node = cls.template_decl_node ? nullptr : semantics::class_body_of(&cls);
    if (!node) return true;
    bool complete = true;
    for (const auto& member : node->children) {
        if (!member || !semantics::inherits_constructors(cls, *member)) continue;
        const Declaration* base =
            depth < 16 ? inherited_ctor_base_class(cls, *member, body, st) : nullptr;
        if (!base) {
            complete = false;
            continue;
        }
        for (const Declaration* e : class_constructor_candidates(*base, &st, depth + 1,
                                                                 &complete))
            if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
    }
    // A primary's entries stood in for an instance that is read now.
    if (complete)
        out.erase(std::remove_if(out.begin(), out.end(), [&](const Declaration* d) {
            const Declaration* owner =
                d->owning_scope && d->owning_scope != body ? d->owning_scope->owning_decl : nullptr;
            return owner && owner->template_decl_node;
        }), out.end());
    return complete;
}

}  // namespace

std::vector<const Declaration*> bases_whose_constructors_are_inherited(const Declaration& cls, SymbolTable& st, bool* waits) {
    std::vector<const Declaration*> out;
    const Node* const node = cls.template_decl_node ? nullptr : semantics::class_body_of(&cls);
    if (!node) return out;
    for (const auto& member : node->children) {
        if (!member || !semantics::inherits_constructors(cls, *member)) continue;
        const Declaration* const base = inherited_ctor_base_class(cls, *member, class_scope_of(cls), st);
        if (waits && !base) *waits = true;
        if (base && std::find(out.begin(), out.end(), base) == out.end()) out.push_back(base);
    }
    return out;
}

std::vector<const Declaration*> class_constructor_candidates(
        const Declaration& cls, SymbolTable* st, int depth, bool* complete) {
    std::vector<Declaration*> raw;
    const Scope* body = cls.introduced_scope;
    if (body && body->kind == ScopeKind::TemplateParams)
        for (const Scope* child : body->children)
            if (child && child->kind == ScopeKind::Class) { body = child; break; }
    if (!body) return {};
    // #3109 — [namespace.udecl]/16: `using S<char>::S;` makes the base
    // INSTANCE's constructors candidates. scope_builder registers the
    // PRIMARY's (no instance exists at scope-build time), whose
    // parameters are spelled in the template's own parameters
    // (`S(const C*)`), so no argument converts to them and `f("q")`
    // with `f(const D2&)` beside a second candidate found `f(const
    // D2&)` not viable. Once the instance the using-declaration names
    // is filed, its constructors stand in for the pattern's entries
    // (lookup.cpp's `using_declared_instance_scopes`, the rule member
    // names follow); unfiled (a dependent base, an early round), the
    // entries stay as registered.
    std::vector<const Declaration*> mapped;
    std::vector<const Scope*> mapped_patterns;
    for (const auto& bucket : body->by_name) {
        for (Declaration* d : bucket.second) {
            if (!d || !d->ast_node || !semantics::is_ctor_node(*d->ast_node))
                continue;
            const Scope* pattern = d->owning_scope;
            const Declaration* od = pattern ? pattern->owning_decl : nullptr;
            if (st && depth < 16 && pattern != body && od
                && scope_pred::is_class(pattern)
                && scope_pred::is_template_params(pattern->parent)) {
                const Declaration* primary =
                    od->is_specialization && od->specialization_of
                        ? od->specialization_of : od;
                if (std::find(mapped_patterns.begin(), mapped_patterns.end(),
                              pattern) != mapped_patterns.end()) {
                    continue;
                }
                std::vector<Scope*> insts;
                using_declared_instance_scopes(*st, &cls, d->name, primary,
                                               insts);
                if (!insts.empty()) {
                    mapped_patterns.push_back(pattern);
                    for (const Scope* is : insts) {
                        if (!is || !is->owning_decl) continue;
                        for (const Declaration* e : class_constructor_candidates(
                                 *is->owning_decl, st, depth + 1)) {
                            if (std::find(mapped.begin(), mapped.end(), e)
                                == mapped.end()) {
                                mapped.push_back(e);
                            }
                        }
                    }
                    continue;
                }
            }
            raw.push_back(d);
        }
    }
    // A generated member-template specialisation is not an additional
    // overload. Use the ordinary member-call set's #1231 normalization,
    // so earlier constructor calls cannot change this call's candidates.
    std::vector<const Declaration*> out =
        member_call_candidates(raw, /*is_dtor_call=*/false);
    for (const Declaration* e : mapped) {
        if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
    }
    if (st && !add_inherited_constructors(out, cls, body, *st, depth) && complete)
        *complete = false;
    // [namespace.udecl]/14, at every level of a chain; the caller, who knows
    // the arguments, asks for the class itself.
    if (st && depth > 0)
        drop_inherited_ctors_hidden_by_own(out, cls, *st, static_cast<std::size_t>(-1));
    return out;
}

// Every candidate at one braced-argument position uses this scale:
// standard conversions precede user-defined conversions, then ellipsis.
// Within either conversion category, initializer_list wins before rank.
int list_argument_rank(int rank, bool initializer_list) {
    if (rank == kRankEllipsis) return 400;
    return (rank >= kRankUserConversion ? 200 : 0)
        + (initializer_list ? 0 : 100)
        + (rank >= kRankUserConversion ? rank - kRankUserConversion : rank);
}

// #1523 — is the argument `arg` (whose type `infer_type` answered as
// `inferred`) an lvalue? The shape rule, plus the one shape it cannot
// judge: a CALL no pin names yet. A member call on a class-template
// instance (`v.front()` with `vector<S> v`) is picked by the LOWERER, so
// here it carries no pin and the shape rule answers "prvalue"; then
// `a = v.front()` / `back()` / `at(0)` bound the MOVE assignment and
// emptied the live element. `infer_type` already answered the call's
// DECLARED return type (`reference`, `using reference = value_type&;`),
// and `return_type_category` reads it through the alias.
bool arg_is_lvalue(const Node& arg, const Node* inferred) {
    if (value_category::is_lvalue_expr_shape(arg)) return true;
    const Node* x = &arg;
    while (x->kind == NodeKind::ParenExpr && !x->children.empty()
           && x->children[0]) {
        x = x->children[0].get();
    }
    // #3114 — a string literal is an LVALUE of array type
    // ([expr.prim.literal]/1). The ranker sees that array exactly when an
    // array-reference parameter un-decayed it (`undecayed_string_literal_
    // arg`); then `h(const char (&&)[2])` must refuse it and `h(const char
    // (&)[2])` win. Ranked as the decayed `const char*`, the argument is
    // the array-to-pointer conversion's prvalue, which a `const char*&&`
    // binds — so only the array answers "lvalue". (The shared shape rule
    // stays silent: the IR lowers a literal as its decayed pointer.)
    if (string_literal_operand(*x)) {
        return inferred && inferred->kind == NodeKind::ArrayType;
    }
    if (x->kind != NodeKind::CallExpr || !inferred) return false;
    // Only a call NOTHING pins: where the shape rule had the callee's
    // declaration it already read the declared return type, and its
    // answer (a `decltype((S{}.m))` xvalue, say) is better than the
    // inferred type's.
    if (x->resolved_decl) return false;
    if (!x->children.empty() && x->children[0]) {
        const Node& callee = *x->children[0];
        if (callee.resolved_decl) return false;
        if (callee.kind == NodeKind::MemberAccess
            && callee.children.size() == 2 && callee.children[1]
            && callee.children[1]->resolved_decl) {
            return false;
        }
    }
    return value_category::return_type_category(inferred)
        == value_category::OpCallCategory::LValue;
}

// refbind S2 — the argument EXPRESSION's value category as far as it
// is PROVABLE, for `conversion_rank`'s reference arm: `LValue` by
// `arg_is_lvalue`; an rvalue only on a proof — `is_rvalue_expr_shape_
// proven` (literals, enumerators, `this`, a pinned call / cast to `T&&`
// or to a provable non-reference, a user-defined operator whose return
// type says so) plus two built-in shapes it does not read: the
// built-in address-of (`&i`, a pointer prvalue — a user-defined
// `operator&` answers through `operator_call_result_category` first,
// and the inferred type must be a pointer), and a functional cast /
// braced temporary of a class (`P{}`, `P()`: a CallExpr whose callee
// names a TYPE that is provably not a reference). Everything else is
// `Unknown` — "not known to be an lvalue", which the ranker reads as
// it always read `false`.
refbind::Category proven_rvalue_category(const Node& arg,
                                         const Node* inferred) {
    using value_category::OpCallCategory;
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    switch (value_category::operator_call_result_category(*e)) {
    case OpCallCategory::XValue: return refbind::Category::XValue;
    case OpCallCategory::PRValue: return refbind::Category::PRValue;
    case OpCallCategory::LValue: return refbind::Category::Unknown;
    case OpCallCategory::Builtin: break;
    }
    if (value_category::is_rvalue_expr_shape_proven(*e)) {
        // An xvalue is a call or cast to `T&&`; every other proven
        // rvalue shape is a prvalue.
        const Node* t = nullptr;
        if (e->kind == NodeKind::CallExpr) {
            // #2789 — a call through a call's RESULT reads that
            // result's function type, never the inner call's pin.
            if (value_category::call_through_call_result(*e, t)) {
            } else if (const Node* ft =
                           value_category::functional_cast_target(*e)) {
                t = ft;   // wave-d10 — `RR(s)` with `using RR = S&&;`
            } else {
                const Declaration* d = e->resolved_decl;
                if (!d && !e->children.empty() && e->children[0]) {
                    d = e->children[0]->resolved_decl;
                }
                if (d && d->kind == DeclKind::Function && d->ast_node) {
                    t = value_category::decl_return_slot(*d);
                } else if (d && d->kind == DeclKind::Variable && d->ast_node) {
                    t = value_category::callee_variable_return_slot(*d);
                }
            }
        } else if ((e->kind == NodeKind::NamedCast
                    || e->kind == NodeKind::CastExpr)
                   && !e->children.empty()) {
            t = e->children[0].get();
        }
        return t && value_category::return_type_category(t)
                        == OpCallCategory::XValue
            ? refbind::Category::XValue
            : refbind::Category::PRValue;
    }
    if (e->kind == NodeKind::UnaryOp && e->punct_id == PunctuatorId::Amp
        && e->children.size() == 1 && inferred
        && (inferred->kind == NodeKind::PointerType || inferred->kind == NodeKind::MemberPointerType)) {
        return refbind::Category::PRValue;
    }
    // #2283 — a BUILT-IN arithmetic, comparison, logical, bitwise or
    // shift operator, unary `+ - ! ~` and postfix `++ --` yield a
    // prvalue ([expr.arith.conv], [expr.add] … [expr.post.incr]). Asked
    // only when no user-defined operator is pinned (the switch above
    // answered `Builtin`) and the result type is a fundamental or a
    // pointer, so a class operand an unresolved operator would have
    // reached is never judged. `i + 1` must not bind `int&`.
    if (!e->resolved_decl && inferred
        && ((inferred->kind == NodeKind::BuiltinType
             && inferred->keyword_id != KeywordId::Auto
             && inferred->keyword_id != KeywordId::Decltype)
            || inferred->kind == NodeKind::PointerType)) {
        auto prvalue_binary = [](PunctuatorId p) {
            switch (p) {
            case PunctuatorId::Plus: case PunctuatorId::Minus:
            case PunctuatorId::Star: case PunctuatorId::Slash:
            case PunctuatorId::Percent: case PunctuatorId::Amp:
            case PunctuatorId::Pipe: case PunctuatorId::Caret:
            case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
            case PunctuatorId::Equal: case PunctuatorId::NotEqual:
            case PunctuatorId::Less: case PunctuatorId::Greater:
            case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
            case PunctuatorId::LogicalAnd: case PunctuatorId::LogicalOr:
                return true;
            default:
                return false;
            }
        };
        if (e->kind == NodeKind::BinaryOp && e->children.size() == 2
            && prvalue_binary(e->punct_id)) {
            return refbind::Category::PRValue;
        }
        if (e->kind == NodeKind::PostfixUnaryOp) {
            return refbind::Category::PRValue;
        }
        if (e->kind == NodeKind::UnaryOp && e->children.size() == 1
            && (e->punct_id == PunctuatorId::Plus
                || e->punct_id == PunctuatorId::Minus
                || e->punct_id == PunctuatorId::LogicalNot
                || e->punct_id == PunctuatorId::Tilde)) {
            return refbind::Category::PRValue;
        }
    }
    // The built-in `<=>` gives a comparison category, a class (#1682).
    if (!e->resolved_decl && inferred && e->kind == NodeKind::BinaryOp
        && e->punct_id == PunctuatorId::Spaceship
        && value_category::type_provably_non_reference(inferred)) {
        return refbind::Category::PRValue;
    }
    // The call node may carry the class (or the picked constructor) as
    // its pin; a FUNCTION pin that is not a constructor is a real call,
    // answered above.
    const Declaration* call_pin = e->resolved_decl;
    if (e->kind == NodeKind::CallExpr
        && (!call_pin || call_pin->kind == DeclKind::Type
            || (call_pin->kind == DeclKind::Function && call_pin->ast_node
                && semantics::is_ctor_node(*call_pin->ast_node)))
        && e->children.size() == 2 && e->children[0]
        && (e->children[0]->kind == NodeKind::NameRef
            || e->children[0]->kind == NodeKind::QualifiedName)
        && e->children[1]
        && (e->children[1]->kind == NodeKind::InitList
            || e->children[1]->kind == NodeKind::ArgList)) {
        const Node& callee = *e->children[0];
        const Declaration* d = callee.resolved_decl;
        if (!d && callee.kind == NodeKind::QualifiedName
            && !callee.children.empty() && callee.children.back()) {
            d = callee.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Type && !d->is_dependent && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl
            && value_category::type_provably_non_reference(&callee)) {
            return refbind::Category::PRValue;
        }
    }
    return refbind::Category::Unknown;
}

namespace {

// The kind of `type` behind a reference, cv and aliases; no value for a name that is none.
std::optional<NodeKind> outermost_type_kind(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    for (int hop = 0; t && hop < 64; ++hop) {
        switch (t->kind) {
        case NodeKind::ReferenceType: case NodeKind::QualifiedType:
            t = t->children.empty() ? nullptr : t->children[0].get();
            break;
        case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId: {
            const Node* const next = peel_type_alias_chain(t, st, scope, st.instance_registry());
            t = next == t ? nullptr : next;
            break;
        }
        default: return t->kind;
        }
    }
    return std::nullopt;
}

}  // namespace

// refbind S3 review — the category of a built-in member access `E.m` or
// subscript `E.arr[i]`, which `is_lvalue_expr_shape` reads as an lvalue
// whatever `E` is. [expr.ref]/6.2: `E.m` for a non-static data member
// of non-reference type is an lvalue when `E` is an lvalue and an XVALUE
// otherwise (a prvalue `E` is materialised, [class.temporary]/2.6); a
// member of reference type and a static member are lvalues ([expr.ref]
// /6.1, /6.2's static case); `E->m` is an lvalue. [expr.sub]/2: an
// array subscript follows the array operand's category (a pointer
// operand: an lvalue). `answered` is false when `e` is not such a shape
// (the caller keeps the general answer). Unknown whenever the object's
// category or the member's declaration cannot be read — never an lvalue
// verdict on an object not proven to be one, which `ref_binding` would
// turn into a hard `LvalueToRref` refusal (`g(A{}.m)` with `g(M&&)` ran
// a `g(char*)` sibling on an `M`).
refbind::Category member_access_category(const Node& e, SymbolTable& st,
                                         const Scope* scope, int depth,
                                         bool& answered) {
    using refbind::Category;
    answered = false;
    if (value_category::operator_call_result_category(e)
        != value_category::OpCallCategory::Builtin) {
        return Category::Unknown;   // a user-defined operator: not ours
    }
    auto peel = [](const Node* x) {
        while (x && x->kind == NodeKind::ParenExpr && !x->children.empty()) {
            x = x->children[0].get();
        }
        return x;
    };
    if (e.kind == NodeKind::MemberAccess) {
        if (e.punct_id != PunctuatorId::Dot || e.is_destructor_name
            || e.children.size() != 2 || !e.children[0] || !e.children[1]) {
            return Category::Unknown;   // `->` etc.: the shape rule's
        }
        answered = true;
        const Node& obj = *e.children[0];
        // A call object (`v.front().m`) needs its inferred type: an
        // unpinned call's category is read off its declared return type.
        NodePtr obj_t;
        if (peel(&obj) && peel(&obj)->kind == NodeKind::CallExpr) {
            obj_t = infer_operand_type(obj, st, scope, st.instance_registry());
        }
        const Category oc =
            arg_category(obj, obj_t.get(), st, scope, depth + 1);
        if (oc == Category::LValue) return Category::LValue;
        const Node& mem = *e.children[1];
        const Declaration* d = mem.resolved_decl;
        if (!d && mem.kind == NodeKind::NameRef && !mem.text.empty()) {
            NodePtr ot = infer_operand_type(obj, st, scope, st.instance_registry());
            const Declaration* cls =
                ot ? refbind::class_of(*ot, st, scope) : nullptr;
            if (cls && cls->introduced_scope) {
                if (const auto* hit = cls->introduced_scope->find_direct(mem.text);
                    hit && hit->size() == 1) {
                    d = hit->front();
                }
            }
        }
        // `f().W::m`, and a member of a base class.
        if (!d) d = member_access_field_decl(e, st, scope, st.instance_registry());
        if (!d) return Category::Unknown;
        if (d->kind != DeclKind::Variable) {
            answered = false;   // a member function: not a data member
            return Category::Unknown;
        }
        if (d->is_static_member) return Category::LValue;
        const Node* decl = d->ast_node;
        const Node* t = decl && !decl->children.empty()
            ? decl->children[0].get() : nullptr;
        if (!t || !decl || (decl->kind != NodeKind::FieldDecl
                            && decl->kind != NodeKind::BitFieldDecl
                            && decl->kind != NodeKind::VarDecl)) {
            return Category::Unknown;
        }
        // The declared type through cv and aliases, looked up from the class (`using Q = T[2];
        // Q q;`). A member of reference type is an lvalue, `T&&` too (/6.1).
        const Scope* const from = d->owning_scope ? d->owning_scope : scope;
        for (int hop = 0; t && hop < 32; ++hop) {
            const Node* next = nullptr;
            if (t->kind == NodeKind::QualifiedType && !t->children.empty()) next = t->children[0].get();
            else if (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName
                     || t->kind == NodeKind::TemplateId)
                next = peel_type_alias_chain(t, st, from, st.instance_registry());
            if (!next || next == t) break;
            t = next;
        }
        if (t->kind == NodeKind::ReferenceType) return Category::LValue;
        if (!value_category::type_provably_non_reference(t)
            && t->kind != NodeKind::ArrayType && !unpinned_field_type_is_class(*d, st)) {
            return Category::Unknown;   // an alias may name a reference
        }
        if (oc == Category::XValue || oc == Category::PRValue) {
            return Category::XValue;
        }
        return Category::Unknown;
    }
    if (e.kind == NodeKind::SubscriptExpr) {
        if (e.children.size() != 2 || !e.children[0] || !e.children[1])
            return Category::Unknown;
        // A named array or pointer, and a pointer made by `&` or arithmetic: the shape
        // rule's lvalue. Only an operand of these kinds can be an xvalue array.
        auto may_be_xvalue = [](const Node& x) {
            switch (x.kind) {
            case NodeKind::MemberAccess: case NodeKind::SubscriptExpr: case NodeKind::CallExpr:
            case NodeKind::NamedCast: case NodeKind::CastExpr: case NodeKind::TernaryExpr:
            case NodeKind::CommaExpr: return true;
            case NodeKind::BinaryOp: return x.punct_id == PunctuatorId::DotStar;
            default: return false;
            }
        };
        // Either operand is the array, the other the index ([expr.sub]/2).
        for (std::size_t i = 0; i < 2; ++i) {
            const Node& base = *peel(e.children[i].get());
            if (!may_be_xvalue(base)) continue;
            NodePtr type = infer_operand_type(base, st, scope, st.instance_registry());
            std::optional<NodeKind> outer;
            if (type) outer = outermost_type_kind(*type, st, scope);
            const bool array = outer && *outer == NodeKind::ArrayType;
            const bool member = i == 0 && (base.kind == NodeKind::MemberAccess
                                           || base.kind == NodeKind::SubscriptExpr);
            if (!array && (outer || !member)) continue;   // the index, or a pointer
            answered = true;
            const Category bc = arg_category(base, type.get(), st, scope, depth + 1);
            if (bc == Category::LValue) return bc;
            return array && bc != Category::Unknown ? Category::XValue : Category::Unknown;
        }
        return Category::Unknown;
    }
    return Category::Unknown;
}

namespace {

// The category an expression takes from its operands: the right operand of a built-in
// comma ([expr.comma]/1), the object of `E1.*E2` ([expr.mptr.oper]/6: an xvalue where it
// is an rvalue), the arms of a conditional ([expr.cond]/4, beside a `throw` the other arm
// alone, /2.1). `answered` is false where that is not known; the shape rule's answer
// stays, as it does for two lvalue arms of one type.
refbind::Category operand_given_category(const Node& e, SymbolTable& st, const Scope* scope,
                                         int depth, bool& answered) {
    using refbind::Category;
    answered = false;
    auto category_of = [&](const Node& x) {
        NodePtr type = infer_operand_type(x, st, scope, st.instance_registry());
        return arg_category(x, type.get(), st, scope, depth + 1);
    };
    if (e.kind == NodeKind::CommaExpr) {
        if (value_category::is_overloaded_comma(e) || e.children.empty() || !e.children.back())
            return Category::Unknown;
        const Category c = category_of(*e.children.back());
        answered = c != Category::Unknown;
        return c;
    }
    if (e.kind == NodeKind::BinaryOp) {
        if (e.children.size() != 2 || !e.children[0]) return Category::Unknown;
        const Category c = category_of(*e.children[0]);
        answered = c != Category::Unknown;
        return c == Category::PRValue ? Category::XValue : c;
    }
    if (e.kind != NodeKind::TernaryExpr || e.children.size() != 3 || !e.children[1] || !e.children[2])
        return Category::Unknown;
    const Node& x = *e.children[1];
    const Node& y = *e.children[2];
    if ((x.kind == NodeKind::ThrowExpr) != (y.kind == NodeKind::ThrowExpr)) {
        const Category c = category_of(x.kind == NodeKind::ThrowExpr ? y : x);
        answered = c != Category::Unknown;
        return c;
    }
    if (x.kind == NodeKind::ThrowExpr) return Category::Unknown;
    const OperandCopies asked_once(e);
    NodePtr xt = infer_operand_type(x, st, scope, st.instance_registry());
    NodePtr yt = infer_operand_type(y, st, scope, st.instance_registry());
    if (xt && yt) {
        const ConditionalConversion to = conditional_conversion(e, *xt, *yt, st, scope, depth);
        const Category c = to.arm ? to.category() : category_of_converted_conditional(e, st, scope);
        answered = to.arm != 0 || c != Category::Unknown;
        if (answered) return c;
    }
    if (conditional_converts_scalars(xt.get(), yt.get(), st, scope)) {
        answered = true;
        return Category::PRValue;
    }
    const Category xc = arg_category(x, xt.get(), st, scope, depth + 1);
    const Category yc = arg_category(y, yt.get(), st, scope, depth + 1);
    if (xc == Category::Unknown || yc == Category::Unknown
        || (xc == Category::LValue && yc == Category::LValue)) return Category::Unknown;
    auto core = [](const Node* t) {
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) t = t->children[0].get();
        return t;
    };
    const Node* const a = core(xt.get());
    const Node* const b = core(yt.get());
    // Arms of two types: one is converted, or both are; no lvalue, and no more is said.
    answered = true;
    if (!a || !b || !same_canonical_type(*a, *b, st.target_info())) return Category::Unknown;
    return xc == Category::XValue && yc == Category::XValue ? Category::XValue : Category::PRValue;
}

}  // namespace

// The category of a cast to a reference that its type does not spell as one: `static_cast<L&&>(x)`
// where `L` is an alias template or a member type that names `T&`, and `decltype(r)(r)`, where the
// declaration of `r` does not tell for the name of a tuple-like structured binding.
refbind::Category category_of_cast(const Node& e, SymbolTable& st, const Scope* scope) {
    const bool cast = (e.kind == NodeKind::NamedCast || e.kind == NodeKind::CastExpr) && !e.children.empty();
    const Node* const to = cast ? e.children[0].get() : value_category::functional_cast_target(e);
    if (!to || tree_has_dependent_name_ref(*to)) return refbind::Category::Unknown;
    NodePtr denoted = type_a_decltype_denotes(*to, st, scope);
    if (!cast && !denoted) return refbind::Category::Unknown;
    NodePtr target = collapsed_reference_argument(denoted ? *denoted : *to, st, scope);
    if (!target && denoted && denoted->kind == NodeKind::ReferenceType) target = std::move(denoted);
    if (!target || target->kind != NodeKind::ReferenceType) return refbind::Category::Unknown;
    return target->punct_id == PunctuatorId::Amp ? refbind::Category::LValue : refbind::Category::XValue;
}

refbind::Category arg_category(const Node& arg, const Node* inferred,
                               SymbolTable& st, const Scope* scope,
                               int depth) {
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    // What a reference to a function names is an lvalue, `F&&` too ([expr.call]/13, [expr.static.cast]/1).
    if (inferred && inferred->kind == NodeKind::ReferenceType && inferred->punct_id == PunctuatorId::LogicalAnd
        && !inferred->children.empty() && names_function_type(*inferred->children[0], st, scope)) return refbind::Category::LValue;
    // A selected operator is a call. Its instantiated return type owns
    // the category, even if the primary declaration still spells R.
    // Read that answer before the builtin * / [] lvalue shape fallback.
    if (inferred && e->resolved_decl && e->resolved_decl->kind == DeclKind::Function
        && !tree_has_dependent_name_ref(*inferred)) {
        switch (value_category::return_type_category(inferred)) {
        case value_category::OpCallCategory::LValue: return refbind::Category::LValue;
        case value_category::OpCallCategory::XValue: return refbind::Category::XValue;
        case value_category::OpCallCategory::PRValue: return refbind::Category::PRValue;
        case value_category::OpCallCategory::Builtin:
            if (value_category::type_provably_non_reference(inferred))
                return refbind::Category::PRValue;
            break;
        }
    }
    if (depth < 16
        && (e->kind == NodeKind::MemberAccess
            || e->kind == NodeKind::SubscriptExpr)) {
        bool answered = false;
        const refbind::Category c =
            member_access_category(*e, st, scope, depth, answered);
        if (answered) return c;
    }
    if (depth < 16
        && (e->kind == NodeKind::TernaryExpr || e->kind == NodeKind::CommaExpr
            || (e->kind == NodeKind::BinaryOp && e->punct_id == PunctuatorId::DotStar))) {
        bool answered = false;
        const refbind::Category c =
            operand_given_category(*e, st, scope, depth, answered);
        if (answered) return c;
    }
    if (const auto c = category_of_cast(*e, st, scope); c != refbind::Category::Unknown) return c;
    if (arg_is_lvalue(arg, inferred)) return refbind::Category::LValue;
    const refbind::Category rvalue = proven_rvalue_category(arg, inferred);
    // A call without a pin, `declval<T>()` of a requirement, is what the return type found
    // for it says ([expr.call]/13).
    if (rvalue != refbind::Category::Unknown || !inferred || e->kind != NodeKind::CallExpr
        || tree_has_dependent_name_ref(*inferred)) return rvalue;
    if (inferred->kind == NodeKind::ReferenceType)
        return inferred->punct_id == PunctuatorId::LogicalAnd ? refbind::Category::XValue
                                                              : refbind::Category::LValue;
    const bool pinned = e->resolved_decl || e->children.empty() || !e->children[0] || e->children[0]->resolved_decl;
    return !pinned && !names_alias_with_arguments(*inferred)
            && value_category::type_provably_non_reference(inferred)
        ? refbind::Category::PRValue : rvalue;
}

// `enum class E`: no value of it converts implicitly.
bool is_scoped_enumeration(const Declaration& e) {
    return e.ast_node && e.ast_node->kind == NodeKind::EnumDecl
        && (e.ast_node->keyword_id == KeywordId::Class || e.ast_node->keyword_id == KeywordId::Struct);
}

namespace {

// No value where a level is not read: a reference, a placeholder, a dependent
// name, a template with no instance yet. `T[]` has the extent `unknown_bound`, without one no shape.
constexpr std::int64_t kNoBound = -2;

}  // namespace

std::optional<TypeShape> type_shape(const Node& type, SymbolTable& st, const Scope* scope,
                                    std::optional<std::int64_t> unknown_bound) {
    if (tree_has_dependent_name_ref(type)) return std::nullopt;
    const InstanceRegistry* const registry = st.instance_registry();
    TypeShape out;
    const Node* t = &type;
    unsigned cv = 0;
    for (int hop = 0; t && hop < 64; ++hop) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            if (t->keyword_id == KeywordId::Const) cv |= kCvConst;
            if (t->keyword_id == KeywordId::Volatile) cv |= kCvVolatile;
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::PointerType && !t->children.empty()) {
            out.levels.push_back({NodeKind::PointerType, cv, -1});
            cv = 0;
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::MemberPointerType && t->children.size() == 2 && t->children[0] && t->children[1]) {
            const Declaration* const c = class_instance_for_type(*t->children[1], st, scope, registry);
            if (!c || c->is_template || c->template_decl_node) return std::nullopt;
            out.levels.push_back({NodeKind::MemberPointerType, cv, -1, c});
            cv = 0;
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::ArrayType && !t->children.empty()) {
            const bool bound = t->children.size() > 1 && t->children[1];
            const auto extent = bound ? semantics::nttp_value(*t->children[1], st.target_info())
                : out.levels.empty() ? unknown_bound : std::nullopt;
            if (!extent) return std::nullopt;
            out.levels.push_back({NodeKind::ArrayType, 0, *extent});
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::DecltypeExpr && names_nullptr_type(*t, st, scope)) t = nullptr_t_builtin_node();
        if (t->kind == NodeKind::BuiltinType) {
            if (t->keyword_id == KeywordId::Auto || t->keyword_id == KeywordId::Decltype)
                return std::nullopt;
            break;
        }
        if (t->kind == NodeKind::FunctionType) break;
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
            && t->kind != NodeKind::TemplateId) return std::nullopt;
        // A name substituted for a template parameter means what it meant where
        // it was written, not what `scope` declares under it.
        const Declaration* const pin = t->kind == NodeKind::NameRef ? t->resolved_decl : nullptr;
        const bool pinned = pin && pin->kind == DeclKind::Type && !pin->is_template
            && !pin->template_decl_node && pin->ast_node;
        if (pinned && pin->ast_node->kind == NodeKind::ClassDecl && semantics::class_body_of(pin)) {
            out.named = pin;
            out.is_class = true;
            break;
        }
        const Node* const next = pinned && pin->ast_node->kind == NodeKind::EnumDecl
            ? t : peel_type_alias_chain(t, st, scope, registry);
        if (next && next != t) {
            t = next;
            continue;
        }
        if (const Declaration* e = enum_decl_of_type_node(t, false, st, scope)) {
            out.named = e;
            break;
        }
        const Declaration* const c = class_instance_for_type(*t, st, scope, registry);
        if (!c || c->is_template || c->template_decl_node || !c->ast_node
            || c->ast_node->kind != NodeKind::ClassDecl) return std::nullopt;
        out.named = c;
        out.is_class = true;
        break;
    }
    if (!t) return std::nullopt;
    if (t->kind == NodeKind::FunctionType) cv = 0;   // [dcl.fct]/7
    out.core = t;
    out.levels.push_back({t->kind, cv, -1});
    for (std::size_t i = out.levels.size() - 1; i-- > 0;)
        if (out.levels[i].kind == NodeKind::ArrayType) out.levels[i].cv = out.levels[i + 1].cv;
    return out;
}

bool same_shape_core(const TypeShape& a, const TypeShape& b, SymbolTable& st,
                     bool any_noexcept) {
    if (a.named || b.named)
        return a.named && b.named
            && (a.named == b.named || a.named->ast_node == b.named->ast_node);
    if (a.core->kind != b.core->kind) return false;
    if (a.core->kind == NodeKind::FunctionType)
        return same_function_signature(*a.core, *b.core, st.target_info())
            && (any_noexcept || a.core->is_noexcept == b.core->is_noexcept);
    const auto ia = semantics::int_kind_of(*a.core), ib = semantics::int_kind_of(*b.core);
    if (ia || ib) return ia == ib;
    return a.core->keyword_id == b.core->keyword_id
        && builtin_identity_modifiers(a.core->keyword_id, a.core->type_modifiers)
               == builtin_identity_modifiers(b.core->keyword_id, b.core->type_modifiers);
}

// [conv.qual]/2: the same type but for cv, at whatever level.
bool similar_shapes(const TypeShape& a, const TypeShape& b, SymbolTable& st) {
    if (a.levels.size() != b.levels.size()) return false;
    for (std::size_t i = 0; i < a.levels.size(); ++i)
        if (i + 1 < a.levels.size()
            && (a.levels[i].kind != b.levels[i].kind || a.levels[i].extent != b.levels[i].extent
                || (a.levels[i].of != b.levels[i].of
                    && a.levels[i].of->ast_node != b.levels[i].of->ast_node)))
            return false;
    return same_shape_core(a, b, st);
}

namespace {

// [conv.qual]/3 for two similar types whose levels from `first` on lie under a
// pointer: cv is only added, and where it is, every level above is `const`.
bool qualification_converts(const TypeShape& from, const TypeShape& to, std::size_t first) {
    bool all_const = true;
    for (std::size_t i = first; i < from.levels.size(); ++i) {
        if (from.levels[i].kind == NodeKind::ArrayType) continue;   // its elements'
        const unsigned f = from.levels[i].cv, t = to.levels[i].cv;
        if ((f & ~t) != 0 || (f != t && !all_const)) return false;
        all_const = all_const && (t & kCvConst) != 0;
    }
    return true;
}

bool same_inner_cv(const TypeShape& a, const TypeShape& b, std::size_t first) {
    for (std::size_t i = first; i < a.levels.size(); ++i)
        if (a.levels[i].cv != b.levels[i].cv) return false;
    return true;
}

}  // namespace

// Are `x` and `y` two types, but for the cv at the top, and neither a class? The value of a conditional
// with two such arms is a prvalue ([expr.cond]/4, /6). An array and a function are not judged: the type
// inferred for a string literal is the pointer.
bool conditional_converts_scalars(const Node* x, const Node* y, SymbolTable& st, const Scope* scope) {
    const auto shape = [&](const Node* t) {
        if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
        return t ? type_shape(*t, st, scope) : std::nullopt;
    };
    const auto a = shape(x), b = shape(y);
    const auto judged = [](const TypeShape& t) { return !t.array() && (t.levels.size() > 1 || t.scalar_core()); };
    return a && b && judged(*a) && judged(*b) && !(similar_shapes(*a, *b, st) && same_inner_cv(*a, *b, 1));
}

namespace {

// The pointer an array or a function decays to ([conv.array], [conv.func]).
TypeShape decayed_shape(TypeShape t) {
    if (t.array()) {
        t.levels[0] = {NodeKind::PointerType, 0, -1};
    } else if (t.function()) {
        t.levels.insert(t.levels.begin(), {NodeKind::PointerType, 0, -1});
    }
    return t;
}

// Initialises a `to` that is no reference from an rvalue `from`.
StandardSequence convert_shapes(const TypeShape& from, const TypeShape& to, SymbolTable& st,
                                const Scope* scope, const Scope* param_scope) {
    using State = StandardSequence::State;
    StandardSequence s;
    s.yields = to;
    const auto refused = [&]() {
        s.state = State::NotViable;
        return s;
    };
    const auto viable = [&](int rank, bool identity) {
        s.state = State::Viable;
        s.rank = rank;
        s.identity = identity;
        return s;
    };
    const auto base = [&]() {
        // Both are classes, not the same one.
        if (!class_derives(from.named, to.named, st)) return false;
        s.from_class = from.named;
        s.to_class = to.named;
        return true;
    };
    if (to.array() || to.function()) return refused();
    if (from.builtin(KeywordId::Nullptr) && to.pointer()) {   // [conv.ptr]/1
        s.from_null = true;
        return viable(kRankConversion, false);
    }
    if (from.builtin(KeywordId::Nullptr) || to.builtin(KeywordId::Nullptr)) {
        if (from.builtin(KeywordId::Nullptr) && to.builtin(KeywordId::Nullptr)) return viable(kRankExact, true);
        if (!to.pointer() && !to.pointer_to_member()) return s;
        s.from_null = true;   // one conversion, to a pointer to const too ([conv.ptr]/1)
        return viable(kRankConversion, false);
    }
    if (from.builtin(KeywordId::Void) || to.builtin(KeywordId::Void)) return s;
    if (from.levels.size() == 1 && from.is_class) {
        if (to.levels.size() != 1 || !to.is_class) return s;   // a conversion function
        if ((from.levels[0].cv & kCvVolatile) != 0) return s;
        if (same_shape_core(from, to, st)) return viable(kRankExact, true);
        return base() ? viable(kRankConversion, false) : s;
    }
    if (to.levels.size() == 1 && to.is_class) return s;        // a converting constructor
    if (from.scalar_core() && to.scalar_core()) {
        if (same_shape_core(from, to, st)) return viable(kRankExact, true);
        if (to.named || (from.named && is_scoped_enumeration(*from.named))) return refused();
        const int r = conversion_rank(*from.core, *to.core, st, scope, param_scope,
                                      /*allow_udc=*/false, refbind::Category::PRValue);
        return r >= kRankPromotion && r < kRankUserConversion ? viable(r, false) : s;
    }
    // (A literal `0` does not come here: `standard_sequence`.)
    if (from.pointer_to_member() && to.pointer_to_member()) {
        if (!similar_shapes(from, to, st)) {
            // [conv.mem]/2: from a member of `B` to one of `D`, then the qualification.
            const Declaration* const of = to.levels[0].of;
            TypeShape same = from;
            same.levels[0].of = of;
            if (!class_derives(of, from.levels[0].of, st) || !similar_shapes(same, to, st)
                || !qualification_converts(same, to, 1)) return s;   // [conv.fctptr], or none
            s.to_member_of = of;
            return viable(kRankConversion, false);
        }
        if (!qualification_converts(from, to, 1)) return refused();
        return viable(same_inner_cv(from, to, 1) ? kRankExact : kRankCvAdjust,
                      same_inner_cv(from, to, 1));
    }
    if (!from.pointer() && !from.pointer_to_member()) return from.scalar_core() ? refused() : s;
    if (!to.pointer() || from.pointer_to_member()) {
        if (!to.builtin(KeywordId::Bool)) return refused();
        s.to_bool = true;
        return viable(kRankConversion + kSubConvBoolean, false);
    }
    if (similar_shapes(from, to, st)) {
        if (!qualification_converts(from, to, 1)) return refused();
        return viable(same_inner_cv(from, to, 1) ? kRankExact : kRankCvAdjust,
                      same_inner_cv(from, to, 1));
    }
    if (from.levels.size() == 2 && to.levels.size() == 2
        && from.core->kind == NodeKind::FunctionType && to.core->kind == NodeKind::FunctionType) {
        if (!same_shape_core(from, to, st, /*any_noexcept=*/true) || to.core->is_noexcept)
            return refused();
        return viable(kRankCvAdjust + kSubCvFnPtrDropNoexcept, false);   // [conv.fctptr]
    }
    if (to.levels.size() == 2 && to.core->kind == NodeKind::BuiltinType
        && to.core->keyword_id == KeywordId::Void) {
        // [conv.ptr]/2: from a pointer to an object type.
        if (from.levels[1].kind == NodeKind::FunctionType
            || (from.levels[1].cv & ~to.levels[1].cv) != 0) return refused();
        s.to_void = true;
        return viable(kRankConversion + kSubConvPointerToVoid, false);
    }
    if (from.levels.size() == 2 && to.levels.size() == 2 && from.is_class && to.is_class) {
        if (!base()) return semantics::class_body_of(from.named)
                             && semantics::class_body_of(to.named)
                             && refbind::class_bases_fully_read(from.named) ? refused() : s;
        if ((from.levels[1].cv & ~to.levels[1].cv) != 0) return refused();
        return viable(kRankConversion, false);
    }
    return refused();
}

// From an expression of type `source`, an array or a function not decayed, and of
// `category` to `param`, the declared type of the parameter.
StandardSequence standard_sequence_of(const TypeShape& source, refbind::Category category,
                                      const Node& param, SymbolTable& st, const Scope* scope,
                                      const Scope* param_scope) {
    using State = StandardSequence::State;
    StandardSequence s;
    // [expr.type]/2: a prvalue of non-class, non-array type has no cv.
    TypeShape unqualified;
    const TypeShape* from = &source;
    if (category == refbind::Category::PRValue && !source.array()
        && !(source.levels.size() == 1 && source.is_class) && source.levels[0].cv != 0) {
        unqualified = source;
        unqualified.levels[0].cv = 0;
        from = &unqualified;
    }
    const Node* p = ast_helpers::peel_cv(
        peel_type_alias_chain(ast_helpers::peel_cv(&param), st, param_scope,
                              st.instance_registry()));
    if (!p) return s;
    if (p->kind != NodeKind::ReferenceType) {
        const std::optional<TypeShape> to = type_shape(param, st, param_scope);
        if (!to) return s;
        // [dcl.fct]/5: a parameter of array or function type is a pointer.
        s = convert_shapes(decayed_shape(*from), decayed_shape(*to), st, scope, param_scope);
        return s;
    }
    if (p->children.empty() || !p->children[0]
        || (p->punct_id != PunctuatorId::Amp && p->punct_id != PunctuatorId::LogicalAnd)) return s;
    if (const NodePtr collapsed = collapsed_reference(*p, st, param_scope))
        return standard_sequence_of(source, category, *collapsed, st, scope, param_scope);
    std::optional<TypeShape> to = type_shape(*p->children[0], st, param_scope);
    // `T(&)[]` binds an array of any bound ([conv.qual]/3); which reference is better is not told here.
    const bool any_bound = !to && from->array();
    if (any_bound) to = type_shape(*p->children[0], st, param_scope, from->levels[0].extent);
    if (!to || (category == refbind::Category::Unknown && !from->function())) return s;
    const bool rvalue_ref = p->punct_id == PunctuatorId::LogicalAnd;
    const bool lvalue = category == refbind::Category::LValue;
    const unsigned from_cv = from->levels[0].cv, to_cv = to->levels[0].cv;
    // [dcl.init.ref]/4.
    bool related = false, compatible = false;
    const Declaration* base = nullptr;
    if (from->function() && to->function()) {
        related = same_shape_core(*from, *to, st, /*any_noexcept=*/true);
        compatible = related && (from->core->is_noexcept || !to->core->is_noexcept);
    } else if (similar_shapes(*from, *to, st)) {
        related = true;
        compatible = qualification_converts(*from, *to, 0);
    } else if (from->levels.size() == 1 && from->is_class) {
        if (to->levels.size() != 1 || !to->is_class || !class_derives(from->named, to->named, st))
            return s;   // a conversion function
        related = true;
        compatible = (from_cv & ~to_cv) == 0;
        base = to->named;
    }
    const auto direct = [&]() {
        if (any_bound) return s;
        s.state = State::Viable;
        s.reference = rvalue_ref ? 2 : 1;
        s.binds_function = from->function();
        s.binds_rvalue = !lvalue && !s.binds_function;
        s.yields = *to;
        if (base) {
            s.rank = kRankConversion;
            s.identity = false;
            s.from_class = from->named;
            s.to_class = base;
        } else if (!from->function() && !same_inner_cv(*from, *to, to->inner())) {
            s.rank = kRankCvAdjust;
            s.identity = false;
        }
        return s;
    };
    const auto refused = [&]() {
        s.state = State::NotViable;
        return s;
    };
    if (from->function() && compatible) return direct();
    if (!rvalue_ref) {
        if (lvalue && compatible) return direct();
        if ((to_cv & kCvConst) == 0 || (to_cv & kCvVolatile) != 0) return refused();
    }
    if (!lvalue && compatible) return direct();
    if (related && ((from_cv & ~to_cv) != 0 || (rvalue_ref && lvalue))) return refused();
    // A temporary ([dcl.init.ref]/5.4).
    TypeShape value = *to;
    for (std::size_t i = 0; i < value.levels.size(); ++i) {
        if (value.levels[i].kind != NodeKind::ArrayType) {
            value.levels[i].cv = 0;
            break;
        }
    }
    if (from->scalar_core() && (to->array() || to->function())) return refused();
    s = convert_shapes(decayed_shape(*from), value, st, scope, param_scope);
    s.reference = rvalue_ref ? 2 : 1;
    s.binds_rvalue = true;
    s.yields = *to;
    return s;
}

}  // namespace

StandardSequence standard_sequence(const Node& arg, const Node& arg_type,
                                   refbind::Category category, const Node& param,
                                   SymbolTable& st, const Scope* scope,
                                   const Scope* param_scope) {
    const Node* e = ast_helpers::peel_parens(&arg);
    if (!e || e->kind == NodeKind::InitList) return {};
    if (null_pointer_constant_for(*e, param, st, param_scope ? param_scope : scope, st.instance_registry())) {
        const std::optional<TypeShape> null = type_shape(*nullptr_t_builtin_node(), st, scope);
        return null ? standard_sequence_of(*null, refbind::Category::PRValue, param, st, scope,
                                           param_scope ? param_scope : scope) : StandardSequence{};
    }
    NodePtr literal;
    const Node* at = &arg_type;
    if (const Node* const lit = string_literal_operand(*e)) {
        literal = string_literal_array_type(*lit);
        at = literal.get();
        category = refbind::Category::LValue;   // [expr.prim.literal]/1
    } else if (at->kind == NodeKind::ReferenceType && !at->children.empty()) {
        at = at->children[0].get();
    }
    const std::optional<TypeShape> from = type_shape(*at, st, scope, kNoBound);
    if (!from) return {};
    // `o.f` of a static member function has the type of its result there.
    if (e->kind != NodeKind::CallExpr && e->resolved_decl
        && e->resolved_decl->kind == DeclKind::Function && !from->function()
        && (e->kind == NodeKind::MemberAccess || e->kind == NodeKind::NameRef
            || e->kind == NodeKind::QualifiedName)) return {};
    return standard_sequence_of(*from, category, param, st, scope,
                                param_scope ? param_scope : scope);
}

// Does `reference`, a reference to an array, bind an expression of type `from`, no class, and `category`
// ([dcl.init.ref]/5)? `conversion_rank` compares no extents and no element types. Not known: null.
// `related`: is the type of the expression that of the array but for cv ([dcl.init.ref]/4)?
std::optional<bool> array_reference_binds(const Node& reference, const Node& from, refbind::Category category,
                                          SymbolTable& st, const Scope* scope, const Scope* reference_scope,
                                          bool* related) {
    const Node* const r = ast_helpers::peel_cv(
        peel_type_alias_chain(ast_helpers::peel_cv(&reference), st, reference_scope, st.instance_registry()));
    if (!r || r->kind != NodeKind::ReferenceType || r->children.empty() || !r->children[0]) return std::nullopt;
    const Node* const f = peel_type_alias_chain(&from, st, scope, st.instance_registry());
    const Node& source = f && f->kind == NodeKind::ReferenceType && !f->children.empty() && f->children[0] ? *f->children[0] : from;
    const std::optional<TypeShape> of = type_shape(source, st, scope, kNoBound);
    std::optional<TypeShape> to = type_shape(*r->children[0], st, reference_scope);
    const bool any_bound = of && !to;   // `T(&)[]`
    if (any_bound) to = type_shape(*r->children[0], st, reference_scope, of->array() ? of->levels[0].extent : kNoBound);
    if (!of || !to || !to->array()) return std::nullopt;
    if (of->levels.size() == 1 && of->is_class) {   // by a conversion function
        const NodePtr object = reference_to(deep_copy(source), category == refbind::Category::LValue
            ? PunctuatorId::Amp : PunctuatorId::LogicalAnd, source);
        const Declaration* const cls = class_decl_for_type(source, st, scope, st.instance_registry());
        // What a conversion function template gives is not read for an array.
        bool undecided = category == refbind::Category::Unknown || !cls || class_may_convert_by_template(*cls, st);
        const bool binds = undecided || can_construct_type(*r, {object.get()}, st, scope, false, false, /*copy_init=*/true, &undecided);
        return binds || undecided ? std::nullopt : std::optional<bool>(false);
    }
    if (!of->array()) return false;
    if (related) *related = similar_shapes(*of, *to, st);
    const StandardSequence s = standard_sequence_of(*of, category, *r, st, scope, reference_scope);
    if (s.state == StandardSequence::State::Unknown && !any_bound) return std::nullopt;
    return s.state != StandardSequence::State::NotViable;
}

// The second standard conversion of a user-defined one: from the call of a
// conversion function declared to return `result`.
StandardSequence sequence_from_result(const Node& result, const Node& param, SymbolTable& st,
                                      const Scope* result_scope, const Scope* param_scope) {
    const Node* r = ast_helpers::peel_cv(
        peel_type_alias_chain(&result, st, result_scope, st.instance_registry()));
    refbind::Category category = refbind::Category::PRValue;
    if (r && r->kind == NodeKind::ReferenceType) {
        if (r->children.empty() || !r->children[0]
            || collapsed_reference(*r, st, result_scope)) return {};
        category = r->punct_id == PunctuatorId::Amp ? refbind::Category::LValue
                                                    : refbind::Category::XValue;
        r = r->children[0].get();
    } else {
        r = &result;
    }
    const std::optional<TypeShape> from = r ? type_shape(*r, st, result_scope) : std::nullopt;
    if (!from) return {};
    StandardSequence s = standard_sequence_of(*from, category, param, st, result_scope, param_scope);
    if (s.state != StandardSequence::State::Unknown) return s;
    // No second user-defined conversion joins a class to another type.
    const Node* p = ast_helpers::peel_cv(
        peel_type_alias_chain(&param, st, param_scope, st.instance_registry()));
    p = p && p->kind == NodeKind::ReferenceType && !p->children.empty() ? p->children[0].get()
                                                                        : &param;
    const std::optional<TypeShape> to = p ? type_shape(*p, st, param_scope) : std::nullopt;
    if (!to) return s;
    const bool from_class = from->levels.size() == 1 && from->is_class;
    const bool to_class = to->levels.size() == 1 && to->is_class;
    // The result of a call is no null pointer constant but a `std::nullptr_t`, which
    // converts to a pointer and to no number ([conv.ptr]/1), nor implicitly to `bool`
    // ([conv.bool]/1).
    const bool from_null = from->builtin(KeywordId::Nullptr), to_null = to->builtin(KeywordId::Nullptr);
    if ((from_null && to->scalar_core() && !to_null)
               || (!from_null && !from_class && !from->builtin(KeywordId::Void)
                   && (to_null || (from->scalar_core() && to->pointer())))) {
        s.state = StandardSequence::State::NotViable;
    }
    if ((from_class || to_class)
        && !(from_class && to_class
             && (same_shape_core(*from, *to, st) || class_derives(from->named, to->named, st)
                 || !refbind::class_bases_fully_read(from->named))))
        s.state = StandardSequence::State::NotViable;
    return s;
}

// [over.ics.rank]/3.2 and /4 for two sequences of one argument: -1 where `a` is
// the better one, 1 where `b` is, 0 where neither.
int compare_standard_sequences(const StandardSequence& a, const StandardSequence& b,
                               SymbolTable& st) {
    const int band_a = a.rank < kRankPromotion ? 0 : a.rank / 10;
    const int band_b = b.rank < kRankPromotion ? 0 : b.rank / 10;
    if (band_a != band_b) return band_a < band_b ? -1 : 1;
    if (a.to_bool != b.to_bool) return a.to_bool ? 1 : -1;     // /4.1
    if (a.to_void != b.to_void) return a.to_void ? 1 : -1;     // /4.4.2
    if (a.to_class && b.to_class && a.to_class != b.to_class) {
        if (class_derives(a.to_class, b.to_class, st)) return -1;
        if (class_derives(b.to_class, a.to_class, st)) return 1;
    } else if (a.to_member_of && b.to_member_of && a.to_member_of != b.to_member_of) {   // /4.4.5
        if (class_derives(b.to_member_of, a.to_member_of, st)) return -1;
        if (class_derives(a.to_member_of, b.to_member_of, st)) return 1;
    } else if (!a.to_class && !b.to_class && !a.to_void && band_a != 0 && a.rank != b.rank) {
        return a.rank < b.rank ? -1 : 1;                       // /4.2, /4.3
    }
    if (band_a == 0 && a.identity != b.identity) return a.identity ? -1 : 1;   // /3.2.1
    const bool similar = similar_shapes(a.yields, b.yields, st);
    if (similar && !a.from_null) {                             // /3.2.5
        const std::size_t first = a.yields.inner();
        // From a `std::nullptr_t` there is no qualification conversion ([conv.ptr]/1).
        if (!(a.from_null && b.from_null) && !same_inner_cv(a.yields, b.yields, first)) {
            if (qualification_converts(a.yields, b.yields, first)) return -1;
            if (qualification_converts(b.yields, a.yields, first)) return 1;
            return 0;
        }
    }
    if (!a.reference || !b.reference) return 0;
    if (a.reference != b.reference && !a.any_object && !b.any_object) {
        if (a.binds_function && b.binds_function) return a.reference == 1 ? -1 : 1;   // /3.2.4
        const StandardSequence& r = a.reference == 2 ? a : b;
        if (r.binds_rvalue) return &r == &a ? -1 : 1;          // /3.2.3
    }
    if (similar && same_inner_cv(a.yields, b.yields, a.yields.inner())) {   // /3.2.6
        const unsigned qa = a.yields.levels[0].cv, qb = b.yields.levels[0].cv;
        if (qa != qb && (qa & ~qb) == 0) return -1;
        if (qa != qb && (qb & ~qa) == 0) return 1;
    }
    return 0;
}

std::optional<bool> converted_object_binds(const Node& arg_type, unsigned arg_cv, bool src_lvalue,
                                           const Node& p, SymbolTable& st, const Scope* scope,
                                           const Scope* param_scope) {
    const Node* from = refbind::peel_ref_and_cv(&arg_type);
    const Node* to = refbind::peel_ref_and_cv(&p);
    const Declaration* from_cls = from ? class_decl_for_type(*from, st, scope,
                                                             st.instance_registry()) : nullptr;
    if (!from_cls || !to) return std::nullopt;
    const Declaration* const to_cls = class_decl_for_type(*to, st, param_scope, st.instance_registry());
    const Declaration* chosen = nullptr;
    NodePtr result;
    const auto converts_to = [&](const Node& target) {
        return user_conversion_exists(*from, from_cls, target, to_cls, st, scope,
                   src_lvalue, (arg_cv & kCvConst) != 0, /*to_lvalue_ref=*/false,
                   /*allow_explicit=*/false, &chosen, /*ranking=*/false, nullptr, &result)
            && chosen && result;
    };
    // A reference asks the functions that yield what it binds first. For a reference to a scalar
    // g++ and clang++ prefer only those that yield a reference: with `operator int&()` and
    // `operator int() const` an `S()` is no argument for `int&&`.
    const Node* const reference = ast_helpers::peel_cv(&p);
    const bool by_reference = reference->kind == NodeKind::ReferenceType && converts_to(*reference)
        && (to_cls || ast_helpers::peel_cv(result.get())->kind == NodeKind::ReferenceType);
    if (!by_reference && !converts_to(*to)) return std::nullopt;
    const StandardSequence s =
        sequence_from_result(*result, p, st, chosen->owning_scope, param_scope);
    if (s.state == StandardSequence::State::Unknown) return std::nullopt;
    return s.state == StandardSequence::State::Viable;
}

// Two declarations of one function may be compared.
bool same_parameter(const StandardSequence& a, const StandardSequence& b, SymbolTable& st) {
    return a.reference == b.reference && similar_shapes(a.yields, b.yields, st)
        && same_inner_cv(a.yields, b.yields, a.reference ? 0 : a.yields.inner());
}
int decided_standard_rank(int rank, const Node& arg, const Node& arg_type,
                          refbind::Category category, const Node& param, SymbolTable& st,
                          const Scope* scope, const Scope* param_scope) {
    const auto peeled = [&](const Node* t, const Scope* at) {
        t = ast_helpers::peel_cv(t);
        if (t && t->kind == NodeKind::ReferenceType && !t->children.empty())
            t = t->children[0].get();
        return t ? ast_helpers::peel_cv(peel_type_alias_chain(ast_helpers::peel_cv(t), st, at,
                                                              st.instance_registry())) : t;
    };
    const Node* const t = peeled(&arg_type, scope);
    if (!t) return rank;
    const Scope* const at = param_scope ? param_scope : scope;
    if (t->kind == NodeKind::MemberPointerType && rank != kRankIncompat) {   // [conv.mem]
        const auto known = [&](const Node& type, const Scope* in) {
            const Declaration* const c = type.children.size() == 2 && !tree_has_dependent_name_ref(type)
                ? class_instance_for_type(*type.children[1], st, in, st.instance_registry()) : nullptr;
            return c && !c->is_template && !c->template_decl_node;
        };
        const Node* const to = peeled(&param, at);
        return to && to->kind == NodeKind::MemberPointerType && known(*t, scope) && known(*to, at)
                && conversion_rank(*t, *to, st, scope, at, false, refbind::Category::Unknown) == kRankIncompat
            ? kRankIncompat : rank;
    }
    if (t->kind != NodeKind::PointerType && t->kind != NodeKind::ArrayType
        && t->kind != NodeKind::FunctionType && t->kind != NodeKind::BuiltinType
        && !enum_decl_of_type_node(t, false, st, scope)) {
        // An object of a class at a parameter that is of none, with no conversion function to be
        // called for it. The parameter is read first: to find the class of an argument may ask for
        // an instance, and an operator template of another class is a candidate of every operator.
        if (rank == kRankIncompat) return rank;
        const Node* const to = peeled(&param, at);
        if (!to || (to->kind != NodeKind::PointerType && to->kind != NodeKind::MemberPointerType
                    && (to->kind != NodeKind::BuiltinType || to->keyword_id == KeywordId::Auto)
                    && !names_nullptr_type(*to, st, at) && !enum_decl_of_type_node(to, false, st, at))) return rank;
        const Declaration* const from = class_decl_for_type(*t, st, scope, st.instance_registry());
        return from && (!from->ast_node || from->ast_node->kind != NodeKind::EnumDecl)
                       && (verdict_is_closure_class(from)
                               ? function_pointer_reaches_not(*to, st, at)
                               : object_has_no_conversion_function(
                                     *from, (top_cv_quals(arg_type) & kCvConst) != 0, st, to, at, category))
            ? kRankIncompat : rank;
    }
    const StandardSequence s =
        standard_sequence(arg, arg_type, category, param, st, scope, param_scope);
    if (s.state == StandardSequence::State::NotViable) return kRankIncompat;
    if (s.state == StandardSequence::State::Viable
        && (rank == kRankIncompat || rank >= kRankUserConversion)) return s.rank;
    return rank;
}

// Is `arg` a zero literal whose parameter is a pointer? Its conversion is the one
// of a `nullptr`; its type, `int`, has none.
bool null_pointer_constant_for(const Node& arg, const Node& param, SymbolTable& st,
                               const Scope* param_scope, const InstanceRegistry* registry) {
    if (!ast_helpers::is_zero_literal(arg)) return false;
    const Node* p = &param;
    if (p->kind == NodeKind::ReferenceType && !p->children.empty()) p = p->children[0].get();
    p = list_type_core(p, st, param_scope, registry);
    return p && (p->kind == NodeKind::PointerType || p->kind == NodeKind::MemberPointerType);
}

int rank_args_vec(const Declaration& cand,
                   const std::vector<const Node*>& args,
                   SymbolTable& st,
                   const Scope* scope,
                   std::vector<int>* out_ranks,
                   const std::vector<NodePtr>* pre_arg_types,
                   const InstanceRegistry* registry,
                   bool* undecided,
                   bool* ambiguous) {
    int total = 0;
    // Param types are spelled in the candidate's owning_scope. That's
    // the right scope to resolve them through for the cross-scope
    // name-equivalence check inside conversion_rank.
    const Scope* param_scope = cand.owning_scope;
    // Positions at or past the last declared param are matched by a
    // trailing `...`, if the candidate has one. They convert at
    // `kRankEllipsis` and are never type-checked ([expr.call]/12 only
    // applies default argument promotions). A braced list converts to a
    // parameter alone ([over.ics.list]/12).
    const bool c_ellipsis = decl_has_c_ellipsis(cand);
    const int fixed_params = param_count(cand);
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (c_ellipsis && fixed_params >= 0
            && i >= static_cast<std::size_t>(fixed_params)) {
            if (args[i]->kind == NodeKind::InitList) return kRankIncompat;
            if (out_ranks) out_ranks->push_back(kRankEllipsis);
            total += kRankEllipsis;
            continue;
        }
        // w73 — an overload-set argument at a function-pointer
        // parameter converts by [over.over], not by its (absent) type.
        if (const Node* pt = param_type_at(cand, static_cast<int>(i))) {
            const int set_rank =
                rank_function_set_argument(*args[i], *pt, st,
                                           param_scope ? param_scope : scope,
                                           scope);
            if (set_rank == kRankIncompat) return kRankIncompat;
            if (set_rank == kRankExact) {
                if (out_ranks) out_ranks->push_back(kRankExact);
                continue;
            }
        }
        if (args[i]->kind == NodeKind::InitList) {
            const Node* pt = param_type_at(cand, static_cast<int>(i));
            if (!pt) return kRankIncompat;
            const ListConversion seq = list_conversion(*args[i], *pt, st,
                scope, param_scope, registry);
            if (!seq.known && undecided) *undecided = true;
            if (!seq.known || seq.rank == kRankIncompat) return kRankIncompat;
            const bool il = initializer_list_element(*pt, st, param_scope, registry);
            const int r = list_argument_rank(seq.rank, il);
            if (out_ranks) out_ranks->push_back(r);
            total += r;
            continue;
        }
        NodePtr inferred_local;
        const Node* inferred_view = nullptr;
        if (pre_arg_types && i < pre_arg_types->size()) {
            inferred_view = (*pre_arg_types)[i].get();
        } else {
            inferred_local = infer_operand_type(*args[i], st, scope);
            inferred_view = inferred_local.get();
        }
        if (!inferred_view) {
            // Arg's type can't be inferred — overwhelmingly because
            // it references a still-dependent template parameter
            // during primary-template-body resolution. A *concrete*
            // candidate (this function ranks only concretes; templates
            // route through `rank_template_candidate`) with concrete
            // param types cannot legally match an unknown-typed arg,
            // so reject the candidate. Without this rejection the
            // primary-walk would silently pick whichever concrete
            // ranked best by the remaining args, and the substitute
            // step would carry the wrong `resolved_decl` into the
            // instance — see e.g. `array<T,N>::operator==`'s inner
            // `x[i] == y[i]` resolving to `exception_ptr`'s defaulted
            // `operator==` because that's a concrete candidate with
            // no work to do when both args have unknown type. CB-30.
            return kRankIncompat;
        }
        const Node* param_type = param_type_at(cand, static_cast<int>(i));
        if (!param_type) return kRankIncompat;
        // [temp.deduct.call]/2 — an array-reference parameter
        // suppresses the string literal's array-to-pointer decay. This
        // also keeps an already-materialised `f<char, 6>` instance
        // from swallowing a `f("abc")` call: ranked as `const char*`
        // the decayed arg looks compatible with EVERY extent, so the
        // first instance would win every later call site. #353.
        if (NodePtr undecayed =
                undecayed_string_literal_arg(*args[i], *param_type)) {
            inferred_local = std::move(undecayed);
            inferred_view = inferred_local.get();
        }
        const refbind::Category cat = arg_category(*args[i], inferred_view, st, scope);
        if (null_pointer_constant_for(*args[i], *param_type, st, param_scope, registry))
            inferred_view = nullptr_t_builtin_node();
        int r = argument_standard_rank(*inferred_view, *param_type, cat, st,
                                       scope, param_scope);
        r = decided_standard_rank(r, *args[i], *inferred_view, cat, *param_type, st, scope,
                                 param_scope);
        // `std::nullptr_t`, or a class made from a pointer: `A(const char*)`.
        if (r == kRankIncompat && ast_helpers::is_zero_literal(*args[i])) {
            r = argument_standard_rank(*nullptr_t_builtin_node(), *param_type, cat, st,
                                       scope, param_scope);
            if (r != kRankIncompat && r < kRankConversion) r = kRankConversion;
        }
        // [over.best.ics.general]/10 — two conversion functions of which none is the better
        // make the sequence ambiguous, not the candidate unviable.
        if (r == kRankIncompat && ambiguous
            && conversion_is_ambiguous(*args[i], *inferred_view, *param_type, st, scope, param_scope)) {
            r = kRankUserConversion;
            *ambiguous = true;
        }
        if (r == kRankIncompat) return kRankIncompat;
        if (out_ranks) out_ranks->push_back(r);
        total += r;
    }
    return total;
}

}  // namespace overload_internal
