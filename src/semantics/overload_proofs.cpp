// Overload resolution: proofs that a call has no viable candidate, is ambiguous or selects a certain
// constructor (`choose_constructor`).
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"
#include "semantics/bind_capture_types.h"

namespace overload_internal {
namespace {

// #2150 — a parameter position the argument PROVABLY cannot reach,
// whatever the ranker's own reason was ([over.match.viable]/4: no
// implicit conversion sequence exists). Only the fundamental /
// pointer split, where no user-defined conversion can take part:
//   - a pointer (or pointer-to-member) parameter — by value or by
//     reference, a template pattern included (`T*` deduces from no
//     arithmetic argument, [temp.deduct.call]) — against an
//     ARITHMETIC argument that is not a literal (only an integer
//     literal 0 is a null pointer constant, [conv.ptr]/1);
//   - an arithmetic parameter other than `bool` against a pointer
//     argument (pointer → bool is the one boolean conversion).
//   - #2790: a class argument against a pointer / pointer-to-member /
//     fundamental parameter, when the class has no conversion function.
//   - #2864: an enumeration argument against a parameter of ANOTHER
//     enumeration.
//   - an `enum class`, a `nullptr_t` or a pointer to a function against what
//     no standard conversion takes it to (`scalar_families_part`).
// A class parameter, anything unreadable: no proof.
bool builtin_is_arithmetic(const Node& n) {
    if (n.kind != NodeKind::BuiltinType) return false;
    switch (n.keyword_id) {
        case KeywordId::Void:
        case KeywordId::Auto:
        case KeywordId::Nullptr:
            return false;
        default:
            return true;
    }
}

// The namespace-scope enumeration a type NAMES straight (no alias hop),
// or null.
const Declaration* written_namespace_enum(const Node& t) {
    if (t.kind != NodeKind::NameRef && t.kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    if (t.is_dependent || value_category::alias_hop_through_pin(&t)) {
        return nullptr;
    }
    const Node* leaf = &t;
    if (t.kind == NodeKind::QualifiedName && !t.resolved_decl
        && !t.children.empty() && t.children.back()) {
        leaf = t.children.back().get();
    }
    const Declaration* d = leaf->resolved_decl;
    if (!d || d->kind != DeclKind::Type || d->is_dependent
        || d->template_decl_node || !d->ast_node
        || d->ast_node->kind != NodeKind::EnumDecl || !d->owning_scope
        || (d->owning_scope->kind != ScopeKind::Namespace
            && d->owning_scope->kind != ScopeKind::Global)) {
        return nullptr;
    }
    return d;
}

}  // namespace

// `decltype(nullptr)`, also through an alias (`std::nullptr_t`).
bool names_nullptr_type(const Node& t, SymbolTable& st, const Scope* scope) {
    const Node* n = &t;
    if (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName)
        n = peel_type_alias_chain(n, st, scope, st.instance_registry());
    if (n && n->kind == NodeKind::DecltypeExpr && n->children.size() == 1 && n->children[0])
        return ast_helpers::peel_parens(n->children[0].get())->kind == NodeKind::NullPtrLit;
    return n && n->kind == NodeKind::BuiltinType && n->keyword_id == KeywordId::Nullptr;
}

namespace {

// `declval<int*&>()`: a call of a function whose return type is written out.
bool calls_a_spelled_type(const Node& x, SymbolTable& st, const Scope* scope) {
    if (x.kind != NodeKind::CallExpr || x.children.size() != 2 || !x.children[0]
        || !x.children[1]) return false;
    // `T()`: a value of the type.
    const Node* const made = value_category::functional_cast_target(x);
    if (value_category::type_provably_non_reference(made ? made : ast_helpers::peel_cv(x.children[0].get())))
        return true;
    const std::function<bool(const Node&)> names_a_placeholder = [&](const Node& n) {
        return n.kind == NodeKind::DecltypeExpr
            || (n.kind == NodeKind::BuiltinType && n.keyword_id == KeywordId::Auto)
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
                   return c && names_a_placeholder(*c);
               });
    };
    const auto spelled = [&](const Declaration* d) {
        const Node* const r = d && d->kind == DeclKind::Function
            ? value_category::decl_return_slot(*d) : nullptr;
        return r && !names_a_placeholder(*r);
    };
    if (x.resolved_decl) return spelled(x.resolved_decl);
    CallCandidates cc;
    return collect_call_candidates(st, *x.children[0], const_cast<Scope*>(scope),
                                   *x.children[1], nullptr, cc)
        && !cc.functions.empty()
        && std::all_of(cc.functions.begin(), cc.functions.end(), spelled);
}

}  // namespace

// `peel_ref_cv` of what the type stands for: `P` with `using P = int*;` is a pointer.
RefCvShape named_shape(const Node& t, SymbolTable& st, const Scope* scope) {
    RefCvShape s = peel_ref_cv(t);
    if (!s.core || (s.core->kind != NodeKind::NameRef && s.core->kind != NodeKind::QualifiedName
                    && s.core->kind != NodeKind::TemplateId)) return s;
    const Node* const target = peel_type_alias_chain(s.core, st, scope, st.instance_registry());
    if (!target || target == s.core || tree_has_dependent_name_ref(*target)) return s;
    const RefCvShape u = peel_ref_cv(*target);
    if (!u.core) return s;
    s.is_rvalue_ref = s.is_ref && u.is_ref ? s.is_rvalue_ref && u.is_rvalue_ref   // [dcl.ref]/6
                                           : s.is_rvalue_ref || u.is_rvalue_ref;
    s.is_ref |= u.is_ref;
    s.is_const |= u.is_const;
    s.other_wrapper |= u.other_wrapper;
    s.core = u.core;
    return s;
}

namespace {

// What a type is to the standard conversions ([conv.general]) when it is no class: aliases
// followed, `None` for a class, a dependent name and `std::nullptr_t`.
struct ScalarFamily {
    enum { None, Arithmetic, Bool, Enum, Pointer, Member, Function } kind = None;
    int function = -1;   // a pointer to a function: 1, to an object or `void`: 0, not known: -1
    bool scoped = false;   // `enum class`: converts to nothing
};
ScalarFamily scalar_family(const Node* t, SymbolTable& st, const Scope* scope) {
    const auto bare = [&](const Node* n) {
        for (int hop = 0; n && hop < 16; ++hop) {
            const Node* const next = peel_type_alias_chain(peel_ref_cv(*n).core, st, scope,
                                                           st.instance_registry());
            if (!next || next == n) return next;
            n = next;
        }
        return n;
    };
    ScalarFamily out;
    t = bare(t);
    if (!t) return out;
    const auto pointee = [&](const NodePtr& n) {
        const Node* const to = n ? bare(n.get()) : nullptr;
        if (!to) return -1;
        if (to->kind == NodeKind::FunctionType) return 1;
        return (to->kind == NodeKind::BuiltinType && to->keyword_id != KeywordId::Auto)
                || to->kind == NodeKind::PointerType || to->kind == NodeKind::ArrayType
                || to->kind == NodeKind::MemberPointerType || class_decl_for_type(*to, st, scope, st.instance_registry())
            ? 0 : -1;
    };
    if (builtin_is_arithmetic(*t)) {
        out.kind = t->keyword_id == KeywordId::Bool ? ScalarFamily::Bool : ScalarFamily::Arithmetic;
    } else if (const Declaration* const e = enum_decl_of_type_node(t, false, st, scope)) {
        out.kind = ScalarFamily::Enum;
        out.scoped = is_scoped_enumeration(*e);
    } else if (t->kind == NodeKind::PointerType && !t->children.empty()) {
        out.kind = ScalarFamily::Pointer;
        out.function = pointee(t->children[0]);
    } else if (t->kind == NodeKind::MemberPointerType && !t->children.empty()) {
        out.kind = ScalarFamily::Member;
        out.function = pointee(t->children[0]);
    } else if (t->kind == NodeKind::FunctionType) {
        out.kind = ScalarFamily::Function;
        out.function = 1;
    }
    return out;
}

}  // namespace

// Could `t`, what a conversion function gives, be a function or a pointer to one?
bool may_name_a_function(const Node& t, SymbolTable& st, const Scope* scope) {
    const ScalarFamily f = scalar_family(&t, st, scope);
    return f.kind == ScalarFamily::Function || (f.kind == ScalarFamily::Pointer && f.function != 0)
        || (f.kind == ScalarFamily::None && !names_nullptr_type(t, st, scope)
            && !class_decl_for_type(*peel_ref_cv(t).core, st, scope, st.instance_registry()));
}

namespace {

bool names_a_pointer_to_member(const Node& type, SymbolTable& st, const Scope* scope) {
    return scalar_family(ast_helpers::peel_cv(&type), st, scope).kind == ScalarFamily::Member;
}

}  // namespace

// The template argument `value` is no converted constant expression of the type `type` of its parameter
// ([temp.arg.nontype]/1, [expr.const]/18): `0` for a pointer, `nullptr` or `2.5` for an `int`, `300` for a `char`.
bool constant_does_not_convert(const Node& value, const Node& type, SymbolTable& st, const Scope* scope,
                               const Scope* type_scope) {
    if (tree_has_dependent_name_ref(type) || tree_has_dependent_name_ref(value) || type_contains_auto_anchor(type))
        return false;
    const NodePtr of = infer_operand_type(*ast_helpers::peel_parens(&value), st, scope, st.instance_registry());
    if (!of || tree_has_dependent_name_ref(*of) || type_contains_auto_anchor(*of)) return false;
    const ScalarFamily to = scalar_family(&type, st, type_scope), from = scalar_family(of.get(), st, scope);
    const bool from_null = names_nullptr_type(*peel_ref_cv(*of).core, st, scope);
    if (ast_helpers::peel_cv(&type)->kind != NodeKind::ReferenceType) {
        // Not an enumeration, which has a declaration as well and no family behind a `decltype(e)`.
        const auto class_of = [&](const Node& t, const Scope* in) -> const Declaration* {
            const Declaration* const d = class_decl_for_type(t, st, in, st.instance_registry());
            return d && d->ast_node && d->ast_node->kind != NodeKind::EnumDecl ? d : nullptr;
        };
        const Declaration* const given = from.kind != ScalarFamily::None ? nullptr : class_of(*peel_ref_cv(*of).core, scope);
        const Declaration* const made = to.kind != ScalarFamily::None ? nullptr : class_of(type, type_scope);
        if (given && to.kind != ScalarFamily::None) return class_provably_has_no_conversion_function(*given, st);   // `P{4}` for an `int`
        const bool other = made && !made->is_template && (given ? !given->is_template && given->ast_node != made->ast_node
            && !derives_from(given, made, st) && class_provably_has_no_conversion_function(*given, st)
            : from.kind != ScalarFamily::None);
        if (other) return converting_constructor_takes(value, type, st, scope, type_scope) == false;
    }
    if (ast_helpers::peel_cv(&type)->kind == NodeKind::ReferenceType
        || (to.kind == ScalarFamily::None && !names_nullptr_type(type, st, type_scope))
        || (from.kind == ScalarFamily::None && !from_null && of->kind != NodeKind::ArrayType)) return false;
    if (to.kind == ScalarFamily::Member) return from.kind != ScalarFamily::Member && !from_null;
    if (from.kind == ScalarFamily::Member) return true;
    if (to.kind == ScalarFamily::Pointer && !from_null && of->kind != NodeKind::ArrayType
        && from.kind != ScalarFamily::Pointer && from.kind != ScalarFamily::Function) return true;
    const StandardSequence s = sequence_from_result(*of, type, st, scope, type_scope);
    if (s.state != StandardSequence::State::Viable) return s.state == StandardSequence::State::NotViable;
    if (s.to_bool || s.to_void || s.from_class) return true;
    if (to.kind != ScalarFamily::Arithmetic && to.kind != ScalarFamily::Bool) return false;
    const target::TargetInfo& ti = st.target_info();
    const Node& source = *peel_ref_cv(*of).core;
    const bool floating = semantics::is_floating_nttp_type(type, ti);
    if (floating != semantics::is_floating_nttp_type(source, ti)) return true;
    if (floating) {   // the value has to be one of the type (P1467)
        const NodePtr is = semantics::fold_floating_constant_as(value, source, ti);
        const NodePtr made = is ? semantics::fold_floating_constant_as(value, type, ti) : nullptr;
        const NodePtr back = made ? semantics::fold_floating_constant_as(*made, source, ti) : nullptr;
        return is && (!back || !semantics::same_float_literal_value(*back, *is));
    }
    if (from.kind == ScalarFamily::Enum) {   // a value above that of the type; one below may be one of 64 bits
        const std::optional<target::IntKind> kind = semantics::integral_type_kind(type);
        const std::optional<std::int64_t> is = kind ? semantics::nttp_value(value, ti) : std::nullopt;
        return is && *is >= 0 && !semantics::int_kind_holds_value(*kind, *is, /*is_u64=*/false, ti);
    }
    return list_conversion_provably_narrows(value, *of, type, st, scope);
}

// No standard conversion takes a pointer to a function to the type `param`, whichever it is.
bool function_pointer_reaches_not(const Node& param, SymbolTable& st, const Scope* scope) {
    const ScalarFamily f = scalar_family(&param, st, scope);
    switch (f.kind) {
    case ScalarFamily::Arithmetic: case ScalarFamily::Enum: case ScalarFamily::Member: return true;
    case ScalarFamily::Pointer: return f.function == 0;
    case ScalarFamily::None: {
        const Node* const core = peel_ref_cv(param).core;
        if (!core || tree_has_dependent_name_ref(param)) return false;
        const Declaration* const cls = class_decl_for_type(*core, st, scope, st.instance_registry());
        return names_nullptr_type(*core, st, scope) || core->kind == NodeKind::ArrayType
            || (cls && cls->kind == DeclKind::Type && !cls->is_template && cls->ast_node
                && cls->ast_node->kind == NodeKind::ClassDecl);
    }
    default: return false;
    }
}

namespace {

// No standard conversion takes a value of the type `from` to `to`: `int E::*` to a number,
// a function to an `int*`, a pointer to an enumeration, `std::nullptr_t` or an `enum class` to
// `bool`. False for what a null pointer constant could do.
bool scalar_families_part(const Node& from, const Node& to, SymbolTable& st, const Scope* scope) {
    using F = ScalarFamily;
    const F p = scalar_family(&to, st, scope);
    if (p.kind == F::None) return false;
    const RefCvShape source = peel_ref_cv(from);
    F a = scalar_family(source.core, st, scope);
    const bool number_to = p.kind == F::Arithmetic || p.kind == F::Bool;
    if ((number_to && a.kind == F::Enum && a.scoped)
        || ((number_to || p.kind == F::Enum) && source.core && names_nullptr_type(*source.core, st, scope)))
        return true;
    if (p.kind == F::Bool) return false;
    if (source.core && source.core->kind == NodeKind::ArrayType) {
        a.kind = F::Pointer;
        a.function = 0;
    }
    if (a.kind == F::None) return false;
    const bool differ = a.function >= 0 && p.function >= 0 && a.function != p.function;
    const bool number = a.kind == F::Arithmetic || a.kind == F::Bool;
    switch (p.kind) {
    case F::Enum: return a.kind != F::Enum;
    case F::Arithmetic: return !number && a.kind != F::Enum;
    case F::Pointer: return a.kind == F::Member || a.kind == F::Enum || (!number && differ);
    case F::Member: return a.kind != F::Member ? !number : differ;
    case F::Function: return a.kind != F::Function && !(a.kind == F::Pointer && a.function != 0);
    default: return false;
    }
}

}  // namespace

bool param_provably_unreachable(const Node& param_type, const Node& arg_type,
                                const Node& arg, SymbolTable& st,
                                const Scope* scope) {
    const RefCvShape p = named_shape(param_type, st, scope);
    const RefCvShape a = named_shape(arg_type, st, scope);
    if (!p.core || !a.core) return false;
    if (scalar_families_part(arg_type, param_type, st, scope)) return true;
    // #2864 — two DIFFERENT enumerations: no standard conversion yields
    // an enumeration ([conv.integral] takes an unscoped one to an
    // integer type only, [conv.prom] likewise) and neither type has a
    // constructor or a conversion function, so no implicit conversion
    // sequence exists, by value or by reference ([over.best.ics],
    // [dcl.init.ref]/5). Two declarations of one enumeration (an opaque
    // declaration and its definition) share name and scope.
    if (const Declaration* pe = written_namespace_enum(*p.core)) {
        if (const Declaration* ae = written_namespace_enum(*a.core)) {
            if (pe != ae && (pe->name != ae->name
                             || pe->owning_scope != ae->owning_scope)) {
                return true;
            }
        }
    }
    // Nothing but a null pointer constant converts to `std::nullptr_t` ([conv.ptr]/1).
    const bool to_nullptr = names_nullptr_type(*p.core, st, scope);
    if (to_nullptr
        && (a.core->kind == NodeKind::PointerType || a.core->kind == NodeKind::MemberPointerType
            || a.core->kind == NodeKind::ArrayType || a.core->kind == NodeKind::FunctionType
            || written_namespace_enum(*a.core)
            || (builtin_is_arithmetic(*a.core) && !ast_helpers::is_zero_literal(arg))))
        return true;
    // #2790 — a CLASS argument against a pointer, pointer-to-member or
    // fundamental parameter (by value or by reference): only a
    // conversion function of the class could bridge the two
    // ([over.best.ics]/6, [over.ics.user]; a `T*` pattern deduces from
    // no class, [temp.deduct.call]), so a complete non-template class
    // that declares none, itself or in a base, reaches none of them.
    if ((p.core->kind == NodeKind::PointerType
         || p.core->kind == NodeKind::MemberPointerType
         || (p.core->kind == NodeKind::FunctionType && p.is_ref)
         || to_nullptr || enum_decl_of_type_node(p.core, false, st, scope)
         || (p.core->kind == NodeKind::BuiltinType
             && p.core->keyword_id != KeywordId::Auto
             && p.core->keyword_id != KeywordId::Void))
        && (a.core->kind == NodeKind::NameRef
            || a.core->kind == NodeKind::QualifiedName
            || a.core->kind == NodeKind::TemplateId)) {
        const InstanceRegistry* registry = st.instance_registry();
        const Declaration* cls = class_decl_for_type(*a.core, st, scope, registry);
        if (cls && cls->kind == DeclKind::Type && !cls->is_template
            && !cls->template_decl_node && cls->ast_node
            && cls->ast_node->kind == NodeKind::ClassDecl
            && !class_has_unfolded_operator_member(cls)) {
            // Nor does one whose result no standard conversion takes there:
            // `operator unsigned()` for a pointer.
            ConversionTarget target{to_nullptr ? *nullptr_t_builtin_node() : *p.core, st, scope};
            target.argument = true;
            if (class_has_no_conversion_function(*cls, 0, &st, registry, &target)) return true;
            // A closure declares none; the one it has is asked by its call operator ([expr.prim.lambda.closure]/8).
            bool waits = false;
            const Declaration* const called = p.core->kind == NodeKind::PointerType && !p.core->children.empty() && p.core->children[0]
                    && p.core->children[0]->kind == NodeKind::FunctionType && verdict_is_closure_class(cls)
                ? closure_call_operator(*cls) : nullptr;
            if (called && !tree_has_dependent_name_ref(*p.core)
                && !closure_converts_to(*a.core, arg_type, *cls, *p.core, st, scope, &waits) && !waits) return true;
        }
    }
    if ((p.core->kind == NodeKind::PointerType
         || p.core->kind == NodeKind::MemberPointerType)
        && builtin_is_arithmetic(*a.core)
        && !ast_helpers::is_zero_literal(arg)) {
        return true;
    }
    if (a.core->kind == NodeKind::PointerType
        && builtin_is_arithmetic(*p.core)
        && p.core->keyword_id != KeywordId::Bool) {
        return true;
    }
    // A reference to an array (`T (&)[N]`, `const int (&)[3]`) binds to an
    // array alone: no conversion yields one but a class's conversion function
    // ([dcl.init.ref]/5, [conv.array] goes the other way), and the pattern
    // deduces from no other type ([temp.deduct.call]/4).
    if (p.is_ref && p.core->kind == NodeKind::ArrayType) {
        // An expression of other kinds may be typed as its decayed array
        // (`"abc"`, `b ? "abc" : "abd"`, a call of `auto& f() { return "abc"; }`).
        const Node* x = &arg;
        while (x->kind == NodeKind::ParenExpr && !x->children.empty() && x->children[0]) {
            x = x->children[0].get();
        }
        const bool pointer_known = x->kind == NodeKind::NameRef
            || x->kind == NodeKind::MemberAccess || x->kind == NodeKind::UnaryOp
            || x->kind == NodeKind::NamedCast || calls_a_spelled_type(*x, st, scope);
        // `int (&)[3]` and an `int[2]`; a bound that is left out takes any.
        const auto bound = [](const Node& array) -> const Node* {
            const Node* n = array.children.size() > 1 ? array.children[1].get() : nullptr;
            return n && n->kind == NodeKind::IntegerLit ? n : nullptr;
        };
        if (a.core->kind == NodeKind::ArrayType) {
            const Node* const pb = bound(*p.core);
            const Node* const ab = bound(*a.core);
            if (pb && ab && pb->int_value != ab->int_value) return true;
            const RefCvShape pe = peel_ref_cv(*p.core->children[0]);
            const RefCvShape ae = peel_ref_cv(*a.core->children[0]);
            std::string sp, sa;
            return pe.core && ae.core && builtin_is_arithmetic(*pe.core) && builtin_is_arithmetic(*ae.core)
                && canonical::spell(*pe.core, sp, st.target_info())
                && canonical::spell(*ae.core, sa, st.target_info()) && sp != sa;
        }
        // The pattern deduces from no class, whatever the class converts to.
        if (tree_has_dependent_name_ref(*p.core)) {
            const Declaration* const cls = class_decl_for_type(*a.core, st, scope, st.instance_registry());
            if (cls && cls->kind == DeclKind::Type && cls->ast_node
                && cls->ast_node->kind == NodeKind::ClassDecl) return true;
        }
        const Declaration* const cls = class_decl_for_type(*a.core, st, scope, st.instance_registry());
        ConversionTarget target{param_type, st, scope};
        target.argument = true;
        return (a.core->kind == NodeKind::PointerType && pointer_known)
            || a.core->kind == NodeKind::MemberPointerType
            || a.core->kind == NodeKind::FunctionType
            || builtin_is_arithmetic(*a.core) || written_namespace_enum(*a.core)
            || names_nullptr_type(*a.core, st, scope)
            || (cls && cls->kind == DeclKind::Type && !cls->is_template && !cls->template_decl_node
                && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl
                && !class_has_unfolded_operator_member(cls)
                && class_has_no_conversion_function(*cls, 0, &st, st.instance_registry(), &target));
    }
    return false;
}

// #2150 r2 — [dcl.fct.default]/4: the default arguments of a function
// are the UNION of those its declarations in a scope supply
// (`int f(long, int); int f(long, int = 1);` is callable with one
// argument). The candidate set is already collapsed to one survivor per
// function. Its default carry (`carry_default_args_forward`) handles
// the declarations it collapses, but does not merge every declaration
// considered by this conservative completeness proof. Here every
// declaration that MAY be the same
// function — same name, same template-ness, same parameter count, in
// the lookup's raw result or the declaring scope's own bucket — lends
// its defaulted positions; over-approximating "the same function" only
// adds defaults, so the arity proof can only get weaker (one-sided).
// -1 when a parameter list cannot be read.
int merged_param_count_min(SymbolTable& st, const Declaration& d,
                           const std::vector<const Declaration*>& raw) {
    const int pc = param_count(d);
    if (pc < 0) return -1;
    std::vector<bool> defaulted(static_cast<std::size_t>(pc), false);
    auto lend_list = [&](const Node* pl) -> bool {
        if (!pl) return false;
        std::size_t k = 0;
        for (const auto& c : pl->children) {
            if (!c || c->kind != NodeKind::ParamDecl) continue;
            if (k >= defaulted.size()) return false;
            if (c->children.size() >= 3 || c->is_pack) defaulted[k] = true;   // a pack takes none
            ++k;
        }
        return k == defaulted.size();
    };
    auto lend = [&](const Declaration& x) -> bool {
        return lend_list(function_param_list_node(x));
    };
    if (!lend(d)) return -1;
    // r3 — an OUT-OF-LINE definition (`int A::f(long a, int b = 2) { … }`,
    // `int N::f(…) { … }`) binds to no Declaration, so neither list
    // below holds it, yet its defaults are added to the declaration's
    // ([dcl.fct.default]/4,6). Every qualified declarator of the same
    // leaf name and parameter count whose qualifier names the scope
    // `d` is declared in (or an enclosing scope of which that one is
    // an inline namespace, or a qualifier the scope builder could not
    // resolve) lends its defaults (over-approximation, as above); one
    // whose list cannot be read → no proof.
    auto owner_may_be_d_scope = [&](const Scope* owner) -> bool {
        if (!owner) return true;
        for (const Scope* s = d.owning_scope; s; s = s->parent) {
            if (s == owner) return true;
            if (!s->is_inline_namespace) break;
        }
        return false;
    };
    for (const SymbolTable::OutOfLineFunction& ool :
         st.out_of_line_functions_named(d.name)) {
        if (!owner_may_be_d_scope(ool.owner)) continue;
        const Node* const list = ool.fn ? function_param_list_node(*ool.fn) : nullptr;
        if (!list) return -1;
        int n = 0;
        for (const auto& c : list->children) {
            if (!c) return -1;
            if (c->kind == NodeKind::PackExpansion || c->is_pack) return -1;
            if (c->kind == NodeKind::ParamDecl) ++n;
        }
        if (n != pc) continue;
        if (!lend_list(list)) return -1;
    }
    auto consider = [&](const Declaration* x) -> bool {
        // A class declares a member function once ([class.mem.general]/6).
        if (x && x->owning_scope == d.owning_scope && scope_pred::is_class(d.owning_scope)) return true;
        if (!x || x == &d || x->kind != DeclKind::Function
            || x->name != d.name || x->is_template != d.is_template
            || param_count(*x) != pc) {
            return true;
        }
        return lend(*x);
    };
    for (const Declaration* x : raw) {
        if (!consider(x)) return -1;
    }
    if (d.owning_scope) {
        if (const auto* own = d.owning_scope->find_direct(d.name)) {
            for (const Declaration* x : *own) {
                if (!consider(x)) return -1;
            }
        }
    }
    int required = pc;
    while (required > 0 && defaulted[static_cast<std::size_t>(required - 1)]) {
        --required;
    }
    return required;
}

bool param_list_has_pack(const Declaration& d) {
    if (!d.ast_node) return true;
    const Node& fn = *d.ast_node;
    const std::size_t pl_idx =
        (fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl) ? 1 : 2;
    if (fn.children.size() <= pl_idx || !fn.children[pl_idx]
        || fn.children[pl_idx]->kind != NodeKind::ParamList) {
        return true;
    }
    for (const auto& c : fn.children[pl_idx]->children) {
        if (!c) return true;
        if (c->kind == NodeKind::ParamDecl && c->is_pack) return true;
        if (c->kind == NodeKind::PackExpansion) return true;
    }
    return false;
}

}  // namespace overload_internal

// Has the constructor `d` of `cls` the parameter types of the definition `fn`?
static bool same_parameter_types(const Node& fn, const Scope* cls, const Declaration& d, SymbolTable& st) {
    const Node *const a = function_param_list_node(fn), *const b = function_param_list_node(d);
    return a && b && std::equal(a->children.begin(), a->children.end(), b->children.begin(), b->children.end(),
        [&](const NodePtr& x, const NodePtr& y) {
            const Node* const p = x ? ast_helpers::child_at(*x, 0) : nullptr;
            const Node* const q = y ? ast_helpers::child_at(*y, 0) : nullptr;
            const auto bare = [&](const Node* t) {
                return ast_helpers::peel_cv(peel_type_alias_chain(t, st, cls, st.instance_registry())); };
            return p && q && bare(p) && bare(q) && types_equal_with_identity(*bare(p), *bare(q), st.target_info());
        });
}

void carry_out_of_line_default_args(SymbolTable& st) {
    for (const auto& [leaf, functions] : st.out_of_line_functions()) {
        for (const SymbolTable::OutOfLineFunction& ool : functions) {
            const Node* fn = ool.fn;
            const Node* const list = fn && ool.owner ? function_param_list_node(*fn) : nullptr;
            if (!list) continue;
            const auto& params = list->children;
            if (std::none_of(params.begin(), params.end(), [](const NodePtr& p) {
                    return p && p->kind == NodeKind::ParamDecl && p->children.size() >= 3;
                })) continue;
            const auto* named = ool.owner->find_direct(leaf);
            if (!named) continue;
            Declaration definition;
            definition.name = leaf;
            definition.kind = DeclKind::Function;
            definition.ast_node = fn;
            std::vector<const Declaration*> same_arity, same_list;
            for (const Declaration* d : *named) {
                if (!d || d->kind != DeclKind::Function || d->is_template || !d->ast_node
                    || d->ast_node == fn
                    || param_count(*d) != static_cast<int>(params.size())
                    || (d->ast_node->keyword_id == KeywordId::Const) != (fn->keyword_id == KeywordId::Const)
                    || d->ast_node->is_volatile_method != fn->is_volatile_method) continue;
                same_arity.push_back(d);
                if (fn->kind == NodeKind::CtorDef ? same_parameter_types(*fn, ool.owner, *d, st)
                                                  : function_param_lists_equal(&definition, d, &st.target_info()))
                    same_list.push_back(d);
            }
            const auto& target = same_list.empty() ? same_arity : same_list;
            if (target.size() == 1) carry_default_args_forward(&definition, target.front());
        }
    }
}

