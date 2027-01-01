// Types of expressions and deduction: one parameter type against one argument type (`deduce_pattern`), template
// template parameters, value parameters, packs and bases.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"

namespace deduce_internal {

// A concrete type copied from an outer specialization can have the same
// spelling as an inner template parameter. Its declaration identity wins
// over the spelling-based set used for unbound parameter patterns.
bool deducible_parameter_name(const Node& n,
        const std::unordered_set<std::string_view>& names) {
    return n.kind == NodeKind::NameRef && names.count(n.text)
        && (!n.resolved_decl || n.resolved_decl->kind == DeclKind::TemplateParam);
}

namespace {

// c6-r2 (#1657) — see deduce.h. The innermost template-parameter list
// whose template-template parameters the ttp arm of `deduce_pattern`
// checks an argument template against.
thread_local const Node* t_ttp_param_list = nullptr;

}  // namespace

// The packs a call gives elements of explicitly, `f<int>(…)`; null outside
// the deduction of a call. A pack deduced follows its explicit elements.
thread_local const SubstitutionPackMap* t_explicit_packs = nullptr;

namespace {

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
}  // namespace deduce_internal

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

namespace deduce_internal {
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
}  // namespace deduce_internal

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

namespace deduce_internal {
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

thread_local const DerivedBaseCtx* t_derived_base_ctx = nullptr;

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

namespace {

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
    // `decltype(x)` with an earlier parameter `T x` ([basic.scope.param]).
    if (const Node* const param = n.kind == NodeKind::NameRef && n.resolved_decl ? n.resolved_decl->ast_node.get() : nullptr;
        param && param->kind == NodeKind::ParamDecl && !param->children.empty() && param->children[0]
        && qualified_pattern_is_dependent(*param->children[0], type_param_names)) return true;
    for (const auto& c : n.children) {
        if (c && qualified_pattern_is_dependent(*c, type_param_names)) {
            return true;
        }
    }
    return false;
}

// `typename Q::template id<int>`, a type in the scope of a parameter ([temp.deduct.type]/5): neither the scope nor
// the arguments behind it are deduced.
bool is_id_in_the_scope_of_a_parameter(const Node& n, const std::unordered_set<std::string_view>& type_param_names) {
    if (n.kind != NodeKind::TemplateId || n.children.empty() || !n.children[0]
        || n.children[0]->kind != NodeKind::QualifiedName) return false;
    const auto names_one = [&](const auto& self, const Node& c) -> bool {
        return deducible_parameter_name(c, type_param_names)
            || std::any_of(c.children.begin(), c.children.end(), [&](const NodePtr& k) { return k && self(self, *k); });
    };
    const auto& path = n.children[0]->children;
    for (std::size_t i = 0; i + 1 < path.size(); ++i)
        if (path[i] && names_one(names_one, *path[i])) return true;
    return false;
}

}  // namespace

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
            if (is_id_in_the_scope_of_a_parameter(n, type_param_names)) return false;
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

namespace {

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
    if (is_id_in_the_scope_of_a_parameter(*probe, type_param_names)) return true;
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

}  // namespace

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
                     bool arg_is_lvalue,
                     bool strict_partial_spec,
                     bool under_reference,
                     SubstitutionPackMap* pack_mapping) {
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
    if (is_id_in_the_scope_of_a_parameter(pattern, type_param_names)) {
        if (strict_partial_spec) ++g_strict_wildcard_accepts;
        return true;
    }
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
            // (`same_canonical_type`, overload_types.cpp #1385 — named shapes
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
                || alias_template_head_decl(*pattern.children[0])   // `F<R, A...>*`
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
        // CB-50. Nor does `T (&)[]` take an `int[3]` ([temp.deduct.call]/4).
        if (strict_partial_spec || under_reference) {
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
        // `R(A...)` is matched by `R(B...)` alone when two patterns are ordered, as above for `P<A...>`; the pack of a
        // parameter list can be a mark at the parameter.
        const auto expands = [](const Node& parameter) {
            return parameter.is_pack || parameter.children[0]->kind == NodeKind::PackExpansion; };
        const auto deduce_parameter = [&](const Node& p_decl, const Node& a_decl) {
            if (strict_partial_spec && expands(a_decl) && !expands(p_decl)) return false;
            const Node& p = *p_decl.children[0];
            const Node& a = *a_decl.children[0];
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
                if (!deduce_parameter(*pp, *ap)) {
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
            if (!deduce_parameter(*pp, *ap)) {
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
    // `typename states<var<int>, char>::type`, a member that no name stands for yet, is the class that it names.
    if (pattern.kind == NodeKind::TemplateId && !strict_partial_spec && arg.kind == NodeKind::QualifiedName
        && t_derived_base_ctx && t_derived_base_ctx->st) {
        NodePtr named = deep_copy(arg);
        reduce_inferred_alias_ids(named, *t_derived_base_ctx->st);
        if (named && named->kind == NodeKind::TemplateId) {
            owned_storage.push_back(std::move(named));
            return deduce_pattern(pattern, *owned_storage.back(), type_param_names, mapping, owned_storage, ti,
                                  arg_is_lvalue, strict_partial_spec, under_reference, pack_mapping);
        }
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
            const Declaration* member_template = nullptr;   // `Outer<char>::In`
            NodePtr member_id;
            // c6-r3 (#1657) — the ttp is bound to the class template
            // the argument DENOTES, never to the head as spelled. An
            // alias-template-id argument is transparent ([temp.alias]/2:
            // `AV<int>` IS `V2<int>`): expand it through the ONE alias
            // expander the pattern side uses and deduce against the
            // target. A member template reached through a qualifier
            // (`Outer<char>::In<int>`) is found in the class template,
            // with its defaults (`complete_member_template_id`). A head
            // that still names no class template the arm can read — an
            // alias the expander cannot reduce — REFUSES the binding:
            // binding the spelling would let one type pick two
            // specialisations.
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
                if (!class_template_primary(ahead) && t_ttp_symbols && !tree_has_dependent_name_ref(arg))
                    member_id = complete_member_template_id(arg, *t_ttp_symbols, &member_template);
                if (!member_id && !class_template_primary(ahead)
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
                    member_template ? member_template : class_template_primary(*arg.children[0]);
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
            if (NodePtr completed = member_id ? std::move(member_id) : complete_defaulted_template_args(arg, ti)) {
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
            // Nor does the conversion of one arithmetic type to another: `V<bool, A>` is no match for `V<int, X>`.
            // Accepted, it had the class `V<bool, X>` made for the ranking, with all its members.
            if (!strict_partial_spec && denotes_arithmetic(*pp) && denotes_arithmetic(*ap))
                return types_equal_with_identity(*pp, *ap, ti) || (denotes_size_t(*pp, ti) && denotes_size_t(*ap, ti))
                    || same_canonical_type(*pp, *ap, ti);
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
            // `base<int>::two<T>`, a member of an instance: the default for its second parameter is written there.
            if (SymbolTable* const st = t_derived_base_ctx ? t_derived_base_ctx->st : t_ttp_symbols; st && !p_full && !a_full) {
                const Declaration* named = nullptr;
                (pn < an ? p_full : a_full) = complete_member_template_id(pn < an ? pattern : *arg_list_owner, *st, &named);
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

namespace {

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
    // `pick<A>(r)` with `Field<K, T>&`: the base whose argument is the one given explicitly.
    const auto has_given = [&](const Node& base) {
        SubstitutionMap own;
        SubstitutionPackMap packs;
        if (pack_mapping) packs = *pack_mapping;
        std::vector<NodePtr> storage;
        return deduce_pattern(pattern, base, type_param_names, own, storage, ti, /*arg_is_lvalue=*/false,
                              /*strict_partial_spec=*/false, /*under_reference=*/false, pack_mapping ? &packs : nullptr)
            && std::all_of(mapping.begin(), mapping.end(), [&](const auto& given) {
                   const auto deduced = own.find(given.first);
                   return deduced == own.end() || same_deduction(given.first, *given.second, *deduced->second, ti);
               });
    };
    if (found.size() > 1 && !mapping.empty() && std::any_of(found.begin(), found.end(), [&](const Node* b) { return has_given(*b); }))
        found.erase(std::remove_if(found.begin(), found.end(), [&](const Node* b) { return !has_given(*b); }), found.end());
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
}  // namespace deduce_internal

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