bool call_has_excess_explicit_template_args(SymbolTable& st,
                                            const Node& call,
                                            Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList) {
        return false;
    }
    const Node& callee = *call.children[0];
    const Node* tpl_args = explicit_template_args_of(callee);
    if (!tpl_args) return false;
    if (callee.is_dependent || tree_has_dependent_name_ref(call)) return false;
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, *call.children[1],
                                 nullptr, cc)) {
        return false;
    }
    if (cc.went_callable_object || cc.res.is_ambiguous) return false;
    if (!explicit_args_exceed_every_candidate(cc.functions, tpl_args,
                                              nullptr)) {
        return false;
    }
    std::vector<NodePtr> arg_types;
    for (const Node* a : cc.args_v) {
        arg_types.push_back(a ? infer_operand_type(*a, st, scope, nullptr)
                              : nullptr);
    }
    return adl_set_complete(callee, arg_types, cc.args_v.size(), st.target_info());
}

namespace overload_internal {
namespace {

bool member_call_provably_ambiguous(const MemberCallSet& m,
                                    SymbolTable& st, const Scope* scope);
bool args_may_be_bit_fields(const std::vector<const Node*>& args,
                            SymbolTable& st, const Scope* scope);
bool takes_the_object_as(const Declaration& a, const Declaration& b);
refbind::Category known_argument_category(const Node& arg, const Node& type,
                                          const DeducedTypeView& view, SymbolTable& st,
                                          const Scope* scope);
bool takes_worse_where_identity(SymbolTable& st, const Declaration& best, const Declaration& d,
                                 const std::vector<const Node*>& args,
                                 const std::vector<NodePtr>& arg_types, const Scope* scope);
bool deduces_one_class(SymbolTable& st, const Declaration& d, const std::vector<const Node*>& args,
                       const std::vector<NodePtr>& arg_types, const Scope* scope);
bool takes_each_argument_as_it_is(SymbolTable& st, const Declaration& best,
                                  const std::vector<const Node*>& args,
                                  const std::vector<NodePtr>& arg_types, const Scope* scope);
bool plain_signature(const Declaration& d, bool bounds = false, bool members = false);
bool plain_but_for_constraints(const Declaration& d, bool bounds = false, bool members = false, bool packs = false,
                               bool defaults = false);
int parameters_before_a_pack(const Declaration& d);
bool names_a_parameter_out_of_deduction(const Declaration& d, const Node& n);
bool reference_refuses_argument(SymbolTable& st, const Declaration& d, const Node& param,
                                const Node& arg, const Node& arg_type, const Scope* scope);
// `It<R>` with `template <class C> using It = decltype(begin(dv<C&>()));`, or an alias of it.
bool stands_for_a_decltype(const Node& t, SymbolTable& st, const Scope* scope) {
    const Node* cur = &t;
    for (int hop = 0; cur && hop < 16; ++hop) {
        const bool id = cur->kind == NodeKind::TemplateId;
        if (!id && cur->kind != NodeKind::NameRef && cur->kind != NodeKind::QualifiedName)
            return cur->kind == NodeKind::DecltypeExpr;
        const Node* const next = id ? type_behind_alias_template(*cur, st, /*of_decltype=*/false)
                                    : alias_target_type(*cur, st, scope);
        if (!next || next == cur) return id && type_behind_alias_template(*cur, st);
        cur = next;
    }
    return false;
}

// The ranker knows how to read `t`, written in the signature of `d` (null: the type of an
// argument): built-in types, classes, enumerations, specialisations of a class template,
// pointers, references and arrays of them, and the template parameters of `d`.
bool type_is_modelled(const Node* t, const Declaration* d, SymbolTable& st, const Scope* scope, int depth = 0) {
    if (!t || depth > 16) return false;
    const auto names_a_parameter = [&](const Node& n) {
        return d && n.kind == NodeKind::NameRef && is_template_parameter_of(*d, n.text);
    };
    switch (t->kind) {
    case NodeKind::BuiltinType:
        return t->keyword_id != KeywordId::Auto && t->keyword_id != KeywordId::Decltype;
    case NodeKind::PackExpansion:
        return d && !t->children.empty() && type_is_modelled(t->children[0].get(), d, st, scope, depth + 1);
    case NodeKind::DecltypeExpr:
        return t->children.size() == 1 && t->children[0] && t->children[0]->kind == NodeKind::NullPtrLit;
    case NodeKind::FunctionType:
        return t->children.size() == 2 && t->children[0] && t->children[1] && t->children[1]->kind == NodeKind::ParamList
            && type_is_modelled(t->children[0].get(), d, st, scope, depth + 1)
            && std::all_of(t->children[1]->children.begin(), t->children[1]->children.end(), [&](const NodePtr& p) {
                   return p && ((p->kind == NodeKind::VariadicEllipsis && !d)
                                || (p->kind == NodeKind::ParamDecl && !p->is_pack && p->children.size() == 1
                                    && type_is_modelled(p->children[0].get(), d, st, scope, depth + 1))); });
    case NodeKind::MemberPointerType:
        return t->children.size() == 2 && type_is_modelled(t->children[0].get(), d, st, scope, depth + 1)
            && type_is_modelled(t->children[1].get(), d, st, scope, depth + 1);
    case NodeKind::ArrayType:
        if (t->children.size() > 1 && t->children[1] && t->children[1]->kind != NodeKind::IntegerLit
            && !names_a_parameter(*t->children[1])) return false;
        [[fallthrough]];
    case NodeKind::QualifiedType: case NodeKind::ReferenceType: case NodeKind::PointerType:
        return !t->children.empty() && type_is_modelled(t->children[0].get(), d, st, scope, depth + 1);
    case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId: {
        if (names_a_parameter(*t)) return true;
        // The deduction of the ranker does not look through each of these, so its "no" is no proof.
        if (stands_for_a_decltype(*t, st, scope)) return false;
        const Node* const next = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (next && next != t) return type_is_modelled(next, nullptr, st, scope, depth + 1);
        const Node* name = t;
        if (t->kind == NodeKind::TemplateId) {
            if (t->children.size() != 2 || !t->children[0] || !t->children[1]
                || !std::all_of(t->children[1]->children.begin(), t->children[1]->children.end(), [&](const NodePtr& a) {
                       return a && (a->kind == NodeKind::IntegerLit || a->kind == NodeKind::BoolLit || a->kind == NodeKind::CharLit
                                    || type_is_modelled(a.get(), d, st, scope, depth + 1))
                           && (a->kind != NodeKind::PackExpansion || a == t->children[1]->children.back());
                   })) return false;
            name = t->children[0].get();
        }
        const Declaration* named = name->resolved_decl;
        if (!named && name->kind == NodeKind::QualifiedName && !name->children.empty() && name->children.back())
            named = name->children.back()->resolved_decl;
        if (!named && name->kind == NodeKind::NameRef && scope) {
            LookupRequest req;
            req.path = {name->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            const LookupResult found = lookup(st, req);
            if (!found.is_ambiguous && found.candidates.size() == 1) named = found.candidates.front();
        }
        if (named && named->kind == DeclKind::Enumerator) return !d && depth > 0;   // a template argument
        return named && named->kind == DeclKind::Type && named->ast_node
            && (t->kind == NodeKind::TemplateId ? named->is_template && named->ast_node->kind == NodeKind::ClassDecl
                    : !named->is_template && (named->ast_node->kind == NodeKind::ClassDecl
                                              || named->ast_node->kind == NodeKind::EnumDecl));
    }
    default:
        return false;
    }
}

// `template<class... T> void f(T...);`
bool takes_one_pack(const Declaration& d) {
    const Node* const head = d.template_decl_node && !d.template_decl_node->children.empty()
        ? d.template_decl_node->children[0].get() : nullptr;
    return d.is_template && d.kind == DeclKind::Function && d.ast_node && head && head->children.size() == 1
        && head->children[0] && head->children[0]->kind == NodeKind::TemplateTypeParam
        && head->children[0]->is_pack && param_count(d) == 1 && param_list_has_pack(d);
}

}  // namespace

// A parameter `W<int>` of `d` for an argument of another type: only the complete class `W<int>` tells what converts to it.
static bool waits_for_class_of_parameter(const Declaration& d, const Node& param, const Node& arg_type, SymbolTable& st) {
    return !tree_has_dependent_name_ref(param)
        && !same_canonical_type(strip_cv_ref(param), strip_cv_ref(arg_type), st.target_info())
        && request_associated_classes(param, st, d.owning_scope);
}

// The ranker's word on this call is a proof: every argument and every parameter of every
// candidate, but one that is `refused` by a proof of its own, is of a type it models, and no
// argument is more than its type says (a null pointer constant, a string literal, a bit-field).
// `reads_it`: is the constraint of a function, not one of sizes alone, known to hold and to order nothing?
// `zeros`: a `0` is ranked as what it is, a number and a null pointer constant.
// `packs`: templates with packs are read, which the ranker does not order for certain.
// `defaults`: `reads_it` answers for a template with default arguments, too, `enable_if_t<c<T>, int> = 0`.
bool ranker_models_the_call(const std::vector<const Declaration*>& functions, const std::vector<const Node*>& args,
                            const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope,
                            const std::function<bool(const Declaration*)>& refused, bool members,
                            const std::function<bool(const Declaration&)>& reads_it, bool zeros,
                            bool packs, bool defaults) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* a = args[i];
        while (a->kind == NodeKind::ParenExpr && !a->children.empty() && a->children[0]) a = a->children[0].get();
        const bool number = (a->kind == NodeKind::IntegerLit && (zeros || !ast_helpers::is_zero_literal(*a)))
            || a->kind == NodeKind::FloatLit || a->kind == NodeKind::CharLit || a->kind == NodeKind::BoolLit;
        if (!number && a->kind != NodeKind::NameRef && a->kind != NodeKind::NamedCast && a->kind != NodeKind::CastExpr
            && !calls_a_spelled_type(*a, st, scope)) return false;
        if (!type_is_modelled(arg_types[i].get(), nullptr, st, scope)) return false;
        const RefCvShape shape = peel_ref_cv(*arg_types[i]);
        const Node* const object = peel_type_alias_chain(shape.core, st, scope, st.instance_registry());
        // The ranker does not take `const decltype(nullptr)` for the identity of `decltype(nullptr)`.
        if (object && ((object->kind == NodeKind::TemplateId
                        && !class_instance_for_type(*object, st, scope, st.instance_registry()))
                       || (object->kind == NodeKind::BuiltinType && object->keyword_id == KeywordId::Nullptr
                           && (shape.is_const || shape.other_wrapper)))) return false;
    }
    // A conversion function that returns an lvalue binds no `P&&`; the ranker takes it.
    const std::function<bool(const Declaration*, int)> converts_to_lvalue = [&](const Declaration* cls, int depth) {
        return cls && depth < 16
            && ((cls->introduced_scope && refbind::class_has_lvalue_ref_conversion(*cls))
                || std::any_of(cls->bases.begin(), cls->bases.end(),
                               [&](const Declaration* b) { return converts_to_lvalue(b, depth + 1); }));
    };
    std::vector<char> lvalue_conversion;
    for (const NodePtr& t : arg_types)
        lvalue_conversion.push_back(converts_to_lvalue(class_decl_for_type(*t, st, scope, st.instance_registry()), 0));
    // The ranker refuses this binding to a reference without having read the conversion: from
    // a class, or by a constructor template.
    const auto binding_unread = [&](const Declaration& d, const Node& p, std::size_t i) {
        if (d.is_template || p.kind != NodeKind::ReferenceType) return false;
        const Declaration* const from = class_decl_for_type(strip_cv_ref(*arg_types[i]), st, scope,
                                                            st.instance_registry());
        const Declaration* const to = class_decl_for_type(strip_cv_ref(p), st, d.owning_scope, st.instance_registry());
        const auto is_class = [](const Declaration* c) {
            return c && c->ast_node && c->ast_node->kind != NodeKind::EnumDecl;
        };
        if (!is_class(from)) {
            if (!is_class(to)) return false;
            const auto ctors = class_constructor_candidates(*to, &st);
            if (std::none_of(ctors.begin(), ctors.end(), [](const Declaration* c) { return c && c->is_template; }))
                return false;
        }
        const refbind::Result bound = refbind::ref_binding(
            *arg_types[i], top_cv_quals(*arg_types[i]), arg_category(*args[i], arg_types[i].get(), st, scope),
            p, st, scope, d.owning_scope, true);
        return bound.verdict == refbind::Verdict::Unknown && bound.rank == kRankIncompat;
    };
    const auto modelled = [&](const Declaration& d) {
        if (!plain_signature(d, /*bounds=*/true, members)
            && !(packs && !d.associated_constraints() && plain_but_for_constraints(d, /*bounds=*/true, members, packs))
            && !(reads_it && plain_but_for_constraints(d, /*bounds=*/true, members, false, defaults) && reads_it(d))
            && !(takes_one_pack(d) && !d.associated_constraints() && d.owning_scope
                 && (d.owning_scope->kind == ScopeKind::Namespace || d.owning_scope->kind == ScopeKind::Global))) return false;
        const bool pack = param_list_has_pack(d);
        const int before = pack ? parameters_before_a_pack(d) : 0;
        for (int i = 0; i < (pack ? std::max(before + 1, static_cast<int>(args.size())) : param_count(d)); ++i) {
            const Node* p = param_type_at(d, pack ? std::min(i, before) : i);
            if (pack && i >= before && p && p->kind == NodeKind::PackExpansion && !p->children.empty()) p = p->children[0].get();
            if (!p) return false;
            // What converts to the `W<int>` of the function, the class itself tells, once it is made.
            if (static_cast<std::size_t>(i) < args.size() && waits_for_class_of_parameter(d, *p, *arg_types[i], st)) return false;
            if (!type_is_modelled(p, d.is_template ? &d : nullptr, st, d.owning_scope)
                || (static_cast<std::size_t>(i) < args.size()
                    && ((lvalue_conversion[i] && p->kind == NodeKind::ReferenceType
                         && p->punct_id == PunctuatorId::LogicalAnd)
                        || binding_unread(d, *p, i)))) return false;
        }
        return true;
    };
    return std::all_of(functions.begin(), functions.end(),
                       [&](const Declaration* d) { return d && (modelled(*d) || refused(d)); });
}
// The function is a candidate beside the constructors of the class, as GCC and Clang answer CWG 2327:
// - A constructor that needs a user-defined conversion of the argument is none in copy-initialization
//   ([over.best.ics]/4). In direct-initialization it is worse than a function that yields the object itself, and as
//   good as the copy or move constructor of the class that takes what `operator C&` returns ([over.ics.rank]/3.3).
// - One that binds the argument itself is compared by `converting_ctor_rival` in copy-initialization.
ConvertedObject converted_object(const Node& target, const Declaration& cls, const std::vector<const Declaration*>& ctors,
                                 const Node& argument, SymbolTable& st, const Scope* scope, bool copy_init) {
    using Way = ConvertedObject::Way;
    const InstanceRegistry* const registry = st.instance_registry();
    const auto class_of = [&](const Node& type, const Scope* at) -> const Declaration* {
        const Declaration* const d = class_decl_for_type(strip_cv_ref(type), st, at, registry);
        return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl ? d : nullptr;
    };
    const auto takes = [&](const Declaration* of, const Declaration* d) { return of == d || converts_to_base(d, of, st); };
    const Declaration* const from = class_of(argument, scope);
    if (!from || from->template_decl_node || takes(&cls, from)
        || class_has_no_conversion_function(*from, 0, &st, registry)) return {};
    // A constructor template is compared only where it is no candidate: `C(T*)` for an object of a class, `C(T, T)`,
    // `C(int, T...)`, or one whose condition says no.
    const NodePtr expression = probe_argument_expression(argument);
    std::vector<NodePtr> types;
    types.push_back(deep_copy(*expression->children[0]));
    if (std::any_of(ctors.begin(), ctors.end(), [&](const Declaration* d) {
            return d && d->is_template && !candidate_refused_by_proof(st, d, {expression.get()}, types, {d}, scope, true)
                && !deduction_provably_fails(st, *d, {expression.get()}, types, scope)
                && !candidate_substitution_fails(st, d, {expression.get()}, scope); })) return {};
    const ProbeRefShape given = probe_ref_shape(argument);
    const Node* object = &argument;
    if (object->kind == NodeKind::ReferenceType && !object->children.empty()) object = object->children[0].get();
    ConvertedObject out;
    bool open = false;
    if (!user_conversion_exists(*object, from, target, nullptr, st, scope ? scope : &st.root(),
            given.is_ref && !given.is_rvalue_ref, given.is_const, /*to_lvalue_ref=*/false, /*allow_explicit=*/!copy_init,
            &out.conversion, false, nullptr, &out.result, nullptr, &open)
        || open || !out.conversion || !out.conversion->ast_node || !out.result) return {};
    const Declaration* const made = class_of(*out.result, out.conversion->owning_scope);
    if (!made || !takes(&cls, made)) return {};
    const ProbeRefShape returned = probe_ref_shape(*out.result);
    out.way = made == &cls && !returned.is_ref ? Way::Itself : Way::Glvalue;
    bool declares_copy = false, takes_result = false, rival = false, compared = false;
    for (const Declaration* ctor : ctors) {
        if (!ctor || ctor->is_compiler_builtin || ctor->is_template || !ctor->ast_node
            || (copy_init && ctor->is_explicit)
            || ctor_param_count(*ctor) == 0 || ctor_needs_arguments(*ctor) > 1) continue;
        const Node* const p0 = ctor_param_type_at(*ctor, 0);
        if (!p0) return {};
        const ProbeRefShape p = probe_ref_shape(*p0);
        const Declaration* const of = class_of(*p0, ctor->owning_scope);
        if (p.is_ref && of == &cls) {
            declares_copy = true;
            takes_result |= p.is_const || p.is_rvalue_ref || (returned.is_ref && !returned.is_rvalue_ref && !returned.is_const);
            continue;
        }
        const SubstitutionContext written_in(written_scope(*ctor, st));
        if (ctor->associated_constraints()
            && !evaluate_associated_constraints(ctor->associated_constraints(), {}, {}, st, scope).satisfied) continue;
        if (of && takes(of, from)) {
            if (!copy_init || compared) return {};
            compared = true;
            switch (converting_ctor_rival(*out.conversion, strip_cv_ref(argument), *from, cls, st, scope,
                                          given.is_ref && !given.is_rvalue_ref, given.is_const, nullptr)) {
            case ConstructorRival::Ambiguous: out.way = Way::Refused; return out;
            case ConstructorRival::Better: return {};
            case ConstructorRival::None: break;
            }
        } else if (copy_init) {
            // An array, a function and `std::nullptr_t` are no classes either.
            const Node* const bare = list_type_core(p0, st, ctor->owning_scope, registry);
            if (!of && !(bare && (bare->kind == NodeKind::ArrayType || bare->kind == NodeKind::FunctionType
                                  || names_nullptr_type(*bare, st, ctor->owning_scope)))
                && !names_scalar_type(p0, st, ctor->owning_scope, /*enums=*/true)) return {};
        } else {
            bool waits = false;
            rival |= can_construct_type(*p0, {&argument}, st, ctor->owning_scope, false, false, /*copy_init=*/true, &waits);
            if (waits) return {};
        }
    }
    if (out.way == Way::Glvalue && rival) {
        if (declares_copy && !takes_result) return {};
        out.way = Way::Refused;
    }
    return out;
}

// Does the constructor template `c` take `arg` in a copy-initialization: is it viable, and `explicit(…)` false for it?
// Null while that is not known.
static std::optional<bool> template_converts(const Declaration& c, const Node& arg, SymbolTable& st, const Scope* scope) {
    if (!c.template_decl_node) return std::nullopt;
    if (is_always_explicit(c)) return false;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> storage;
    bool undecided = false;
    const int rank = rank_template_candidate(c, {&arg}, st, scope, nullptr, mapping, packs, storage, nullptr,
                                             st.instance_registry(), &undecided, nullptr, &undecided);
    if (undecided) return std::nullopt;
    if (rank == kRankIncompat) return false;
    const bool is_explicit = template_specialization_is_explicit(*c.template_decl_node, c.is_explicit, mapping, packs, st,
                                                                 c.owning_scope, &undecided);
    if (undecided) return std::nullopt;
    return !is_explicit;
}

ConstructorChoice choose_constructor(const Node& target, const Declaration& cls,
                                     const std::vector<const Declaration*>& declared,
                                     const std::vector<const Node*>& arg_types, SymbolTable& st,
                                     const Scope* scope, bool copy_init, bool* undecided,
                                     const std::vector<bool>* prvalues, const Node* zero) {
    using Result = ConstructorChoice::Result;
    const InstanceRegistry* const registry = st.instance_registry();
    const Scope* const body = probe_class_body_scope(cls);
    if (arg_types.empty() || !body || cls.is_template || cls.template_decl_node || !semantics::class_body_of(&cls))
        return {};
    // `const S1&` with `using S1 = const C;` is `const C&` ([dcl.type.cv]/1).
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        const NodePtr exposed = arg_types[i] ? alias_cv_exposed_type(strip_cv_ref(*arg_types[i]), st, scope, false) : nullptr;
        if (!exposed) continue;
        const Node& written = *arg_types[i];
        const Node& object = written.kind == NodeKind::ReferenceType ? *written.children[0] : written;
        NodePtr read = add_cv_wrappers(deep_copy(*ast_helpers::peel_cv(exposed.get())), top_cv_quals(object) | top_cv_quals(*exposed));
        if (&object != &written) read = reference_to(std::move(read), written.punct_id, written);
        std::vector<const Node*> types = arg_types;
        types[i] = read.get();
        return choose_constructor(target, cls, declared, types, st, scope, copy_init, undecided, prvalues, zero);
    }
    const auto class_of = [&](const Node& type, const Scope* at) -> const Declaration* {
        const Declaration* const d = class_decl_for_type(strip_cv_ref(type), st, at, registry);
        return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl ? d : nullptr;
    };
    std::vector<NodePtr> expressions, types;
    std::vector<const Node*> arguments;
    for (const Node* a : arg_types) {
        if (!a || tree_has_dependent_name_ref(*a)) return {};
        if (request_associated_classes(*a, st, scope)) {   // It may turn out to be of a derived class.
            if (undecided) *undecided = true;
            return {};
        }
        expressions.push_back(probe_argument_expression(*a));
        types.push_back(deep_copy(*expressions.back()->children[0]));
        // `zero`: the one argument is this `0`, a null pointer constant too ([conv.ptr]/1).
        if (zero) expressions.back() = deep_copy(*ast_helpers::peel_parens(zero));
        arguments.push_back(expressions.back().get());
        // `prvalues`: `X()`, which makes a parameter `X` in place ([dcl.init.general]/16.6.1), and
        // no `X&&`, which is moved to it.
        if (prvalues && (*prvalues)[types.size() - 1] && class_of(*types.back(), scope)) {
            Node& made = *expressions.back();
            made.kind = NodeKind::CallExpr;
            made.children[0] = deep_copy(strip_cv_ref(*types.back()));
            made.children[1] = std::make_unique<Node>();
            made.children[1]->kind = NodeKind::ArgList;
        }
        // (What the ranker says of a conversion function for one of several arguments is not proven.)
        const Declaration* const cls_of = arg_types.size() > 1 ? class_of(*types.back(), scope) : nullptr;
        if (cls_of && !class_has_no_conversion_function(*cls_of, 0, &st, registry)) return {};
    }
    const Declaration* const from = arguments.size() == 1 ? class_of(*types[0], scope) : nullptr;
    if (from && arguments.size() == 1) {
        const ConvertedObject object = converted_object(target, cls, declared, *arg_types[0], st, scope, copy_init);
        ConstructorChoice made;
        made.converted = true;
        made.result = object.way == ConvertedObject::Way::Refused ? Result::Refused : Result::Found;
        if (object.way == ConvertedObject::Way::Glvalue) {
            made = choose_constructor(target, cls, declared, {object.result.get()}, st, scope, /*copy_init=*/false, undecided);
            made.converted = true;
        }
        if (object.way != ConvertedObject::Way::Unknown) return made;
    }
    // What an object of another class converts to is an object to copy, or that object itself.
    bool converts = false, converts_explicitly = false, converts_to_a_glvalue = false;
    unsigned converted_cv = 0;
    NodePtr converted;
    // (The bases of a specialization: `Declaration::bases` has the templates of theirs.)
    const auto derives = [&](const Declaration* d, const Declaration* base) {
        return is_derived_from(d, base) || concrete_base_relation(d, base, st) != BaseRelation::None;
    };
    const bool related = from && (from == &cls || derives(from, &cls));
    if (related && from != &cls && !converts_to_base(from, &cls, st)) return {};
    if (from && !related && !class_has_no_conversion_function(*from, 0, &st, registry)) {
        const Declaration* conversion = nullptr;
        NodePtr result;
        bool open = false;
        const ProbeRefShape shape = probe_ref_shape(*arg_types[0]);
        converts = user_conversion_exists(*types[0]->children[0], from, target, nullptr, st, scope,
            shape.is_ref && !shape.is_rvalue_ref, shape.is_const, /*to_lvalue_ref=*/false,
            /*allow_explicit=*/!copy_init, &conversion, false, nullptr, &result, nullptr, &open);
        // Which constructor takes what a template makes for each of them is not read here.
        if (open || (converts && (!conversion || conversion->is_template || !result))) return {};
        if (converts) {
            const RefCvShape made = named_shape(*result, st, conversion->owning_scope);
            const Declaration* const of = class_of(*result, conversion->owning_scope);
            converts_explicitly = conversion->is_explicit;
            converts_to_a_glvalue = made.is_ref || of != &cls;   // or an object of a derived class
            converted_cv = (made.is_const ? kCvConst : 0) | (made.other_wrapper ? kCvVolatile : 0);
            if (converts_to_a_glvalue
                && (!of || (of != &cls && (converts_explicitly || !converts_to_base(of, &cls, st))))) return {};
            converted = std::move(result);
        }
    }
    // ... and `C(...)` converts everything to an object to copy.
    const bool takes_all = !copy_init && !related && !converts && arguments.size() == 1
        && std::any_of(declared.begin(), declared.end(), [](const Declaration* c) {
               return c && !c->is_template && !c->is_explicit && param_count(*c) == 0 && decl_has_c_ellipsis(*c); });

    // [class.copy.ctor]/6-10.
    const semantics::ConstructorFacts facts = semantics::constructor_facts(&cls, st);
    if (facts.pending && undecided) *undecided = true;
    if (!facts.known) return {};
    std::vector<const Declaration*> candidates;
    bool declares_copy = false;
    for (const Declaration* c : declared) {
        if (!c || !c->ast_node || !semantics::is_ctor_node(*c->ast_node) || (!c->is_template && c->associated_constraints())) return {};
        if (c->is_compiler_builtin) continue;
        const Node* const first = c->is_template || ctor_param_count(*c) == 0 ? nullptr : ctor_param_type_at(*c, 0);
        const RefCvShape shape = first ? named_shape(*first, st, c->owning_scope) : RefCvShape{};
        const bool special = shape.is_ref && callable_with_one_arg(*c)
            && c->owning_scope == body && class_of(*first, c->owning_scope) == &cls;
        const bool move = special && shape.is_rvalue_ref;
        declares_copy |= special && !move;
        if (special && c->ast_node->is_defaulted) {
            if (move && facts.defaulted_move_deleted) continue;
            if (!move && facts.defaulted_copy_deleted && !c->is_deleted) return {};
        }
        if (copy_init && c->is_explicit) {
            const std::optional<bool> converts = !c->is_template ? false
                : arguments.size() == 1 ? template_converts(*c, *arguments[0], st, scope) : std::nullopt;
            if (!converts) return {};
            if (!*converts) continue;
        }
        // [over.best.ics.general]/4: no user-defined conversion to the class itself, and none at all in
        // the first step of a copy-initialisation from something else.
        if (arguments.size() == 1 && !related && first) {
            const Declaration* const to = class_of(*first, c->owning_scope);
            if ((to == &cls && !takes_all) || (converts_to_a_glvalue && to && derives(to, &cls)) || (copy_init && (to || from) && to != from
                               && !(to && from && derives(from, to)))) continue;
        }
        candidates.push_back(c);
    }
    std::vector<NodePtr> trees;   // before the declarations that name them, to be gone after them (NodeLink)
    std::vector<std::unique_ptr<Declaration>> implicit;
    const auto add_implicit = [&](bool move, unsigned cv, bool deleted) {
        const auto node = [](NodeKind kind) { auto n = std::make_unique<Node>(); n->kind = kind; return n; };
        // (Not a bound name for `s::C<int>`: the ranker compares it with the id by the spelling. So an object of the
        // class itself is taken as it spells the class: `C<int>` and `C<int, int>` may be one.)
        const Node* const given = from == &cls ? &strip_cv_ref(*types[0]) : nullptr;
        NodePtr type = deep_copy(given && given->kind == NodeKind::TemplateId && !template_id_names_alias_template(*given)
                                 ? *given : strip_cv_ref(target));
        if (class_of(*type, body) != &cls) {
            type = node(NodeKind::NameRef);
            type->text = cls.name;
            type->resolved_decl = &cls;
        }
        for (const auto& [bit, keyword] : {std::pair{kCvConst, KeywordId::Const}, std::pair{kCvVolatile, KeywordId::Volatile}}) {
            if (!(cv & bit)) continue;
            NodePtr qualified = node(NodeKind::QualifiedType);
            qualified->keyword_id = keyword;
            qualified->children.push_back(std::move(type));
            type = std::move(qualified);
        }
        NodePtr ref = node(NodeKind::ReferenceType), param = node(NodeKind::ParamDecl);
        ref->punct_id = move ? PunctuatorId::LogicalAnd : PunctuatorId::Amp;
        ref->children.push_back(std::move(type));
        param->children.push_back(std::move(ref));
        NodePtr list = node(NodeKind::ParamList), name = node(NodeKind::NameRef), ctor = node(NodeKind::CtorDecl);
        name->text = cls.name;
        list->children.push_back(std::move(param));
        ctor->children.push_back(std::move(name));
        ctor->children.push_back(std::move(list));
        auto d = std::make_unique<Declaration>();
        d->name = cls.name;
        d->kind = DeclKind::Function;
        d->owning_scope = const_cast<Scope*>(body);
        d->access = Declaration::Access::Public;
        d->is_deleted = deleted;
        d->ast_node = ctor.get();
        candidates.push_back(d.get());
        implicit.push_back(std::move(d));
        trees.push_back(std::move(ctor));
    };
    // The object that a conversion function returns needs no constructor (CWG 2327, as GCC and Clang answer).
    // Any other one is initialised by it, where no converting constructor competes ([dcl.init.general]/16.6.3).
    if (converts && copy_init) {   // `C(...)` does not: it converts worse.
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [](const Declaration* c) {
            return !c->is_template && ctor_param_count(*c) == 0 && decl_has_c_ellipsis(*c); }), candidates.end());
        if (!candidates.empty()) return {};
    }
    const auto made_from_the_converted = [&](std::vector<const Declaration*> constructors) {
        return choose_constructor(target, cls, constructors, {converted.get()}, st, scope, /*copy_init=*/false, undecided);
    };
    if (converts && copy_init && converts_to_a_glvalue) return made_from_the_converted(declared);
    if (converts) {
        if (!converts_explicitly && !converts_to_a_glvalue) add_implicit(true, converted_cv, false);
    } else if (related || takes_all) {
        if (!declares_copy) add_implicit(false, facts.implicit_copy_const ? kCvConst : 0, facts.implicit_copy_deleted);
        if (facts.implicit_move_usable) add_implicit(true, 0, false);
    }
    // Is a class that a constructor takes not made yet? Its constructors may convert the argument.
    const auto awaits_a_class = [&] {
        bool waits = false;
        for (const Declaration* c : candidates) {
            if (!c->is_template && c->owning_scope) {
                for (std::size_t i = 0; i < arguments.size(); ++i) {
                    const Node* const p = param_type_at(*c, static_cast<int>(i));
                    waits |= p && !tree_has_dependent_name_ref(*p) && !semantics::in_final_fold()
                        && request_associated_classes(*p, st, c->owning_scope);
                }
            }
        }
        if (waits && undecided) *undecided = true;
        return waits;
    };
    ConstructorChoice out;
    if (candidates.empty() && !converts_to_a_glvalue) {
        out.result = converts ? Result::Found : Result::None;
        return out;
    }
    UnevaluatedOperandScope unevaluated(scope);
    const auto takes_nothing = [&](const Declaration* d) {
        return deduction_provably_fails(st, *d, arguments, types, scope)
            || candidate_refused_by_proof(st, d, arguments, types, candidates, scope);
    };
    // Two that take a value of no class equally well, or a deleted one that takes it best.
    if (!from && call_ties(st, candidates, nullptr, arguments, types, scope, takes_nothing, nullptr,
                           [](const Declaration* d) { return d->is_deleted; })) {
        out.result = Result::Refused;
        return out;
    }
    // Does the constructor template take these arguments? Null while that is not known.
    const auto takes_them = [&](const Declaration& d) -> std::optional<bool> {
        if (!d.template_decl_node) return std::nullopt;
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        std::vector<NodePtr> storage;
        bool unknown = false;
        const int rank = rank_template_candidate(d, arguments, st, scope, nullptr, mapping, packs, storage, nullptr, registry,
                                                 &unknown, nullptr, &unknown);
        return unknown ? std::nullopt : std::optional<bool>(rank != kRankIncompat);
    };
    // Its constraint and the default arguments of its head are read, when the constraint orders it with no other one.
    const auto constraint_read = [&](const Declaration& d) {
        const std::optional<bool> takes = d.is_template ? takes_them(d) : std::nullopt;
        if (!takes || !*takes) return takes.has_value();
        return std::none_of(candidates.begin(), candidates.end(), [&](const Declaration* x) {
            return x != &d && x->is_template && x->template_decl_node && x->associated_constraints()
                && constraints_may_order(*d.template_decl_node, *x->template_decl_node)
                && !templates_have_other_parameters(d, *x, st.target_info()) && takes_them(*x) != false;
        });
    };
    if (!ranker_models_the_call(candidates, arguments, types, st, scope, takes_nothing, /*members=*/true,
                                constraint_read, /*zeros=*/zero != nullptr, /*packs=*/false, /*defaults=*/true)) return {};
    PickProbe probe;
    out.pick = pick_best(candidates, arguments, st, scope, nullptr, registry, &probe);
    // The ranker is generous with a constructor that nothing competes with.
    const auto refused = [&](const Declaration* c) {
        return candidate_refused_by_proof(st, c, arguments, types, candidates, scope);
    };
    if (probe.ambiguous || (out.pick.concrete && !out.pick.template_decl && refused(out.pick.concrete))) {
        std::vector<const Declaration*> viable;
        std::copy_if(candidates.begin(), candidates.end(), std::back_inserter(viable), [&](const Declaration* c) { return !refused(c); });
        if (viable.size() != candidates.size()) {
            candidates = std::move(viable);
            probe = PickProbe{};
            out.pick = candidates.empty() ? PickResult{}
                                          : pick_best(candidates, arguments, st, scope, nullptr, registry, &probe);
        }
    }
    if (probe.undecided) return {};
    const Declaration* const winner = out.pick.template_decl ? out.pick.template_decl : out.pick.concrete;
    if ((!winner || (!winner->is_template && ctor_param_count(*winner) == 0)) && awaits_a_class()) return {};
    if ((converts_explicitly || converts_to_a_glvalue) && !(winner && winner->is_template)) {
        // No constructor takes the argument as it is: the converted object goes to the others.
        const bool to_ellipsis = winner && ctor_param_count(*winner) == 0;
        if (!to_ellipsis && (winner || probe.ambiguous || probe.viable > 0)) return {};
        if (!converts_to_a_glvalue) {
            out.result = Result::Found;
            return out;
        }
        std::vector<const Declaration*> others = declared;
        others.erase(std::remove_if(others.begin(), others.end(), [&](const Declaration* c) {
            const Node* const first = c->is_template || ctor_param_count(*c) == 0 ? nullptr : ctor_param_type_at(*c, 0);
            // [over.match.copy]/1.2: an explicit one makes a reference to the class alone.
            return !first || (converts_explicitly && class_of(*first, c->owning_scope) != &cls);
        }), others.end());
        ConstructorChoice made = made_from_the_converted(std::move(others));
        made.converted = true;
        if (made.result != Result::None || !to_ellipsis) return made;
    }
    if (!winner) {
        out.result = probe.ambiguous || probe.viable > 1 ? Result::Refused : Result::None;
        return out;
    }
    if (winner->is_deleted || probe_inaccessible(*winner)
        || (out.pick.template_decl ? takes_a_deleted_copy(*winner, arguments, types, st, &st.root(), &out.pick)
                                   : uses_a_barred_conversion(*winner, arguments, st, &st.root()))) {
        // GCC lets `C(...)` take the argument where Clang calls the deleted copy of what it would make.
        const bool gcc_takes_it = takes_all && !winner->is_template && ctor_param_count(*winner) != 0
            && class_of(*ctor_param_type_at(*winner, 0), winner->owning_scope) == &cls;
        out.result = gcc_takes_it ? Result::Found : Result::Refused;
        out.converted = gcc_takes_it;
        out.deleted = !gcc_takes_it && winner->is_deleted;
        return out;
    }
    // GCC copies the object for `C(...)`, Clang does not.
    if (related && (from == &cls || peel_ref_cv(*arg_types[0]).other_wrapper)
        && !winner->is_template && ctor_param_count(*winner) == 0) return {};
    out.result = Result::Found;
    out.constructor = winner;
    for (const auto& d : implicit)
        if (d.get() == winner) {
            out.constructor = nullptr;
            out.implicit_move = winner->ast_node->children[1]->children[0]->children[0]->punct_id == PunctuatorId::LogicalAnd;
        }
    return out;
}

}  // namespace overload_internal

bool request_associated_classes(const Node& type, SymbolTable& st, const Scope* scope, int depth) {
    const Node* t = &type;
    while ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
           && !t->children.empty() && t->children[0]) t = t->children[0].get();
    if (const Node* const next = peel_type_alias_chain(t, st, scope, st.instance_registry())) t = next;
    if (t->kind == NodeKind::TemplateId) return request_class_instance(*t, st);
    const Declaration* const cls = t->kind == NodeKind::NameRef ? t->resolved_decl : nullptr;
    if (depth > 8 || !cls || cls->is_template || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl)
        return false;
    bool waiting = false;
    const auto ask = [&](const Node& base) {
        if (!base.children.empty() && base.children[0])
            waiting |= request_associated_classes(*base.children[0], st, scope, depth + 1);
    };
    for (const NodePtr& c : cls->ast_node->children) {
        if (c && c->kind == NodeKind::BaseSpec) ask(*c);
        if (c && c->kind == NodeKind::BaseSpecList)
            for (const NodePtr& b : c->children) if (b) ask(*b);
    }
    return waiting;
}

namespace overload_internal {
namespace {

// A function of the compiler is declared nowhere, and of another compiler there may be some that this one does not know.
bool may_name_builtin_function(std::string_view name) {
    for (const std::string_view prefix : {"__builtin_", "__cpplet_", "__is_", "__has_", "__sync_", "__atomic_", "__c11_",
                                          "__reference_", "__lambda_", "__alignof", "__typeof", "__real", "__imag", "__extension__"})
        if (name.substr(0, prefix.size()) == prefix) return true;
    return false;
}

// Does no declaration at all have the unqualified name `head` of the call: ordinary lookup
// from the definition and from here finds nothing, and no class around the definition has a
// base that is not read? The caller answers for argument-dependent lookup.
bool names_no_declaration(const Node& head, SymbolTable& st, const Scope* scope,
                          const Scope* definition_scope) {
    if (head.text.empty() || may_name_builtin_function(head.text) || head.resolved_decl) return false;
    for (const Scope* from : {scope, definition_scope}) {
        LookupRequest req;
        req.path = {head.text};
        req.from_scope = const_cast<Scope*>(from);
        req.kind = LookupKind::Ordinary;
        const LookupResult found = lookup(st, req);
        if (found.is_ambiguous || !found.candidates.empty()) return false;
        for (const Scope* s = from; s; s = s->parent) {
            if (!scope_pred::is_class(s) || !s->owning_decl) continue;
            std::vector<Declaration*> members;
            bool ambiguous = false, undecided = false;
            collect_class_base_members(s->owning_decl, head.text, members, ambiguous, &undecided);
            if (undecided || ambiguous || !members.empty()) return false;
        }
    }
    return true;
}

}  // namespace
}  // namespace overload_internal

// Is `d` declared so that it may throw, or a default argument that a call with `given` arguments
// evaluates? `picked`: the arguments of its template. A function
// defaulted on its first declaration has an implicit specification, which is not read here.
std::optional<bool> declared_nothrow(const Declaration& d, SymbolTable& st, const PickResult* picked,
                                     std::optional<std::size_t> given) {
    const Node* const fn = d.ast_node && d.ast_node->kind == NodeKind::TemplateDecl
        ? template_wrapped_decl(*d.ast_node) : d.ast_node;
    if (!fn || d.is_compiler_builtin || defaulted_without_exception_spec(*fn)
        || fn->made_comparison != Node::MadeComparison::No) return std::nullopt;
    // The condition of a template is that of the specialization ([except.spec]/13), which only the pick names.
    const Node* const spec = !picked && (d.is_template || d.template_decl_node) ? semantics::exception_spec_of(*fn) : nullptr;
    if (spec && spec->keyword_id == KeywordId::Invalid && !spec->children.empty()) return std::nullopt;
    bool undecided = false;
    const SubstitutionMap* const mapping = picked ? &picked->template_mapping : nullptr;
    const SubstitutionPackMap* const packs = picked ? &picked->template_pack_mapping : nullptr;
    const bool nothrow = given ? call_is_nothrow(*fn, *given, st, d.owning_scope, &undecided, mapping, packs)
                               : function_is_nothrow(*fn, st, d.owning_scope, &undecided, mapping, packs);
    return undecided ? std::nullopt : std::optional<bool>(nothrow);
}

bool declared_throwing(const Declaration& d, SymbolTable& st, const PickResult* picked) {
    return declared_nothrow(d, st, picked) == false;
}

namespace overload_internal {

// Does a usable constructor make the parameter `type`, an object of a class, from `arg`? Empty: the
// constructors are not all read, or `scope` may have access to one that is not public.
std::optional<bool> parameter_initialised(const Node& type, const Scope* type_scope, const Node& arg,
                                          SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (tree_has_dependent_name_ref(type)) return std::nullopt;
    const RefCvShape shape = named_shape(type, st, type_scope);
    if (shape.is_ref && (!shape.core || (!shape.is_rvalue_ref && !shape.is_const))) return std::nullopt;
    const Declaration* const cls = class_decl_for_type(shape.is_ref ? *shape.core : *ast_helpers::peel_cv(&type), st,
                                                       type_scope, registry);
    if (!cls || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
        || constructor_may_be_accessible(*cls, st, scope)) return std::nullopt;
    bool prvalue = false, waits = false;
    if (ast_helpers::is_zero_literal(arg)) return constructs_of_zero(type, *cls, arg, st, scope, /*copy_init=*/true);
    const NodePtr source = probed_operand_type(arg, st, scope, &prvalue);
    if (!source) return std::nullopt;
    // Of a number, an enumerator, or an object of a class that is no such one and has no conversion function to one, an
    // object is made that a reference to the class is bound to, too.
    if (shape.is_ref) {
        const Node* const from = peel_type_alias_chain(&strip_cv_ref(*source), st, scope, registry);
        const Declaration* const other = from ? class_decl_for_type(*from, st, scope, registry) : nullptr;
        ConversionTarget target{*shape.core, st, type_scope};
        target.argument = true;
        const bool made = from && (from->kind == NodeKind::BuiltinType || from->kind == NodeKind::PointerType
            || (other && other->ast_node && other->ast_node->kind == NodeKind::EnumDecl)
            || (other && other != cls && semantics::class_body_of(other) && !derives_from(other, cls, st)
                && class_has_no_conversion_function(*other, 0, &st, registry, &target)));
        return made ? parameter_initialised(*shape.core, type_scope, arg, st, scope) : std::nullopt;
    }
    if (prvalue && class_decl_for_type(strip_cv_ref(*source), st, scope, registry) == cls) return true;
    auto constructors = class_constructor_candidates(*cls, &st);
    drop_inherited_ctors_hidden_by_own(constructors, *cls, st, 1,
                                       class_decl_for_type(strip_cv_ref(*source), st, scope, registry));
    const std::vector<bool> prvalues{prvalue};
    NodePtr named = deep_copy(type);
    reduce_probe_type(named, st, type_scope);   // `Id<C>` and `decltype(c)` name the class `C`
    const ConstructorChoice made = choose_constructor(*named, *cls, constructors, {source.get()}, st, scope,
                                                      /*copy_init=*/true, &waits, &prvalues);
    if (waits || made.result == ConstructorChoice::Result::Unknown) return std::nullopt;
    if (made.result != ConstructorChoice::Result::Found) return false;
    const bool deleted = made.constructor && inherited_constructor_deleted(*made.constructor, *cls, st, &waits);
    return waits ? std::nullopt : std::optional<bool>(!deleted);
}

namespace {

// Is `arg` of a class that a constructor of the parameter's class and a conversion function convert
// equally well ([over.match.copy], [over.best.ics.general]/10)?
bool converts_two_ways(const Node& type, const Scope* type_scope, const Node& arg, SymbolTable& st, const Scope* scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (tree_has_dependent_name_ref(type)) return false;
    const Node* to = peel_type_alias_chain(&type, st, type_scope, registry);
    // A temporary is made for `const T&` and `T&&`.
    if (to && to->kind == NodeKind::ReferenceType && !to->children.empty() && to->children[0]) {
        if (to->punct_id != PunctuatorId::LogicalAnd
            && !(top_cv_quals(*to->children[0]) & kCvConst)) return false;
        to = to->children[0].get();
    }
    const Declaration* const to_cls = to ? class_decl_for_type(strip_cv_ref(*to), st, type_scope, registry) : nullptr;
    const NodePtr source = to_cls ? probed_operand_type(arg, st, scope, nullptr) : nullptr;
    const Declaration* const from_cls = source ? class_decl_for_type(strip_cv_ref(*source), st, scope, registry) : nullptr;
    const auto is_class = [](const Declaration* c) {
        return c && c->ast_node && c->ast_node->kind == NodeKind::ClassDecl; };
    if (!is_class(to_cls) || !is_class(from_cls) || from_cls == to_cls
        || is_derived_from(from_cls, to_cls) || is_derived_from(to_cls, from_cls)) return false;
    const refbind::Category category = arg_category(arg, source.get(), st, scope);
    if (category == refbind::Category::Unknown) return false;
    const Node& from = strip_cv_ref(*source);
    const Node& object = source->kind == NodeKind::ReferenceType && !source->children.empty() ? *source->children[0] : *source;
    const bool lvalue = category == refbind::Category::LValue;
    const bool is_const = (top_cv_quals(object) & kCvConst) != 0;
    const Declaration* function = nullptr;
    NodePtr result;
    bool undecided = false;
    return user_conversion_exists(from, from_cls, strip_cv_ref(*to), to_cls, st, scope, lvalue, is_const,
                                  /*to_lvalue_ref=*/false, /*allow_explicit=*/false, &function, /*ranking=*/false,
                                  nullptr, &result, nullptr, &undecided)
        && function && result && !undecided && result->kind != NodeKind::ReferenceType
        && converting_ctor_rival(*function, from, *from_cls, *to_cls, st, scope, lvalue, is_const, nullptr)
               == ConstructorRival::Ambiguous;
}

}  // namespace

// Does the call of `d` from `scope` convert an argument by a deleted or inaccessible constructor or
// conversion function, or to a base that is ambiguous or inaccessible ([conv.ptr]/3, [dcl.init.ref]/5)?
bool uses_a_barred_conversion(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st,
                           const Scope* scope) {
    for (std::size_t i = 0; scope && i < args.size(); ++i) {
        const Node* const p = args[i] ? param_type_at(d, static_cast<int>(i)) : nullptr;
        if (p && converts_two_ways(*p, d.owning_scope, *args[i], st, scope)) return true;
        const std::optional<bool> initialised =
            p ? parameter_initialised(*p, d.owning_scope, *args[i], st, scope) : std::nullopt;
        if (initialised == false) return true;
        if (!initialised && p && !tree_has_dependent_name_ref(*p)
            && implicit_conversion_access_error(*args[i], *p, st, scope, d.owning_scope)) return true;
        const NodePtr source = p && !tree_has_dependent_name_ref(*p) ? probed_operand_type(*args[i], st, scope, nullptr)
                                                                     : nullptr;
        if (!source || !converts_to_a_barred_base(*source, scope, *p, d.owning_scope, st, scope)) continue;
        // An object is made by a constructor, which may take the derived class.
        const Node* const t = peel_type_alias_chain(ast_helpers::peel_cv(p), st, d.owning_scope, st.instance_registry());
        bool undecided = false;
        if (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::PointerType
                  || (!can_construct_type(*p, {source.get()}, st, d.owning_scope, false, false, /*copy_init=*/true, &undecided)
                      && !undecided))) return true;
    }
    return false;
}

// The call of `d` initialises a parameter that is a class object, not a reference, from an
// object of that class or of a derived one by a deleted constructor ([expr.call]/6): the
// conversion ranks as the identity whatever the constructors are ([over.best.ics.general]/7),
// so `d` is the best viable function and the call is ill-formed. A constructor that is not
// public proves nothing: a friend may be calling.
// Where every constructor of its class is read, no best one for the argument is as bad
// ([dcl.init.general]/16.6.2, /16.6.3). `pick`: the arguments of the template `d`.
bool takes_a_deleted_copy(const Declaration& d, const std::vector<const Node*>& args,
                          const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope,
                          const PickResult* pick) {
    const int fixed = parameters_before_a_pack(d);
    for (std::size_t i = 0; i < args.size() && i < arg_types.size(); ++i) {
        // Past them the pattern of a pack, `X... x`; nothing for `...`.
        if (static_cast<int>(i) >= fixed && (!d.is_template || param_count(d) != fixed + 1)) break;
        const Node* const p = param_type_at(d, std::min(static_cast<int>(i), fixed));
        const Node* const pt = p ? ast_helpers::peel_cv(p) : nullptr;
        if (!pt || !args[i] || !arg_types[i] || pt->kind == NodeKind::ReferenceType
            || (!tree_has_dependent_name_ref(*pt) && named_shape(*pt, st, d.owning_scope).is_ref)) continue;   // `Cr<X>`
        SubstitutionResult made;
        if (static_cast<int>(i) < fixed) {
            if (d.is_template && pick)
                made = substitute(*pt, pick->template_mapping, pick->template_pack_mapping, st.target_info());
            const std::optional<bool> initialised = !d.is_template
                ? parameter_initialised(*pt, d.owning_scope, *args[i], st, scope)
                : made.ok && made.tree ? parameter_initialised(*made.tree, scope, *args[i], st, scope) : std::nullopt;
            if (initialised == false) return true;
            if (initialised) continue;
            // `f<const X&>(x)` for `f(T)` copies nothing.
            const Node* const given = made.ok && made.tree
                ? peel_type_alias_chain(ast_helpers::peel_cv(made.tree.get()), st, scope, st.instance_registry()) : nullptr;
            if (given && given->kind == NodeKind::ReferenceType) continue;
        }
        const Node& at = strip_cv_ref(*arg_types[i]);
        if (at.kind != NodeKind::NameRef && at.kind != NodeKind::QualifiedName
            && at.kind != NodeKind::TemplateId) continue;
        const Declaration* const from = class_decl_for_type(at, st, scope, st.instance_registry());
        const bool deduced = pt->kind == NodeKind::NameRef && is_template_parameter_of(d, pt->text);
        // `Id<T>` is the type that the deduced `T` makes of it.
        const Node& type = deduced ? at : made.ok && made.tree ? *made.tree : *pt;
        const Declaration* const to = deduced ? from
            : class_decl_for_type(type, st, &type == pt ? d.owning_scope : scope, st.instance_registry());
        const auto complete = [](const Declaration* c) {
            return c && c->kind == DeclKind::Type && !c->is_template && c->ast_node
                && c->ast_node->kind == NodeKind::ClassDecl && semantics::class_body_of(c);
        };
        if (!complete(from) || !complete(to) || (from != to && !is_derived_from(from, to))) continue;
        const auto constructors = class_constructor_candidates(*to, &st);
        if (std::any_of(constructors.begin(), constructors.end(), [](const Declaration* c) {
                   return !c || c->access == Declaration::Access::Private
                       || c->access == Declaration::Access::Protected;
               })) continue;
        bool prvalue = false;
        const NodePtr source = probed_operand_type(*args[i], st, scope, &prvalue);
        if (prvalue && from == to) continue;   // `f(X())` makes the parameter ([dcl.init.general]/16.6.1)
        bool undecided = false;
        // A parameter is copy-initialised: an explicit constructor is none for it, nor is its guard asked.
        if (source && !can_construct_type(type, {source.get()}, st, scope, false, false,
                                          /*copy_init=*/true, &undecided) && !undecided) return true;
    }
    return false;
}

namespace {

// `f(Tu<T...>&, T...)` for a `Tu<int>` alone takes one argument more.
bool lacks_arguments_for_its_pack(const Declaration& d, const SubstitutionPackMap& deduced, std::size_t given) {
    const int before = param_list_has_pack(d) ? parameters_before_a_pack(d) : -1;
    if (before < 0 || static_cast<std::size_t>(before) != given) return false;
    const std::function<bool(const Node&)> has_elements = [&](const Node& n) {
        const auto bound = n.kind == NodeKind::NameRef ? deduced.find(n.text) : deduced.end();
        return (bound != deduced.end() && !bound->second.empty())
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && has_elements(*c); });
    };
    const Node* const last = param_type_at(d, before);
    return last && has_elements(*last);
}

// A type that nothing is deduced from takes its argument after the deduction ([temp.deduct.call]/4):
// `f(const Bx<T>&, typename Of<T>::type)`.
bool deduced_signature_refuses(const Declaration& d, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                               const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
                               SymbolTable& st, const Scope* scope) {
    const Node* const params = function_param_list_node(d);
    if (!params || !d.template_decl_node || !names_a_parameter_out_of_deduction(d, *params)) return false;
    Node deduced;
    deduced.kind = NodeKind::TemplateArgList;
    for (const NodePtr& p : d.template_decl_node->children[0]->children) {
        const std::string_view name = p ? ast_helpers::template_param_name(*p) : std::string_view{};
        if (const auto bound = mapping.find(name); bound != mapping.end() && bound->second) {
            deduced.children.push_back(deep_copy(*bound->second));
        } else if (const auto elements = packs.find(name); elements != packs.end()) {
            for (const Node* const e : elements->second)
                if (e) deduced.children.push_back(deep_copy(*e));
        } else {
            return false;
        }
    }
    return explicit_specialization_refused(d, &deduced, args, arg_types, st, scope);
}

}  // namespace

// The ranker refuses the template `d`, and reads all of its parameters and of the arguments: `f(Tu<T...>&, Tu<T...>&)`
// for a `Tu<int>` and a `Tu<>` ([temp.deduct.type]/2).
bool no_deduction_takes(const Declaration& d, const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
                        SymbolTable& st, const Scope* scope, bool members, const Node* written) {
    const Node* const params = function_param_list_node(d);
    if (!d.is_template || !d.template_decl_node || !params) return false;
    const bool out_of_deduction = names_a_parameter_out_of_deduction(d, *params);
    if (out_of_deduction && written) return false;
    // A requires-clause takes nothing that no deduction takes, and one without a value is asked for below.
    const auto may_be_constrained = [](const Declaration&) { return true; };
    if (!out_of_deduction && !ranker_models_the_call({&d}, args, arg_types, st, scope, [](const Declaration*) { return false; },
                                                     members, may_be_constrained, false, /*packs=*/true)) return false;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> storage;
    bool undecided = false, constraint_undecided = false;
    const int rank = rank_template_candidate(d, args, st, scope, written, mapping, packs, storage, nullptr, nullptr,
                                             &undecided, nullptr, &constraint_undecided);
    return lacks_arguments_for_its_pack(d, packs, args.size())
        || (out_of_deduction ? deduced_signature_refuses(d, mapping, packs, args, arg_types, st, scope)
                             : rank == kRankIncompat && !undecided && !constraint_undecided);
}

}  // namespace overload_internal

// The proof of `call_provably_has_no_viable_candidate` (below) over the functions `cc`; `receiver` is
// the object of a member call.
static bool no_function_is_called(SymbolTable& st, const Node& call, const Node& callee, const CallCandidates& cc,
                                  const std::vector<const Node*>& args_v, const ObjectArg* receiver,
                                  bool unqualified, Scope* scope, bool* waits, bool throwing) {
    const bool object_call = cc.went_callable_object || receiver;
    // `S::m(s, args)`, which `explicit_object_call` makes of `s.m(args)`.
    const bool object_given = !object_call
        && (callee.kind == NodeKind::QualifiedName
            || (callee.kind == NodeKind::TemplateId && !callee.children.empty() && callee.children[0]
                && callee.children[0]->kind == NodeKind::QualifiedName));
    PickProbe probe;
    ObjectArg object;
    const bool object_known = receiver || object_of_the_call(cc, scope, object, st);
    if (receiver) object = *receiver;
    PickResult pick = pick_best(cc.functions, cc.args_v, st, scope,
                                explicit_template_args_of(callee),
                                nullptr, &probe, object_known ? &object : nullptr);
    const Declaration* winner =
        pick.template_decl ? pick.template_decl : pick.concrete;
    // The functions whose choice gives the answer: the deleted ones, and those that may throw.
    const auto barred = [&](const Declaration* d) {
        return d->is_deleted
            || (throwing && declared_throwing(*d, st, d == pick.template_decl ? &pick : nullptr));
    };
    // The ranker's own argument types; one untyped / dependent → unknown.
    std::vector<NodePtr> arg_types;
    if (probe.arg_types.size() == args_v.size()) {
        arg_types = std::move(probe.arg_types);
    } else {
        for (const Node* a : args_v) {
            arg_types.push_back(infer_operand_type(*a, st, scope, nullptr));
        }
    }
    for (const NodePtr& t : arg_types) {
        if (!t || tree_has_dependent_name_ref(*t)) return false;
    }
    bool waiting = false;
    for (const NodePtr& t : arg_types) waiting |= waits && request_associated_classes(*t, st, scope);
    // Nor is the answer known while the constraints of each function that takes the arguments wait for one:
    // `auto size() requires requires(D& d) { d.end() - d.begin(); }` where `end()` has no type yet.
    waiting |= waits && probe.viable > 0 && probe.viable_on_trust == probe.viable;
    if (waiting) {
        *waits = true;
        return false;
    }
    // A winner decides nothing here unless it is DELETED: the proof
    // below then still has to show every non-deleted candidate is not
    // viable (the best viable function, whatever the ranker thinks,
    // is then a deleted one — ill-formed, [over.match.best]/2 +
    // [dcl.fct.def.delete]/2). Nor does one the ranker keeps at a finite
    // penalty although a position provably cannot be reached (`int*` for
    // `int (&)[3]`).
    const auto deduction_fails = [&](const Declaration* d) {
        const Node* const written = explicit_template_args_of(callee);
        return written ? explicit_specialization_refused(*d, written, args_v, arg_types, st, scope)
                       : deduction_provably_fails(st, *d, args_v, arg_types, scope, object_given);
    };
    // The other candidates of a pair neither of which can be the best:
    // functions of two scopes with one signature (a template's return type
    // is read, as it may refuse the template arguments).
    const auto same_return_type = [&](const Declaration& a, const Declaration& b) {
        const Node* ra = value_category::decl_return_slot(a);
        const Node* rb = value_category::decl_return_slot(b);
        return !a.is_template
            || (ra && rb && ((ra->kind == NodeKind::BuiltinType && rb->kind == NodeKind::BuiltinType)
                             || types_equal_modulo_tparams(*ra, *rb, tparam_index_map(&a),
                                                           tparam_index_map(&b))));
    };
    // Or two functions that differ in taking the class an argument is converted to by value or
    // by a reference that binds the temporary, `f(C)` and `f(C&&)`: no rule orders the two
    // conversions ([over.ics.rank]/3.2.3 is about two references).
    const auto converts_alike = [&](const Declaration& a, const Declaration& b) {
        const int n = static_cast<int>(args_v.size());
        if (a.is_template || b.is_template || param_count(a) != n || param_count(b) != n) return false;
        const InstanceRegistry* const registry = st.instance_registry();
        const auto takes_a_temporary = [](const Node& p) {
            return p.kind != NodeKind::ReferenceType
                || (!p.children.empty() && (p.punct_id == PunctuatorId::LogicalAnd
                                            || top_cv_quals(*p.children[0]) == kCvConst));
        };
        bool differ = false;
        for (int i = 0; i < n; ++i) {
            const Node* const pa = param_type_at(a, i);
            const Node* const pb = param_type_at(b, i);
            if (!pa || !pb) return false;
            if (same_canonical_type(*pa, *pb, st.target_info())) continue;
            const Declaration* const to = class_decl_for_type(strip_cv_ref(*pa), st, a.owning_scope, registry);
            const Declaration* const from = class_decl_for_type(strip_cv_ref(*arg_types[i]), st, scope, registry);
            const ConversionTarget target{strip_cv_ref(*pa), st, a.owning_scope};
            if ((pa->kind == NodeKind::ReferenceType) == (pb->kind == NodeKind::ReferenceType)
                || !takes_a_temporary(*pa) || !takes_a_temporary(*pb) || !to || !to->ast_node
                || to->ast_node->kind != NodeKind::ClassDecl
                || to != class_decl_for_type(strip_cv_ref(*pb), st, b.owning_scope, registry)
                || (from && from != to
                    && (converts_to_base(from, to, st)
                        || !class_has_no_conversion_function(*from, 0, &st, registry, &target))))
                return false;
            // An object of the class itself: `C&&` takes no lvalue and nothing `const`.
            const Node& reference = pa->kind == NodeKind::ReferenceType ? *pa : *pb;
            const unsigned cv = top_cv_quals(*arg_types[i]);
            const refbind::Category category = arg_category(*args_v[i], arg_types[i].get(), st, scope);
            if (from == to
                && ((cv & kCvVolatile) != 0
                    || (reference.punct_id == PunctuatorId::LogicalAnd
                        && (cv != 0 || !(category == refbind::Category::PRValue
                                         || category == refbind::Category::XValue))))) return false;
            differ = true;
        }
        return differ;
    };
    // Or `template<class T> f(T)` and `f(T&)`, `f(const T&)` or `f(T&&)`: neither is more specialised
    // ([temp.deduct.partial]/5-7), and a constraint orders no two parameter lists that
    // differ ([over.match.best.general]/2.6).
    const auto deduces_alike = [&](const Declaration& a, const Declaration& b) {
        if (args_v.size() != 1 || explicit_template_args_of(callee) || param_count(a) != 1
            || param_count(b) != 1) return false;
        if (param_list_has_pack(a) != param_list_has_pack(b)) return false;
        const auto deduced = [](const Declaration& d, bool by_reference) {
            const Node* p = param_type_at(d, 0);
            if (p && p->kind == NodeKind::PackExpansion && !p->children.empty()) p = p->children[0].get();
            if (by_reference) {
                if (!p || p->kind != NodeKind::ReferenceType || p->children.empty() || !p->children[0])
                    return false;
                const bool forwards = p->punct_id == PunctuatorId::LogicalAnd;
                p = p->children[0].get();
                if (!forwards && p->kind == NodeKind::QualifiedType && p->keyword_id == KeywordId::Const
                    && !p->children.empty()) p = p->children[0].get();
            }
            return p && p->kind == NodeKind::NameRef && is_template_parameter_of(d, p->text);
        };
        if (!(deduced(a, false) && deduced(b, true)) && !(deduced(a, true) && deduced(b, false))) return false;
        const RefCvShape arg = peel_ref_cv(*arg_types[0]);
        return arg.core && !arg.other_wrapper && arg.core->kind != NodeKind::ArrayType
            && arg.core->kind != NodeKind::FunctionType;
    };
    const auto takes_the_arguments = [&](const Declaration& d) {
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        std::vector<NodePtr> storage;
        bool undecided = false, constraint_undecided = false;
        return rank_template_candidate(d, args_v, st, scope, nullptr, mapping, packs, storage, nullptr,
                                       nullptr, &undecided, nullptr, &constraint_undecided) != kRankIncompat
            && !undecided && !constraint_undecided;
    };
    // Is the object of the call bound alike by two members?
    const auto takes_the_object_alike = [&](const Declaration& a, const Declaration& b) {
        if (!object_call || takes_the_object_as(a, b)) return true;
        const bool a_volatile = a.ast_node->is_volatile_method, b_volatile = b.ast_node->is_volatile_method;
        if (a.is_static_member || b.is_static_member) return a.is_static_member && b.is_static_member;
        const MemberRefQual qa = member_ref_qual(&a), qb = member_ref_qual(&b);
        if (qa == MemberRefQual::Rvalue || qb == MemberRefQual::Rvalue) {
            // (An object with a name is an lvalue.) `&&` is the better one of `&&` and `const &`.
            if (!receiver || qa == MemberRefQual::Lvalue || qb == MemberRefQual::Lvalue) return false;
        }
        if (a.is_const_method == b.is_const_method && a_volatile == b_volatile) return true;
        // `const` and `volatile`: neither holds of an object that both take.
        return a.is_const_method != a_volatile && b.is_const_method != b_volatile
            && (receiver ? !receiver->is_const && !receiver->is_volatile
                         : std::all_of(cc.res.candidates.begin(), cc.res.candidates.end(), [&](const Declaration* object) {
                   ObjectArg known;
                   return object && object->kind == DeclKind::Variable && variable_object_arg(*object, scope, known, st)
                       && !known.is_const && !known.is_volatile; }));
    };
    const auto has_rival = [&](const Declaration* d) {
        return d && cc.functions.size() > 1 && (plain_but_for_constraints(*d, false, object_call) || takes_one_pack(*d))
            && !decl_has_c_ellipsis(*d)
            && std::any_of(cc.functions.begin(), cc.functions.end(), [&](const Declaration* x) {
                   // An instance made for another call is no candidate beside its template.
                   if (!x || x == d || x->ast_node == d->ast_node || x->is_specialization
                       || !takes_the_object_alike(*d, *x)) return false;
                   // One signature, `const` and `volatile`.
                   if (object_call && d->is_const_method != x->is_const_method && !d->associated_constraints()
                       && !x->associated_constraints() && function_param_lists_equal(d, x, &st.target_info())
                       && same_return_type(*d, *x) && !decl_has_c_ellipsis(*x)
                       && (!x->is_template || takes_the_arguments(*x))) return true;
                   if (d->is_template && x->is_template
                       && (plain_but_for_constraints(*x, false, object_call) || takes_one_pack(*x))
                       && !decl_has_c_ellipsis(*x) && deduces_alike(*d, *x) && takes_the_arguments(*x))
                       return true;
                   if (!plain_signature(*d, false, object_call) || !plain_signature(*x, false, object_call)) return false;
                   return (x->owning_scope != d->owning_scope
                           && function_param_lists_equal(d, x, &st.target_info())
                           && same_return_type(*d, *x))
                       || converts_alike(*d, *x);
               });
    };
    // `f(T...)`, `f(...)` beside a pair as `f(T)` and `f(const T&)`: `f(T)` takes the argument as it is,
    // and is more specialized ([temp.deduct.partial]/8, [over.ics.rank]/2.2).
    const auto behind_a_tie_by_value = [&](const Declaration& d) {
        // `f(T, U...)` too, whatever reference to its `T`.
        const Node* first = d.is_template && param_count(d) == 2 && param_list_has_pack(d) ? param_type_at(d, 0) : nullptr;
        while (first && (first->kind == NodeKind::ReferenceType || first->kind == NodeKind::QualifiedType)
               && !first->children.empty()) first = first->children[0].get();
        if (!takes_one_pack(d) && !(decl_has_c_ellipsis(d) && param_count(d) == 0)
            && !(first && first->kind == NodeKind::NameRef && is_template_parameter_of(d, first->text))) return false;
        const auto takes_one = [&](const Declaration* b) {
            return b && b != &d && b->is_template && !b->is_specialization
                && plain_but_for_constraints(*b, false, object_call)
                && !param_list_has_pack(*b) && !decl_has_c_ellipsis(*b) && takes_the_object_alike(d, *b)
                && takes_the_arguments(*b);
        };
        return std::any_of(cc.functions.begin(), cc.functions.end(), [&](const Declaration* a) {
            const Node* const p = a && param_count(*a) == 1 ? param_type_at(*a, 0) : nullptr;
            return p && p->kind == NodeKind::NameRef && takes_one(a)
                && std::any_of(cc.functions.begin(), cc.functions.end(), [&](const Declaration* b) {
                       return a != b && takes_one(b) && a->ast_node != b->ast_node && deduces_alike(*a, *b); });
        });
    };
    const bool written_arguments = explicit_template_args_of(callee) != nullptr;
    const auto no_deduction_takes_the_arguments = [&](const Declaration& d) {
        return !written_arguments && (!object_call || receiver)
            && no_deduction_takes(d, args_v, arg_types, st, scope, /*members=*/receiver != nullptr);
    };
    // No function returns an array or a function: `T dv();` with an array for `T` is a
    // deduction failure ([temp.deduct.general]/11).
    const Node* const returned = winner && winner->is_template && cc.functions.size() == 1 && !object_call
        ? value_category::decl_return_slot(*winner) : nullptr;
    if (returned && (returned->kind == NodeKind::NameRef || returned->kind == NodeKind::QualifiedName
                     || returned->kind == NodeKind::TemplateId || returned->kind == NodeKind::QualifiedType)
        && calls_a_spelled_type(call, st, scope)) {
        NodePtr type = infer_operand_type(call, st, scope, nullptr);
        if (type) reduce_inferred_alias_ids(type, st);
        const Node* const t = type ? ast_helpers::peel_cv(peel_type_alias_chain(type.get(), st, scope,
                                                                                st.instance_registry()))
                                   : nullptr;
        if (t && (t->kind == NodeKind::ArrayType || t->kind == NodeKind::FunctionType)) return true;
    }
    if (!throwing && !object_call && !explicit_template_args_of(callee)
        && (!unqualified || callee.is_adl_suppressed
            || adl_set_complete(callee, arg_types, args_v.size(), st.target_info()))
        && call_ties(st, cc.functions, &callee, args_v, arg_types, scope, [&](const Declaration* d) {
               return deduction_fails(d)
                   || candidate_refused_by_proof(st, d, args_v, arg_types, cc.res.candidates, scope, object_given); },
               nullptr, barred)) return true;
    // Where the ranker finds no best function it may have counted one that a proof refuses.
    if (!winner && probe.viable >= 2) {
        std::vector<const Declaration*> rest;
        std::copy_if(cc.functions.begin(), cc.functions.end(), std::back_inserter(rest), [&](const Declaration* d) {
            // An instance made for another call does not stand for its template, which is refused here.
            return d && !(d->is_specialization && d->specialization_of) && !deduction_fails(d)
                && !candidate_refused_by_proof(st, d, args_v, arg_types, cc.res.candidates, scope, object_given); });
        if (!rest.empty() && rest.size() < cc.functions.size()) {
            PickProbe second;
            pick = pick_best(rest, cc.args_v, st, scope, explicit_template_args_of(callee), nullptr, &second,
                             object_known ? &object : nullptr);
            winner = pick.template_decl ? pick.template_decl : pick.concrete;
            probe = std::move(second);
        }
    }
    const auto waits_for_a_parameter = [&](const Declaration& d) {
        for (std::size_t i = 0; waits && i < args_v.size(); ++i) {
            const Node* const p = param_type_at(d, static_cast<int>(i));
            if (p && waits_for_class_of_parameter(d, *p, *arg_types[i], st)) *waits = true;
        }
        return waits && *waits;
    };
    if (winner && !barred(winner) && !has_rival(winner)
        && !deduction_fails(winner)
        && !lacks_arguments_for_its_pack(*winner, pick.template_pack_mapping, args_v.size())
        && !(pick.template_decl && !written_arguments
             && deduced_signature_refuses(*winner, pick.template_mapping, pick.template_pack_mapping, args_v, arg_types, st, scope))
        && !candidate_refused_by_proof(st, winner, args_v, arg_types, cc.res.candidates, scope, object_given)) {
        if (waits_for_a_parameter(*winner)) return false;
        return !throwing && (takes_a_deleted_copy(*winner, args_v, arg_types, st, scope, &pick)
                             || (!winner->is_template && uses_a_barred_conversion(*winner, args_v, st, scope)));
    }
    // #2790 — the ADL half of an unqualified call: no argument type that
    // could still bring in an associated namespace's overload.
    if (unqualified && !object_call && !callee.is_adl_suppressed
        && !adl_set_complete(callee, arg_types, args_v.size(),
                             st.target_info())) {
        return false;
    }
    // Two templates that nothing orders ([over.match.best.general]/2): their constraints do not, nor does
    // the object of a member call.
    if (!throwing && !probe.undecided && !explicit_template_args_of(callee) && probe.tied_templates.size() >= 2
        && std::all_of(arg_types.begin(), arg_types.end(), [](const NodePtr& t) {
               const Node& core = strip_cv_ref(*t);
               return core.kind != NodeKind::ArrayType && core.kind != NodeKind::FunctionType; })) {
        std::vector<const Declaration*> tied;
        for (const Declaration* d : probe.tied_templates)
            if (takes_the_arguments(*d) && !deduction_fails(d)
                && !candidate_refused_by_proof(st, d, args_v, arg_types, cc.res.candidates, scope, object_given)) tied.push_back(d);
        if (tied.size() >= 2 && std::all_of(tied.begin(), tied.end(), [&](const Declaration* d) {
                return d == tied[0] || takes_the_object_alike(*tied[0], *d); })) return true;
    }
    const auto refused = [&](const Declaration* d) {
        return deduction_fails(d)
            || candidate_refused_by_proof(st, d, args_v, arg_types, cc.res.candidates, scope, object_given);
    };
    // Two functions of one scope with one parameter list may be no two candidates here: a
    // friend of a class that is no associated one, a template redeclared. With a constraint and
    // without one they are two.
    const auto declared_twice = [&] {
        for (const Declaration* d : cc.functions)
            for (const Declaration* x : cc.functions)
                if (d != x && d && x && d->owning_scope == x->owning_scope
                    && static_cast<bool>(d->associated_constraints()) == static_cast<bool>(x->associated_constraints())
                    && function_param_lists_equal(d, x, &st.target_info()) && !refused(d) && !refused(x)) return true;
        return false;
    };
    // Nor does it order two user-defined conversions of one argument: `f(int&&)` and
    // `f(const int&&)` for a class with `operator bool()`.
    const auto ties_conversions = [&] {
        const InstanceRegistry* const registry = st.instance_registry();
        for (std::size_t i = 0; probe.viable >= 2 && i < args_v.size(); ++i) {
            const Declaration* const from = class_decl_for_type(strip_cv_ref(*arg_types[i]), st, scope, registry);
            const auto converts = [&](const Declaration* d) {
                const Node* const p = d && !d->is_template ? param_type_at(*d, static_cast<int>(i)) : nullptr;
                if (!p) return false;
                const Declaration* const to = class_decl_for_type(strip_cv_ref(*p), st, d->owning_scope, registry);
                const auto is_class = [](const Declaration* c) {
                    return c && c->ast_node && c->ast_node->kind != NodeKind::EnumDecl;
                };
                // No constructor makes a `P&`.
                if (!is_class(from) && p->kind == NodeKind::ReferenceType && !p->children.empty()
                    && p->punct_id != PunctuatorId::LogicalAnd && (top_cv_quals(*p->children[0]) & kCvConst) == 0)
                    return false;
                return (is_class(from) || is_class(to)) && from != to
                    && !(from && to && converts_to_base(from, to, st))
                    && !candidate_refused_by_proof(st, d, args_v, arg_types, cc.res.candidates, scope, object_given);
            };
            // Both are worse than a template that deduces the parameter, which no such conversion reaches.
            const auto deduces = [&](const Declaration* d) {
                const Node* const p = d && d->is_template && d->template_decl_node ? param_type_at(*d, static_cast<int>(i)) : nullptr;
                const std::function<bool(const Node&)> names_a_parameter = [&](const Node& n) {
                    return (n.kind == NodeKind::NameRef && is_template_parameter_of(*d, n.text))
                        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
                               return c && names_a_parameter(*c); });
                };
                return p && !names_a_parameter_out_of_deduction(*d, *p) && names_a_parameter(*p) && takes_the_arguments(*d);
            };
            if (std::count_if(cc.functions.begin(), cc.functions.end(), converts) >= 2
                && std::none_of(cc.functions.begin(), cc.functions.end(), deduces)) return true;
        }
        return false;
    };
    // The answer to a constraint is known where the ranker has one; whether one constraint is more than another
    // is not always.
    const auto refused_by_constraint = [&](const Declaration* d) {
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        std::vector<NodePtr> storage;
        bool undecided = false, constraint_undecided = false;
        return d->is_template && d->associated_constraints()
            && rank_template_candidate(*d, args_v, st, scope, nullptr, mapping, packs, storage, nullptr, nullptr,
                                       &undecided, nullptr, &constraint_undecided) == kRankIncompat
            && !undecided && !constraint_undecided;
    };
    const auto constraint_read = [&](const Declaration& d) {
        return d.is_template && d.template_decl_node && takes_the_arguments(d)
            && std::none_of(cc.functions.begin(), cc.functions.end(), [&](const Declaration* x) {
                   return x && x != &d && x->is_template && x->template_decl_node && x->associated_constraints()
                       && constraints_may_order(*d.template_decl_node, *x->template_decl_node)
                       && !templates_have_other_parameters(d, *x, st.target_info()) && !refused_by_constraint(x);
               });
    };
    if (!probe.undecided && (winner ? barred(winner) : !declared_twice() && !ties_conversions())
        && (!object_call || receiver) && !explicit_template_args_of(callee)
        && ranker_models_the_call(cc.functions, args_v, arg_types, st, scope, [&](const Declaration* d) {
               return d != winner && d->kind == DeclKind::Function && d->ast_node
                   && !ast_helpers::has_explicit_object_parameter(*d->ast_node)
                   && (refused(d) || refused_by_constraint(d));
           }, /*members=*/receiver != nullptr, constraint_read)) return true;
    // #2895 — an AMBIGUOUS call is ill-formed too ([over.match.best]/3).
    // The ranker's word is not the proof (it refuses to order calls it
    // cannot model); `validate_ambiguous_calls`' own ranking is, over
    // the set it can rank whole: arithmetic parameters and arguments,
    // namespace-scope functions or static members only. A namespace-
    // scope candidate declared after the call is not one at the
    // definition ([basic.scope.pdecl], [temp.res]) yet may sit in the
    // set the lookup returned, and an extra candidate can CREATE an
    // ambiguity: every one must provably precede the call. Asked when
    // the ranker left two or more candidates unrefused without a best
    // (its `ambiguous` flag covers crossing conversion vectors only).
    auto proven_ambiguous = [&]() -> bool {
        if (object_call || call.children[0]->kind == NodeKind::TemplateId
            || callee.tu_order == 0) {
            return false;
        }
        for (const Declaration* d : cc.functions) {
            if (!d || !d->ast_node) return false;
            if (d->is_static_member) continue;
            if (d->ast_node->tu_order == 0
                || d->ast_node->tu_order >= callee.tu_order) {
                return false;
            }
        }
        std::vector<const Node*> types;
        for (const NodePtr& t : arg_types) types.push_back(t.get());
        return arithmetic_call_provably_ambiguous(cc.functions, nullptr, types,
                                                  st.target_info())
            && !args_may_be_bit_fields(args_v, st, scope);
    };
    if (probe.ambiguous || probe.viable >= 2) {
        if (proven_ambiguous()) {
            if (std::getenv("CPPLET_DBG_SFINAE")) {
                std::fprintf(stderr,
                             "ambiguous-call: %zu candidate(s) at %u:%u\n",
                             cc.functions.size(),
                             static_cast<unsigned>(call.start_loc.line),
                             static_cast<unsigned>(call.start_loc.column));
            }
            return true;
        }
        if (probe.ambiguous
            && std::none_of(cc.functions.begin(), cc.functions.end(), has_rival)) return false;
    }
    // The verdicts an evaluated call gets (#1518, #892): the sole function
    // named is constrained out, or cannot take the arguments with its
    // template parameters named explicitly.
    if (!winner && sole_function_named(cc.functions)) {
        std::string why;
        if (every_candidate_constrained_out(probe)
            || (!probe.undecided && probe.viable == 0
                && explicit_template_provably_nonviable(
                       cc.functions, explicit_template_args_of(callee),
                       cc.args_v, arg_types, st, scope, why))) {
            return true;
        }
    }
    for (const Declaration* d : cc.functions) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) return false;
        if (barred(d)) continue;                // viable or not: the answer
        if (!d->is_template && !d->is_specialization && !d->specialization_of && explicit_template_args_of(callee))
            continue;                           // no candidate for `f<int>(x)`
        if (has_rival(d) || behind_a_tie_by_value(*d)) continue;   // not viable or ambiguous
        if (instance_beside_its_template(d, cc.functions)) continue;
        if (candidate_substitution_fails(st, d, args_v, scope,
                                        explicit_template_args_of(callee))) continue;
        // An explicit object parameter shifts every position.
        const bool takes_the_object = ast_helpers::has_explicit_object_parameter(*d->ast_node);
        if (!object_given && takes_the_object) return false;
        // Viable or not: it converts an argument by a deleted or inaccessible function.
        if (!throwing && !takes_the_object && !d->is_template && uses_a_barred_conversion(*d, args_v, st, scope)) continue;
        // Worse than a pair neither of which can be the best.
        if (std::any_of(cc.functions.begin(), cc.functions.end(), [&](const Declaration* b) {
                return b != d && has_rival(b) && deduces_one_class(st, *b, args_v, arg_types, scope)
                    && takes_worse_where_identity(st, *b, *d, args_v, arg_types, scope);
            })) continue;
        if (winner && barred(winner) && !probe.ambiguous && !probe.undecided
            && (takes_worse_where_identity(st, *winner, *d, args_v, arg_types, scope)
                || explicit_specialization_no_worse(*winner, *d, explicit_template_args_of(callee), args_v.size(), st)
                || (d->is_template
                    && takes_each_argument_as_it_is(st, *winner, args_v, arg_types, scope)))) continue;
        // The types that `f<int>(1, x, 2)` writes are known beside a `...` or a pack too.
        const bool open = (decl_has_c_ellipsis(*d) || param_list_has_pack(*d)) && !explicit_template_args_of(callee);
        if (no_deduction_takes_the_arguments(*d)) continue;
        if ((open || !deduction_fails(d))
            && !candidate_refused_by_proof(st, d, args_v, arg_types,
                                           cc.res.candidates, scope, object_given)) {
            (void)waits_for_a_parameter(*d);
            return false;
        }
    }
    if (std::getenv("CPPLET_DBG_SFINAE")) {
        std::fprintf(stderr,
                     "no-viable-call: %zu candidate(s) all provably not viable"
                     " at %u:%u\n",
                     cc.functions.size(),
                     static_cast<unsigned>(call.start_loc.line),
                     static_cast<unsigned>(call.start_loc.column));
    }
    return true;
}

// `l` of `requires { l(1); }` in a function of a template: written at `written`, it names a variable of the pattern,
// whose type is not the one of the variable that `scope`, in the instance, knows by this name
// (`auto l = [](auto) requires Small<T> { };`).
static bool names_variable_of_instance(std::string_view name, const Scope* written, const Scope* scope) {
    const auto declared_in = [name](const Scope* s) {
        while (s && !s->find_direct(name)) s = s->parent;
        return s;
    };
    const auto captured = [](const Scope& s) {
        return s.kind == ScopeKind::Class && s.ast_node && is_closure_class_decl(*s.ast_node);
    };
    const auto local = [&](const Scope* s) {
        return s && (s->kind == ScopeKind::Function || s->kind == ScopeKind::Block || captured(*s));
    };
    const auto place = [name](const Scope& s) {
        const auto* const found = s.find_direct(name);
        const Node* const n = found && !found->empty() && found->front() ? found->front()->ast_node.get() : nullptr;
        return std::pair<unsigned, unsigned>(n ? n->start_loc.line : 0, n ? n->start_loc.column : 0);
    };
    const Scope* const from = declared_in(written);
    const Scope* const in = declared_in(scope);
    return from != in && local(from) && local(in) && (captured(*from) || captured(*in) || place(*from) == place(*in));
}

// #2150 — the DECIDED half of "this call has no type": the call
// `Q::f(args)` names a COMPLETE candidate set and every candidate in it
// is provably not viable. A requires-expression's simple / type
// requirement, a SFINAE default and a decltype in a signature read a
// `true` here as a substitution failure ([expr.prim.req]/5,
// [temp.deduct]/8); `false` is "typed or unknown" — the one-sided
// silence of every other oracle. Deliberately narrow:
//   - QUALIFIED callees only: qualified lookup has no ADL leg and does
//     not depend on the scope the question is asked from, so the set
//     `collect_call_candidates` returns is the whole set wherever the
//     constraint is evaluated (an unqualified call needs the
//     definition context + ADL — not decided here);
//   - nothing dependent, every argument typed by the ranker itself
//     (`PickProbe::arg_types`), the ranker found no winner and no
//     ambiguity;
//   - and then a PROOF per candidate independent of the ranker (which
//     refuses valid calls it cannot model — #1394's lesson): the arity
//     excludes the call (no pack, no C ellipsis), or one position is
//     `param_provably_unreachable`. One unprovable candidate → false.
// #2895 — or, where the ranker found no best among several, a proof
// that the call is AMBIGUOUS (below), as ill-formed as no viable one.
bool call_provably_has_no_viable_candidate(SymbolTable& st,
                                           const Node& call,
                                           Scope* scope,
                                           const Scope* definition_scope,
                                           bool* waits, bool throwing) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]) {
        return false;
    }
    const Node& args = *call.children[1];
    if (args.kind != NodeKind::ArgList) return false;
    // #2894 — a MEMBER call `recv.m(args)` / `p->m(args)`: class member
    // lookup in the receiver's complete class names the whole set, which
    // the #2786 deleted-selection proof already reads; with no deleted
    // candidate in it and every candidate refused, no function is viable.
    if (call.children[0]->kind == NodeKind::MemberAccess) {
        UnevaluatedOperandScope unevaluated(scope);
        MemberCallSet m;
        if (!read_member_call_set(call, st, scope, m)) {
            m = {};
            if (!definition_scope || !read_member_call_set(call, st, definition_scope, m)) return false;
        }
        bool any_deleted = false;
        const char* verdict = nullptr;
        if (throwing) return false;   // `expression_provably_selects_deleted` reads it
        if (member_call_candidates_refused(m, st, scope, any_deleted,
                                           /*ranker_proof=*/false)) {
            if (any_deleted) return false;   // #2786's answer, not this one
            verdict = "every candidate provably not viable";
        } else if (member_call_provably_ambiguous(m, st, scope)) {
            verdict = "provably ambiguous";   // #2895
        } else {
            CallCandidates cc;
            cc.functions = m.raw;
            cc.args_v = m.args;
            cc.res.candidates.assign(m.found->begin(), m.found->end());
            if (!m.receiver_known || std::find(m.arg_types.begin(), m.arg_types.end(), nullptr) != m.arg_types.end()
                || !no_function_is_called(st, call, *call.children[0]->children[1], cc, m.args, &m.receiver,
                                          /*unqualified=*/false, scope, waits, throwing)) return false;
            verdict = "no best function";
        }
        if (std::getenv("CPPLET_DBG_SFINAE")) {
            std::fprintf(stderr, "no-viable-member-call: %s at %u:%u\n",
                         verdict,
                         static_cast<unsigned>(call.start_loc.line),
                         static_cast<unsigned>(call.start_loc.column));
        }
        return true;
    }
    // `[]<class U>(X<U>) { }(t)`: the call operator of its closure is the one candidate.
    if (const Node* const lambda = ast_helpers::peel_parens(call.children[0].get()); lambda->kind == NodeKind::LambdaExpr) {
        UnevaluatedOperandScope unevaluated(scope);
        const NodePtr closure = infer_operand_type(*lambda, st, scope, st.instance_registry());
        const Declaration* const cls = closure ? class_decl_for_type(*closure, st, scope, st.instance_registry()) : nullptr;
        const Scope* const members = cls && verdict_is_closure_class(cls) ? class_scope_of(*cls) : nullptr;
        const auto* const operators = members ? members->find_direct("operator()") : nullptr;
        if (!operators) return false;
        const std::vector<const Declaration*> found(operators->begin(), operators->end());
        CallCandidates cc;
        std::copy_if(found.begin(), found.end(), std::back_inserter(cc.functions), [&](const Declaration* d) {
            return d && !instance_beside_its_template(d, found); });
        cc.went_callable_object = true;
        for (const NodePtr& a : args.children) {
            if (!a || a->kind == NodeKind::PackExpansion || tree_has_dependent_name_ref(*a)) return false;
            cc.args_v.push_back(a.get());
        }
        return !cc.functions.empty() && no_function_is_called(st, call, *call.children[0], cc, cc.args_v, nullptr,
                                                              /*unqualified=*/false, scope, waits, throwing);
    }
    // #2790 — an UNQUALIFIED callee (`g(x)`, `g<int>(x)`) is decided
    // only with the requirement's DEFINITION scope: its ordinary lookup
    // runs from there ([temp.dep.candidate]: unqualified lookup at the
    // definition, ADL at the instantiation), stamped on a copy of the
    // callee as the #2356 `ordinary_lookup_scope` every lookup of it
    // already honours; the ADL half must be provably complete (below).
    const Node* head = call.children[0].get();
    if (head->kind == NodeKind::TemplateId && !head->children.empty()
        && head->children[0]) {
        head = head->children[0].get();
    }
    if (head->kind != NodeKind::QualifiedName
        && head->kind != NodeKind::NameRef) {
        return false;
    }
    // A parameter of the requires-expression, or of one around it, is no
    // name of the definition scope: `requires(const F& f, T& t) { f(t); }`.
    bool names_requires_parameter = false;
    for (const Scope* s = scope;
         head->kind == NodeKind::NameRef && s && s->ast_node
         && s->ast_node->kind == NodeKind::RequiresExpr && !names_requires_parameter;
         s = s->parent) {
        names_requires_parameter = s->find_direct(head->text) != nullptr;
    }
    const bool unqualified = head->kind == NodeKind::NameRef
        && !names_requires_parameter
        && !is_global_qualified_name(*call.children[0]);
    if (unqualified && !definition_scope) return false;
    NodePtr stamped;
    if (unqualified && !head->ordinary_lookup_scope
        && !names_variable_of_instance(head->text, definition_scope, scope)) {
        stamped = deep_copy(*call.children[0]);
        Node* h = stamped.get();
        if (h->kind == NodeKind::TemplateId) h = h->children[0].get();
        h->ordinary_lookup_scope = definition_scope;
    }
    // `U::f(t)` with `n::A` for `U` is `(n::A)::f(t)`.
    if (head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children[0]
        && head->children[0]->kind == NodeKind::QualifiedName) {
        stamped = deep_copy(*call.children[0]);
        ast_helpers::flatten_qualified_names(*stamped);
    }
    const Node& callee = stamped ? *stamped : *call.children[0];
    if (callee.is_dependent || tree_has_dependent_name_ref(call)) return false;
    std::vector<const Node*> args_v;
    bool listed = false;   // `f({})`
    for (const auto& c : args.children) {
        if (!c) return false;
        if (c->kind == NodeKind::PackExpansion) return false;
        listed |= c->kind == NodeKind::InitList;
        args_v.push_back(c.get());
    }
    // A requirement / decltype operand is UNEVALUATED: an argument that
    // is itself an unpinned call (`dv<T>()` after substitution) is typed
    // by the one unevaluated ranker (#2136), as `decltype` types it. The
    // argument-dependent lookup reads the types too.
    UnevaluatedOperandScope unevaluated(scope);
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, args, nullptr, cc)) {
        return false;
    }
    if (cc.res.is_ambiguous) return false;
    if (cc.functions.empty()) {
        // `f(t)` where nothing named `f` is declared ([temp.dep.candidate]/1); without an
        // argument the name is no dependent one.
        if (!unqualified || args_v.empty() || !cc.res.candidates.empty()
            || !names_no_declaration(*head, st, scope, definition_scope)) return false;
        std::vector<NodePtr> types;
        bool waiting = false;
        for (const Node* a : args_v) {
            NodePtr type = infer_operand_type(*a, st, scope, nullptr);
            if ((!type || tree_has_dependent_name_ref(*type)) && names_overload_set(*a, st, scope))
                continue;   // the lookup has read its functions
            if (!type) return false;
            waiting |= waits && request_associated_classes(*type, st, scope);
            types.push_back(std::move(type));
        }
        if (waiting) *waits = true;
        return !waiting && adl_set_complete(callee, types, types.size(), st.target_info());
    }
    if (unqualified) drop_strange_friends(cc, st, scope);
    // #892 — a call through an OBJECT (`f(x)` with `f` a lambda): its
    // `operator()` overloads are the whole set when the object converts to
    // no function; neither the namespace nor the ADL question applies.
    const bool object_call = cc.went_callable_object;
    if (object_call
        && !object_converts_to_nothing(cc.res.candidates, st, scope)) {
        return false;
    }
    // Complete? `Scope::find_direct` answers a namespace's OWN bucket
    // whole and folds its inline-namespace children in only when the
    // own bucket is empty, so `I::f` with `f` declared in `I` AND in an
    // `inline namespace v1` of `I` names a partial set. Any declaration
    // of the name in an inline child of a candidate's scope that the set
    // does not hold → unknown.
    if (!object_call) {
        std::string_view leaf;
        if (head->kind == NodeKind::NameRef) {
            leaf = head->text;
        } else if (!head->children.empty() && head->children.back()) {
            const Node& l = *head->children.back();
            if (l.kind == NodeKind::NameRef) {
                leaf = l.text;
            } else if (l.kind == NodeKind::TemplateId && !l.children.empty()
                       && l.children[0]
                       && l.children[0]->kind == NodeKind::NameRef) {
                leaf = l.children[0]->text;
            }
        }
        if (leaf.empty()) return false;
        for (const Declaration* d : cc.functions) {
            const Scope* os = d ? d->owning_scope : nullptr;
            if (!os) return false;
            if (const auto* extra = os->find_direct_inline_children(leaf)) {
                for (const Declaration* x : *extra) {
                    if (std::find(cc.functions.begin(), cc.functions.end(), x) == cc.functions.end()
                        && !(x && head->kind == NodeKind::NameRef && is_object_declared_after(*x, *head))) {
                        return false;
                    }
                }
            }
        }
    }
    if (listed) {
        // Only whether two functions tie is asked, or no parameter is there for a list.
        if (throwing || object_call || explicit_template_args_of(callee)) return false;
        std::vector<NodePtr> types, typed;   // a list has no type and no associated namespace
        for (const Node* a : args_v) {
            types.push_back(a->kind == NodeKind::InitList ? nullptr : infer_operand_type(*a, st, scope, nullptr));
            if (types.back() ? tree_has_dependent_name_ref(*types.back()) : a->kind != NodeKind::InitList) return false;
            if (types.back()) typed.push_back(deep_copy(*types.back()));
        }
        const auto refused = [&](const Declaration* d) {
            if (!d || !d->ast_node) return false;
            // [over.ics.list]/11
            const std::size_t fixed = decl_has_c_ellipsis(*d) && param_count(*d) >= 0
                ? static_cast<std::size_t>(param_count(*d)) : args_v.size();
            for (std::size_t i = 0; i < args_v.size(); ++i) {
                if (args_v[i]->kind != NodeKind::InitList) continue;
                if (i >= fixed) return true;
                // Two elements for a number or a pointer (/10).
                const Node* const pt = param_type_at(*d, static_cast<int>(i));
                if (pt && args_v[i]->children.size() > 1 && !tree_has_dependent_name_ref(*pt)
                    && scalar_family(pt, st, d->owning_scope).kind != ScalarFamily::None) return true;
            }
            return deduction_provably_fails(st, *d, args_v, types, scope);
        };
        return (!unqualified || callee.is_adl_suppressed
                || adl_set_complete(callee, typed, typed.size(), st.target_info()))
            && (std::all_of(cc.functions.begin(), cc.functions.end(), refused)
                || call_ties(st, cc.functions, &callee, args_v, types, scope, refused));
    }
    return no_function_is_called(st, call, callee, cc, args_v, nullptr, unqualified, scope, waits, throwing);
}

namespace overload_internal {

bool decl_is_deleted(const Declaration* d) {
    return d && (d->is_deleted || (d->ast_node && d->ast_node->is_deleted));
}

// Selecting `d` makes the expression ill-formed: it is deleted or, asked from `access_from`
// (null: access is not judged), a private or protected member ([temp.deduct.general]/8).
// `naming` is the class the member is looked up in, null when unknown.
bool deleted_or_inaccessible(const Declaration* d, const Scope* access_from,
                             const Declaration* naming, SymbolTable& st) {
    if (decl_is_deleted(d)) return true;
    if (!d || !access_from) return false;
    if (!naming) return selected_conversion_provably_inaccessible(*d, access_from);
    Node name;
    name.kind = NodeKind::NameRef;
    name.text = d->name;
    ClassMembers members = class_member_lookup(*naming, name, st);
    members.through_object = true;
    return members.found && class_member_provably_inaccessible(*naming, members, *d, access_from);
}

namespace {

// The parameters of `d` in front of a pack or `...`: each takes the argument of its
// position. 0 where the list is not read.
// Does `n`, a part of the signature of the template `d`, name a parameter of it where nothing is deduced,
// `typename Of<T>::type` or `Ar<N + 1>` ([temp.deduct.type]/5)?
bool names_a_parameter_out_of_deduction(const Declaration& d, const Node& n) {
    const std::function<bool(const Node&)> names = [&](const Node& t) {
        return (t.kind == NodeKind::NameRef && is_template_parameter_of(d, t.text))
            || std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) { return c && names(*c); });
    };
    if (n.kind == NodeKind::QualifiedName || n.kind == NodeKind::BinaryOp) return names(n);
    const Declaration* const alias = alias_template_head_decl(n);
    const NodePtr target = alias ? expand_alias_template_pattern(n, *alias) : nullptr;
    if (target) return names_a_parameter_out_of_deduction(d, *target);
    // A default argument is no part of the type.
    const std::size_t parts = n.kind == NodeKind::ParamDecl ? std::min<std::size_t>(1, n.children.size()) : n.children.size();
    return std::any_of(n.children.begin(), n.children.begin() + static_cast<std::ptrdiff_t>(parts), [&](const NodePtr& c) {
        return c && names_a_parameter_out_of_deduction(d, *c); });
}

int parameters_before_a_pack(const Declaration& d) {
    const Node* const list = function_param_list_node(d);
    int n = 0;
    if (list)
        for (const auto& p : list->children) {
            if (!p || p->kind != NodeKind::ParamDecl || p->is_pack) break;
            ++n;
        }
    return n;
}

// #2786 — a NON-deleted candidate the explicit arguments provably cannot
// call: the arity excludes it, or one position is
// `param_provably_unreachable` — the #2150 / #2790 per-candidate proof,
// independent of the ranker. Anything unreadable → false (no proof).
// `object_given`: `args` begins with the object, for an explicit object parameter.
// The callers below also accept the #2509 proof
// (`operator_candidate_may_be_viable` false: the ranker's Incompat over
// fully-read types), which covers a class argument against an unrelated
// class parameter.
// The type `t` of a parameter with what a `decltype(e)` denotes in the place of it, also behind the
// names of aliases: `using diff_t = decltype(p - q);`. Null without one, or where it has no value yet.
NodePtr parameter_type_of_decltype(const Node& t, SymbolTable& st, const Scope* scope) {
    if (tree_has_dependent_name_ref(t)) return nullptr;   // the `T` of a template is no alias `T` around it
    const auto wraps = [](const Node& n) {
        return (n.kind == NodeKind::ReferenceType || n.kind == NodeKind::QualifiedType || n.kind == NodeKind::PointerType)
            && !n.children.empty() && n.children[0];
    };
    const Node* core = &t;
    while (wraps(*core)) core = core->children[0].get();
    const InstanceRegistry* const registry = st.instance_registry();
    if (core->kind == NodeKind::NameRef || core->kind == NodeKind::QualifiedName)
        core = peel_type_alias_chain(core, st, scope, registry);
    if (!core || core->kind != NodeKind::DecltypeExpr || core->children.size() != 1 || !core->children[0]
        || decltype_is_type_dependent(*core, &st)) return nullptr;
    NodePtr type = infer_decltype_type(*core, st, scope, registry);
    if (!type || type->kind == NodeKind::DecltypeExpr || decltype_answer_not_yet_a_value(*core, type.get())
        || tree_has_dependent_name_ref(*type)) return nullptr;
    NodePtr out = deep_copy(t);
    NodePtr* at = &out;
    while (wraps(**at)) at = &(*at)->children[0];
    *at = std::move(type);
    return out;
}

}  // namespace

bool candidate_provably_not_viable(SymbolTable& st, const Declaration* d,
                                   const std::vector<const Node*>& args,
                                   const std::vector<NodePtr>& arg_types,
                                   const std::vector<const Declaration*>& raw,
                                   const Scope* scope, bool object_given) {
    if (!d || d->kind != DeclKind::Function || !d->ast_node) return false;
    if (!object_given && ast_helpers::has_explicit_object_parameter(*d->ast_node)) return false;
    int n = static_cast<int>(args.size());
    if (decl_has_c_ellipsis(*d) || param_list_has_pack(*d)) {
        if (n < merged_param_count_min(st, *d, raw)) return true;
        n = std::min(n, parameters_before_a_pack(*d));
    } else {
        const int pc = param_count(*d);
        const int pmin = merged_param_count_min(st, *d, raw);
        if (pc < 0 || pmin < 0) return false;
        if (n > pc || n < pmin) return true;
    }
    for (int i = 0; i < n; ++i) {
        const Node* pt = param_type_at(*d, i);
        if (!pt || !args[i] || !arg_types[i]) return false;
        const NodePtr denoted = parameter_type_of_decltype(*pt, st, d->owning_scope);
        if (denoted) pt = denoted.get();
        const NodePtr collapsed = collapsed_reference(*pt, st, d->owning_scope);   // `NR&` with `using NR = N&`
        if (collapsed) pt = collapsed.get();
        else if (const Node* const meant = type_behind_alias_template(*pt, st)) pt = meant;
        if (param_provably_unreachable(*pt, *arg_types[i], *args[i], st, scope)
            || reference_refuses_argument(st, *d, *pt, *args[i], *arg_types[i], scope)
            || (!tree_has_dependent_name_ref(*pt)
                && decided_standard_rank(kRankExact, *args[i], *arg_types[i],
                                         arg_category(*args[i], arg_types[i].get(), st, scope), *pt, st,
                                         scope, d->owning_scope) == kRankIncompat))
            return true;
    }
    return false;
}

namespace {

// Every constraint of `d`, if there is any, is arithmetic: `requires (sizeof(T) > 1)`.
bool constrained_by_sizes(const Declaration& d) {
    const std::function<bool(const Node&)> arithmetic = [&](const Node& n) {
        if (n.kind == NodeKind::IntegerLit || n.kind == NodeKind::BoolLit || n.kind == NodeKind::SizeofExpr) return true;
        return (n.kind == NodeKind::ParenExpr || n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp)
            && !n.resolved_decl
            && std::all_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && arithmetic(*c); });
    };
    const AssociatedConstraints all = d.associated_constraints();
    return (!all.head || arithmetic(*all.head)) && (!all.trailing || arithmetic(*all.trailing));
}

// The parameter list alone says when `d`, of a namespace or a static member, is viable and how it
// ranks: no constraint, no default template argument, no pack, no `...`; with `bounds`, a
// template may have parameters of an integer type (`template<class T, size_t N> void f(T (&)[N])`)
// and a constraint of sizes, and `...` is read too.
// (`members`: a member function that is not static is one too.)
bool plain_signature(const Declaration& d, bool bounds, bool members) {
    return (bounds ? constrained_by_sizes(d) : !d.associated_constraints() && !decl_has_c_ellipsis(d))
        && plain_but_for_constraints(d, bounds, members);
}

// (`packs`: a template may have packs, and take one after its other parameters. `defaults`: a parameter of the
// template may have a default argument.)
bool plain_but_for_constraints(const Declaration& d, bool bounds, bool members, bool packs, bool defaults) {
    if (d.kind != DeclKind::Function || !d.ast_node || !d.owning_scope
        || (d.owning_scope->kind != ScopeKind::Namespace
            && d.owning_scope->kind != ScopeKind::Global
            && !(d.owning_scope->kind == ScopeKind::Class && (d.is_static_member || members)
                 && !ast_helpers::has_explicit_object_parameter(*d.ast_node)))
        || d.has_c_language_linkage || (param_list_has_pack(d) && !(packs && parameters_before_a_pack(d) + 1 == param_count(d)))) {
        return false;
    }
    if (!d.is_template) return true;
    if (!d.template_decl_node || d.template_decl_node->children.empty()
        || !d.template_decl_node->children[0]) return false;
    const auto& params = d.template_decl_node->children[0]->children;
    return std::all_of(params.begin(), params.end(), [&](const NodePtr& p) {
        if (bounds && p && p->kind == NodeKind::TemplateNonTypeParam)
            return (packs || !p->is_pack) && (p->children.size() == 2 || (defaults && p->children.size() == 3))
                && p->children[0] && p->children[1] && p->children[1]->kind == NodeKind::NameRef;
        return p && p->kind == NodeKind::TemplateTypeParam && (packs || !p->is_pack)
            && (p->children.size() == 1 || (defaults && p->children.size() == 2)) && p->children[0]
            && p->children[0]->kind == NodeKind::NameRef;
    });
}

}  // namespace

DeducedTypeView view_deduced_type(const Node& t, SymbolTable& st, const Scope* scope) {
    DeducedTypeView view;
    const InstanceRegistry* registry = st.instance_registry();
    const Node* v = &t;
    for (int hops = 0; v && hops < 32; ++hops) {
        if (v->kind == NodeKind::ReferenceType || v->kind == NodeKind::QualifiedType) {
            if (v->kind == NodeKind::QualifiedType) {
                (v->keyword_id == KeywordId::Const ? view.is_const : view.is_volatile) = true;
            } else {
                (v->punct_id == PunctuatorId::LogicalAnd ? view.is_rvalue_ref : view.is_lvalue_ref) = true;
            }
            v = v->children.empty() ? nullptr : v->children[0].get();
            continue;
        }
        if (v->kind != NodeKind::NameRef && v->kind != NodeKind::QualifiedName
            && v->kind != NodeKind::TemplateId) break;
        const Node* next = peel_type_alias_chain(v, st, scope, registry);
        if (next && next != v) {
            v = next;
            continue;
        }
        const Declaration* d = v->resolved_decl ? v->resolved_decl
            : class_decl_for_type(*v, st, scope, registry);
        if (!d || d->kind != DeclKind::Type || !d->ast_node
            || (d->ast_node->kind != NodeKind::ClassDecl
                && d->ast_node->kind != NodeKind::EnumDecl)) return view;
        break;
    }
    if (v && ((v->kind == NodeKind::BuiltinType && v->keyword_id != KeywordId::Auto
               && v->keyword_id != KeywordId::Decltype && v->keyword_id != KeywordId::Nullptr)
              || v->kind == NodeKind::PointerType || v->kind == NodeKind::NameRef
              || v->kind == NodeKind::QualifiedName || v->kind == NodeKind::TemplateId)) {
        view.core = v;
    }
    return view;
}

namespace {

// `cls` is a class with another name than the template `name`, so no specialisation of it.
bool class_has_other_name(const Declaration& cls, std::string_view name) {
    if (cls.is_template || cls.template_decl_node) return false;
    std::string_view own = cls.name;
    own = own.substr(0, own.find('<'));
    if (const std::size_t scope = own.rfind("::"); scope != std::string_view::npos)
        own.remove_prefix(scope + 2);
    return own != name;
}

}  // namespace

// True when neither the class `cls` nor a base of it is a specialisation of a template
// called `name`. Every base has to be known.
bool class_provably_no_specialization_of(const Declaration& cls, std::string_view name,
                                         SymbolTable& st, int depth) {
    if (depth > 32 || !class_has_other_name(cls, name)) return false;
    const auto bases = concrete_member_bases(&cls, st, st.instance_registry());
    return verdict_bases_known(cls, &bases)
        && std::all_of(bases.begin(), bases.end(), [&](const Declaration* b) {
               return class_provably_no_specialization_of(*b, name, st, depth + 1);
           });
}

namespace {

// The one specialization of a template called `name` that the class `cls` is or derives from. Null when there are two,
// or a base that is not known.
const Declaration* only_specialization_of(const Declaration& cls, std::string_view name, SymbolTable& st) {
    const Declaration* found = nullptr;
    std::vector<const Declaration*> classes{&cls};
    for (std::size_t i = 0; i < classes.size(); ++i) {
        const Declaration* const c = classes[i];
        if (c->is_template || c->template_decl_node || !semantics::class_body_of(c)) return nullptr;
        const auto bases = concrete_member_bases(c, st, st.instance_registry());
        if (!verdict_bases_known(*c, &bases) || (found && !class_has_other_name(*c, name))) return nullptr;
        if (!class_has_other_name(*c, name)) found = c;
        for (const Declaration* const b : bases)
            if (std::find(classes.begin(), classes.end(), b) == classes.end()) classes.push_back(b);
    }
    return found;
}

// `name` is a type parameter of the function template `d`, or with `pack` a type pack.
bool is_type_parameter_of(const Declaration& d, std::string_view name, bool pack = false) {
    if (!d.is_template || !d.template_decl_node || d.template_decl_node->children.empty()
        || !d.template_decl_node->children[0]) return false;
    const auto& params = d.template_decl_node->children[0]->children;
    return std::any_of(params.begin(), params.end(), [&](const NodePtr& p) {
        return p && p->kind == NodeKind::TemplateTypeParam && p->is_pack == pack
            && !p->children.empty() && p->children[0]
            && p->children[0]->kind == NodeKind::NameRef && p->children[0]->text == name;
    });
}

}  // namespace

// `name` is a parameter of the function template `d`, for a type or for a value.
bool is_template_parameter_of(const Declaration& d, std::string_view name) {
    if (!d.is_template || !d.template_decl_node || d.template_decl_node->children.empty()
        || !d.template_decl_node->children[0]) return false;
    const auto& params = d.template_decl_node->children[0]->children;
    return std::any_of(params.begin(), params.end(), [&](const NodePtr& p) {
        return p && std::any_of(p->children.begin(), p->children.end(), [&](const NodePtr& c) {
                   return c && c->kind == NodeKind::NameRef && c->text == name;
               });
    });
}

namespace {

// The type `t` in the signature of the function template `d` deduces one of its type
// parameters: `T`, `Ts...`, `T*`, `R(Args...)` ([temp.deduct.type]/8).
const Declaration* deduced_class_template(const Declaration& d, const RefCvShape& p);
bool deduces_a_parameter(const Declaration& d, const Node& t) {
    switch (t.kind) {
    case NodeKind::NameRef:
        return is_type_parameter_of(d, t.text) || is_type_parameter_of(d, t.text, /*pack=*/true);
    case NodeKind::PackExpansion: case NodeKind::PointerType: case NodeKind::ReferenceType:
    case NodeKind::QualifiedType: case NodeKind::FunctionType: case NodeKind::ParamList:
    case NodeKind::MemberPointerType:
        return std::any_of(t.children.begin(), t.children.end(),
                           [&](const NodePtr& c) { return c && deduces_a_parameter(d, *c); });
    case NodeKind::ArrayType:
        return !t.children.empty() && t.children[0] && deduces_a_parameter(d, *t.children[0]);
    case NodeKind::TemplateId:
        return deduced_class_template(d, peel_ref_cv(t));
    case NodeKind::ParamDecl:
        return !t.children.empty() && t.children[0] && deduces_a_parameter(d, *t.children[0]);
    default:
        return false;
    }
}

// A type parameter of the function template `d` that has no default and that none of the first
// `given` parameters of the function names is never deduced: `template<class> void f(int)` takes
// no call `f(1)`. Nor is one named in `decltype` or in a type with a parameter in front of `::`
// only, `f(typename T::x)` ([temp.deduct.type]/4, /5).
bool leaves_a_parameter_undeduced(const Declaration& d, std::size_t given) {
    if (!d.is_template || !d.template_decl_node || d.template_decl_node->children.empty()
        || !d.template_decl_node->children[0] || !d.ast_node) return false;
    const auto& parts = d.ast_node->children;
    const auto list = std::find_if(parts.begin(), parts.end(),
                                   [](const NodePtr& c) { return c && c->kind == NodeKind::ParamList; });
    if (list == parts.end()) return false;
    const auto& params = d.template_decl_node->children[0]->children;
    // `named`: a parameter of `d`, the one with that name if it is not empty.
    const auto names = [&](const auto& self, const Node& n, std::string_view named, int depth) -> bool {
        if (n.kind == NodeKind::DecltypeExpr && !named.empty()) return false;
        if (n.kind == NodeKind::QualifiedName && !n.children.empty() && !named.empty()
            && std::any_of(n.children.begin(), n.children.end() - 1,
                           [&](const NodePtr& c) { return c && self(self, *c, {}, depth); })) return false;
        if (const Declaration* const alias = depth < 8 ? alias_template_head_decl(n) : nullptr) {
            const NodePtr target = expand_alias_template_pattern(n, *alias);
            if (target) return self(self, *target, named, depth + 1);
        }
        return (named.empty() ? n.kind == NodeKind::NameRef && is_template_parameter_of(d, n.text) : n.text == named)
            || (n.kind == NodeKind::BuiltinType && n.keyword_id == KeywordId::Auto)
            || std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && self(self, *c, named, depth); });
    };
    const auto& taken = (*list)->children;
    const auto end = std::any_of(taken.begin(), taken.end(), [](const NodePtr& p) { return !p || p->is_pack; })
        ? taken.end() : taken.begin() + static_cast<std::ptrdiff_t>(std::min(given, taken.size()));
    return std::any_of(params.begin(), params.end(), [&](const NodePtr& p) {
        if (!p || p->is_pack || ast_helpers::template_param_default(*p)
            || (p->kind != NodeKind::TemplateTypeParam && p->kind != NodeKind::TemplateNonTypeParam)) return false;
        const Node* const name = ast_helpers::template_param_name_node(*p);
        return !name
            || std::none_of(taken.begin(), end, [&](const NodePtr& c) {
                   if (!c) return false;
                   // The bound of an array that is a pointer deduces nothing: `h(T[N])`.
                   const NodePtr adjusted = c->children.empty() || !c->children[0]
                       ? nullptr : adjusted_parameter_pattern(*c->children[0]);
                   return names(names, adjusted ? *adjusted : *c, name->text, 0); });
    });
}

// The parameter type `t` with the alias templates in it looked through: `P<P<T>>&` with
// `template<class T> using P = T*;` is `T**&`. Null where it names none.
NodePtr behind_alias_templates(const Node& t, int depth = 0) {
    NodePtr out;
    for (int hops = 0; hops < 8; ++hops) {
        const Node* at = out ? out.get() : &t;
        std::size_t wrappers = 0;
        bool reference = false;
        while ((at->kind == NodeKind::ReferenceType || at->kind == NodeKind::QualifiedType)
               && !at->children.empty() && at->children[0]) {
            reference = at->kind == NodeKind::ReferenceType;
            at = at->children[0].get();
            ++wrappers;
        }
        const Declaration* const alias = alias_template_head_decl(*at);
        NodePtr target = alias ? expand_alias_template_pattern(*at, *alias) : nullptr;
        // `R<T>&` with a reference for `R<T>` collapses.
        if (!target || (reference && target->kind == NodeKind::ReferenceType)) break;
        if (!out) out = deep_copy(t);
        NodePtr* slot = &out;
        while (wrappers-- > 0) slot = &(*slot)->children[0];
        *slot = std::move(target);
    }
    const Node& whole = out ? *out : t;
    if (depth >= 8 || whole.kind == NodeKind::DecltypeExpr || whole.kind == NodeKind::QualifiedName) return out;
    for (std::size_t i = 0; i < whole.children.size(); ++i) {
        const Node* const part = (out ? *out : t).children[i].get();
        NodePtr read = part ? behind_alias_templates(*part, depth + 1) : nullptr;
        if (!read) continue;
        if (!out) out = deep_copy(t);
        out->children[i] = std::move(read);
    }
    return out;
}

// The template argument `a`, written in `scope`, provably does not have the form `p` that a
// parameter of the function template `d` spells: `R()` for `int`, `T*` for a class.
bool argument_form_differs(const Declaration& d, const Node& p, const Node& a, SymbolTable& st, const Scope* scope) {
    if (const NodePtr aliased = behind_alias_templates(p)) return argument_form_differs(d, *aliased, a, st, scope);
    // `Mat<T, 3, K>` and a `Mat<T, 2, 2>`.
    if (p.kind == NodeKind::IntegerLit && a.kind == NodeKind::IntegerLit) return p.int_value != a.int_value;
    if (p.kind == NodeKind::BoolLit && a.kind == NodeKind::BoolLit) return p.keyword_id != a.keyword_id;
    const Node* const given = ast_helpers::peel_cv(peel_type_alias_chain(&a, st, scope, st.instance_registry()));
    if (!given || tree_has_dependent_name_ref(*given)) return false;
    if (p.kind == NodeKind::QualifiedType) {
        const Node* const bare = ast_helpers::peel_cv(&p);
        // `const T` is no function type (CWG 1584).
        return bare && ((given->kind == NodeKind::FunctionType && bare->kind == NodeKind::NameRef
                         && is_type_parameter_of(d, bare->text))
                        || argument_form_differs(d, *bare, a, st, scope));
    }
    const auto composite = [](const Node& n) {
        return n.kind == NodeKind::PointerType || n.kind == NodeKind::ReferenceType
            || n.kind == NodeKind::FunctionType || n.kind == NodeKind::ArrayType
            || n.kind == NodeKind::MemberPointerType;
    };
    const bool null = names_nullptr_type(*given, st, scope);
    const bool plain = null || (given->kind == NodeKind::BuiltinType && given->keyword_id != KeywordId::Auto
                                && given->keyword_id != KeywordId::Decltype);
    if (p.kind == NodeKind::BuiltinType)
        return composite(*given)
            || (null ? p.keyword_id != KeywordId::Nullptr
                     : plain && (p.keyword_id != given->keyword_id
                                 || semantics::int_kind_of(p) != semantics::int_kind_of(*given))
                         && !types_equal(p, *given));
    if (p.kind == NodeKind::TemplateId) {
        if (!deduces_a_parameter(d, p)) return false;
        if (composite(*given) || plain || enum_decl_of_type_node(given, false, st, scope)) return true;
        const Declaration* const primary = deduced_class_template(d, peel_ref_cv(p));
        const Declaration* const cls = class_decl_for_type(*given, st, scope, st.instance_registry());
        return primary && cls && cls->kind == DeclKind::Type && class_provably_no_specialization_of(*cls, primary->name, st);
    }
    if (!composite(p)) return false;
    if (given->kind != p.kind) {
        const Declaration* const named = class_decl_for_type(*given, st, scope, st.instance_registry());
        return composite(*given) || plain || (named && named->kind == DeclKind::Type && named->ast_node);
    }
    if (p.children.empty() || !p.children[0] || given->children.empty() || !given->children[0]) return false;
    if (argument_form_differs(d, *p.children[0], *given->children[0], st, scope)) return true;
    if (p.kind == NodeKind::ArrayType && p.children.size() > 1 && p.children[1] && p.children[1]->kind == NodeKind::IntegerLit)
        return given->children.size() < 2 || !given->children[1]
            || (given->children[1]->kind == NodeKind::IntegerLit && given->children[1]->int_value != p.children[1]->int_value);
    if (p.kind != NodeKind::FunctionType || p.children.size() < 2 || given->children.size() < 2
        || !p.children[1] || !given->children[1]) return false;
    // The parameters, up to a pack.
    const auto parameters = [](const Node& list, bool& open) {
        std::vector<const Node*> types;
        for (const NodePtr& c : list.children) {
            const Node* const t = c && c->kind == NodeKind::ParamDecl && !c->is_pack && !c->children.empty()
                ? c->children[0].get() : nullptr;
            open = !t || t->kind == NodeKind::PackExpansion;
            if (open) break;
            types.push_back(t);
        }
        if (types.size() == 1 && types[0]->kind == NodeKind::BuiltinType
            && types[0]->keyword_id == KeywordId::Void) types.clear();
        return types;
    };
    bool open_p = false, open_a = false;
    const auto of_p = parameters(*p.children[1], open_p), of_a = parameters(*given->children[1], open_a);
    if (!open_p && !open_a && of_p.size() != of_a.size()) return true;
    for (std::size_t i = 0; i < of_p.size() && i < of_a.size(); ++i) {
        // One of an array or a function type is a pointer ([dcl.fct]/5).
        const auto adjusted = [](const Node& t) {
            return t.kind == NodeKind::ArrayType || t.kind == NodeKind::FunctionType;
        };
        if (!adjusted(*of_p[i]) && !adjusted(*of_a[i]) && argument_form_differs(d, *of_p[i], *of_a[i], st, scope))
            return true;
    }
    return false;
}

// The class template `Box` of a parameter `Box<T>`, `Box<T>&` or `const Box<T>&` of the
// function template `d` that deduces a parameter there; else null.
const Declaration* deduced_class_template(const Declaration& d, const RefCvShape& p) {
    if (!p.core || p.core->kind != NodeKind::TemplateId || p.other_wrapper
        || p.core->children.size() != 2 || !p.core->children[0] || !p.core->children[1]) return nullptr;
    const Node* head = p.core->children[0].get();
    const Declaration* primary = head->resolved_decl;
    if (head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back()) {
        head = head->children.back().get();
        if (!primary) primary = head->resolved_decl;
    }
    const auto& written = p.core->children[1]->children;
    const bool deduces = std::any_of(written.begin(), written.end(), [&](const NodePtr& a) {
        return a && (deduces_a_parameter(d, *a)
                     || (a->kind == NodeKind::NameRef && is_template_parameter_of(d, a->text)));   // `Of<N>`
    });
    return deduces && head->kind == NodeKind::NameRef && primary && primary->is_template
            && primary->kind == DeclKind::Type && primary->ast_node
            && primary->ast_node->kind == NodeKind::ClassDecl
        ? primary : nullptr;
}

// Every parameter of the template `best` is a bare `T`, `T&` or `T&&`, to which any argument
// it takes converts by the identity (or by a decay, which ranks alike), while `d` takes one
// of the arguments as a base of it (the template `Tw<T>&` and a class derived from `Tw<int>`)
// or, being no template, as another type or, where `best` takes a reference, as `const X&`:
// `d` is the worse candidate ([over.ics.rank]/3.2.6, /4).
bool takes_worse_where_identity(SymbolTable& st, const Declaration& best, const Declaration& d,
                                 const std::vector<const Node*>& args,
                                 const std::vector<NodePtr>& arg_types, const Scope* scope) {
    if (!best.is_template) return false;
    const auto class_of = [&](const Node* type, const Scope* at) -> const Declaration* {
        const Declaration* const c = type && !tree_has_dependent_name_ref(*type)
            ? class_decl_for_type(*type, st, at, st.instance_registry()) : nullptr;
        return c && c->kind == DeclKind::Type && !c->is_template ? c : nullptr;
    };
    bool base = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* const bt = param_type_at(best, static_cast<int>(i));
        const Node* const dt = param_type_at(d, static_cast<int>(i));
        if (!bt || !dt || i >= arg_types.size() || !arg_types[i]) return false;
        const RefCvShape b = peel_ref_cv(*bt);
        if (!b.core || b.core->kind != NodeKind::NameRef || (b.is_ref && b.is_const) || b.other_wrapper
            || !is_type_parameter_of(best, b.core->text)) return false;
        const DeducedTypeView a = view_deduced_type(*arg_types[i], st, scope);
        // `T&` takes no rvalue but a const one ([temp.deduct.call]/3, [dcl.init.ref]/5).
        if (b.is_ref && !b.is_rvalue_ref && !(a.is_const && !a.is_volatile)
            && known_argument_category(*args[i], *arg_types[i], a, st, scope) != refbind::Category::LValue)
            return false;
        if (!d.is_template) {
            const DeducedTypeView p = view_deduced_type(*dt, st, d.owning_scope);
            const Declaration* const from = class_of(a.core, scope);
            const Declaration* const to = class_of(p.core, d.owning_scope);
            base |= from && to
                && (from != to || (b.is_ref && p.is_lvalue_ref && p.is_const && !a.is_const));
            continue;
        }
        const Declaration* const primary = deduced_class_template(d, peel_ref_cv(*dt));
        const Node* const given = a.core;
        const Declaration* const cls = primary && given
            ? class_decl_for_type(*given, st, scope, st.instance_registry()) : nullptr;
        base |= cls && cls->kind == DeclKind::Type && class_has_other_name(*cls, primary->name);
    }
    return base;
}

}  // namespace

// The value category of an argument whose type `view` reads. A call is what
// its return type says ([expr.call]/13).
// A literal but a string, an enumerator or a lambda: a prvalue.
bool is_value_literal(const Node& arg) {
    const Node& e = *ast_helpers::peel_parens(&arg);
    switch (e.kind) {
    case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit: case NodeKind::BoolLit:
    case NodeKind::NullPtrLit: case NodeKind::LambdaExpr: case NodeKind::NameRef: case NodeKind::QualifiedName:
        return value_category::is_rvalue_expr_shape_proven(e);
    default: return false;
    }
}

namespace {

refbind::Category known_argument_category(const Node& arg, const Node& type,
                                          const DeducedTypeView& view, SymbolTable& st,
                                          const Scope* scope) {
    if (is_value_literal(arg)) return refbind::Category::PRValue;
    const refbind::Category category = argument_value_category(arg, &type, st, scope);
    if (category != refbind::Category::Unknown || !view.core
        || !calls_a_spelled_type(*ast_helpers::peel_parens(&arg), st, scope)) return category;
    return view.is_lvalue_ref ? refbind::Category::LValue
        : view.is_rvalue_ref ? refbind::Category::XValue : refbind::Category::PRValue;
}

}  // namespace

bool is_rvalue(refbind::Category c) {
    return c == refbind::Category::XValue || c == refbind::Category::PRValue;
}

namespace {

// `template<class T> void d(T&, T&)`, without constraints, called with lvalues of one class:
// it provably is viable.
bool deduces_one_class(SymbolTable& st, const Declaration& d, const std::vector<const Node*>& args,
                       const std::vector<NodePtr>& arg_types, const Scope* scope) {
    if (!d.is_template || d.associated_constraints() || !d.template_decl_node
        || d.template_decl_node->children.empty() || !d.template_decl_node->children[0]
        || d.template_decl_node->children[0]->children.size() != 1
        || args.empty() || args.size() != arg_types.size()
        || param_count(d) != static_cast<int>(args.size())) return false;
    const Declaration* cls = nullptr;
    bool is_const = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* const pt = param_type_at(d, static_cast<int>(i));
        if (!pt || pt->kind != NodeKind::ReferenceType || pt->punct_id != PunctuatorId::Amp || !arg_types[i]) return false;
        const RefCvShape p = peel_ref_cv(*pt);
        if (!p.core || p.core->kind != NodeKind::NameRef || p.is_const || p.other_wrapper
            || !is_type_parameter_of(d, p.core->text)) return false;
        const DeducedTypeView a = view_deduced_type(*arg_types[i], st, scope);
        const Declaration* const c = a.core && !tree_has_dependent_name_ref(*a.core)
            ? class_decl_for_type(*a.core, st, scope, st.instance_registry()) : nullptr;
        if (!c || c->is_template || a.is_volatile || (i > 0 && (c != cls || a.is_const != is_const))
            || known_argument_category(*args[i], *arg_types[i], a, st, scope) != refbind::Category::LValue)
            return false;
        cls = c;
        is_const = a.is_const;
    }
    return true;
}

// The function `best`, no template, takes every argument as it is: `S&` for an lvalue `S`.
// No candidate converts one better, and a template that converts all as well is the worse
// candidate ([over.match.best.general]/2.5).
bool takes_each_argument_as_it_is(SymbolTable& st, const Declaration& best,
                                  const std::vector<const Node*>& args,
                                  const std::vector<NodePtr>& arg_types, const Scope* scope) {
    if (best.is_template || best.associated_constraints() || args.size() != arg_types.size()) return false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* const pt = param_type_at(best, static_cast<int>(i));
        if (!pt || !arg_types[i] || tree_has_dependent_name_ref(*pt)) return false;
        const DeducedTypeView p = view_deduced_type(*pt, st, best.owning_scope);
        const DeducedTypeView a = view_deduced_type(*arg_types[i], st, scope);
        if (!p.core || !a.core) return false;
        std::string sp, sa;
        if (!canonical::spell(*p.core, sp, st.target_info())
            || !canonical::spell(*a.core, sa, st.target_info()) || sp.empty() || sp != sa) return false;
        if (!p.is_lvalue_ref && !p.is_rvalue_ref) continue;
        const refbind::Category category =
            known_argument_category(*args[i], *arg_types[i], a, st, scope);
        if (p.is_const != a.is_const || p.is_volatile != a.is_volatile
            || (p.is_lvalue_ref ? category != refbind::Category::LValue : !is_rvalue(category))) return false;
    }
    return !args.empty();
}

// The reference parameter `param` of `d` provably does not bind to the argument
// ([dcl.init.ref]/5): `int&` to an rvalue, `int&&` to an lvalue `int`.
bool reference_refuses_argument(SymbolTable& st, const Declaration& d, const Node& param,
                                const Node& arg, const Node& arg_type, const Scope* scope) {
    if (param.kind != NodeKind::ReferenceType || tree_has_dependent_name_ref(param)) return false;
    const DeducedTypeView type = view_deduced_type(arg_type, st, scope);
    if (!type.core) return false;
    return reference_param_refuses_argument(
        param, arg_type, known_argument_category(arg, arg_type, type, st, scope), st, scope,
        d.owning_scope);
}

// No template parameter of `d` has a default argument.
bool has_no_default_argument(const Declaration& d) {
    if (!d.template_decl_node || d.template_decl_node->children.empty()
        || !d.template_decl_node->children[0]) return false;
    const auto& params = d.template_decl_node->children[0]->children;
    return std::all_of(params.begin(), params.end(), [](const NodePtr& p) {
        return p && p->kind == NodeKind::TemplateTypeParam && p->children.size() <= 1;
    });
}

// A function template whose parameters are its own type parameters, bare or behind `&` /
// `const &` (`template<class T> void f(T&, T&)`), refuses the call when two arguments deduce
// different types ([temp.deduct.type]/2), or when a `T&` meets an rvalue of a type that is
// not const ([dcl.init.ref]/5). `Box<T>&` refuses what is no `Box` and derives from none
// ([temp.deduct.call]/4). Every other pattern is unknown.
// Are the types `a` and `b`, without aliases and top-level cv, two types?
bool deduced_cores_differ(const Node& a, const Node& b, SymbolTable& st, const Scope* scope, int depth = 0) {
    const auto named = [](const Node& n) {
        return n.kind != NodeKind::BuiltinType && n.kind != NodeKind::PointerType;
    };
    if (named(a) && named(b)) return provably_different_canonical_type(a, b, st.target_info());
    if (a.kind != b.kind) return true;
    if (a.kind == NodeKind::BuiltinType) {
        if ((a.keyword_id == KeywordId::Nullptr) != (b.keyword_id == KeywordId::Nullptr)) return true;
        std::string sa, sb;
        return canonical::spell(a, sa, st.target_info()) && canonical::spell(b, sb, st.target_info())
            && !sa.empty() && !sb.empty() && sa != sb;
    }
    if (depth > 8 || a.children.empty() || b.children.empty() || !a.children[0] || !b.children[0]) return false;
    const DeducedTypeView x = view_deduced_type(*a.children[0], st, scope);
    const DeducedTypeView y = view_deduced_type(*b.children[0], st, scope);
    return x.core && y.core
        && (x.is_const != y.is_const || x.is_volatile != y.is_volatile
            || deduced_cores_differ(*x.core, *y.core, st, scope, depth + 1));
}

}  // namespace

// `const int (&)[3]`, `const T[3]`
static bool has_const_elements(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    for (int hop = 0; t && hop < 16; ++hop) {
        t = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (t && t->kind == NodeKind::QualifiedType && t->keyword_id == KeywordId::Const) return true;
        if (!t || t->children.empty()
            || (t->kind != NodeKind::ReferenceType && t->kind != NodeKind::ArrayType && t->kind != NodeKind::QualifiedType)) break;
        t = t->children[0].get();
    }
    return false;
}

bool deduction_provably_fails(SymbolTable& st, const Declaration& d,
                              const std::vector<const Node*>& args,
                              const std::vector<NodePtr>& arg_types, const Scope* scope,
                              bool object_given) {
    if (!d.is_template || !d.ast_node) return false;
    if (!object_given && ast_helpers::has_explicit_object_parameter(*d.ast_node)) return false;
    if (leaves_a_parameter_undeduced(d, args.size())) return true;
    const auto is_type_parameter = [&](std::string_view name) { return is_type_parameter_of(d, name); };
    struct Deduced { std::string_view name; DeducedTypeView type; bool cv_known; bool is_reference; };
    std::vector<Deduced> deduced;
    // Does the parameter `name` stand for another type at an earlier position ([temp.deduct.type]/2)?
    const auto deduces_another = [&](const Deduced& now) {
        for (const Deduced& other : deduced) {
            if (other.name != now.name) continue;
            if (other.is_reference != now.is_reference
                || (now.cv_known && other.cv_known
                    && (other.type.is_const != now.type.is_const || other.type.is_volatile != now.type.is_volatile))
                || deduced_cores_differ(*other.type.core, *now.type.core, st, scope)) return true;
        }
        deduced.push_back(now);
        return false;
    };
    // `view_deduced_type` reads no array, no function and no pointer to a member: each is another type than those in `deduced`.
    const auto is_unread = [&](const Node& t) {
        const Node* const named = peel_type_alias_chain(&t, st, scope, st.instance_registry());
        const Node* const core = named ? peel_ref_cv(*named).core : nullptr;
        return core && (core->kind == NodeKind::ArrayType || core->kind == NodeKind::FunctionType
                        || core->kind == NodeKind::MemberPointerType);
    };
    const auto is_deduced = [&](std::string_view name, bool but_for_a_pointer = false) {
        return std::any_of(deduced.begin(), deduced.end(), [&](const Deduced& other) {
            return other.name == name && !(but_for_a_pointer && other.type.core->kind == NodeKind::PointerType); });
    };
    for (std::size_t i = 0; i < args.size() && i < arg_types.size(); ++i) {
        const Node* pt = param_type_at(d, static_cast<int>(i));
        if (!pt || !args[i]) return false;
        const NodePtr aliased = behind_alias_templates(*pt);
        if (aliased) pt = aliased.get();
        const NodePtr adjusted = adjusted_parameter_pattern(*pt);
        if (adjusted) pt = adjusted.get();
        const RefCvShape p = peel_ref_cv(*pt);
        // A braced list deduces an array or a `std::initializer_list`, by its elements
        // ([temp.deduct.call]/1).
        if (args[i]->kind == NodeKind::InitList && args.size() == 1 && p.core
            && (p.core->kind == NodeKind::NameRef || p.core->kind == NodeKind::PointerType
                || args[i]->children.empty())
            && deduces_a_parameter(d, *p.core) && has_no_default_argument(d)) return true;
        if (!arg_types[i]) return false;
        const bool to_non_const_lvalue = p.is_ref && !p.is_rvalue_ref && !p.is_const;
        // `W<T>&&`, `T*&&`, `T (&&)[N]` is no forwarding reference: it takes no lvalue of a type that it deduces from. Nor
        // does `W<T>&`, `T*&`, `T (&)[N]` take an rvalue, but for an array of constants.
        if (p.is_ref && p.core && p.core->kind != NodeKind::NameRef && p.core->kind != NodeKind::FunctionType
            && deduces_a_parameter(d, *p.core)) {
            const refbind::Category category = known_argument_category(
                *args[i], *arg_types[i], view_deduced_type(*arg_types[i], st, scope), st, scope);
            const bool pointer = p.core->kind == NodeKind::PointerType || p.core->kind == NodeKind::MemberPointerType;
            if (pointer && (top_cv_quals(*arg_types[i]) & ~top_cv_quals(*pt->children[0])) != 0) return true;   // `T*&` and a `int* const`
            if (p.is_rvalue_ref ? category == refbind::Category::LValue
                                : is_rvalue(category) && (top_cv_quals(*pt->children[0]) & kCvConst) == 0
                                    && !(p.core->kind == NodeKind::ArrayType && (has_const_elements(*p.core, st, d.owning_scope)
                                                                                 || has_const_elements(*arg_types[i], st, scope))))
                return true;
        }
        if (const Declaration* const primary = deduced_class_template(d, p)) {
            const DeducedTypeView view = view_deduced_type(*arg_types[i], st, scope);
            const Node* given = view.core;
            if (!given) {
                // An array is no class, nor is the pointer it decays to.
                const Node* const named = peel_type_alias_chain(peel_ref_cv(*arg_types[i]).core, st, scope,
                                                                st.instance_registry());
                const Node* const core = named ? peel_ref_cv(*named).core : nullptr;
                if (core && (core->kind == NodeKind::ArrayType || core->kind == NodeKind::FunctionType
                             || core->kind == NodeKind::MemberPointerType
                             || names_nullptr_type(*core, st, scope))) return true;
                continue;
            }
            if (to_non_const_lvalue
                && is_rvalue(known_argument_category(*args[i], *arg_types[i], view, st, scope))) return true;
            if (given->kind == NodeKind::BuiltinType || given->kind == NodeKind::PointerType) return true;
            const Declaration* cls = class_decl_for_type(*given, st, scope, st.instance_registry());
            if (cls && cls->kind == DeclKind::Type && cls->ast_node
                && (cls->ast_node->kind == NodeKind::EnumDecl
                    || class_provably_no_specialization_of(*cls, primary->name, st))) return true;
            const auto& written = p.core->children[1]->children;
            // `operator<<(Os<C>&, C)`: the `C` of an `Os<char>` is `char`.
            const auto deduces_others = [&](const Node& arguments) {
                const auto& own = arguments.children;
                for (std::size_t k = 0; k < written.size() && k < own.size(); ++k) {
                    if (!written[k] || !own[k] || written[k]->kind == NodeKind::PackExpansion) break;
                    if (written[k]->kind != NodeKind::NameRef || !is_type_parameter(written[k]->text)
                        || tree_has_dependent_name_ref(*own[k])) continue;
                    const DeducedTypeView type = view_deduced_type(*own[k], st, scope);
                    if (type.core && deduces_another({written[k]->text, type, true, type.is_lvalue_ref || type.is_rvalue_ref})) return true;
                }
                return false;
            };
            const auto is_primary = [&](const Node& head) { return head.resolved_decl == primary; };
            const Node* arguments = nullptr;   // of the one specialization that the class is or derives from
            if (given->kind == NodeKind::TemplateId && given->children.size() == 2 && given->children[0]
                && given->children[1] && is_primary(*given->children[0])) {
                // `Box<T>&` drops no `const` ([temp.deduct.call]/4).
                if (to_non_const_lvalue && view.is_const) return true;
                if (deduces_others(*given->children[1])) return true;
                // A base of the class may still have the form.
                if (cls && cls->introduced_scope && semantics::class_body_of(cls)) {
                    if (only_specialization_of(*cls, primary->name, st) == cls) arguments = given->children[1].get();
                } else if (!semantics::class_body_of(primary)) {
                    arguments = given->children[1].get();
                }
            } else if (cls && cls->kind == DeclKind::Type) {
                if (const Declaration* const base = only_specialization_of(*cls, primary->name, st))
                    arguments = instance_argument_list(*base, st.instance_registry());
            }
            if (!arguments) continue;
            if (deduces_others(*arguments)) return true;
            const auto& own = arguments->children;
            for (std::size_t k = 0; k < written.size() && k < own.size(); ++k) {
                if (!written[k] || !own[k] || written[k]->kind == NodeKind::PackExpansion) break;
                if (argument_form_differs(d, *written[k], *own[k], st, scope)) return true;
            }
            continue;
        }
        // `T*`, `T (*)(U)`, `T C::*`, `T (&)[N]`: the argument has that form, or becomes a pointer
        // ([temp.deduct.call]/2). A name may be typed as a pointer for a function.
        if (p.core && (p.core->kind == NodeKind::PointerType || p.core->kind == NodeKind::MemberPointerType
                       || ((p.core->kind == NodeKind::FunctionType || p.core->kind == NodeKind::ArrayType) && p.is_ref))
            && deduces_a_parameter(d, *p.core)) {
            const Node* const named = peel_type_alias_chain(peel_ref_cv(*arg_types[i]).core, st, scope,
                                                            st.instance_registry());
            const Node* const given = named ? peel_ref_cv(*named).core : nullptr;
            if (!given || (p.core->kind == NodeKind::ArrayType && given->kind == NodeKind::PointerType
                           && string_literal_operand(*args[i]))) continue;   // "abc" is typed as a pointer
            const bool array = given->kind == NodeKind::ArrayType && !given->children.empty() && given->children[0];
            if (!p.is_ref && p.core->kind == NodeKind::PointerType && !p.core->children.empty() && p.core->children[0]
                && (array || given->kind == NodeKind::FunctionType)) {
                if (argument_form_differs(d, *p.core->children[0], array ? *given->children[0] : *given, st, scope))
                    return true;
            } else if (!(p.core->kind == NodeKind::FunctionType && given->kind == NodeKind::PointerType)
                       && argument_form_differs(d, *p.core, *given, st, scope)) {
                return true;
            }
            const RefCvShape to = p.core->kind == NodeKind::PointerType && !p.core->children.empty() && p.core->children[0]
                ? peel_ref_cv(*p.core->children[0]) : RefCvShape{};
            if (to.core && to.core->kind == NodeKind::NameRef && !to.other_wrapper && !to.is_ref
                && (top_cv_quals(*p.core->children[0]) & kCvVolatile) == 0
                && is_type_parameter(to.core->text) && (given->kind == NodeKind::PointerType || (array && !p.is_ref))
                && !given->children.empty() && given->children[0]) {
                DeducedTypeView type = view_deduced_type(*given->children[0], st, scope);
                if (to.is_const) type.is_const = false;
                if (type.core ? deduces_another({to.core->text, type, true, false})
                              : is_unread(*given->children[0]) && is_deduced(to.core->text)) return true;
            }
            continue;
        }
        if (!p.core || p.core->kind != NodeKind::NameRef || p.other_wrapper
            || !is_type_parameter(p.core->text)) continue;
        DeducedTypeView type = view_deduced_type(*arg_types[i], st, scope);
        // Only a name, a cast and a call with a written type are typed with their cv for certain.
        const Node* const e = ast_helpers::peel_parens(args[i]);
        const bool typed_as_written = e->kind == NodeKind::NameRef || e->kind == NodeKind::NamedCast
            || is_value_literal(*e) || calls_a_spelled_type(*e, st, scope);
        const refbind::Category category = known_argument_category(*args[i], *arg_types[i], type, st, scope);
        if (!type.core) {
            // `T&` and an rvalue of `int C::*` or of `std::nullptr_t`.
            const Node* const named = peel_type_alias_chain(peel_ref_cv(*arg_types[i]).core, st, scope,
                                                            st.instance_registry());
            const Node* const core = named ? peel_ref_cv(*named).core : nullptr;
            if (to_non_const_lvalue && !type.is_const && core && typed_as_written && !type.is_lvalue_ref
                && (is_rvalue(category) || (category == refbind::Category::Unknown && e->kind == NodeKind::CallExpr))
                && (core->kind == NodeKind::MemberPointerType || names_nullptr_type(*core, st, scope))) return true;
            // An array becomes a pointer, a function too ([temp.deduct.call]/2), but for a `C&`.
            if (core && is_unread(*core)
                && is_deduced(p.core->text, !p.is_ref && core->kind != NodeKind::MemberPointerType)) return true;
            if (!core || !names_nullptr_type(*core, st, scope)) continue;
            type.core = nullptr_t_builtin_node();
        }
        if (p.is_rvalue_ref && !p.is_const) {
            // `T&&` deduces `A&` for an lvalue ([temp.deduct.call]/3).
            const bool lvalue = category == refbind::Category::LValue;
            const bool prvalue = category == refbind::Category::PRValue;   // of a class it may have cv
            if (prvalue) type.is_const = type.is_volatile = false;
            if ((lvalue || is_rvalue(category))
                && deduces_another({p.core->text, type,
                                    prvalue ? type.core->kind == NodeKind::BuiltinType : typed_as_written,
                                    lvalue})) return true;
            continue;
        }
        // `const T&&` is no forwarding reference: it takes no lvalue.
        if (p.is_rvalue_ref && category == refbind::Category::LValue) return true;
        // A prvalue that is no object of a class has none ([expr.type]/2).
        const bool cv_known = typed_as_written
            || (category == refbind::Category::PRValue && type.core->kind == NodeKind::PointerType);
        if (to_non_const_lvalue && cv_known && !type.is_const && is_rvalue(category)) return true;
        if (!p.is_ref) type.is_const = type.is_volatile = false;
        if (p.is_const) type.is_const = false;
        if (deduces_another({p.core->text, type, cv_known, false})) return true;
    }
    return false;
}

namespace {

// A braced list of literals or of one element ([over.ics.list]). A parameter of an array type, or a
// `std::initializer_list` for several elements, is not compared.
ArgumentSequence list_sequence(const Node& list, const Node& pt, SymbolTable& st, const Scope* scope,
                               const Scope* param_scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    ArgumentSequence out;
    if (const Node* const one = list.children.size() == 1 ? list.children[0].get() : nullptr;
        one && one->kind != NodeKind::InitList && one->kind != NodeKind::PackExpansion
        && one->kind != NodeKind::DesignatedInit) {
        // The conversion of the element is the one of the list (/6, /10).
        const Node* const element = initializer_list_element(pt, st, param_scope, registry);
        const std::optional<TypeShape> to = element ? std::nullopt : type_shape(*peel_ref_cv(pt).core, st, param_scope);
        if (element || (to && !to->array() && !to->function() && !(to->levels.size() == 1 && to->is_class)
                        && !is_value_literal(*one))) {
            const NodePtr type = infer_operand_type(*one, st, scope, registry);
            if (!type) return out;
            out = argument_sequence(*one, *type, element ? *element : pt, st, scope, param_scope);
            out.to_list = element != nullptr;
            return out;
        }
    }
    if (!std::all_of(list.children.begin(), list.children.end(),
                     [](const NodePtr& c) { return c && is_value_literal(*c); })
        || initializer_list_element(pt, st, param_scope, registry)) return out;
    const Node* const p = ast_helpers::peel_cv(peel_type_alias_chain(&pt, st, param_scope, registry));
    if (!p || (p->kind == NodeKind::ReferenceType && (p->children.empty() || !p->children[0]))) return out;
    const Node& value = p->kind == NodeKind::ReferenceType ? *p->children[0] : *p;
    const std::optional<TypeShape> to = type_shape(value, st, param_scope);
    if (!to || to->array() || to->function()) return out;
    StandardSequence& s = out.standard;
    const ListConversion c = list_conversion(list, value, st, scope, param_scope, registry);
    if (!c.known || c.rank == kRankIncompat) return out;
    if (p->kind == NodeKind::ReferenceType) {
        // The reference binds a temporary.
        if (p->punct_id == PunctuatorId::Amp && to->levels[0].cv != kCvConst) return out;
        s.reference = p->punct_id == PunctuatorId::LogicalAnd ? 2 : 1;
        s.binds_rvalue = true;
    }
    s.state = StandardSequence::State::Viable;
    s.yields = *to;
    if (to->levels.size() == 1 && to->is_class) {
        out.conversion = to->named;   // by a constructor of it, or member by member (/7, /8)
    } else {
        s.rank = c.rank;
        s.identity = c.rank == kRankExact;
        out.null_pointer = list.children.empty();
    }
    return out;
}

// From an expression of the type `at`, `C<int>`, to a parameter of that very class or to a reference to it, where no
// instance is made yet: `type_shape` reads neither.
StandardSequence sequence_to_its_own_class(const Node& at, const Node& pt, refbind::Category category, SymbolTable& st,
                                           const Scope* scope, const Scope* param_scope) {
    StandardSequence s;
    const InstanceRegistry* const registry = st.instance_registry();
    const Node* const from = peel_type_alias_chain(peel_ref_cv(at).core, st, scope, registry);
    const Node* const p = ast_helpers::peel_cv(peel_type_alias_chain(ast_helpers::peel_cv(&pt), st, param_scope, registry));
    const Node* const to = p ? peel_type_alias_chain(peel_ref_cv(*p).core, st, param_scope, registry) : nullptr;
    if (!from || !to || from->kind != NodeKind::TemplateId || to->kind != NodeKind::TemplateId
        || !w73_over_over::same_type(*from, *to, st)) return s;
    if (p->kind == NodeKind::ReferenceType) {
        const bool rvalue_ref = p->punct_id == PunctuatorId::LogicalAnd, lvalue = category == refbind::Category::LValue;
        const unsigned cv = top_cv_quals(*p);
        if ((top_cv_quals(at) & ~cv) != 0 || (rvalue_ref ? lvalue : !lvalue && cv != kCvConst)) {
            s.state = StandardSequence::State::NotViable;
            return s;
        }
        s.reference = rvalue_ref ? 2 : 1;
        s.binds_rvalue = !lvalue;
        s.yields.levels.push_back({to->kind, cv, -1});
    } else {
        s.yields.levels.push_back({to->kind, 0, -1});
    }
    s.yields.core = to;
    s.yields.named = class_template_primary(*to->children[0]);
    s.yields.is_class = true;
    s.state = StandardSequence::State::Viable;
    return s;
}

}  // namespace

ArgumentSequence argument_sequence(const Node& arg, const Node& at, const Node& pt, SymbolTable& st,
                                   const Scope* scope, const Scope* param_scope) {
    const InstanceRegistry* const registry = st.instance_registry();
    ArgumentSequence out;
    const Node* const to = peel_ref_cv(pt).core;
    if (!to) return out;
    if (arg.kind == NodeKind::InitList) return list_sequence(arg, pt, st, scope, param_scope);
    const refbind::Category category =
        known_argument_category(arg, at, view_deduced_type(at, st, scope), st, scope);
    const bool zero = ast_helpers::is_zero_literal(arg);
    if (zero || names_nullptr_type(*peel_ref_cv(at).core, st, scope)) {
        const bool null = !zero || names_nullptr_type(*to, st, param_scope)
            || null_pointer_constant_for(arg, pt, st, param_scope, registry);
        const Node* const target = peel_type_alias_chain(&pt, st, param_scope, registry);
        if (null && target && names_a_pointer_to_member(*ast_helpers::peel_cv(target), st, param_scope)) {
            out.standard.state = StandardSequence::State::Viable;   // [conv.mem]/1
            out.standard.identity = false;
        } else {
            out.standard = sequence_from_result(null ? *nullptr_t_builtin_node() : at, pt, st, scope, param_scope);
        }
        if (null && (zero || !out.standard.identity)) out.standard.rank = kRankConversion;   // [conv.ptr]/1
        out.null_pointer = null && out.standard.rank == kRankConversion;
        if (out.standard.state == StandardSequence::State::Viable) return out;
        out.standard = {};
    }
    out.standard = standard_sequence(arg, at, category, pt, st, scope, param_scope);
    if (out.standard.state != StandardSequence::State::Unknown || category == refbind::Category::Unknown) return out;
    out.standard = sequence_to_its_own_class(at, pt, category, st, scope, param_scope);
    if (out.standard.state != StandardSequence::State::Unknown) return out;
    const Node* const param = peel_type_alias_chain(&pt, st, param_scope, registry);
    if (!param) return out;
    const UserSequence user = user_sequence_of(arg, at, *param, st, scope, param_scope, registry);
    if (user.ambiguous) {
        out.ambiguous = true;
        out.standard.state = StandardSequence::State::Viable;
        return out;
    }
    NodePtr given;   // by a deleted conversion function
    const Declaration* const conversion = user.conversion
        ? user.conversion : deleted_conversion(arg, at, *param, st, scope, param_scope, &given);
    if (!conversion || !conversion->ast_node) return out;
    const NodeKind kind = conversion->ast_node->kind;
    const bool constructor = kind == NodeKind::CtorDef || kind == NodeKind::CtorDecl;
    if (conversion->is_template && !constructor && user.specialization.empty()) return out;
    if (constructor) {
        const Node* const made = refbind::peel_ref_and_cv(param);
        if (made) out.standard = sequence_from_result(*made, *param, st, param_scope, param_scope);
    } else {
        out.standard = user.conversion ? user.second
            : given ? sequence_from_result(*given, *param, st, conversion->owning_scope, param_scope) : StandardSequence{};
    }
    if (out.standard.state != StandardSequence::State::Viable) {
        out.standard = {};
        return out;
    }
    out.conversion = conversion;
    out.specialization = user.specialization;
    out.deleted = !user.conversion;
    return out;
}

int compare_argument_sequences(const ArgumentSequence& a, const ArgumentSequence& b, SymbolTable& st) {
    if (a.ellipsis || b.ellipsis) return static_cast<int>(a.ellipsis) - static_cast<int>(b.ellipsis);
    const auto user_defined = [](const ArgumentSequence& s) { return s.conversion || s.ambiguous; };
    if (user_defined(a) != user_defined(b)) return user_defined(a) ? 1 : -1;
    if (a.ambiguous || b.ambiguous) return 0;
    if (a.to_list != b.to_list) return a.to_list ? -1 : 1;   // /3.1
    // `int*` and `const int*` for a `nullptr`: there is no qualification conversion ([conv.ptr]/1).
    if (a.null_pointer && b.null_pointer && !(a.standard.reference && b.standard.reference)) return 0;
    return a.conversion == b.conversion && a.specialization == b.specialization
        ? compare_standard_sequences(a.standard, b.standard, st) : 0;
}

namespace {

// The object is converted alike.
bool takes_the_object_as(const Declaration& a, const Declaration& b) {
    return a.is_static_member == b.is_static_member && a.is_const_method == b.is_const_method
        && a.ast_node->is_volatile_method == b.ast_node->is_volatile_method
        && member_ref_qual(&a) == member_ref_qual(&b);
}

// [over.ics.rank]/3.2.3, /3.2.6 for the object of a call that both functions can be called for: -1
// where `a` binds it better, 1 where `b` does.
int compare_object_parameters(const Declaration& a, const Declaration& b) {
    if (a.is_static_member || b.is_static_member) return 0;
    const MemberRefQual qa = member_ref_qual(&a), qb = member_ref_qual(&b);
    if (qa == MemberRefQual::Rvalue && qb == MemberRefQual::Lvalue) return -1;
    if (qa == MemberRefQual::Lvalue && qb == MemberRefQual::Rvalue) return 1;
    const bool va = a.ast_node->is_volatile_method, vb = b.ast_node->is_volatile_method;
    if (a.is_const_method == b.is_const_method && va == vb) return 0;
    if (a.is_const_method <= b.is_const_method && va <= vb) return -1;
    return b.is_const_method <= a.is_const_method && vb <= va ? 1 : 0;
}

// Is the function template `a`, called with `n` arguments, no more specialized than `b`
// ([temp.deduct.partial]), and ordered before it by no constraint? False where that is not known.
bool no_more_specialized(const Declaration& a, const Declaration& b, std::size_t n) {
    struct Parameter { const Node* type = nullptr; bool pack = false; };
    const auto parameter = [](const Declaration& d, std::size_t i) {
        const std::size_t before = static_cast<std::size_t>(parameters_before_a_pack(d));
        Parameter p{param_type_at(d, static_cast<int>(std::min(i, before))), i >= before};
        if (p.type && p.type->kind == NodeKind::PackExpansion && !p.type->children.empty())
            p.type = p.type->children[0].get();
        return p;
    };
    const bool packs = param_list_has_pack(a) || param_list_has_pack(b);
    bool differ = false;   // constraints order equal parameter lists alone ([over.match.best.general]/2.6)
    std::vector<std::string_view> seen;
    // One type but for the names of the parameters: each is as specialized as the other.
    std::unordered_map<std::string_view, std::string_view> named, named_back;
    const std::function<bool(const Node&, const Node&)> alike = [&](const Node& x, const Node& y) {
        if (x.kind != y.kind || x.children.size() != y.children.size() || x.keyword_id != y.keyword_id
            || x.punct_id != y.punct_id || x.type_modifiers != y.type_modifiers || x.int_value != y.int_value
            || x.is_pack != y.is_pack) return false;
        if (x.kind == NodeKind::NameRef && is_type_parameter_of(a, x.text) && is_type_parameter_of(b, y.text))
            return named.emplace(x.text, y.text).first->second == y.text
                && named_back.emplace(y.text, x.text).first->second == x.text;
        if (x.text != y.text || x.resolved_decl != y.resolved_decl) return false;
        for (std::size_t k = 0; k < x.children.size(); ++k)
            if (!x.children[k] || !y.children[k] || !alike(*x.children[k], *y.children[k])) return false;
        return true;
    };
    bool all_alike = true;
    for (std::size_t i = 0; all_alike && i < n; ++i) {
        const Parameter pa = parameter(a, i), pb = parameter(b, i);
        if (!pa.type || !pb.type) return false;
        const RefCvShape x = peel_ref_cv(*pa.type), y = peel_ref_cv(*pb.type);
        all_alike = pa.pack == pb.pack && x.core && y.core && !x.other_wrapper && !y.other_wrapper
            && !(x.is_ref && y.is_ref) && alike(*x.core, *y.core);
        differ |= x.is_ref != y.is_ref;
    }
    if (all_alike) {   // the one without the pack that the arguments leave empty is the more specialized (/11)
        const bool pack_a = param_list_has_pack(a), pack_b = param_list_has_pack(b);
        if (pack_a != pack_b) return pack_a;
        if (differ) return true;
    }
    differ = false;
    for (std::size_t i = 0; i < n; ++i) {
        const Parameter pa = parameter(a, i), pb = parameter(b, i);
        if (!pa.type || !pb.type) return false;
        if (pa.pack && !pb.pack) return true;   // an element of a pack deduces no parameter that is none (/8)
        // The parameters of `a` are its own type parameters, one each: `b` is at least as specialized,
        // but for the two rules about references (/9).
        const RefCvShape x = peel_ref_cv(*pa.type), y = peel_ref_cv(*pb.type);
        if (packs || !x.core || !y.core || x.other_wrapper || y.other_wrapper
            || x.core->kind != NodeKind::NameRef || !is_type_parameter_of(a, x.core->text)
            || std::find(seen.begin(), seen.end(), x.core->text) != seen.end()) {
            if (!packs) return false;
            continue;
        }
        seen.push_back(x.core->text);
        if (x.is_ref && y.is_ref
            && ((!x.is_rvalue_ref && y.is_rvalue_ref) || (x.is_const && !y.is_const))) return false;
        differ |= x.is_ref != y.is_ref || (x.is_ref && (x.is_rvalue_ref != y.is_rvalue_ref || x.is_const != y.is_const))
            || y.core->kind != NodeKind::NameRef || !is_type_parameter_of(b, y.core->text);
    }
    return differ;
}

// How the object of type `at` reaches the implicit object parameter of `member`
// ([over.match.funcs.general]/4, /5).
StandardSequence object_sequence(const Node& at, refbind::Category category, const Declaration& member,
                                 SymbolTable& st, const Scope* scope) {
    StandardSequence s;
    const std::optional<TypeShape> from = type_shape(
        at.kind == NodeKind::ReferenceType && !at.children.empty() ? *at.children[0] : at, st, scope);
    const Declaration* const cls = member.owning_scope ? member.owning_scope->owning_decl : nullptr;
    if (!from || from->levels.size() != 1 || !from->is_class || !cls || member.is_static_member
        || category == refbind::Category::Unknown) return s;
    const bool same = from->named == cls || from->named->ast_node == cls->ast_node;
    if (!same && !class_derives(from->named, cls, st)) return s;
    const MemberRefQual ref = member_ref_qual(&member);
    const bool lvalue = category == refbind::Category::LValue;
    const unsigned cv = (member.is_const_method ? kCvConst : 0u)
        | (member.ast_node->is_volatile_method ? kCvVolatile : 0u);
    s.yields = *from;
    s.yields.named = cls;
    s.yields.levels[0].cv = cv;
    s.reference = ref == MemberRefQual::Rvalue ? 2 : 1;
    s.binds_rvalue = !lvalue;
    s.any_object = ref == MemberRefQual::None;
    if (!same) {
        s.rank = kRankConversion;
        s.identity = false;
        s.from_class = from->named;
        s.to_class = cls;
    }
    const bool binds = (from->levels[0].cv & ~cv) == 0
        && (ref == MemberRefQual::None || (ref == MemberRefQual::Rvalue ? !lvalue : lvalue || cv == kCvConst));
    s.state = binds ? StandardSequence::State::Viable : StandardSequence::State::NotViable;
    return s;
}

// Which of two templates is more specialized for `arguments` operands: negative for `a`, 0 for
// neither, nothing when that is not known.
std::optional<int> order_of_templates(const CallCandidate& a, const CallCandidate& b, std::size_t arguments,
                                      SymbolTable& st) {
    const Node* const ta = a.decl->template_decl_node;
    const Node* const tb = b.decl->template_decl_node;
    // `x == y` and `y == x` of one template ([temp.func.order]/2): what deduces one from the other deduces both.
    // So too of `C<int>` and of `C<char>`, whose member it is.
    const auto template_of_class = [](const Declaration& d) {
        const Declaration* const cls = d.owning_scope ? d.owning_scope->owning_decl : nullptr;
        return cls ? cls->specialization_of : nullptr; };
    if (ta && tb && a.of_object == b.of_object
        && (a.decl == b.decl
            || (a.reversed != b.reversed && a.of_object && template_of_class(*a.decl)
                && template_of_class(*a.decl) == template_of_class(*b.decl)
                && ta->start_loc.offset == tb->start_loc.offset))) return 0;
    if (!ta || !tb || a.reversed != b.reversed || a.of_object != b.of_object) return std::nullopt;
    if (a.of_object) --arguments;
    if (partial_order_equivalent(*ta, *tb, st.target_info(), arguments)) {
        const bool constrained = a.decl->associated_constraints() || b.decl->associated_constraints();
        if (!constrained || !constraints_may_order(*ta, *tb)) return 0;
        // One with a constraint before one without ([temp.constr.order]/2).
        const bool first = static_cast<bool>(a.decl->associated_constraints());
        if (first != static_cast<bool>(b.decl->associated_constraints())) return first ? -1 : 1;
        return std::nullopt;
    }
    bool certain = true;
    for (const Declaration* d : {a.decl, b.decl}) {
        // The parameters that got an argument decide, `priority_queue(from_range_t, R&&, C = C())` before
        // `priority_queue(C, K)`. A constraint decides only among templates that are alike in them.
        const bool plain = a.guide ? constrained_by_sizes(*d) && plain_but_for_constraints(*d, true, false, /*packs=*/true)
                                   : plain_signature(*d, /*bounds=*/true, a.of_object);
        if (!plain && (!a.guide || !plain_but_for_constraints(*d, true, false, /*packs=*/true, /*defaults=*/true)))
            return std::nullopt;
        certain &= plain;
        for (int i = 0; i < param_count(*d) && (plain || i < static_cast<int>(arguments)); ++i)
            if (!type_is_modelled(param_type_at(*d, i), d, st, d->owning_scope)) return std::nullopt;
    }
    const int order = int{is_more_specialized(*tb, *ta, st.target_info(), arguments)}
        - int{is_more_specialized(*ta, *tb, st.target_info(), arguments)};
    return certain || order != 0 ? std::optional<int>(order) : std::nullopt;
}

bool is_a_bit_field(const Node& arg, SymbolTable& st, const Scope* scope) {
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty() && e->children[0]) e = e->children[0].get();
    const Declaration* const d = e->kind == NodeKind::MemberAccess
        ? member_access_field_decl(*e, st, scope, st.instance_registry()) : e->resolved_decl;
    return d && d->ast_node && d->ast_node->kind == NodeKind::BitFieldDecl;
}

}  // namespace

bool candidates_tie(SymbolTable& st, const std::vector<CallCandidate>& functions, const Node* callee,
                    const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
                    const Scope* scope, const std::function<bool(const CallCandidate&)>& refused,
                    const ObjectArg* receiver, const std::function<bool(const Declaration*)>& barred,
                    RankedCandidates* ranked) {
    if (functions.size() < (ranked || barred ? 1 : 2)) return false;
    // Without an argument each function that can be called is as good as the next.
    if (args.empty() && (ranked || barred || std::any_of(functions.begin(), functions.end(), [](const CallCandidate& c) {
            return !c.decl || c.decl->is_template || c.decl->is_specialization; }))) return false;
    std::vector<const Node*> integral;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::optional<TypeShape> shape = arg_types[i]
            ? type_shape(strip_cv_ref(*arg_types[i]), st, scope) : std::nullopt;
        if (!shape || (shape->levels.size() == 1 && !shape->is_class)) integral.push_back(args[i]);
    }
    // Beside `k(char)` a `k(this S&, int)` that is not known to be the best is not called for `x.k(n - 1)`.
    const bool given_the_object = st.has_explicit_object_functions() && std::any_of(functions.begin(), functions.end(),
        [](const CallCandidate& c) { return c.decl && c.decl->ast_node && ast_helpers::has_explicit_object_parameter(*c.decl->ast_node); });
    if (given_the_object ? std::any_of(integral.begin(), integral.end(), [&](const Node* a) { return is_a_bit_field(*a, st, scope); })
                         : args_may_be_bit_fields(integral, st, scope)) return false;
    std::vector<const Declaration*> declared;
    for (const CallCandidate& c : functions) declared.push_back(c.decl);
    std::vector<CallCandidate> viable;
    std::vector<const Declaration*> templates;
    std::vector<std::vector<ArgumentSequence>> sequences;
    std::vector<NodePtr> signatures, denoted_types;   // the sequences point into them
    for (const CallCandidate& c : functions) {
        const Declaration* const d = c.decl;
        if (!d || !d->ast_node) return false;
        if (instance_beside_its_template(d, declared) || refused(c)) continue;
        std::vector<const Node*> given = args;   // to the parameters that are written
        if (c.reversed) std::reverse(given.begin(), given.end());
        if (c.of_object) given.erase(given.begin());
        const bool object_known = receiver || callee || semantics::is_ctor_node(*d->ast_node);
        const bool ellipsis = object_known && !d->is_template && decl_has_c_ellipsis(*d) && !param_list_has_pack(*d);
        const std::size_t fixed = ellipsis ? static_cast<std::size_t>(param_count(*d)) : given.size();
        PickResult made;   // the specialization that the arguments give
        NodePtr signature;
        if (d->is_template) {
            bool undecided = false, constraint_undecided = false, fails = false;
            bool deduced = false;
            const bool asked = (object_known || ranked) && !decl_has_c_ellipsis(*d);
            if (asked)
                deduced = rank_template_candidate(*d, given, st, scope, nullptr, made.template_mapping,
                                                  made.template_pack_mapping, made.mapping_storage, nullptr, nullptr,
                                                  &undecided, nullptr, &constraint_undecided, nullptr,
                                                  &fails) != kRankIncompat;
            if (undecided || constraint_undecided) deduced = false;
            else if (fails) continue;
            made.template_decl = d;
            // `f(W<T>&&)` deduces `T` from a const object, which it does not bind.
            if (asked && !deduced && !undecided && !constraint_undecided) {
                bool refuses = false;
                NodePtr type;
                for (std::size_t i = 0; !refuses && i < given.size(); ++i) {
                    const std::size_t written = i + (c.of_object ? 1 : 0);
                    const NodePtr& from = arg_types[c.reversed ? args.size() - 1 - written : written];
                    const Node* const pt = from && given[i]->kind != NodeKind::InitList
                        ? chosen_param_type(made, i, st, type) : nullptr;
                    refuses = pt && pt->kind == NodeKind::ReferenceType
                        && reference_param_refuses_argument(
                               *pt, *from,
                               known_argument_category(*given[i], *from, view_deduced_type(*from, st, scope), st, scope),
                               st, scope, d->owning_scope);
                }
                if (refuses) continue;
            }
            const bool read = deduced && !given.empty() && chosen_param_type(made, given.size() - 1, st, signature);
            if (signature) signatures.push_back(std::move(signature));
            if (!read) {
                templates.push_back(d);
                continue;
            }
        } else {
            // Each parameter without an argument has a default one.
            const int least = decl_has_c_ellipsis(*d) && !ellipsis ? -1
                : param_count(*d) == static_cast<int>(given.size()) ? param_count(*d)
                : merged_param_count_min(st, *d, declared);
            if (least < 0 || least > static_cast<int>(given.size())
                || (!ellipsis && param_count(*d) < static_cast<int>(given.size()))
                || param_list_has_pack(*d) || d->associated_constraints() || !d->owning_scope
                || (d->owning_scope->kind != ScopeKind::Class && !plain_but_for_constraints(*d))) return false;
        }
        bool twice = false;
        for (const CallCandidate& v : viable) {
            const Declaration* const x = v.decl;
            if (v.reversed != c.reversed || v.rewritten != c.rewritten || v.of_object != c.of_object
                || v.guide != c.guide || x->is_template != d->is_template
                || ((receiver || c.of_object) && !takes_the_object_as(*x, *d))
                || !function_param_lists_equal(d, x, &st.target_info())) continue;
            if (x->owning_scope != d->owning_scope) {
                if (ranked) continue;
                // Those of two namespaces are two functions, but for one with C linkage ([dcl.link]/7).
                const auto of_a_namespace = [](const Declaration& f) {
                    return f.owning_scope && !f.has_c_language_linkage
                        && (f.owning_scope->kind == ScopeKind::Namespace || f.owning_scope->kind == ScopeKind::Global); };
                if (receiver || !of_a_namespace(*x) || !of_a_namespace(*d)) return false;
                continue;
            }
            // With a constraint and without one they are two functions ([temp.over.link]/7).
            twice = twice || static_cast<bool>(x->associated_constraints()) == static_cast<bool>(d->associated_constraints());
        }
        if (twice) continue;
        if (!receiver && !ranked && !viable.empty() && !takes_the_object_as(*viable[0].decl, *d)) return false;
        if (callee && d->owning_scope->kind != ScopeKind::Class && callee->tu_order != 0
            && d->ast_node->tu_order >= callee->tu_order) {
            const AdlAssociated found = associated_entities(args, st, scope);
            if (std::find(found.namespaces.begin(), found.namespaces.end(), d->owning_scope) == found.namespaces.end())
                return false;
        }
        std::vector<ArgumentSequence> all;
        bool reached = true, known = true;
        for (std::size_t i = 0; reached && known && i < args.size(); ++i) {
            if (i >= fixed && !ranked) {   // of a type that no type matters for
                all.push_back({});
                all.back().ellipsis = true;
                continue;
            }
            const std::size_t position = c.reversed ? args.size() - 1 - i : i;
            if (c.of_object && position == 0) {
                all.push_back({});
                all.back().standard = object_sequence(*arg_types[i], known_argument_category(
                    *args[i], *arg_types[i], view_deduced_type(*arg_types[i], st, scope), st, scope), *d, st, scope);
            } else {
                const std::size_t at = position - (c.of_object ? 1 : 0);
                const Node* pt = d->is_template ? chosen_param_type(made, at, st, signatures.back())
                                                : param_type_at(*d, static_cast<int>(at));
                if (NodePtr denoted = pt ? parameter_type_of_decltype(*pt, st, d->owning_scope) : nullptr) {
                    pt = denoted.get();
                    denoted_types.push_back(std::move(denoted));
                }
                if (!pt || (!arg_types[i] && args[i]->kind != NodeKind::InitList) || tree_has_dependent_name_ref(*pt)) {
                    known = false;
                    break;
                }
                all.push_back(argument_sequence(*args[i], arg_types[i] ? *arg_types[i] : *args[i], *pt, st, scope,
                                                d->owning_scope));
            }
            known = all.back().standard.state != StandardSequence::State::Unknown;
            reached = all.back().standard.state == StandardSequence::State::Viable;
        }
        if (!known) {
            if (!d->is_template) return false;
            templates.push_back(d);
            continue;
        }
        if (!reached) continue;
        viable.push_back(c);
        sequences.push_back(std::move(all));
    }
    bool certain = templates.empty();   // that the candidate below is better than each other one
    if (ranked) ranked->none = certain && viable.empty();
    const auto better = [&](std::size_t x, std::size_t y) {
        bool once = false;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const int order = compare_argument_sequences(sequences[x][i], sequences[y][i], st);
            if (order > 0) return false;
            once |= order < 0;
        }
        const Declaration& a = *viable[x].decl;
        const Declaration& b = *viable[y].decl;
        const int object = receiver ? compare_object_parameters(a, b) : 0;
        if (object > 0) return false;
        if (once || object < 0) return true;
        if (a.is_template != b.is_template) return b.is_template;
        if (b.is_template) {
            if (!ranked) return !no_more_specialized(a, b, args.size());
            const std::optional<int> order = order_of_templates(viable[x], viable[y], args.size(), st);
            certain = certain && order;
            if (!order || *order != 0) return !order || *order < 0;   // not known: perhaps this one
        }
        if (viable[x].rewritten != viable[y].rewritten) return viable[y].rewritten;   // /2.8, /2.9
        if (viable[x].guide != viable[y].guide) return viable[x].guide < viable[y].guide;
        return viable[y].reversed && !viable[x].reversed;
    };
    // Nor is one called with an ambiguous conversion of an argument, or by a deleted function.
    const auto refused_as_best = [&](std::size_t x) {
        return (barred && barred(viable[x].decl))
            || std::any_of(sequences[x].begin(), sequences[x].end(), [](const ArgumentSequence& a) {
                   return a.ambiguous || a.deleted; });
    };
    for (std::size_t x = 0; x < viable.size(); ++x) {
        bool best = true;
        certain = templates.empty();
        for (std::size_t y = 0; best && y < viable.size(); ++y) best = x == y || better(x, y);
        if (!best || refused_as_best(x)) continue;
        if (ranked && certain) {
            ranked->best = x;
            ranked->viable = std::move(viable);
            ranked->sequences = std::move(sequences);
        }
        return false;
    }
    // No template is better than a function that takes every argument by value as it is (/2.4), nor
    // than such a template if it is no more specialized.
    if (viable.size() <= (barred || (viable.size() == 1 && refused_as_best(0)) ? 0 : 1)
        || !std::all_of(templates.begin(), templates.end(), [&](const Declaration* d) {
        if (barred && barred(d)) return true;
        for (std::size_t x = 0; !ranked && x < viable.size(); ++x)
            if (takes_the_object_as(*viable[x].decl, *d)
                && (!viable[x].decl->is_template
                    || (callee && no_more_specialized(*d, *viable[x].decl, args.size())))
                && std::all_of(sequences[x].begin(), sequences[x].end(), [](const ArgumentSequence& a) {
                       return !a.conversion && !a.null_pointer && !a.ellipsis && a.standard.identity
                           && a.standard.reference == 0; })) return true;
        return false; })) return false;
    if (ranked) {
        ranked->viable = std::move(viable);
        ranked->sequences = std::move(sequences);
    }
    return true;
}

bool call_ties(SymbolTable& st, const std::vector<const Declaration*>& functions, const Node* callee,
               const std::vector<const Node*>& args, const std::vector<NodePtr>& arg_types,
               const Scope* scope, const std::function<bool(const Declaration*)>& refused,
               const ObjectArg* receiver, const std::function<bool(const Declaration*)>& barred) {
    std::vector<CallCandidate> candidates;
    for (const Declaration* d : functions) candidates.push_back({d});
    return candidates_tie(st, candidates, callee, args, arg_types, scope,
                          [&](const CallCandidate& c) { return refused(c.decl); }, receiver, barred);
}

// RV-G c6_usable_ifc — [over.best.ics]/4: no implicit conversion takes the argument `arg` of
// the type `at` to the parameter `pt` of `d`, whose type is a class `X` or a reference to one
// (`X` may be a specialisation: its constructors are read from its instance). Three could:
//  - a standard one, from `X` or a class derived from it;
//  - a conversion function of the argument's class whose result does so ([over.match.copy]/1.2);
//  - a converting constructor of `X` callable with ONE argument, where `X` by value or a
//    reference that may bind a temporary is initialised ([over.match.copy]/1.1,
//    [dcl.init.ref]/5.4.1: copy-initialisation, so an `explicit` one is no candidate). Its first
//    parameter takes the argument WITHOUT a second user-defined conversion ([over.best.ics]/4):
//    a class only as itself or a class derived from it, anything else by a standard conversion.
// Unknown → false: a constructor template callable with one argument, an inheriting `using`,
// a `...` / pack parameter, an unreadable or dependent first parameter, a class body that is
// not there.
bool arg_reaches_no_class_param(SymbolTable& st, const Declaration& d, const Node& pt,
                                const Node& at, const Node& arg, const Scope* scope) {
    const InstanceRegistry* registry = st.instance_registry();
    if (tree_has_dependent_name_ref(pt) || tree_has_dependent_name_ref(at)) {
        return false;
    }
    if (const Node* const meant = type_behind_alias_template(pt, st))
        return arg_reaches_no_class_param(st, d, *meant, at, arg, scope);
    const RefCvShape a = named_shape(at, st, scope);
    if (!a.core) return false;
    const auto is_class = [](const Declaration* c) {
        return c && c->kind == DeclKind::Type && !c->is_template && !c->template_decl_node
            && c->ast_node && c->ast_node->kind == NodeKind::ClassDecl;
    };
    const bool named = a.core->kind == NodeKind::NameRef || a.core->kind == NodeKind::QualifiedName
        || a.core->kind == NodeKind::TemplateId;
    const Declaration* const ac = named ? class_decl_for_type(*a.core, st, scope, registry) : nullptr;
    // Every base is known: the argument also reaches a parameter of the type of
    // one ([conv.ptr], [dcl.init.ref]/5.1.1).
    std::vector<const Declaration*> bases;
    if (named && !(ac && ac->ast_node && ac->ast_node->kind == NodeKind::EnumDecl)) {
        if (!is_class(ac) || a.other_wrapper || !ac->introduced_scope || !verdict_class_body(*ac)) return false;
        for (std::size_t next = 0; next <= bases.size(); ++next) {
            const Declaration* const c = next == 0 ? ac : bases[next - 1];
            const auto direct = concrete_member_bases(c, st, registry);
            if (bases.size() > 64 || !verdict_bases_known(*c, &direct)) return false;
            bases.insert(bases.end(), direct.begin(), direct.end());
        }
        ConversionTarget target{pt, st, d.owning_scope, a.is_const};
        target.argument = true;
        if (!class_has_no_conversion_function(*ac, 0, &st, registry, &target)) return false;
    } else if (!named && a.core->kind != NodeKind::PointerType && a.core->kind != NodeKind::ArrayType
               && a.core->kind != NodeKind::MemberPointerType && a.core->kind != NodeKind::FunctionType
               && !builtin_is_arithmetic(*a.core) && !names_nullptr_type(*a.core, st, scope)) {
        return false;
    }
    const bool from_class = named && ac->ast_node->kind == NodeKind::ClassDecl;
    // Does PROVABLY no standard conversion take the argument to `t`, written in `in`?
    const auto unreachable = [&](const Node& t, const Scope* in) -> bool {
        if (tree_has_dependent_name_ref(t)) return false;
        const RefCvShape s = peel_ref_cv(t);
        const Node* core = s.core;
        if (!core) return false;
        if (core->kind == NodeKind::NameRef || core->kind == NodeKind::QualifiedName || core->kind == NodeKind::TemplateId) {
            core = peel_type_alias_chain(core, st, in, registry);
            if (!core) return false;
            core = peel_ref_cv(*core).core;
            if (!core || tree_has_dependent_name_ref(*core)
                || (core->kind == NodeKind::TemplateId && template_id_names_alias_template(*core))) return false;   // not read
        }
        if (!from_class) {
            // Only a null pointer constant becomes a `std::nullptr_t`, or a pointer from a number.
            if (names_nullptr_type(*core, st, in))
                return !names_nullptr_type(*a.core, st, scope) && !ast_helpers::is_zero_literal(arg);
            const bool pointer = core->kind == NodeKind::PointerType || core->kind == NodeKind::MemberPointerType;
            return is_class(class_decl_for_type(*core, st, in, registry))
                || (pointer && builtin_is_arithmetic(*a.core) && !ast_helpers::is_zero_literal(arg))
                || scalar_families_part(at, t, st, in)
                || decided_standard_rank(kRankExact, arg, at, arg_category(arg, &at, st, scope), t,
                                         st, scope, in) == kRankIncompat;
        }
        switch (core->kind) {
        case NodeKind::BuiltinType:
            return core->keyword_id != KeywordId::Auto
                && core->keyword_id != KeywordId::Decltype;
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
            return true;
        case NodeKind::DecltypeExpr:   // `nullptr_t` = `decltype(nullptr)`
            return core->children.size() == 1 && core->children[0]
                && core->children[0]->kind == NodeKind::NullPtrLit;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
            if (!provably_different_canonical_type(*core, *a.core, st.target_info())) return false;
            if (!bases.empty()) {
                const Declaration* const c = class_decl_for_type(*core, st, in, registry);
                return c && !c->is_template && !c->template_decl_node
                    && std::none_of(bases.begin(), bases.end(), [&](const Declaration* b) {
                           return b == c || b->ast_node == c->ast_node;
                       });
            }
            return true;
        default:
            return false;
        }
    };
    const auto takes_no_lvalue = [&](const Node& t, const Scope* in) {
        if (t.kind != NodeKind::ReferenceType || tree_has_dependent_name_ref(t)
            || arg_category(arg, &at, st, scope) != refbind::Category::LValue) return false;
        const refbind::Result r = refbind::ref_binding(at, top_cv_quals(at), refbind::Category::LValue, t, st, scope, in,
                                                       /*allow_udc=*/false);
        return r.verdict == refbind::Verdict::NotViable && r.hard
            && (r.reason == refbind::Reason::RelatedLvalueToRref || r.reason == refbind::Reason::LvalueToRref);
    };
    const RefCvShape p = named_shape(pt, st, d.owning_scope);
    if (!p.core) return false;
    // Only a braced list makes one ([dcl.init.list]/5).
    const bool list = initializer_list_element(*p.core, st, d.owning_scope, registry) != nullptr;
    if (!(list && !from_class) && !unreachable(pt, d.owning_scope)) return false;
    // A reference that cannot bind a temporary.
    if (from_class && p.is_ref && !p.is_rvalue_ref && (!p.is_const || p.other_wrapper)) return true;
    if (list) return true;
    if (p.other_wrapper) return false;   // volatile by value / rvalue ref
    const Declaration* pc = class_instance_for_type(*p.core, st, d.owning_scope, registry);
    if (!is_class(pc) || !pc->introduced_scope) return false;
    if (p.is_ref && !p.is_rvalue_ref && !p.is_const) return true;
    const Node* body = verdict_class_body(*pc);
    if (!body) return false;
    for (const auto& m : body->children) {
        if (m && m->kind == NodeKind::UsingDecl) return false;   // inheriting
    }
    const std::vector<const Declaration*> ctors =
        class_constructor_candidates(*pc, &st);
    std::vector<NodePtr> types(1);
    for (const Declaration* c : ctors) {
        if (!c || !c->ast_node) return false;
        if ((c->is_template ? is_always_explicit(*c) : c->is_explicit) || instance_beside_its_template(c, ctors)) continue;
        // A first parameter the argument cannot reach decides it, or a second one that no
        // declaration gives a default argument ([dcl.fct.default]/4). The own declaration of a
        // template has them all; behind the first one a pack may be empty.
        const Node* const list = function_param_list_node(*c);
        const Node* const first = list ? ast_helpers::child_at(*list, 0) : nullptr;
        const Node* const p0 = first && first->kind == NodeKind::ParamDecl && !first->is_pack ? param_type_at(*c, 0) : nullptr;
        if (p0 && unreachable(*p0, c->owning_scope)) continue;
        if (c->is_template && list && std::count_if(list->children.begin(), list->children.end(), [](const NodePtr& p) {
                return p && p->kind == NodeKind::ParamDecl && !p->is_pack && p->children.size() < 3; }) >= 2) continue;
        // `X(T&)` takes no rvalue, `X(T&&)` no lvalue of the type.
        if (p0 && !c->is_template
            && (ctor_param_refuses(*p0, *c, ConversionSource{at, arg, st, scope}) || takes_no_lvalue(*p0, c->owning_scope))) continue;
        if (c->is_template && template_converts(*c, arg, st, scope) == false) continue;
        if (decl_has_c_ellipsis(*c) || verdict_has_pack_param(*c)
            || param_list_has_pack(*c)) {
            return false;
        }
        const int n = param_count(*c);
        if (n < 0) return false;
        if (n == 0) continue;
        if (!c->is_template && merged_param_count_min(st, *c, {}) >= 2) continue;
        // A constructor TEMPLATE may deduce A for its first parameter.
        if (c->is_template) {
            // `template <class U> X(const X<U>&)` for what is no `X`.
            if (!types.back()) types.back() = deep_copy(at);
            if (types.back() && deduction_provably_fails(st, *c, {&arg}, types, scope)) continue;
            if (candidate_substitution_fails(st, c, {&arg}, scope)) continue;
            if (c->is_explicit) {   // `explicit(big<M>)`: with the arguments it is known
                bool open = false;
                if (!user_conversion_exists(*a.core, from_class ? ac : nullptr, *p.core, pc, st, scope,
                        arg_category(arg, &at, st, scope) == refbind::Category::LValue, a.is_const,
                        /*to_lvalue_ref=*/false, /*allow_explicit=*/false, nullptr, false, nullptr, nullptr, nullptr, &open)
                    && !open) continue;
            }
        }
        return false;
    }
    return true;
}

// #2864 — the ranker-independent proof that the NON-deleted candidate
// `d` cannot take `args` in a requirement or SFINAE context:
// `candidate_provably_not_viable` (the arity, a
// `param_provably_unreachable` position) or, for a non-template
// candidate, the refbind S4 proof the evaluated verdicts read
// (`candidate_provably_nonviable`): a class or reference parameter no
// conversion reaches — an UNRELATED class or enumeration argument with
// no conversion function, against a class with no converting
// constructor ([over.match.viable]/4, [dcl.init.ref]/5) — or, there
// too, an argument no converting constructor of the parameter's
// class can take without a second user-defined conversion
// (`arg_reaches_no_class_param`, above).
bool candidate_refused_by_proof(SymbolTable& st, const Declaration* d,
                                const std::vector<const Node*>& args,
                                const std::vector<NodePtr>& arg_types,
                                const std::vector<const Declaration*>& raw,
                                const Scope* scope, bool object_given) {
    if (!object_given && d && d->ast_node && ast_helpers::has_explicit_object_parameter(*d->ast_node)) return false;
    if (candidate_provably_not_viable(st, d, args, arg_types, raw, scope, object_given)) {
        return true;
    }
    std::string why;
    if (d && candidate_provably_nonviable(*d, args, arg_types, st, scope,
                                          why)) {
        return true;
    }
    // RV-G c6_usable_ifc — an argument no converting constructor of
    // the parameter's class can take (`L` for `const std::string&`).
    if (!d || d->kind != DeclKind::Function || !d->ast_node || arg_types.size() != args.size()) {
        return false;
    }
    const std::size_t n = std::min(args.size(), static_cast<std::size_t>(parameters_before_a_pack(*d)));
    for (std::size_t i = 0; i < n; ++i) {
        const Node* pt = param_type_at(*d, static_cast<int>(i));
        const NodePtr denoted = pt ? parameter_type_of_decltype(*pt, st, d->owning_scope) : nullptr;
        if (denoted) pt = denoted.get();
        if (pt && arg_types[i] && args[i]
            && arg_reaches_no_class_param(st, *d, *pt, *arg_types[i], *args[i], scope)) {
            return true;
        }
    }
    return false;
}

// A complete non-template class with no conversion function in itself or
// any base: no built-in operator candidate ([over.built] — every one
// takes only fundamental, enumeration and pointer parameters) can take
// an operand of this type ([over.best.ics]/6, [over.ics.user]). Nor, unless the
// operator `takes_null`, for one that converts to `std::nullptr_t` alone. `implicitly`: an `explicit operator bool` does
// not count either, which converts no operand of an operator that does not `takes_null` ([over.match.oper]/3).
bool type_reaches_no_builtin_operator(SymbolTable& st, const Node& type,
                                      const Scope* scope, bool takes_null, bool implicitly) {
    const RefCvShape s = peel_ref_cv(type);
    if (!s.core || (s.core->kind != NodeKind::NameRef
                    && s.core->kind != NodeKind::QualifiedName
                    && s.core->kind != NodeKind::TemplateId)) {
        return false;
    }
    const InstanceRegistry* registry = st.instance_registry();
    const Declaration* cls = class_decl_for_type(*s.core, st, scope, registry);
    ConversionTarget number{type, st, scope};
    number.no_null = true;
    number.argument = implicitly;
    return cls && cls->kind == DeclKind::Type && !cls->is_template
        && !cls->template_decl_node && cls->ast_node
        && cls->ast_node->kind == NodeKind::ClassDecl
        && !verdict_is_closure_class(cls)
        && !class_has_unfolded_operator_member(cls)
        && class_has_no_conversion_function(*cls, 0, &st, registry, takes_null ? nullptr : &number);
}

// Does a class have conversion functions, each one deleted or inaccessible from `access_from`?
bool converts_by_barred_functions_alone(const Node& type, SymbolTable& st, const Scope* scope, const Scope* access_from) {
    const RefCvShape s = peel_ref_cv(type);
    if (!s.core || (s.core->kind != NodeKind::NameRef && s.core->kind != NodeKind::QualifiedName
                    && s.core->kind != NodeKind::TemplateId)) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    const Declaration* const cls = class_decl_for_type(*s.core, st, scope, registry);
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
        || cls->is_template || cls->template_decl_node || verdict_is_closure_class(cls)) return false;
    bool any = false;
    std::vector<const Declaration*> classes{cls};
    std::vector<std::string_view> named;   // hidden in a base ([class.conv.fct]/6)
    for (std::size_t i = 0; i < classes.size(); ++i) {
        const Scope* const body = class_scope_of(*classes[i]);
        const auto bases = concrete_member_bases(classes[i], st, registry);
        if (!body || class_has_unfolded_operator_member(classes[i]) || !verdict_bases_known(*classes[i], &bases)) return false;
        for (const auto& [name, functions] : body->by_name) {
            if (name.rfind("operator ", 0) != 0 || std::find(named.begin(), named.end(), name) != named.end()) continue;
            for (const Declaration* d : functions) {
                if (!d || d->is_template || !deleted_or_inaccessible(d, access_from, nullptr, st)) return false;
                any = true;
            }
            named.push_back(name);
        }
        for (const Declaration* b : bases)
            if (b && std::find(classes.begin(), classes.end(), b) == classes.end()) classes.push_back(b);
    }
    return any;
}

// An arithmetic or pointer type, behind a reference and cv; an enumeration with `enums`.
bool names_scalar_type(const Node* type, SymbolTable& st, const Scope* scope, bool enums) {
    for (int hop = 0; type && hop < 16; ++hop) {
        const Node* const target = peel_type_alias_chain(type, st, scope, st.instance_registry());
        const Node* const core = target ? peel_ref_cv(*target).core : nullptr;
        if (!core || core == type) break;
        type = core;
    }
    if (!type) return false;
    if (type->kind == NodeKind::BuiltinType)
        return type->keyword_id != KeywordId::Auto && type->keyword_id != KeywordId::Decltype
            && type->keyword_id != KeywordId::Void;
    return type->kind == NodeKind::PointerType || type->kind == NodeKind::MemberPointerType
        || (enums && enum_decl_of_type_node(type, true, st, scope));
}

// The initializer `e` provably cannot throw ([expr.unary.noexcept]/3): literals, objects of
// scalar type, built-in operators on them, and calls whose every candidate is `noexcept`
// and takes and returns scalars. A class in it may bring a conversion function or an
// overloaded operator.
bool initializer_proven_nothrow(const Node& e, SymbolTable& st, const Scope* scope, bool* undecided) {
    const auto parts = [&](const Node& n, std::size_t from) {
        return std::all_of(n.children.begin() + static_cast<std::ptrdiff_t>(std::min(from, n.children.size())),
                           n.children.end(), [&](const NodePtr& c) {
                               return c && initializer_proven_nothrow(*c, st, scope, undecided);
                           });
    };
    const auto scalar = [&](const Node& n, bool enums) {
        const NodePtr type = infer_operand_type(n, st, scope, st.instance_registry());
        return type && names_scalar_type(type.get(), st, scope, enums);
    };
    const auto built_in = [&](const Node& n) {
        return std::all_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && scalar(*c, /*enums=*/false);
        });
    };
    // An object that no call produced: `g`, `this`, `g.k`, `p->k`.
    const std::function<bool(const Node&)> object = [&](const Node& n) {
        if (n.kind == NodeKind::ThisExpr) return true;
        if (n.kind == NodeKind::ParenExpr) return n.children.size() == 1 && n.children[0] && object(*n.children[0]);
        if (n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName) {
            const Declaration* const d = n.resolved_decl ? n.resolved_decl
                : n.children.empty() || !n.children.back() ? nullptr : n.children.back()->resolved_decl;
            return d && d->kind == DeclKind::Variable;
        }
        return n.kind == NodeKind::MemberAccess && !n.children.empty() && n.children[0] && object(*n.children[0])
            && (n.punct_id != PunctuatorId::Arrow || n.children[0]->kind == NodeKind::ThisExpr
                || scalar(*n.children[0], false));
    };
    switch (e.kind) {
    case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit: case NodeKind::BoolLit:
    case NodeKind::StringLit: case NodeKind::NullPtrLit: case NodeKind::SizeofExpr: case NodeKind::SizeofType:
    case NodeKind::NoexceptExpr:
        return true;
    case NodeKind::ParenExpr: case NodeKind::InitList:
        return parts(e, 0);
    case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::MemberAccess: {
        const Declaration* const d = e.resolved_decl;
        if (d && (d->kind == DeclKind::Enumerator || (d->kind == DeclKind::Function && e.kind != NodeKind::MemberAccess)))
            return true;
        return object(e) && scalar(e, /*enums=*/true);
    }
    case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp: case NodeKind::BinaryOp: case NodeKind::TernaryExpr:
    case NodeKind::CommaExpr:
        return parts(e, 0) && built_in(e) && scalar(e, false);
    case NodeKind::SubscriptExpr: {
        if (e.children.size() != 2 || !e.children[0] || !e.children[1] || !object(*e.children[0])
            || !initializer_proven_nothrow(*e.children[1], st, scope, undecided)
            || !scalar(*e.children[1], false)) return false;
        const NodePtr type = infer_operand_type(*e.children[0], st, scope, st.instance_registry());
        const Node* const array = type ? peel_type_alias_chain(type.get(), st, scope, st.instance_registry()) : nullptr;
        const Node* const core = array ? peel_ref_cv(*array).core : nullptr;
        return core && (core->kind == NodeKind::ArrayType || core->kind == NodeKind::PointerType)
            && scalar(e, /*enums=*/true);
    }
    case NodeKind::CastExpr: case NodeKind::NamedCast: case NodeKind::CallExpr:
        break;
    default:
        return false;
    }
    if (e.children.size() != 2 || !e.children[0] || !e.children[1]) return false;
    const Node& callee = *e.children[0];
    const bool cast = e.kind != NodeKind::CallExpr;
    if (!parts(cast ? e : *e.children[1], cast ? 1 : 0)) return false;
    if (cast || callee.kind == NodeKind::BuiltinType)
        return names_scalar_type(&callee, st, scope, true);
    std::vector<const Declaration*> candidates;
    if (callee.kind == NodeKind::MemberAccess) {
        if (callee.children.empty() || !callee.children[0] || !object(*callee.children[0])) return false;
        MemberCallSet set;
        if (!read_member_call_set(e, st, scope, set) || set.written) return false;
        candidates = set.raw;
    } else {
        CallCandidates set;
        if (!collect_call_candidates(st, callee, const_cast<Scope*>(scope), *e.children[1], nullptr, set)) return false;
        candidates = set.functions;
    }
    return !candidates.empty() && std::all_of(candidates.begin(), candidates.end(), [&](const Declaration* d) {
        if (!d || d->kind != DeclKind::Function || d->is_template || !d->ast_node
            || param_count(*d) != static_cast<int>(e.children[1]->children.size())
            || !names_scalar_type(value_category::decl_return_slot(*d), st, d->owning_scope, true)) return false;
        for (int i = 0; i < param_count(*d); ++i)
            if (!names_scalar_type(param_type_at(*d, i), st, d->owning_scope, true)) return false;
        return function_is_nothrow(*d->ast_node, st, d->owning_scope, undecided);
    });
}

// ── member call `recv.m(args)` / `p->m(args)` ───────────────────────
// Class member lookup of `m` in the receiver's class names the whole
// candidate set (a declaration of `m` hides every base one,
// [class.member.lookup]; a using-declaration's members are filed in the
// class's own bucket). False when `e` is not that shape, or the
// receiver's complete non-template class, its declarations of `m` or an
// argument's type cannot be read. Every reader is a requirement /
// SFINAE operand, UNEVALUATED, and holds an `UnevaluatedOperandScope`
// across the read and the proof: an unpinned call (`dv<S>()` after
// substitution) as receiver or argument is typed by the one unevaluated
// ranker (#2136).
// Does a braced list in `args` initialize no parameter of the function `d` at its position?
bool list_argument_refused(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st,
                           const Scope* scope) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* const p = args[i] && args[i]->kind == NodeKind::InitList
            ? param_type_at(d, static_cast<int>(i)) : nullptr;
        if (p && !tree_has_dependent_name_ref(*p)
            && (list_provably_unconvertible(*args[i], *p, st, scope, d.owning_scope)
                || braced_argument_initialization_error(*args[i], *p, st, scope, d.owning_scope, st.instance_registry())))
            return true;
    }
    return false;
}

bool read_member_call_set(const Node& e, SymbolTable& st, const Scope* scope,
                          MemberCallSet& out) {
    if (e.kind != NodeKind::CallExpr || e.children.size() != 2
        || !e.children[0] || !e.children[1]
        || e.children[0]->kind != NodeKind::MemberAccess
        || e.children[1]->kind != NodeKind::ArgList) {
        return false;
    }
    const InstanceRegistry* registry = st.instance_registry();
    const Node& mem = *e.children[0];
    if (mem.children.size() != 2 || !mem.children[0] || !mem.children[1]) return false;
    const Node* name = mem.children[1].get();
    if (name->kind == NodeKind::TemplateId && name->children.size() == 2 && name->children[0] && name->children[1]) {
        out.written = name->children[1].get();
        name = name->children[0].get();
    }
    if (name->kind != NodeKind::NameRef || tree_has_dependent_name_ref(e)) return false;
    const bool arrow = mem.punct_id == PunctuatorId::Arrow;
    const NodePtr recv = arrow ? arrow_pointer_type(*mem.children[0], st, scope)
                               : infer_operand_type(*mem.children[0], st, scope, registry);
    if (!recv || tree_has_dependent_name_ref(*recv)) return false;
    const Node* obj = arrow ? recv->children.empty() ? nullptr : recv->children[0].get() : recv.get();
    if (!obj) return false;
    const RefCvShape o = peel_ref_cv(*obj);
    if (!o.core || (o.core->kind != NodeKind::NameRef
                    && o.core->kind != NodeKind::QualifiedName
                    && o.core->kind != NodeKind::TemplateId)) {
        return false;
    }
    const Declaration* cls = class_decl_for_type(*o.core, st, scope, registry);
    if (!cls || cls->kind != DeclKind::Type || cls->is_template
        || cls->template_decl_node || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl
        || !cls->introduced_scope) {
        return false;
    }
    const ClassMembers members = class_member_lookup(*cls, *name, st);
    if (!members.found || members.found->empty() || members.unknown) return false;
    for (const auto& c : e.children[1]->children) {
        if (!c || c->kind == NodeKind::PackExpansion) return false;
        out.args.push_back(c.get());
    }
    for (const Node* a : out.args) {
        if (a->kind == NodeKind::InitList) {   // it has no type
            out.arg_types.push_back(nullptr);
            continue;
        }
        NodePtr t = infer_operand_type(*a, st, scope, registry);
        if (!t || tree_has_dependent_name_ref(*t)) return false;
        out.arg_types.push_back(std::move(t));
    }
    out.cls = cls;
    out.found = members.found;
    out.raw.assign(members.found->begin(), members.found->end());
    drop_members_hidden_by_derived(out.raw, st);
    // A function is no candidate for an object that its object parameter does not take
    // ([over.match.funcs.general]/4): `volatile`, and an rvalue for a `&` one.
    out.receiver_known = member_object_arg(mem, scope, out.receiver, &st);
    if (out.receiver_known)
        out.raw.erase(std::remove_if(out.raw.begin(), out.raw.end(), [&](const Declaration* d) {
                          return d && d->ast_node && !ast_helpers::has_explicit_object_parameter(*d->ast_node)
                              && object_param_rank(*d, out.receiver) == kRankIncompat; }), out.raw.end());
    if (std::any_of(out.raw.begin(), out.raw.end(), [](const Declaration* d) {
            return d && d->ast_node && ast_helpers::has_explicit_object_parameter(*d->ast_node); })) {
        out.object = deep_copy(*mem.children[0]);
        if (arrow) {
            auto star = std::make_unique<Node>();
            star->kind = NodeKind::UnaryOp;
            star->punct_id = PunctuatorId::Star;
            star->start_loc = mem.start_loc;
            star->end_loc = mem.end_loc;
            star->children.push_back(std::move(out.object));
            out.object = std::move(star);
        }
        out.with_object.push_back(out.object.get());
        out.with_object.insert(out.with_object.end(), out.args.begin(), out.args.end());
        out.with_object_types.push_back(deep_copy(*obj));
        for (const NodePtr& t : out.arg_types) out.with_object_types.push_back(t ? deep_copy(*t) : nullptr);
    }
    return true;
}

// True when every NON-deleted candidate of `m` is provably not viable
// for the explicit arguments — the per-candidate proof
// `candidate_provably_not_viable`, or with `ranker_proof` (#2786's
// reading) the ranker's Incompat over fully-read types (#2509) — and
// `any_deleted` then says whether the set holds a deleted one: with it
// the best viable function is that deleted one or none (#2786),
// without it there is none (#2894); ill-formed either way
// ([over.match.best]/2, [over.match.viable], [dcl.fct.def.delete]/2).
// The "none" answer does not take the ranker's word: its Incompat
// misses a constructor inherited from a template base (`struct D :
// B<int> { using B<int>::B; }` from `int`). A member call has no
// built-in fallback, and the object argument is never needed: a
// candidate excluded by its explicit arguments is excluded for any
// object. False is silence, never "viable".
bool member_call_candidates_refused(const MemberCallSet& m, SymbolTable& st,
                                    const Scope* scope, bool& any_deleted,
                                    bool ranker_proof, const Scope* access_from, bool throwing) {
    any_deleted = false;
    const bool args_read =
        ranker_proof && operator_args_fully_read(st, m.args, scope);
    for (const Declaration* d : m.raw) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) return false;
        // Its template, which is in the set too, answers for an instance.
        if (instance_beside_its_template(d, m.raw) || (m.written && !d->is_template)) continue;
        const auto barred = [&](const Declaration* f) {
            return deleted_or_inaccessible(f, access_from, m.cls, st) || (throwing && declared_throwing(*f, st, nullptr));
        };
        if (barred(d)) { any_deleted = true; continue; }
        const bool with_object = !m.with_object.empty() && ast_helpers::has_explicit_object_parameter(*d->ast_node);
        const std::vector<const Node*>& args = with_object ? m.with_object : m.args;
        const std::vector<NodePtr>& arg_types = with_object ? m.with_object_types : m.arg_types;
        if (m.written) {
            const auto refused = [&](const Declaration* f) {
                return explicit_specialization_refused(*f, m.written, args, arg_types, st, scope)
                    || candidate_substitution_fails(st, f, args, scope, m.written);
            };
            // Or a deleted one takes the arguments no worse, and not both take each other's.
            if (!refused(d) && std::none_of(m.raw.begin(), m.raw.end(), [&](const Declaration* f) {
                    return f && f != d && f->is_template && barred(f) && !refused(f)
                        && explicit_specialization_no_worse(*f, *d, m.written, m.args.size(), st)
                        && !explicit_specialization_no_worse(*d, *f, m.written, m.args.size(), st); })) return false;
            continue;
        }
        if (!candidate_refused_by_proof(st, d, args, arg_types, m.raw,
                                        scope, with_object)
            && !(!d->is_template && list_argument_refused(*d, args, st, scope))
            && !candidate_substitution_fails(st, d, args, scope)
            && !deduction_provably_fails(st, *d, args, arg_types, scope, with_object)
            && (!ranker_proof || with_object
                || operator_candidate_may_be_viable(st, d, false, m.args,
                                                    args_read, scope)))
            return false;
    }
    return true;
}

namespace {

// #2895 — a bit-field argument promotes by its WIDTH ([conv.prom]/5),
// which its type does not show, so an argument ranked by its type alone
// must provably not be one: a call, a literal, a cast, or a name of a
// variable that is not a data member. Anything else (a member access, a
// conditional, an assignment, an unreadable name) → true.
bool args_may_be_bit_fields(const std::vector<const Node*>& args,
                            SymbolTable& st, const Scope* scope) {
    for (const Node* a : args) {
        const Node* e = a;
        while (e && e->kind == NodeKind::ParenExpr && !e->children.empty()) {
            e = e->children[0].get();
        }
        if (!e) return true;
        if (is_value_literal(*e)) continue;
        switch (e->kind) {
        case NodeKind::CallExpr: case NodeKind::StringLit: case NodeKind::InitList:
        case NodeKind::NamedCast: case NodeKind::CastExpr:
            continue;
        case NodeKind::UnaryOp:
            if (e->punct_id == PunctuatorId::PlusPlus || e->punct_id == PunctuatorId::MinusMinus) return true;
            continue;
        case NodeKind::NameRef: {
            const Declaration* d = e->resolved_decl;
            if (!d) {
                LookupRequest req;
                req.path.push_back(e->text);
                req.from_scope = const_cast<Scope*>(scope);
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup(st, req);
                if (!res.found_any() || res.is_ambiguous
                    || res.candidates.size() != 1) {
                    return true;
                }
                d = res.candidates[0];
            }
            if (!d || d->kind != DeclKind::Variable || !d->owning_scope
                || d->owning_scope->kind == ScopeKind::Class) {
                return true;
            }
            continue;
        }
        default:
            return true;
        }
    }
    return false;
}

// #2895 — the member call is AMBIGUOUS by `validate_ambiguous_calls`'
// own ranking (`arithmetic_call_provably_ambiguous`: a base-less class,
// one cv-qualification, arithmetic parameters and arguments), the proof
// that pass reports an evaluated call by.
bool member_call_provably_ambiguous(const MemberCallSet& m,
                                    SymbolTable& st, const Scope* scope) {
    if (m.written) return false;
    std::vector<const Node*> types;
    for (const NodePtr& t : m.arg_types) types.push_back(t.get());
    const bool typed = std::find(types.begin(), types.end(), nullptr) == types.end();
    return (typed && arithmetic_call_provably_ambiguous(m.raw, m.cls, types,
                                               st.target_info())
            && !args_may_be_bit_fields(m.args, st, scope))
        || call_ties(st, m.raw, nullptr, m.args, m.arg_types, scope, [&](const Declaration* d) {
               return deduction_provably_fails(st, *d, m.args, m.arg_types, scope)
                   || candidate_refused_by_proof(st, d, m.args, m.arg_types, m.raw, scope); },
               m.receiver_known ? &m.receiver : nullptr);
}

}  // namespace
}  // namespace overload_internal
