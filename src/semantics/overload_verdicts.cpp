// Overload resolution: the diagnostics of a call that no candidate can take (`report_unviable_calls`)
// and what they must know for certain.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"

namespace overload_internal {

thread_local std::vector<UnviableCall> g_unviable_calls;
thread_local bool g_record_unviable = false;
// #2235 review — > 0 while walking a body whose calls are NOT the program's
// own to judge: a `LambdaExpr`'s body left in place after `lower_lambdas`
// (its closure class carries the real copy), or a closure class hoisted
// out of a template, whose body still spells the template's parameters.
// Read only by the too-many-template-arguments verdict.
thread_local int g_verdict_mute_depth = 0;
// `note_ranker_refusal`: judge an argument only by the proofs that explain a
// refusal of the ranker in every instance body.
thread_local bool g_ranker_proofs_only = false;

namespace {

// #1394 — spell one type node for the verdict message. The
// registry-key contract is the speller that qualifies an owner class
// (#657) and a namespace (#989), which is exactly what makes
// `Holder<int>` and `n::Holder<int>` read differently in the message.
// A node it refuses has no identity to print; on the ARGUMENT side
// that refusal is treated as "not decidable" and abandons the whole
// verdict, so a `?` can only ever appear in a CANDIDATE's parameter
// list.
std::string spell_for_verdict(const Node& t, const target::TargetInfo& ti) {
    std::string out;
    if (canonical::spell(t, out, ti) && !out.empty()) return out;
    return "?";
}

}  // namespace

// #1394 — the callee's own spelling, for the message only.
std::string callee_spelling(const Node& callee) {
    if (callee.kind == NodeKind::NameRef) return std::string(callee.text);
    // #2235 — `N::g<int>` is a TemplateId over a QualifiedName: spell
    // the head, not the (text-less) children of the template-id.
    if (callee.kind == NodeKind::TemplateId && !callee.children.empty()
        && callee.children[0]) {
        return callee_spelling(*callee.children[0]);
    }
    std::string out;
    for (const auto& c : callee.children) {
        if (!c) continue;
        const Node* leaf = c.get();
        if (leaf->kind == NodeKind::TemplateId && !leaf->children.empty()) {
            leaf = leaf->children[0].get();
        }
        if (!leaf || leaf->text.empty()) continue;
        if (!out.empty()) out += "::";
        out += std::string(leaf->text);
    }
    return out;
}

namespace {

// #1394 — one candidate rendered as `name(param, param)`, capped by
// the caller so a 40-strong overload set cannot produce a 40-line
// diagnostic.
std::string candidate_spelling(const Declaration& d, const target::TargetInfo& ti) {
    std::string out(d.name);
    out += '(';
    const int pc = param_count(d);
    for (int i = 0; i < pc; ++i) {
        if (i) out += ", ";
        const Node* pt = param_type_at(d, i);
        out += pt ? spell_for_verdict(*pt, ti) : std::string("?");
    }
    if (decl_has_c_ellipsis(d)) out += pc > 0 ? ", ..." : "...";
    out += ')';
    return out;
}

// #1394 — a class whose lvalue can bind ONLY to a reference to its own
// type: no base (so no derived-to-base binding, [dcl.init.ref]/5) and
// no member whose name begins with `operator` (so no conversion
// function can hand out a reference to something else). Deliberately
// blunt on the second half — `operator+` is not a conversion function,
// but refusing to judge a class that has one costs only silence, and
// silence is the safe direction for a widening diagnostic.
bool class_binds_only_its_own_type(const Declaration* cls) {
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node) return false;
    const Node* body = nullptr;
    for (const auto& c : cls->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList) {
            return false;
        }
        if (c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return false;
    for (const auto& m : body->children) {
        if (!m) continue;
        const Node* name = nullptr;
        if (m->kind == NodeKind::FuncDef || m->kind == NodeKind::FuncDecl) {
            if (m->children.size() >= 2) name = m->children[1].get();
        } else if (m->kind == NodeKind::TemplateDecl) {
            return false;      // a member template may be anything
        }
        if (name && name->kind == NodeKind::NameRef
            && name->text.rfind("operator", 0) == 0) {
            return false;
        }
        if (!m->text.empty() && m->text.rfind("operator", 0) == 0) return false;
    }
    return true;
}

// #1394 — the PROOF: parameter `X&` (a plain, non-const lvalue
// reference to a class type) cannot bind this argument, whatever the
// ranker's own reason was. Requires the argument to be either a
// non-class type or a class that binds only to its own type, and the
// two types to be provably different under the registry-key contract.
// Anything it cannot establish answers false — silence.
bool param_provably_cannot_bind(const Node& param_type, const Node& arg_type,
                                SymbolTable& st, const Scope* scope) {
    const RefCvShape p = peel_ref_cv(param_type);
    if (!p.core || p.other_wrapper) return false;
    // `const X&` and `X&&` both take a materialised temporary, so a
    // conversion this predicate does not model could still bind them.
    if (!p.is_ref || p.is_rvalue_ref || p.is_const) return false;
    const Declaration* pcls = class_decl_of_type(*p.core, st, scope);
    if (!pcls || pcls->kind != DeclKind::Type) return false;

    const RefCvShape a = peel_ref_cv(arg_type);
    if (!a.core || a.other_wrapper || a.is_const) return false;
    if (a.core->kind == NodeKind::BuiltinType) {
        // A class lvalue reference can never bind a builtin: no
        // temporary may be materialised for a non-const `X&`.
        return true;
    }
    if (!provably_different_canonical_type(*p.core, *a.core, st.target_info())) return false;
    const Declaration* acls = class_decl_of_type(*a.core, st, scope);
    if (!acls) return false;
    return class_binds_only_its_own_type(acls);
}

// ---- refbind S4 (#2273) — the PROOF, widened to the predicate ----------
//
// `param_provably_cannot_bind` above proves one shape (a plain `X&` to a
// class). S4 lets every refusal `refbind::ref_binding` makes HARD count as
// a proof too — but only where the refusal's own inputs are proven, since
// a loud verdict on a VALID program is a compile error while silence is
// only the status quo:
//   * both types are spelled with nothing an alias could hide (a cv, a
//     reference, a template argument): fundamental types, pointers to
//     them, and names pinned straight to a complete non-template class or
//     enumeration (`verdict_type_is_written`);
//   * a refusal that reads the argument's category reads a PROVEN one: a
//     named variable, or a member access `member_access_category` proves
//     (`lvalue_proven_for_verdict`); `arg_category`'s rvalue answers are
//     proofs already (refbind S2);
//   * a refusal of an UNRELATED pair (no conversion of the argument to
//     the referent at all, or one only a temporary could carry) also
//     needs that no user-defined conversion can reach the referent: no
//     conversion function on the argument's class (or its bases), and —
//     where the reference can bind a temporary — no converting
//     constructor on the referent's class.
// One unreadable thing answers false, and the caller goes silent for the
// whole call.

// A type spelled without any alias hop, through cv / one reference (the
// argument side) / pointers, down to a fundamental type or a name pinned
// straight to a complete, non-template class or enumeration.
bool verdict_type_is_written(const Node* t, bool allow_ref) {
    if (!t) return false;
    if (allow_ref && t->kind == NodeKind::ReferenceType) {
        if (t->children.empty() || !t->children[0]) return false;
        t = t->children[0].get();
    }
    for (int depth = 0; t && depth < 16; ++depth) {
        while (t && t->kind == NodeKind::QualifiedType) {
            if (t->children.empty() || !t->children[0]
                || (t->keyword_id != KeywordId::Const
                    && t->keyword_id != KeywordId::Volatile)) {
                return false;
            }
            t = t->children[0].get();
        }
        if (!t || t->is_dependent) return false;
        switch (t->kind) {
        case NodeKind::PointerType:
            if (t->children.empty() || !t->children[0]) return false;
            t = t->children[0].get();
            continue;
        case NodeKind::BuiltinType:
            return t->keyword_id != KeywordId::Auto
                && t->keyword_id != KeywordId::Decltype;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            if (value_category::alias_hop_through_pin(t)) return false;
            const Node* leaf = t;
            if (t->kind == NodeKind::QualifiedName && !t->resolved_decl
                && !t->children.empty() && t->children.back()) {
                leaf = t->children.back().get();
            }
            const Declaration* d = leaf->resolved_decl;
            if (!d || d->kind != DeclKind::Type || d->is_dependent
                || d->template_decl_node || !d->ast_node) {
                return false;
            }
            if (d->ast_node->kind == NodeKind::EnumDecl) return true;
            return d->ast_node->kind == NodeKind::ClassDecl
                && d->introduced_scope;
        }
        default:
            return false;
        }
    }
    return false;
}

// The complete class a WRITTEN type names at its top (through cv and one
// reference), or null for a fundamental / pointer / enumeration type.
const Declaration* verdict_class_of(const Node* t) {
    if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || (t->kind != NodeKind::NameRef
               && t->kind != NodeKind::QualifiedName)) {
        return nullptr;
    }
    const Node* leaf = t;
    if (t->kind == NodeKind::QualifiedName && !t->resolved_decl
        && !t->children.empty() && t->children.back()) {
        leaf = t->children.back().get();
    }
    const Declaration* d = leaf->resolved_decl;
    if (!d || d->kind != DeclKind::Type || !d->ast_node
        || d->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return d;
}

}  // namespace

// review A2 — a pack-flagged ParamDecl in a NON-template function is the
// comma-less C variadic `f(int...)` (= `f(int, ...)`, [dcl.fct]/3), which
// `decl_has_c_ellipsis` (a VariadicEllipsis sibling) does not see: the
// proofs treat it as unbounded arity.
bool verdict_has_pack_param(const Declaration& d) {
    if (!d.ast_node) return true;
    const Node& n = *d.ast_node;
    std::size_t pl = SIZE_MAX;
    if (n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl) pl = 1;
    else if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl) pl = 2;
    if (pl == SIZE_MAX || n.children.size() <= pl || !n.children[pl]) {
        return true;
    }
    for (const auto& c : n.children[pl]->children) {
        if (c && c->kind == NodeKind::ParamDecl && c->is_pack) return true;
    }
    return false;
}

const Node* verdict_class_body(const Declaration& cls) {
    if (!cls.ast_node) return nullptr;
    for (const auto& c : cls.ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) return c.get();
    }
    return nullptr;
}

}  // namespace overload_internal

// `V<int>::N`, and `VI::N` with `using VI = V<int>;`, as it is asked for in the instance: where
// it was named before the instance was made, its pin is the member of the template. Null for any
// other name.
NodePtr member_asked_in_instance(const Node& name) {
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2) return nullptr;
    const Node* of = name.children[0].get();
    for (int hop = 0; hop < 16 && of && of->kind == NodeKind::NameRef; ++hop)
        of = canonical::peel_alias_target(*of);
    // `D::In` with `using D = N::Deep;` is `N::Deep::In`.
    const NodePtr outer = of && of->kind == NodeKind::QualifiedName && of != name.children[0].get()
        ? member_asked_in_instance(*of) : nullptr;
    if (!outer && (!of || of->kind != NodeKind::TemplateId || tree_has_dependent_name_ref(*of))) return nullptr;
    NodePtr whole = outer ? deep_copy(*outer) : deep_copy(name);
    if (!outer) whole->children[0] = deep_copy(*of);
    for (std::size_t i = 1; outer && i < name.children.size(); ++i)
        whole->children.push_back(name.children[i] ? deep_copy(*name.children[i]) : nullptr);
    whole->resolved_decl = nullptr;
    for (std::size_t i = 1; i < whole->children.size(); ++i)
        if (whole->children[i]) whole->children[i]->resolved_decl = nullptr;
    return whole;
}

namespace overload_internal {

// Every base specifier of `cls` resolved to a complete non-template
// class (`Declaration::bases` silently leaves out the ones it could not
// resolve, so the count is compared against the written specifiers).
bool verdict_bases_known(const Declaration& cls,
                         const std::vector<const Declaration*>* concrete) {
    if (!cls.ast_node) return false;
    std::size_t specs = 0;
    for (const auto& c : cls.ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) ++specs;
        if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) {
                if (b && b->kind == NodeKind::BaseSpec) ++specs;
            }
        }
    }
    if (specs != (concrete ? concrete->size() : cls.bases.size())) return false;
    for (const Declaration* b : (concrete ? *concrete
            : std::vector<const Declaration*>(cls.bases.begin(), cls.bases.end()))) {
        if (!b || b->template_decl_node || !b->introduced_scope
            || !b->ast_node || b->ast_node->kind != NodeKind::ClassDecl) {
            return false;
        }
    }
    return true;
}

// No conversion function ([class.conv.fct]) anywhere in `cls` or its
// bases — so no expression of the class converts to anything but its
// own type and its bases ([over.best.ics], [dcl.init.ref]/5.1.2, 5.3.2).
// A member template, an unresolved base or a missing body answers false.
// A lambda's closure type (lowered to a `__lambda_N` ClassDecl).
bool verdict_is_closure_class(const Declaration* cls) {
    if (!cls) return false;
    if (cls->name.rfind("__lambda", 0) == 0) return true;
    return cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl
        && cls->ast_node->lambda_pointer_conversion
               != LambdaPointerConversion::NotClosure;
}

// The `operator()` of a closure class.
const Declaration* closure_call_operator(const Declaration& cls) {
    const Scope* const body = cls.introduced_scope;
    const auto* const hit = body ? body->find_direct(std::string_view("operator()")) : nullptr;
    return hit && hit->size() == 1 ? (*hit)[0] : nullptr;
}

// Is the function template `td` declared `explicit`? For `explicit(b)` that is known with its arguments only.
static bool is_explicit_always(const Node& td) {
    for (const NodePtr& child : td.children)
        for (const Node* mods = child.get(); mods && mods->kind == NodeKind::DeclModifierList;
             mods = mods->children.empty() ? nullptr : mods->children.back().get())
            for (std::size_t k = 0; k + 1 < mods->children.size(); ++k) {
                const Node* const kw = mods->children[k].get();
                const Node* const next = mods->children[k + 1].get();
                if (kw && next && kw->kind == NodeKind::TokenKw && kw->keyword_id == KeywordId::Explicit)
                    return next->kind == NodeKind::TokenKw || k + 2 == mods->children.size();
            }
    return false;
}

bool class_has_no_conversion_function(const Declaration& cls, int depth,
        SymbolTable* st, const InstanceRegistry* registry,
        const ConversionTarget* to) {
    const auto bases = st ? concrete_member_bases(&cls, *st, registry)
        : std::vector<const Declaration*>(cls.bases.begin(), cls.bases.end());
    if (depth > 32 || !cls.introduced_scope || !verdict_bases_known(cls, &bases)) {
        return false;
    }
    // review B2 — a captureless closure converts to a pointer to function
    // ([expr.prim.lambda.closure]/8; a generic one through a conversion
    // TEMPLATE, /9), and the lowered class need not declare it. That takes it
    // to no number, no object pointer and no class.
    if (verdict_is_closure_class(&cls)) {
        const LambdaPointerConversion own = cls.ast_node->lambda_pointer_conversion;
        if (own == LambdaPointerConversion::Unavailable || own == LambdaPointerConversion::ExplicitObjectNoCapture)
            return true;
        if (to && to->called && std::any_of(to->called->begin(), to->called->end(), [&](const Declaration* d) {
                return d && d->owning_scope == cls.introduced_scope; })) return true;
        if (!to || to->no_null || to->function || !function_pointer_reaches_not(to->param, to->st, to->scope))
            return false;
        to->refused = true;
        return true;
    }
    const Node* body = verdict_class_body(cls);
    if (!body) return false;
    for (const auto& m : body->children) {
        if (m && m->kind == NodeKind::TemplateDecl) {
            const Node* fn = template_wrapped_decl(*m);
            // A member class, variable or alias template, or a constructor.
            if (fn && (fn->kind == NodeKind::ClassDecl || fn->kind == NodeKind::VarDecl
                       || fn->kind == NodeKind::UsingAliasDecl || fn->kind == NodeKind::CtorDecl
                       || fn->kind == NodeKind::CtorDef)) continue;
            if (!fn || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)
                || fn->children.size() < 2 || !fn->children[1]) return false;
            const Node& name = *fn->children[1];
            if (to && to->argument && is_explicit_always(*m)) {
                to->refused = true;
                continue;
            }
            if (name.kind != NodeKind::NameRef
                && (name.kind != NodeKind::OperatorName
                    || name.punct_id == PunctuatorId::Invalid)) return false;
        }
    }
    for (const auto& kv : cls.introduced_scope->by_name) {
        if (kv.first.size() > 9 && kv.first.substr(0, 9) == "operator ") {
            for (const Declaration* d : kv.second) {
                if (!d || d->kind != DeclKind::Function || (st && conversion_refused(*d, *st))) continue;
                if (to && to->argument && d->is_explicit
                    && (!d->is_template || (d->template_decl_node && is_explicit_always(*d->template_decl_node)))) {
                    to->refused = true;
                    continue;
                }
                if (to && to->const_object && !d->is_const_method && !d->is_template
                    && member_ref_qual(d) == MemberRefQual::None) {
                    to->uncallable = true;
                    continue;
                }
                if (!to || d->is_template || !d->ast_node || d->ast_node->children.empty()
                    || !d->ast_node->children[0]
                    || (to->no_null
                        ? !names_nullptr_type(*d->ast_node->children[0], to->st, d->owning_scope)
                        : to->function
                        ? may_name_a_function(*d->ast_node->children[0], to->st, d->owning_scope)
                        : sequence_from_result(*d->ast_node->children[0], to->param, to->st,
                                               d->owning_scope, to->scope).state
                              != StandardSequence::State::NotViable)) return false;
                to->refused = true;
            }
        }
    }
    for (const Declaration* b : bases) {
        if (!class_has_no_conversion_function(*b, depth + 1, st, registry, to)) return false;
    }
    return true;
}

// A closure type has a copy and a move constructor, and nothing but these takes an argument
// ([expr.prim.lambda.closure]/15): the constructor that is given the captures is not the program's.
bool closure_not_made_from(const Declaration& closure, const std::vector<const Node*>& arguments, SymbolTable& st,
                           const Scope* scope) {
    if (arguments.size() != 1) return !arguments.empty();
    if (!arguments[0]) return false;
    const InstanceRegistry* const registry = st.instance_registry();
    const Node& type = strip_cv_ref(*arguments[0]);
    const Declaration* const from = class_decl_for_type(type, st, scope, registry);
    if (!from) return type.kind == NodeKind::BuiltinType || type.kind == NodeKind::PointerType
        || type.kind == NodeKind::MemberPointerType || type.kind == NodeKind::ArrayType || type.kind == NodeKind::FunctionType;
    if (from == &closure || is_derived_from(from, &closure)) return false;
    return verdict_is_closure_class(from) || class_has_no_conversion_function(*from, 0, &st, registry);
}

// An object of `cls` has none it can be called for: one that is not `const` is not
// there for a `const` object ([over.match.funcs]/4); of these none, with a `param` that is
// no class, whose result converts to it. False where one is not read.
bool object_has_no_conversion_function(const Declaration& cls, bool is_const, SymbolTable& st,
                                       const Node* param, const Scope* param_scope,
                                       refbind::Category category, int depth) {
    const auto bases = concrete_member_bases(&cls, st, st.instance_registry());
    const Node* const body = verdict_class_body(cls);
    if (depth > 32 || !body || !cls.introduced_scope || !verdict_bases_known(cls, &bases)
        || verdict_is_closure_class(&cls)) return false;
    // `operator int(this const C&)` has a parameter.
    const auto callable = [&](const Node* fn) {
        return !is_const || !fn || fn->keyword_id == KeywordId::Const || fn->children.size() < 3
            || !fn->children[2] || !fn->children[2]->children.empty();
    };
    for (const auto& kv : cls.introduced_scope->by_name)
        if (kv.first.size() > 9 && kv.first.substr(0, 9) == "operator ")
            for (const Declaration* d : kv.second) {
                if (!d || d->kind != DeclKind::Function || !(d->is_const_method || callable(d->ast_node))
                    || conversion_refused(*d, st)) continue;
                // `operator int() &&` of an lvalue, `operator int() &` of an rvalue.
                const MemberRefQual qualifier = member_ref_qual(d);
                if (category != refbind::Category::Unknown && qualifier != MemberRefQual::None
                    && (qualifier == MemberRefQual::Rvalue) == (category == refbind::Category::LValue)
                    && (qualifier == MemberRefQual::Rvalue || !d->is_const_method)) continue;
                const Node* const result = param && !d->is_template && d->ast_node && !d->ast_node->children.empty()
                    ? d->ast_node->children[0].get() : nullptr;
                if (!result || sequence_from_result(*result, *param, st, d->owning_scope, param_scope).state
                                   != StandardSequence::State::NotViable) return false;
            }
    for (const auto& m : body->children) {
        if (!m || m->kind != NodeKind::TemplateDecl) continue;
        const Node* const fn = template_wrapped_decl(*m);
        if (!fn) return false;
        // A member class, variable or alias template.
        if (fn->kind == NodeKind::ClassDecl || fn->kind == NodeKind::VarDecl
            || fn->kind == NodeKind::UsingAliasDecl) continue;
        const Node* const name = fn->children.size() < 2 ? nullptr : fn->children[1].get();
        const bool other = fn->kind == NodeKind::CtorDecl || fn->kind == NodeKind::CtorDef
            || (name && (name->kind == NodeKind::NameRef
                         || (name->kind == NodeKind::OperatorName
                             && name->punct_id != PunctuatorId::Invalid)));
        if (!other && callable(fn)) return false;
    }
    return std::all_of(bases.begin(), bases.end(), [&](const Declaration* b) {
        return object_has_no_conversion_function(*b, is_const, st, param, param_scope, category, depth + 1);
    });
}

bool class_reaches_no_other_type(const Declaration& cls, SymbolTable& st) {
    if (!cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl
        || !cls.bases.empty()) {
        return false;
    }
    for (const auto& c : cls.ast_node->children) {
        if (c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList))
            return false;
    }
    return class_has_no_conversion_function(cls, 0, &st, st.instance_registry());
}

namespace {

bool arg_refused_by_binding(const Node& pt, const Node& at, const Node& arg,
                            const Declaration& cand, SymbolTable& st,
                            const Scope* scope, std::string& why,
                            bool ranker_refused, bool nested);

}  // namespace

bool ctor_param_refuses(const Node& p0, const Declaration& ctor,
                        const ConversionSource& source) {
    std::string why;
    return !g_ranker_proofs_only && !tree_has_dependent_name_ref(p0)
        && arg_provably_cannot_bind(p0, source.type, source.arg, ctor,
                                    source.st, source.scope, why,
                                    /*ranker_refused=*/false, /*nested=*/true);
}

namespace {

// `[cv] X&` / `[cv] X&&` of the class `cls` itself.
bool is_copy_form_param(const Node& p0, const Declaration& cls) {
    if (p0.kind != NodeKind::ReferenceType || p0.children.empty()) return false;
    const Node* r = p0.children[0].get();
    while (r && r->kind == NodeKind::QualifiedType && !r->children.empty()) {
        r = r->children[0].get();
    }
    if (!r || (r->kind != NodeKind::NameRef
               && r->kind != NodeKind::QualifiedName)) {
        return false;
    }
    const Node* leaf = r;
    if (r->kind == NodeKind::QualifiedName && !r->resolved_decl
        && !r->children.empty() && r->children.back()) {
        leaf = r->children.back().get();
    }
    return leaf->resolved_decl == &cls || leaf->text == cls.name;
}

bool class_has_no_converting_ctor(const Declaration& cls,
                                  const ConversionSource* source = nullptr) {
    const Node* body = verdict_class_body(cls);
    if (!body || !cls.introduced_scope) return false;
    for (const auto& m : body->children) {
        if (!m) continue;
        if (m->kind == NodeKind::TemplateDecl
            || m->kind == NodeKind::UsingDecl) {
            return false;
        }
    }
    const auto* hit = cls.introduced_scope->find_direct(cls.name);
    if (!hit) return true;
    for (const Declaration* d : *hit) {
        if (!d || d->kind != DeclKind::Function) continue;
        if (d->is_template) return false;
        if (!d->ast_node) return false;
        const Node& cd = *d->ast_node;
        if (cd.kind != NodeKind::CtorDecl && cd.kind != NodeKind::CtorDef) {
            continue;
        }
        // review C2 — `P(...)` / `P(int, ...)` / the comma-less
        // `P(int...)` take one argument whatever the fixed list says.
        if (decl_has_c_ellipsis(*d) || verdict_has_pack_param(*d)) {
            return false;
        }
        const int pc = param_count(*d);
        if (pc < 0) return false;
        if (pc == 0) continue;   // a default constructor converts nothing
        // review C1 — whether the constructor is callable with ONE
        // argument depends on default arguments a later (out-of-line)
        // declaration may add ([dcl.fct.default]/4: `P::P(int a, int b =
        // 0)`), so the parameter count of this declaration decides
        // nothing: any constructor with a first parameter that is not a
        // copy / move form may convert.
        // An `explicit` one-argument constructor converts nothing in a
        // copy-initialisation, but the IR's copy-initialisation check
        // names it ("the only constructor ... is explicit"), which says
        // more than this verdict would: left to it.
        if (d->is_explicit) return false;
        const Node* p0 = param_type_at(*d, 0);
        if (!p0) return false;
        // `X(int)`, `X(X)`: converting (or unread), unless `source`
        // provably cannot initialise that parameter.
        if (!is_copy_form_param(*p0, cls)
            && !(source && ctor_param_refuses(*p0, *d, *source))) {
            return false;
        }
    }
    return true;
}

}  // namespace

// The argument expression is PROVABLY an lvalue: a named variable (or
// parameter), or a member access whose category `member_access_category`
// proves. `arg_category`'s LValue answer is the general lvalue SHAPE
// rule, which a ranking may read but a verdict does not.
bool lvalue_proven_for_verdict(const Node& arg, SymbolTable& st,
                               const Scope* scope) {
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    if (e->kind == NodeKind::NameRef || e->kind == NodeKind::QualifiedName) {
        const Declaration* d = e->resolved_decl;
        if (!d && e->kind == NodeKind::QualifiedName && !e->children.empty()
            && e->children.back()) {
            d = e->children.back()->resolved_decl;
        }
        return d && d->kind == DeclKind::Variable;
    }
    if (e->kind == NodeKind::MemberAccess) {
        bool answered = false;
        const refbind::Category c =
            member_access_category(*e, st, scope, 0, answered);
        return answered && c == refbind::Category::LValue;
    }
    if (g_ranker_proofs_only) return false;
    // A cast to a written lvalue reference ([expr.static.cast]/1).
    if (e->kind == NodeKind::NamedCast) {
        const Node* to = e->children.empty() ? nullptr : e->children[0].get();
        return to && to->kind == NodeKind::ReferenceType
            && to->punct_id == PunctuatorId::Amp
            && !tree_has_dependent_name_ref(*to);
    }
    // #888 — the built-in `*p` and `p[i]` of a pointer ([expr.unary.op]/1,
    // [expr.sub]/2); a class operand may have an operator of its own.
    const bool deref = e->kind == NodeKind::UnaryOp
        && e->punct_id == PunctuatorId::Star && e->children.size() == 1;
    if ((deref || (e->kind == NodeKind::SubscriptExpr && e->children.size() == 2))
        && e->children[0]) {
        const NodePtr t = infer_type(*e->children[0], st, scope,
                                     st.instance_registry());
        const Node* core = t ? refbind::peel_ref_and_cv(t.get()) : nullptr;
        return core && core->kind == NodeKind::PointerType;
    }
    return false;
}

namespace {

bool verdict_type_is_class(const Node* t) {
    if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t && verdict_class_of(t) != nullptr;
}

}  // namespace

// refbind S4 — does argument `arg` (type `at`) PROVABLY not initialise
// parameter `pt` of candidate `cand`? On true, `why` says why, in words.
bool arg_provably_cannot_bind(const Node& pt, const Node& at, const Node& arg,
                              const Declaration& cand, SymbolTable& st,
                              const Scope* scope, std::string& why,
                              bool ranker_refused, bool nested) {
    if (arg_refused_by_binding(pt, at, arg, cand, st, scope, why, ranker_refused, nested))
        return true;
    // [over.best.ics]: an argument of a type that is no class has no conversion
    // function, so the standard conversions are all there are.
    if (!g_record_unviable || tree_has_dependent_name_ref(pt) || tree_has_dependent_name_ref(at)
        || decided_standard_rank(kRankExact, arg, at, arg_category(arg, &at, st, scope), pt, st,
                                 scope, cand.owning_scope) != kRankIncompat) return false;
    const std::string ps = spell_for_verdict(pt, st.target_info());
    const std::string as = spell_for_verdict(
        at.kind == NodeKind::ReferenceType && !at.children.empty() && at.children[0]
            ? *at.children[0] : at, st.target_info());
    if (ps == "?" || as == "?") return false;
    why = "no implicit conversion from '" + as + "' to '" + ps + "'";
    return true;
}

namespace {

bool arg_refused_by_binding(const Node& pt, const Node& at, const Node& arg,
                            const Declaration& cand, SymbolTable& st,
                            const Scope* scope, std::string& why,
                            bool ranker_refused, bool nested) {
    if (pt.kind == NodeKind::ReferenceType && !tree_has_dependent_name_ref(pt))
        if (const NodePtr meant = refbind::reference_behind_alias(pt, st))   // `Id<T>&` is `T&`
            return arg_refused_by_binding(*meant, at, arg, cand, st, scope, why, ranker_refused, nested);
    if (const Node* const meant = type_behind_alias_template(pt, st))   // `decltype(dv<T&>())` is `T&`
        return arg_refused_by_binding(*meant, at, arg, cand, st, scope, why, ranker_refused, nested);
    const ConversionSource source{at, arg, st, scope};
    const ConversionSource* via = nested ? nullptr : &source;
    const ConversionTarget target{pt, st, cand.owning_scope,
                                  pt.kind == NodeKind::ReferenceType
                                      && (top_cv_quals(at) & kCvConst) != 0};
    const std::string ps = spell_for_verdict(pt, st.target_info());
    // An expression has no reference type ([expr.type]/1): the reason
    // names the argument's type without the one the ranker may carry.
    const std::string as = spell_for_verdict(
        at.kind == NodeKind::ReferenceType && !at.children.empty()
            && at.children[0] ? *at.children[0] : at, st.target_info());
    if (ps == "?" || as == "?") return false;
    // The #1394 proof reads class-template specialisations by their
    // canonical spelling, which an instance body's half-substituted
    // member types can get wrong (`tget<U, Tail...>::at(s.tail_)` in
    // std/variant): TU-root walks only.
    // It also explains a refusal the RANKER made (a typedef's hidden
    // `const`, a conversion function returning `P&` pass it), so it is no
    // proof about a candidate the ranker accepts.
    if (ranker_refused && g_record_unviable
        && param_provably_cannot_bind(pt, at, st, scope)) {
        why = "cannot bind non-const lvalue reference '" + ps
              + "' to a value of type '" + as + "'";
        return true;
    }
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    // #3021 — a string literal is an lvalue of ARRAY type ([lex.string]/10)
    // with no conversion function: it reaches a written CLASS referent
    // only through a converting constructor's temporary, which an lvalue
    // reference to a non-const or volatile type cannot bind
    // ([dcl.init.ref]/5.2) — `f("x")` for `f(S&)` with `S(const char*)`.
    // Any other parameter is left to the ranker, as before.
    if (e->kind == NodeKind::StringLit && e->ud_suffix.empty()
        && pt.kind == NodeKind::ReferenceType && pt.punct_id == PunctuatorId::Amp
        && !pt.children.empty() && pt.children[0]) {
        const Node& referent = *pt.children[0];
        const unsigned rq = top_cv_quals(referent);
        if (((rq & kCvConst) == 0 || (rq & kCvVolatile) != 0)
            && verdict_type_is_written(&referent, false)
            && verdict_class_of(&referent)) {
            why = std::string("cannot bind ")
                  + ((rq & kCvConst) != 0 ? "volatile" : "non-const")
                  + " lvalue reference '" + ps + "' to a string literal";
            return true;
        }
        return false;
    }
    if (e->kind == NodeKind::InitList || e->kind == NodeKind::StringLit) {
        return false;
    }
    if (tree_has_dependent_name_ref(pt) || tree_has_dependent_name_ref(at)
        || tree_has_dependent_name_ref(arg)) {
        return false;
    }
    if (pt.kind != NodeKind::ReferenceType) {
        // A BY-VALUE parameter is copy-initialised from the argument
        // ([dcl.init]/17.6): with a class on either side only a
        // user-defined conversion joins two types that are not the same
        // class or derived from it. Read only where none can exist; two
        // non-class types are the ranker's business (a null pointer
        // constant converts to a pointer, which a type cannot show).
        if (!verdict_type_is_written(&pt, false)
            || !verdict_type_is_written(&at, true)) {
            return false;
        }
        // #2498 — [conv.qual], [conv.ptr]/2-3: no standard conversion
        // DROPS a pointee's cv, and a pointer has no conversion function:
        // `get(&x)` with `int get(int*)` and a `const int x`, `get(&d)`
        // with `get(B*)` and a `const D d`. A POINTER-typed argument is
        // never a null pointer constant (an integer literal or a
        // `nullptr_t` prvalue, [conv.ptr]/1), and a string literal never
        // reaches here (refused above). One level only: deeper levels
        // are [conv.qual]/3's similar-type rules.
        {
            auto pointer_of = [](const Node* t) -> const Node* {
                if (t && t->kind == NodeKind::ReferenceType && !t->children.empty())
                    t = t->children[0].get();
                while (t && t->kind == NodeKind::QualifiedType && !t->children.empty())
                    t = t->children[0].get();
                return t && t->kind == NodeKind::PointerType && !t->children.empty()
                        && t->children[0] ? t : nullptr;
            };
            const Node* pp = pointer_of(&pt);
            const Node* ap = pointer_of(&at);
            if (pp && ap) {
                const unsigned dropped = top_cv_quals(*ap->children[0])
                                         & ~top_cv_quals(*pp->children[0]);
                if (dropped != 0) {
                    why = "cannot convert '" + as + "' to '" + ps
                          + "': it drops the pointee's qualifiers";
                    return true;
                }
            }
        }
        const Declaration* pc = verdict_class_of(&pt);
        const Declaration* ac = verdict_class_of(&at);
        if (!pc && !ac) return false;
        if (pc && ac && (pc == ac || is_derived_from(ac, pc))) return false;
        // A closure's sole conversion yields a function pointer, which
        // cannot reach an unrelated class by a standard conversion.
        if (ac && !(pc && verdict_is_closure_class(ac))
            && !class_has_no_conversion_function(*ac, 0, nullptr, nullptr, &target)) return false;
        if (pc && !class_has_no_converting_ctor(*pc, via)) return false;
        why = "no implicit conversion from '" + as + "' to '" + ps + "'";
        return true;
    }
    if (pt.children.empty() || !pt.children[0]) return false;
    // An unstamped ReferenceType is UNDEFINED (CLAUDE.md landmines).
    if (pt.punct_id != PunctuatorId::Amp
        && pt.punct_id != PunctuatorId::LogicalAnd) {
        return false;
    }
    const Node& referent = *pt.children[0];
    if (!verdict_type_is_written(&referent, false)
        || !verdict_type_is_written(&at, true)) {
        return false;
    }
    const refbind::Category cat = arg_category(arg, &at, st, scope);
    const refbind::Result r = refbind::ref_binding(
        at, top_cv_quals(at), cat, pt, st, scope,
        cand.owning_scope, /*allow_udc=*/!nested);
    if (r.verdict != refbind::Verdict::NotViable || !r.hard) return false;
    const bool rref = pt.punct_id == PunctuatorId::LogicalAnd;
    const unsigned rq = top_cv_quals(referent);
    const bool can_temp =
        rref || ((rq & kCvConst) != 0 && (rq & kCvVolatile) == 0);
    const bool lv = cat == refbind::Category::LValue
        && lvalue_proven_for_verdict(arg, st, scope);
    const bool rv = cat == refbind::Category::XValue
        || cat == refbind::Category::PRValue;
    // An unrelated pair: no user-defined conversion may reach the
    // referent — none out of the argument's class, and none into the
    // referent's class where the reference could bind its temporary.
    auto no_udc = [&]() {
        if (nested) return true;
        if (const Declaration* ac = verdict_class_of(&at)) {
            if (!(verdict_class_of(&referent) && verdict_is_closure_class(ac))
                && !(class_has_no_conversion_function(*ac, 0, nullptr, nullptr, &target)
                     && target.proven())) return false;
        }
        if (can_temp) {
            if (const Declaration* pc = verdict_class_of(&referent)) {
                if (!class_has_no_converting_ctor(*pc, via)) return false;
            }
        }
        return true;
    };
    using refbind::Reason;
    switch (r.reason) {
    case Reason::CvDrop:
        // A related initialiser less cv-qualified than the referent. A
        // non-class PRVALUE has its cv dropped ([expr.type]/2), so the
        // refusal stands only for a reference that cannot take a
        // temporary at all, or a proven lvalue / xvalue / class object.
        if (!can_temp || lv || cat == refbind::Category::XValue
            || (cat == refbind::Category::PRValue
                && verdict_type_is_class(&at))) {
            why = "binding reference '" + ps + "' to "
                  + (lv ? "an lvalue" : "a value") + " of type '" + as
                  + "' discards qualifiers";
            return true;
        }
        return false;
    case Reason::NonConstLrefNeedsTemp:
        if (!no_udc()) return false;
        why = std::string("cannot bind ")
              + ((rq & kCvVolatile) != 0 && (rq & kCvConst) != 0
                     ? "volatile" : "non-const")
              + " lvalue reference '" + ps + "' to a value of type '" + as
              + "'";
        return true;
    case Reason::VolatileLrefFromRvalue:
        if (!rv || !no_udc()) return false;
        why = "cannot bind volatile lvalue reference '" + ps
              + "' to an rvalue of type '" + as + "'";
        return true;
    case Reason::ConvertedLvalueToRref:
        why = "cannot bind rvalue reference '" + ps
              + "' to what the conversion function of '" + as + "' returns";
        return true;
    case Reason::RelatedLvalueToRref:
    case Reason::LvalueToRref:
        if (!lv) return false;
        why = "cannot bind rvalue reference '" + ps
              + "' to an lvalue of type '" + as + "'";
        return true;
    case Reason::RvalueToNonConstLref:
        if (!rv) return false;
        why = "cannot bind non-const lvalue reference '" + ps
              + "' to an rvalue of type '" + as + "'";
        return true;
    case Reason::IncompatibleReferent: {
        // No conversion at all. A pointer referent is never read here:
        // a null pointer constant (`0`) converts to it, and its TYPE is
        // all the ranker saw.
        const Node* rc = &referent;
        while (rc && rc->kind == NodeKind::QualifiedType
               && !rc->children.empty()) {
            rc = rc->children[0].get();
        }
        if (!rc || rc->kind == NodeKind::PointerType) return false;
        if (!no_udc()) return false;
        std::string rs = spell_for_verdict(referent, st.target_info());
        if (rs == "?") return false;
        why = "no implicit conversion from '" + as + "' to '" + rs + "'";
        return true;
    }
    default:
        return false;
    }
}

}  // namespace

// #2906 — [over.match.viable]/3: are the associated constraints of the
// non-template function `d` (a member of a class-template INSTANCE,
// whose trailing requires-clause is already substituted) PROVEN not
// satisfied? A dependent clause, or one the evaluator could not decide,
// answers false — silence, never "satisfied".
bool constraints_proven_unsatisfied(const Declaration& d, SymbolTable& st,
                                    const Scope* scope) {
    if (d.kind != DeclKind::Function || d.is_template) return false;
    const AssociatedConstraints ac = d.associated_constraints();
    if (!ac) return false;
    if (associated_constraints_dependent(ac)) return false;
    const SubstitutionContext written_in(written_scope(d, st));
    const ConstraintResult cr =
        evaluate_associated_constraints(ac, {}, {}, st, scope);
    return !cr.undecided && !cr.satisfied;
}

// refbind S4 — is non-template candidate `d` PROVABLY not viable for
// `args` (explicit arguments only; `arg_types` the ranker's inferred
// types, parallel)? Proven reasons: too many arguments for a parameter
// list without `...`, or one argument `arg_provably_cannot_bind`. On
// true, `why` names the reason; false is silence, never "viable".
bool candidate_provably_nonviable(const Declaration& d,
                                  const std::vector<const Node*>& args,
                                  const std::vector<NodePtr>& arg_types,
                                  SymbolTable& st, const Scope* scope,
                                  std::string& why, bool ranker_refused) {
    if (d.kind != DeclKind::Function || d.is_template || !d.ast_node) {
        return false;
    }
    if (is_ctor_decl(d) || verdict_has_pack_param(d)) return false;
    const bool ellipsis = decl_has_c_ellipsis(d);
    const int pc = param_count(d);
    const int pmin = param_count_min(d);
    if (pc < 0 || pmin < 0) return false;
    if (!ellipsis && args.size() > static_cast<std::size_t>(pc)) {
        why = "takes " + std::to_string(pc) + " argument"
              + (pc == 1 ? "" : "s") + ", "
              + std::to_string(args.size()) + " given";
        return true;
    }
    // Fewer than the non-defaulted parameters: a default argument may
    // live on another declaration ([dcl.fct.default]/4) — not read.
    if (args.size() < static_cast<std::size_t>(pmin)) return false;
    if (arg_types.size() != args.size()) return false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        // [over.ics.list]/12: a braced list converts to a parameter alone.
        const bool list = args[i] && args[i]->kind == NodeKind::InitList;
        const bool to_ellipsis = ellipsis && i >= static_cast<std::size_t>(pc);
        if (to_ellipsis && !list) continue;
        const Node* pt = to_ellipsis ? nullptr : param_type_at(d, static_cast<int>(i));
        const Node* at = arg_types[i].get();
        if (!pt && !to_ellipsis) return false;
        if (pt && tree_has_dependent_name_ref(*pt)) return false;
        if (list && (to_ellipsis || list_provably_unconvertible(*args[i], *pt, st, scope, d.owning_scope))) {
            why = "argument " + std::to_string(i + 1) + ": no implicit conversion of a braced list to '"
                + (pt ? spell_for_verdict(*pt, st.target_info()) : "...") + "'";
            return true;
        }
        if (!at || !args[i]) continue;
        std::string w;
        if (arg_provably_cannot_bind(*pt, *at, *args[i], d, st, scope, w,
                                     ranker_refused)) {
            why = "argument " + std::to_string(i + 1) + ": " + w;
            return true;
        }
    }
    return false;
}

namespace {

// The message tail shared by every S4 verdict: `cands` (each spelled
// candidate with its proven reason), capped at four.
std::string verdict_candidate_list(
        const std::vector<std::pair<std::string, std::string>>& cands) {
    std::string msg;
    const std::size_t cap = 4;
    for (std::size_t i = 0; i < cands.size() && i < cap; ++i) {
        if (i) msg += ", ";
        msg += cands[i].first + " [" + cands[i].second + "]";
    }
    if (cands.size() > cap) {
        msg += ", ... (" + std::to_string(cands.size() - cap) + " more)";
    }
    return msg;
}

}  // namespace

// The argument types of a call, spelled for the message; false when one
// has no type, is still dependent or has no canonical identity — the
// same refusals `note_unviable_call` has always made.
bool verdict_arg_list(const std::vector<const Node*>& args,
                      const std::vector<NodePtr>& arg_types,
                      std::string& out, const target::TargetInfo& ti) {
    if (arg_types.size() != args.size()) return false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!args[i]) return false;
        const Node* t = arg_types[i].get();
        if (tree_has_dependent_name_ref(*args[i])) return false;
        if (args[i]->kind == NodeKind::InitList) {
            out += i ? ", {...}" : "{...}";
            continue;
        }
        if (!t) return false;
        if (tree_has_dependent_name_ref(*t)) return false;
        std::string s;
        if (!canonical::spell(*t, s, ti) || s.empty()) return false;
        if (i) out += ", ";
        out += s;
    }
    return true;
}

// #2133 — a member use on a concrete class whose using-declaration of
// `name` names a base instance lookup cannot determine
// (`class_using_set_undecided`): its set still holds a base TEMPLATE's
// primary entry, which the IR replaces by name — silently picking a
// derived overload that the using-declaration's member should have
// beaten. Recorded like an unviable call, so it reports only when the
// resolve fixpoint has converged and only for TU-root code.
void note_undecided_using(const Scope* class_scope, std::string_view name,
                          const Node& at, const target::TargetInfo& ti) {
    if (!g_record_unviable || g_template_body_depth || g_requirement_depth
        || !class_scope) {
        return;
    }
    if (!class_using_set_undecided(class_scope, name)) return;
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(at.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(at.start_loc.column);
    std::string cls = class_scope->owning_decl
        ? std::string(class_scope->owning_decl->name) : std::string("?");
    rec.message = "cannot determine which base class instance the "
                  "using-declaration of '" + std::string(name) + "' in '"
        + cls + "' names (the class template is a base more than once, "
                "or the qualifier names no instance)";
    g_unviable_calls.push_back(std::move(rec));
}

// A cached specialization cannot rescue a call whose template parameters
// provably cannot be deduced from braces. Report only if EVERY arity-matched
// candidate failed for that reason; unknown candidates keep the call open.
void note_nondeduced_braced_call(const Node& callee,
                                const std::vector<const Node*>& args,
                                const PickProbe& probe) {
    if (!g_record_unviable || g_template_body_depth || g_requirement_depth
        || probe.undecided || probe.ambiguous || probe.viable
        || probe.arity_matches <= 0
        || probe.braced_non_deduced != probe.arity_matches
        || tree_has_dependent_name_ref(callee)) return;
    for (const Node* arg : args) {
        if (!arg || tree_has_dependent_name_ref(*arg)) return;
    }
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(callee.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(callee.start_loc.column);
    rec.message = "no matching function for call to '" + callee_spelling(callee)
        + "': template argument cannot be deduced from a braced initializer list";
    g_unviable_calls.push_back(std::move(rec));
}

// #2235 — the PROOF that an explicit template-argument list is LONGER
// than every candidate's template-parameter list, which is ill-formed
// by count alone ([temp.deduct]/2): `f<int, int>(42)` against
// `template<class T> int f(T)`. Purely syntactic, so it holds only
// where the count is fixed: no candidate with a parameter pack (named
// or unnamed), no explicit PackExpansion argument, every candidate a
// function template. `widest` (optional) receives the longest list.
bool explicit_args_exceed_every_candidate(
        const std::vector<const Declaration*>& functions,
        const Node* tpl_args, std::size_t* widest) {
    if (functions.empty()) return false;
    if (!tpl_args || tpl_args->kind != NodeKind::TemplateArgList) return false;
    for (const auto& a : tpl_args->children) {
        if (!a || a->kind == NodeKind::PackExpansion) return false;
    }
    const std::size_t given = tpl_args->children.size();
    std::size_t w = 0;
    bool any_primary = false;
    for (const Declaration* d : functions) {
        // An instance (`pick<int>`, filed once some other call used it)
        // or an explicit specialisation is not a candidate of its own
        // ([temp.over]/1): its primary, also in the set, answers.
        if (d && d->kind == DeclKind::Function && d->is_specialization) {
            continue;
        }
        // A constructor in the set means the template-id names a CLASS
        // template (a functional cast): its arguments are the class's.
        if (!d || is_ctor_decl(*d)) return false;
        // Nor is a plain function: a template-id names only templates
        // (the same filter `pick_best` applies).
        if (d->kind == DeclKind::Function && !d->is_template) continue;
        if (d->kind != DeclKind::Function || !d->is_template
            || !d->template_decl_node
            || d->template_decl_node->kind != NodeKind::TemplateDecl
            || d->template_decl_node->children.empty()) return false;
        const Node* tps = d->template_decl_node->children[0].get();
        if (!tps || tps->kind != NodeKind::TemplateParamList) return false;
        for (const auto& tp : tps->children) {
            if (!tp || tp->is_pack) return false;
        }
        if (tps->children.size() >= given) return false;
        w = std::max(w, tps->children.size());
        any_primary = true;
    }
    if (!any_primary) return false;
    if (widest) *widest = w;
    return true;
}

// #2235 review — may argument-dependent lookup still widen the
// candidate set? A qualified callee is never looked up by ADL. An
// unqualified one is complete only when every argument's type is known,
// non-dependent and has a canonical identity: an unknown or dependent
// type (`t` of a closure hoisted out of a template, an NSDMI or
// default-argument lambda, a lambda inside a generic lambda) may bring
// in an associated namespace's wider overload at instantiation.
bool adl_set_complete(const Node& callee, const std::vector<NodePtr>& arg_types,
                      std::size_t n_args, const target::TargetInfo& ti) {
    const Node* head = &callee;
    if (head->kind == NodeKind::TemplateId && !head->children.empty()
        && head->children[0]) {
        head = head->children[0].get();
    }
    if (head->kind == NodeKind::QualifiedName) return true;
    if (arg_types.size() != n_args) return false;
    // Every name in the type must be pinned to a non-parameter entity: a
    // hoisted closure's `T` is a bare, unpinned NameRef that the speller
    // still spells.
    // A QualifiedName (`std::string`, `N::X`) is judged by its own pin
    // or its leaf's: the qualifier components are lookup steps that carry
    // no pin of their own.
    auto bad_pin = [](const Node* n) {
        return !n || !n->resolved_decl
               || n->resolved_decl->kind == DeclKind::TemplateParam;
    };
    std::function<bool(const Node&)> pinned = [&](const Node& n) -> bool {
        if (n.kind == NodeKind::QualifiedName) {
            const Node* leaf = n.children.empty() ? nullptr
                                                  : n.children.back().get();
            if (bad_pin(&n) && bad_pin(leaf)) return false;
            // #2240 — a template-id QUALIFIER component (`N::Box<T>` in
            // `N::Box<T>::type`) carries no pin of its own, but its
            // ARGUMENTS still must be pinned: a hoisted `T` there is as
            // dependent as anywhere else.
            for (std::size_t k = 0; k + 1 < n.children.size(); ++k) {
                const Node* q = n.children[k].get();
                if (!q || q->kind != NodeKind::TemplateId) continue;
                for (std::size_t a = 1; a < q->children.size(); ++a) {
                    if (q->children[a] && !pinned(*q->children[a])) return false;
                }
            }
            // A template-id leaf's arguments still count.
            if (leaf && leaf->kind == NodeKind::TemplateId) return pinned(*leaf);
            return true;
        }
        if (n.kind == NodeKind::NameRef && bad_pin(&n)) return false;
        for (const auto& c : n.children) {
            if (c && !pinned(*c)) return false;
        }
        return true;
    };
    for (const NodePtr& t : arg_types) {
        if (!t || tree_has_dependent_name_ref(*t) || !pinned(*t)) return false;
        std::string spelled;
        if (!canonical::spell(*t, spelled, ti) || spelled.empty()) return false;
    }
    return true;
}

// #2235 — the verdict: the ranker already drops each such candidate;
// "all dropped for that reason" becomes a diagnostic. Silent in
// template bodies, requirements and when the ranker is undecided.
void note_excess_explicit_args(Node& callee,
                               const std::vector<const Declaration*>& functions,
                               const Node* tpl_args,
                               const PickProbe& probe,
                               std::size_t n_args,
                               bool member_call, const target::TargetInfo& ti) {
    if (g_template_body_depth || g_requirement_depth || g_verdict_mute_depth
        || probe.undecided || probe.viable) return;
    if (tree_has_dependent_name_ref(callee)) return;
    if (!member_call && !adl_set_complete(callee, probe.arg_types, n_args, ti)) {
        return;
    }
    std::size_t widest = 0;
    if (!explicit_args_exceed_every_candidate(functions, tpl_args, &widest)) {
        return;
    }
    // An instance body (recording disarmed, see
    // `resolve_one_instance_tree`): the body may be an eagerly
    // instantiated member nobody uses, so the verdict is STAMPED and the
    // lowerer reports it only for a body it actually lowers.
    if (!g_record_unviable) {
        callee.excess_template_args_accepted =
            static_cast<std::uint16_t>(std::min<std::size_t>(widest, 0xfffe) + 1);
        return;
    }
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(callee.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(callee.start_loc.column);
    rec.message = "no matching function for call to '" + callee_spelling(callee)
        + "': too many template arguments ("
        + std::to_string(tpl_args->children.size())
        + " given, at most " + std::to_string(widest) + " accepted)";
    g_unviable_calls.push_back(std::move(rec));
}

// #1394 — the one place that decides whether a null pick is a VERDICT
// ("no candidate can ever accept these arguments") or merely this
// walk's silence. Every test below asks "could the ranker read this?",
// and a single unreadable thing abandons the whole call: a false
// rejection is a compile error on valid code, while silence is only
// the status quo.
// refbind S4 — where a proven verdict goes: the TU-root walk RECORDS it
// (drained by `report_unviable_calls` once the fixpoint converged); an
// instance-body walk, which records nothing (eager instantiation, see
// `resolve_one_instance_tree`), STAMPS `stamp_on` instead, and the
// lowerer reports it only for a body it actually lowers — so neither
// path leaves the null pick to an IR re-pick by name.
bool unviable_verdict_wanted() {
    return g_record_unviable || g_instance_body_depth > 0;
}

//
// `needs_use_proof` marks a verdict of the checks that judge a call the
// ranker accepted, constraints, operators in an instance or a `*p` operand:
// such a one is reported only for a body the program provably instantiates.
// `note_ranker_refusal` asks the two older notes first without the added
// proofs, so what they always reported stays reported wherever it was.

void record_or_stamp_unviable(Node& stamp_on, const Node& at,
                              std::string message,
                              bool needs_use_proof) {
    if (g_record_unviable) {
        UnviableCall rec;
        rec.loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        rec.loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        rec.message = std::move(message);
        g_unviable_calls.push_back(std::move(rec));
    } else if (g_instance_body_depth > 0) {
        stamp_on.call_proven_unviable = true;
        stamp_on.unviable_needs_use_proof = needs_use_proof;
    }
}

void note_unviable_call(Node& callee,
                        const std::vector<const Node*>& args,
                        const std::vector<const Declaration*>& functions,
                        const PickProbe& probe,
                        SymbolTable& st,
                        const Scope* scope) {
    if (!unviable_verdict_wanted() || probe.undecided) return;
    // A call in an uninstantiated template body is ranked against
    // arguments that do not exist yet; a call inside a requirement fails
    // the requirement, not the program; and a body under
    // `g_verdict_mute_depth` is judged through its closure-class copy.
    if (g_template_body_depth > 0 || g_requirement_depth > 0
        || g_verdict_mute_depth > 0) {
        return;
    }
    // The callee must NAME the candidate set. A TemplateId callee adds
    // explicit-argument filtering on top of the ranker, and a callable
    // object / expression callee is not a name at all.
    if (callee.kind != NodeKind::NameRef
        && callee.kind != NodeKind::QualifiedName) return;
    if (functions.empty()) return;
    // Exactly "every candidate the RANKER judged said no": a
    // wrong-arity call (nothing reached the ranker) keeps its existing
    // #294-family diagnostic, and an ambiguity (survivors exist, no
    // unique best) is `validate_ambiguous_calls`' verdict, not this
    // one.
    if (probe.arity_matches <= 0 || probe.viable != 0) return;
    if (probe.arg_types.size() != args.size()) return;

    // The PROOF. `pick_best` refusing every candidate is not on its own
    // a reason to reject a program: cpplet's ranker refuses plenty of
    // VALID calls it cannot model yet (a user-defined conversion at an
    // argument, a braced initializer, a `std::thread`-shaped variadic
    // template — the general verdict without this gate rejected 40 unit
    // tests, each a live ranker gap, listed in the report). So the
    // verdict speaks only where the refusal is INDEPENDENTLY provable:
    // every candidate the ranker judged must have a parameter position
    // that [dcl.init.ref] forbids binding — a plain `X&` to a class,
    // against an argument of a provably different type that cannot
    // convert. One candidate we cannot prove abandons the whole call.
    //
    // refbind S4 (#2273) — the proof is `candidate_provably_nonviable`:
    // the #1394 `X&` shape, every HARD `refbind::ref_binding` refusal
    // whose inputs are themselves proven, or too many arguments. A
    // candidate whose refusal is Unknown, unmodelled or dependent keeps
    // the whole call silent, as before.
    std::vector<std::pair<std::string, std::string>> proven;
    for (const Declaration* d : functions) {
        if (!d || d->kind != DeclKind::Function) return;
        // A template candidate's parameters are patterns, not types:
        // deduction, not [dcl.init.ref], decides them.
        if (d->is_template) return;
        std::string why;
        if (!candidate_provably_nonviable(*d, args, probe.arg_types, st,
                                          scope, why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }

    // No type, still dependent, or no canonical identity: silence.
    std::string arg_list;
    if (!verdict_arg_list(args, probe.arg_types, arg_list, st.target_info())) return;

    std::string msg = "no matching function for call to '"
                      + callee_spelling(callee) + "' with argument types ("
                      + arg_list + "); candidates: "
                      + verdict_candidate_list(proven);
    record_or_stamp_unviable(callee, callee, std::move(msg),
                             /*needs_use_proof=*/!g_ranker_proofs_only);
}

namespace {

// May a verdict be given at the call being resolved now? The guards
// `note_unviable_call` documents, shared by the two below.
bool verdict_allowed_here(const PickProbe& probe) {
    return unviable_verdict_wanted() && !probe.undecided && !probe.ambiguous
        && g_template_body_depth == 0 && g_requirement_depth == 0
        && g_verdict_mute_depth == 0;
}

}  // namespace

// The one function a candidate set names, counting the instances and
// specializations of a template as the template itself; null when it
// names two.
const Declaration* sole_function_named(
        const std::vector<const Declaration*>& functions) {
    const Declaration* sole = nullptr;
    for (const Declaration* d : functions) {
        if (!d || d->kind != DeclKind::Function) return nullptr;
        if (d->is_specialization && d->specialization_of) d = d->specialization_of;
        if (sole && sole != d) return nullptr;
        sole = d;
    }
    return sole;
}

// An instance or a specialisation of a function template that is in `set` too.
bool instance_beside_its_template(const Declaration* d,
                                  const std::vector<const Declaration*>& set) {
    return d->is_specialization && d->specialization_of
        && std::find(set.begin(), set.end(), d->specialization_of) != set.end();
}

// Every candidate the arity admits has associated constraints that are
// PROVEN not satisfied ([temp.constr.decl], [over.match.viable]/3).
bool every_candidate_constrained_out(const PickProbe& probe) {
    return !probe.undecided && !probe.ambiguous && probe.viable == 0
        && probe.constrained_out > 0
        && probe.constrained_out == probe.arity_matches;
}

// Candidate `d` takes the arguments but for its associated constraints, which
// evaluate to false, or its signature, which names no type for what they deduce
// ([temp.deduct.general]/8).
bool candidate_substitution_fails(SymbolTable& st, const Declaration* d,
                                 const std::vector<const Node*>& args, const Scope* scope,
                                 const Node* explicit_template_args) {
    if (!d || (!d->is_template && !d->associated_constraints())) return false;
    PickProbe probe;
    (void)pick_best({d}, args, st, scope, explicit_template_args, nullptr, &probe);
    return !probe.undecided && probe.viable == 0 && probe.arity_matches == 1
        && probe.substitution_fails == 1;
}

// #1518 — nothing was picked for that reason: `k(1)` for the sole
// `int k(T) requires false`. The arguments must be fully typed, so the
// deduction the constraints were asked about is the call's own.
bool note_constrained_out_call(Node& stamp_on, const std::string& name,
                               const std::vector<const Node*>& args,
                               const PickProbe& probe, SymbolTable& st) {
    if (!verdict_allowed_here(probe) || !every_candidate_constrained_out(probe)) {
        return false;
    }
    std::string arg_list;
    if (!verdict_arg_list(args, probe.arg_types, arg_list, st.target_info())) {
        return false;
    }
    record_or_stamp_unviable(stamp_on, stamp_on,
        "no matching function for call to '" + name
        + "': associated constraints are not satisfied",
        /*needs_use_proof=*/true);
    return true;
}

// #892 / #1388 / #2498 — the call names ONE function (a set of redeclarations
// and instances of one template is one), which the ranker either picked
// although an argument PROVABLY cannot initialise its parameter
// (`t<int>(x)` for `t(T&&)`: the parameter is `int&&`, not a forwarding
// reference; `get(&d)` through `H(B*)` from a `const D`), or refused at a
// call through an object, whose refusal had no verdict (`l(x)` for a
// closure taking `int&&`). `picked` is the picked function or null. With
// two functions in the set another one may be the right pick: silent.
void note_sole_candidate_unviable(Node& stamp_on, const std::string& name,
                                  const std::vector<const Node*>& args,
                                  const std::vector<const Declaration*>& functions,
                                  const Declaration* picked,
                                  const PickProbe& probe, SymbolTable& st,
                                  const Scope* scope) {
    if (!verdict_allowed_here(probe)) return;
    const Declaration* sole = sole_function_named(functions);
    if (!sole) return;
    const Declaration* judged = picked ? picked : sole;
    if (!judged || judged->is_template) return;
    std::string why;
    std::string arg_list;
    if (!candidate_provably_nonviable(*judged, args, probe.arg_types, st,
                                      scope, why, /*ranker_refused=*/!picked)
        || !verdict_arg_list(args, probe.arg_types, arg_list,
                             st.target_info())) {
        return;
    }
    record_or_stamp_unviable(stamp_on, stamp_on,
        "no matching function for call to '" + name
        + "' with argument types (" + arg_list + "); candidates: "
        + verdict_candidate_list({{candidate_spelling(*judged, st.target_info()),
                                   why}}),
        /*needs_use_proof=*/true);
}

// [over.call.object]/2 — the object a call goes through adds a surrogate
// candidate for each conversion of its class to a pointer or reference to
// function. True when it provably adds none that could take what its
// `operator()` refuses: a closure (its one conversion has the operator's
// own parameter types, [expr.prim.lambda.closure]/8), or a class with no
// conversion function.
bool object_converts_to_nothing(const std::vector<const Declaration*>& found,
                                SymbolTable& st, const Scope* scope) {
    for (const Declaration* d : found) {
        if (!d || d->kind != DeclKind::Variable) continue;
        const Node* t = d->synthesized_type ? d->synthesized_type.get()
            : d->ast_node && !d->ast_node->children.empty()
                ? d->ast_node->children[0].get() : nullptr;
        if (!t) return false;
        t = refbind::peel_ref_and_cv(t);
        if (!t) return false;
        const Declaration* cls = class_instance_for_type(
            *t, st, d->owning_scope ? d->owning_scope : scope,
            st.instance_registry());
        if (!cls || verdict_is_closure_class(cls)
            || class_has_no_conversion_function(*cls, 0, &st, st.instance_registry())) return cls != nullptr;
        // `struct Ov : F... { using F::operator()...; }` over closures.
        std::vector<Declaration*> operators;
        bool ambiguous = false;
        if (cls->introduced_scope && cls->introduced_scope->kind == ScopeKind::Class)
            class_own_member_set(cls->introduced_scope, "operator()", operators);
        if (operators.empty()) collect_class_base_members(cls, "operator()", operators, ambiguous);
        ConversionTarget pointer{*t, st, scope};
        pointer.function = true;
        pointer.called = &operators;
        return !ambiguous && !operators.empty()
            && class_has_no_conversion_function(*cls, 0, &st, st.instance_registry(), &pointer);
    }
    return false;
}

namespace {

// The name of the template parameter pack of `d` when it is the last template parameter and the
// function's one parameter pack, which names it, the last parameter; null otherwise.
const Node* trailing_pack_of_both(const Declaration& d) {
    const Node* const td = d.template_decl_node;
    const Node* const last = td && !td->children.empty() && td->children[0] && !td->children[0]->children.empty()
        ? td->children[0]->children.back().get() : nullptr;
    if (!last || last->kind != NodeKind::TemplateTypeParam || !last->is_pack || last->children.empty()
        || !last->children[0] || last->children[0]->kind != NodeKind::NameRef || !d.ast_node
        || (d.ast_node->kind != NodeKind::FuncDef && d.ast_node->kind != NodeKind::FuncDecl)
        || d.ast_node->children.size() < 3 || !d.ast_node->children[2]) return nullptr;
    const auto& params = d.ast_node->children[2]->children;
    const auto packs = std::count_if(params.begin(), params.end(), [](const NodePtr& p) { return p && p->is_pack; });
    return packs == 1 && params.back()->kind == NodeKind::ParamDecl && params.back()->is_pack
        ? last->children[0].get() : nullptr;
}

// The types of the first `arity` parameters of the function template `d` with the written template
// arguments put in, null where one is still dependent. Empty where they are not all read. What a `...`
// takes has no parameter: there are fewer types than arguments then.

}  // namespace

std::vector<NodePtr> explicit_template_parameters(const Declaration& d, const Node* tpl_args, std::size_t arity,
                                                  SymbolTable& st) {
    std::vector<NodePtr> out;
    if (!tpl_args || tpl_args->kind != NodeKind::TemplateArgList || is_ctor_decl(d) || !d.is_template
        || !d.template_decl_node || !d.ast_node || d.template_decl_node->children.empty()) {
        return out;
    }
    const Node* tps = d.template_decl_node->children[0].get();
    if (!tps || tps->kind != NodeKind::TemplateParamList || tps->children.empty()) return out;
    // `template <class... T> void f(const T&...)`: the pack is the last parameter of both lists.
    const Node* const pack = trailing_pack_of_both(d);
    const int fixed = param_count(d) - (pack ? 1 : 0);
    if (fixed >= 0 && decl_has_c_ellipsis(d)) arity = std::min(arity, static_cast<std::size_t>(fixed));
    if (pack ? fixed > static_cast<int>(arity)
             : verdict_has_pack_param(d) || fixed < static_cast<int>(arity)
                   || param_count_min(d) > static_cast<int>(arity)
                   || tps->children.size() < tpl_args->children.size()) return out;
    SubstitutionMap mapping;
    std::vector<const Node*> elements;   // of the pack, the ones that are given
    std::vector<NodePtr> values;
    bool valued = false;
    for (std::size_t i = 0; i < tpl_args->children.size(); ++i) {
        const Node* tp = tps->children[std::min(i, tps->children.size() - 1)].get();
        const Node* ta = tpl_args->children[i].get();
        const bool of_pack = pack && i + 1 >= tps->children.size();
        if (tp && ta && tp->kind == NodeKind::TemplateNonTypeParam && !tp->is_pack
            && ta->kind != NodeKind::PackExpansion) {
            // `Ar<T, N + 1>` for an `N` of 2, `Of<C>` for a `C` that is `Color::red`.
            if (tp->children.size() >= 2 && tp->children[0] && tp->children[1]
                && tp->children[1]->kind == NodeKind::NameRef && !tree_has_dependent_name_ref(*ta)) {
                mapping[tp->children[1]->text] = ta;
                valued = true;
            }
            continue;
        }
        if (!tp || !ta || tp->kind != NodeKind::TemplateTypeParam || tp->is_pack != of_pack
            || tp->children.empty() || !tp->children[0]
            || tp->children[0]->kind != NodeKind::NameRef
            || ta->kind == NodeKind::PackExpansion
            || ta->kind == NodeKind::DecltypeExpr
            || tree_has_dependent_name_ref(*ta)) {
            return out;
        }
        if (of_pack) elements.push_back(ta);
        else mapping[tp->children[0]->text] = ta;
    }
    // Each value has the type of its parameter: `97` is `'a'` for a `char C`.
    if (valued) stamp_nttp_arguments({tps}, mapping, values, st.target_info());
    for (const NodePtr& value : values)   // `&S::m` is a class argument as it is written, without the cast to its type.
        if (value->kind == NodeKind::NamedCast && value->children.size() == 2 && value->children[1]
            && value->children[1]->kind == NodeKind::UnaryOp)
            for (auto& [name, bound] : mapping)
                if (bound == value.get()) bound = value->children[1].get();
    for (std::size_t i = 0; i < arity; ++i) {
        const std::size_t element = i - std::min(i, static_cast<std::size_t>(fixed));
        const bool of_pack = pack && i >= static_cast<std::size_t>(fixed);
        const Node* pt = param_type_at(d, static_cast<int>(of_pack ? fixed : i));
        if (of_pack) {
            if (element < elements.size()) mapping[pack->text] = elements[element];
            else pt = nullptr;
        }
        SubstitutionResult sub;
        if (pt) sub = substitute(*pt, mapping, {}, st.target_info());
        out.push_back(pt && sub.ok && sub.tree && !tree_has_dependent_name_ref(*sub.tree) ? std::move(sub.tree)
                                                                                          : nullptr);
        if (valued && out.back()) semantics::fold_template_arg_constants(*out.back(), st);
        if (out.back()) name_member_templates(*out.back(), st);
        reduce_probe_type(out.back(), st, d.owning_scope);
    }
    return out;
}

namespace {

// Has `f<…>(…)` more template arguments, arguments of another kind, or more or fewer function
// arguments than the function template `d` takes?
bool explicit_arguments_misfit(const Declaration& d, const Node& tpl_args, std::size_t arity, const Scope* scope,
                               SymbolTable& st, std::string& why) {
    const Node* const td = d.template_decl_node;
    const Node* const params = td && !td->children.empty() ? td->children[0].get() : nullptr;
    if (!params || params->kind != NodeKind::TemplateParamList || params->children.empty()) return false;
    const InjectedName injected = injected_name_at(scope);
    for (std::size_t i = 0; i < tpl_args.children.size(); ++i) {
        const Node* const p = params->children[std::min(i, params->children.size() - 1)].get();
        if (!p || !tpl_args.children[i] || tpl_args.children[i]->kind == NodeKind::PackExpansion) return false;
        if (i >= params->children.size() && !p->is_pack) why = "takes fewer template arguments";
        else if (explicit_template_arg_fit(*p, *tpl_args.children[i], injected, st.target_info()) == ExplicitArgFit::Misfits)
            why = "template argument " + std::to_string(i + 1) + " is of another kind";
        if (!why.empty()) return true;
        if (p->is_pack && i + 1 < params->children.size()) return false;
    }
    if (verdict_has_pack_param(d) || param_count(d) < 0 || param_count_min(d) < 0) return false;
    const auto most = static_cast<std::size_t>(param_count(d)), least = static_cast<std::size_t>(param_count_min(d));
    if (arity >= least && (arity <= most || decl_has_c_ellipsis(d))) return false;
    why = "takes " + std::to_string(arity < least ? least : most) + " arguments, " + std::to_string(arity) + " given";
    return true;
}

}  // namespace

// #892 — is the sole candidate, a function TEMPLATE whose parameters
// the call names explicitly, PROVABLY unable to take `args`?
// `t<int>(x)` for `template<class T> int t(T&& a)`. Nothing is left to
// deduce ([temp.arg.explicit]/3), so the parameter types are the
// substituted ones (`int&&`, no forwarding reference: [temp.deduct.call]/3
// concerns a deduced P) and [dcl.init.ref] decides. A pack, an argument
// that is a pack expansion, a `decltype` or dependent, or a parameter
// list shorter or longer than the call's answers false.
bool explicit_template_provably_nonviable(
        const std::vector<const Declaration*>& functions, const Node* tpl_args,
        const std::vector<const Node*>& args,
        const std::vector<NodePtr>& arg_types, SymbolTable& st,
        const Scope* scope, std::string& why_out) {
    if (arg_types.size() != args.size() || !tpl_args || tpl_args->kind != NodeKind::TemplateArgList) return false;
    const auto refused = [&](const Declaration& d, std::string& why_not) {
        const std::vector<NodePtr> params = explicit_template_parameters(d, tpl_args, args.size(), st);
        for (std::size_t i = 0; i < params.size(); ++i) {
            std::string why;
            if (params[i] && arg_types[i] && args[i]
                && arg_provably_cannot_bind(*params[i], *arg_types[i], *args[i], d, st, scope, why)) {
                why_not = "argument " + std::to_string(i + 1) + ": " + why;
                return true;
            }
        }
        // `typename Bad<int>::type` that is read by nobody is reported as such.
        const std::function<bool(const Node&)> unread = [&](const Node& n) {
            return (n.kind == NodeKind::QualifiedName
                    && std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
                           return c && c->kind == NodeKind::TemplateId; }))
                || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && unread(*c); });
        };
        if (std::any_of(params.begin(), params.end(), [&](const NodePtr& p) { return p && unread(*p); })
            || !explicit_specialization_refused(d, tpl_args, args, arg_types, st, scope)) return false;
        why_not = "an argument does not convert to its parameter";
        return true;
    };
    if (const Declaration* const sole = sole_function_named(functions)) return refused(*sole, why_out);
    // Of several each template is refused; a function that is none is no candidate for `f<int>(x)`.
    std::vector<std::pair<std::string, std::string>> proven;
    std::vector<const Declaration*> judged;
    for (const Declaration* d : functions) {
        if (d && d->kind == DeclKind::Function && d->is_specialization && d->specialization_of) d = d->specialization_of;
        if (!d || d->kind != DeclKind::Function) return false;
        if (!d->is_template || std::find(judged.begin(), judged.end(), d) != judged.end()) continue;
        judged.push_back(d);
        std::string why;
        if (!explicit_arguments_misfit(*d, *tpl_args, args.size(), scope, st, why) && !refused(*d, why)) {
            if (!template_constraints_fail(*d, *tpl_args, st, d->owning_scope)) return false;
            why = "its associated constraints are not satisfied";
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    if (proven.empty()) return false;
    why_out = "candidates: " + verdict_candidate_list(proven);
    return true;
}

namespace {

// Does no conversion function of a class make what a scalar parameter, or a reference to a scalar or to an unrelated
// class, takes of an argument ([over.best.ics]/6)? An `explicit` one does not, nor one that needs a non-const object.
bool no_function_converts(const Declaration& d, const std::vector<const Node*>& args, SymbolTable& st, const Scope* scope) {
    for (std::size_t i = 0; scope && i < args.size(); ++i) {
        const Node* const p = args[i] ? param_type_at(d, static_cast<int>(i)) : nullptr;
        const bool scalar = p && names_scalar_type(p, st, d.owning_scope, /*enums=*/true);
        const Declaration* const to = p && !scalar && p->kind == NodeKind::ReferenceType
            ? class_decl_for_type(*peel_ref_cv(*p).core, st, d.owning_scope, st.instance_registry()) : nullptr;
        if (!p || tree_has_dependent_name_ref(*p) || (!scalar && !to)) continue;
        const NodePtr source = probed_operand_type(*args[i], st, scope, nullptr);
        const Declaration* const from = source
            ? class_decl_for_type(*peel_ref_cv(*source).core, st, scope, st.instance_registry()) : nullptr;
        if (!from || !from->ast_node || from->ast_node->kind != NodeKind::ClassDecl || from->is_template
            || verdict_is_closure_class(from) || class_has_unfolded_operator_member(from)
            || !context_is_unprivileged(*from, scope)
            || (to && (to == from || to->is_template || !context_is_unprivileged(*to, scope)
                       || concrete_base_relation(from, to, st) != BaseRelation::None))) continue;
        bool undecided = false;
        if (!can_construct_type(*p, {source.get()}, st, d.owning_scope, false, false, /*copy_init=*/true, &undecided)
            && !undecided) return true;
    }
    return false;
}

}  // namespace

// Is a call of a function `like`, but with the parameter types `params`, refused?
bool signature_refused(const Declaration& like, std::vector<NodePtr> params, const std::vector<const Node*>& args,
                       const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope) {
    Node function;
    function.kind = NodeKind::FuncDecl;
    function.start_loc = like.ast_node->start_loc;
    function.end_loc = like.ast_node->end_loc;
    auto result = std::make_unique<Node>();
    result->kind = NodeKind::BuiltinType;
    result->keyword_id = KeywordId::Void;
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = like.name;
    auto list = std::make_unique<Node>();
    list->kind = NodeKind::ParamList;
    for (NodePtr& p : params) {
        auto param = std::make_unique<Node>();
        param->kind = NodeKind::ParamDecl;
        param->children.push_back(std::move(p));
        list->children.push_back(std::move(param));
    }
    function.children.push_back(std::move(result));
    function.children.push_back(std::move(name));
    function.children.push_back(std::move(list));
    Declaration plain;
    plain.kind = DeclKind::Function;
    plain.name = like.name;
    plain.ast_node = &function;
    plain.owning_scope = like.owning_scope;
    plain.is_static_member = like.is_static_member;
    return candidate_refused_by_proof(st, &plain, args, arg_types, {&plain}, scope)
        || list_argument_refused(plain, args, st, scope) || uses_a_barred_conversion(plain, args, st, scope)
        || no_function_converts(plain, args, st, scope);
}

// Is the function that `d<tpl_args>` names refused as one written with those parameter types is?
bool explicit_specialization_refused(const Declaration& d, const Node* tpl_args,
                                     const std::vector<const Node*>& args,
                                     const std::vector<NodePtr>& arg_types, SymbolTable& st, const Scope* scope) {
    // `f<int, char>(1)` of `template <class A, class... P> void f(A, P...)`: a parameter for each type that is written.
    if (tpl_args && tpl_args->kind == NodeKind::TemplateArgList && trailing_pack_of_both(d)
        && std::none_of(tpl_args->children.begin(), tpl_args->children.end(), [](const NodePtr& a) {
               return !a || a->kind == NodeKind::PackExpansion || tree_has_dependent_name_ref(*a); })) {
        const auto heading = static_cast<int>(d.template_decl_node->children[0]->children.size());
        const int written = static_cast<int>(tpl_args->children.size()) - heading + 1;   // elements of the pack
        if (written > 0 && param_count(d) - 1 + written > static_cast<int>(args.size())) return true;
    }
    std::vector<NodePtr> params = explicit_template_parameters(d, tpl_args, args.size(), st);
    if (params.empty() || arg_types.size() != args.size() || params.size() > args.size()) return false;
    if (std::any_of(params.begin(), params.end(), [](const NodePtr& p) { return !p; })
        && std::all_of(arg_types.begin(), arg_types.end(), [](const NodePtr& t) { return t != nullptr; })
        && (no_deduction_takes(d, args, arg_types, st, scope, /*members=*/true, tpl_args)
            || (tpl_args->children.empty() && deduction_provably_fails(st, d, args, arg_types, scope, false)))) return true;
    for (std::size_t i = 0; i < params.size(); ++i) {   // One still deduced may take anything.
        if (!params[i] && !arg_types[i]) return false;
        if (!params[i]) params[i] = deep_copy(*arg_types[i]);
    }
    if (params.size() == args.size()) return signature_refused(d, std::move(params), args, arg_types, st, scope);
    std::vector<NodePtr> types;   // of the arguments that a `...` leaves to the parameters
    for (std::size_t i = 0; i < params.size(); ++i) types.push_back(arg_types[i] ? deep_copy(*arg_types[i]) : nullptr);
    const std::vector<const Node*> taken(args.begin(), args.begin() + static_cast<std::ptrdiff_t>(params.size()));
    return signature_refused(d, std::move(params), taken, types, st, scope);
}

// Of `f(T&&)` and `f(const T&)` in `f<int>(1)`: is the first no worse, as it binds an rvalue where
// the other binds an lvalue reference ([over.ics.rank]/3.2.3) or takes the same type?
bool explicit_specialization_no_worse(const Declaration& a, const Declaration& b, const Node* tpl_args,
                                      std::size_t arity, SymbolTable& st) {
    const std::vector<NodePtr> pa = explicit_template_parameters(a, tpl_args, arity, st);
    const std::vector<NodePtr> pb = explicit_template_parameters(b, tpl_args, arity, st);
    if (arity == 0 || pa.size() != arity || pb.size() != arity) return false;
    for (std::size_t i = 0; i < arity; ++i) {
        const Node* const x = pa[i] ? pa[i].get() : param_type_at(a, static_cast<int>(i));
        const Node* const y = pb[i] ? pb[i].get() : param_type_at(b, static_cast<int>(i));
        if (!x || !y || !pa[i] != !pb[i]) return false;
        if (same_canonical_type(*x, *y, st.target_info())) continue;
        if (x->kind != NodeKind::ReferenceType || y->kind != NodeKind::ReferenceType
            || x->punct_id != PunctuatorId::LogicalAnd || y->punct_id != PunctuatorId::Amp
            || !same_canonical_type(*refbind::peel_ref_and_cv(x), *refbind::peel_ref_and_cv(y), st.target_info()))
            return false;
    }
    return true;
}

// The verdict of the above at a call the ranker refused: without one the
// IR picked the instance by name.
void note_explicit_template_unviable(Node& stamp_on, const std::string& name,
                                     const std::vector<const Node*>& args,
                                     const std::vector<const Declaration*>& functions,
                                     const Node* tpl_args,
                                     const PickProbe& probe, SymbolTable& st,
                                     const Scope* scope) {
    std::string why;
    std::string arg_list;
    if (!verdict_allowed_here(probe) || probe.viable != 0
        || !explicit_template_provably_nonviable(functions, tpl_args, args,
                                                 probe.arg_types, st, scope, why)
        || !verdict_arg_list(args, probe.arg_types, arg_list, st.target_info())) {
        return;
    }
    record_or_stamp_unviable(stamp_on, stamp_on,
        "no matching function for call to '" + name + "' with argument types ("
        + arg_list + "): " + why,
        /*needs_use_proof=*/true);
}

namespace {

// The object of a member call, in words: "a const lvalue".
std::string verdict_object_spelling(const ObjectArg& object) {
    std::string s = object.is_const ? "a const" : "a non-const";
    if (object.is_volatile) s += " volatile";
    s += object.is_rvalue ? " rvalue object" : " lvalue object";
    return s;
}

}  // namespace

// refbind S4 (#2273) — the member-call twin of `note_unviable_call`:
// the receiver's cv and category are KNOWN (`object`), nothing was
// picked, the ranker refused every candidate, and each refusal is
// PROVEN — the implicit object parameter cannot bind the object
// (`object_param_rank`, #2043's proof) or one argument cannot bind its
// parameter (`candidate_provably_nonviable`). Before S4 this call stayed
// unpinned and the IR's `repick_method_by_score` chose among the same
// candidates by name, blind to category and cv.
void note_unviable_member_call(Node& method, std::string_view name,
                               const std::vector<const Declaration*>& fns,
                               const std::vector<const Node*>& args,
                               const PickProbe& probe,
                               const ObjectArg& object,
                               SymbolTable& st, const Scope* scope) {
    if (!unviable_verdict_wanted() || g_template_body_depth > 0
        || g_requirement_depth > 0 || g_verdict_mute_depth > 0) {
        return;
    }
    if (probe.undecided || probe.ambiguous || probe.viable != 0
        || probe.arity_matches <= 0 || fns.empty()) {
        return;
    }
    if (probe.arg_types.size() != args.size()) return;
    // #2906 B2 — an argument's refusal is the proof the operator path
    // reads too (`instance_member_proven_unviable`): S4's, a proven
    // lvalue of the class an rvalue-reference parameter refers to
    // ([over.ics.ref]/3, [dcl.init.ref]/5.4.4), or an unsatisfied
    // associated constraint ([over.match.viable]/3). Before it, `a.f(b)`
    // over `f(const W&) requires never<T>` and `f(W&&)` stayed unpinned
    // and the IR, whose class no longer holds the constrained-out
    // member, re-picked `f(W&&)` by name and bound it to the lvalue.
    std::vector<std::pair<std::string, std::string>> proven;
    bool binding_proof = false;
    for (const Declaration* d : fns) {
        if (!d || d->kind != DeclKind::Function || d->is_template) return;
        std::string why;
        bool by_constraint_only = false;
        if (object_param_rank(*d, object) == kRankIncompat) {
            why = "its implicit object parameter cannot bind "
                  + verdict_object_spelling(object);
        } else if (!instance_member_proven_unviable(*d, args, probe.arg_types,
                                                    st, scope, &why,
                                                    &by_constraint_only)) {
            return;
        }
        if (!by_constraint_only) binding_proof = true;
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    // An instance body whose candidates are refused by their constraints
    // ALONE stays unstamped: the IR's class holds none of them
    // (lower_collect drops a constrained-out member), so its by-name
    // re-pick finds nothing to bind and the call is already a
    // Placeholder, while a stamp would report a body that is lowered
    // only because an unfolded discarded `if constexpr` arm calls it
    // (the h2rv2-c corpus rows).
    if (!g_record_unviable && !binding_proof) return;
    std::string arg_list;
    if (!verdict_arg_list(args, probe.arg_types, arg_list, st.target_info())) return;
    record_or_stamp_unviable(method, method,
        "no matching member function for call to '"
        + std::string(name) + "' on " + verdict_object_spelling(object)
        + " with argument types (" + arg_list + "); candidates: "
        + verdict_candidate_list(proven),
        /*needs_use_proof=*/!g_ranker_proofs_only);
}

namespace {

// Is `d` a user-declared COPY assignment operator of `cls`
// ([class.copy.assign]/1: a non-template `operator=` with exactly one
// parameter of type `X`, `X&`, `const X&`, `volatile X&` or `const
// volatile X&`)? Declaring one suppresses BOTH implicit assignment
// operators: the copy one outright, the move one by /4.
bool is_user_copy_assignment(const Declaration& d, const Declaration& cls) {
    if (d.kind != DeclKind::Function || d.is_template) return false;
    if (param_count(d) != 1 || decl_has_c_ellipsis(d)) return false;
    const Node* p = param_type_at(d, 0);
    if (!p) return false;
    if (p->kind == NodeKind::ReferenceType) {
        if (p->punct_id != PunctuatorId::Amp || p->children.empty()) {
            return false;
        }
        p = p->children[0].get();
    }
    while (p && p->kind == NodeKind::QualifiedType && !p->children.empty()) {
        p = p->children[0].get();
    }
    if (!p || p->kind != NodeKind::NameRef) return false;
    return p->resolved_decl == &cls;
}

}  // namespace

// refbind S4 (#2273) — `x = y` on a class object whose `operator=`
// overloads ALL provably refuse. The candidate set is the class's own
// `operator=` declarations ([over.match.oper]/3.1; an assignment
// operator is never a non-member, and there is no built-in candidate
// for a class left operand, [over.built]/19), plus the implicitly-
// declared copy / move assignment operators unless the class declares a
// copy assignment operator itself (which suppresses both). Each written
// candidate is refused by its implicit object parameter (receiver cv /
// category known) or by `candidate_provably_nonviable` on the right
// operand; the implicit pair by the receiver's cv, or by a right operand
// that converts to the class in no way at all.
// Before S4 the null pick fell to the IR's `operator=` fallback, which
// ran one of the refused overloads by name.
void note_unviable_assignment(Node& op_node,
                              const std::vector<const Node*>& args,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (!unviable_verdict_wanted() || g_template_body_depth > 0
        || g_requirement_depth > 0 || g_verdict_mute_depth > 0) {
        return;
    }
    if (args.size() != 2 || !args[0] || !args[1]) return;
    if (tree_has_dependent_name_ref(*args[0])
        || tree_has_dependent_name_ref(*args[1])) {
        return;
    }
    NodePtr lhs_t = infer_operand_type(*args[0], st, scope, registry);
    if (!lhs_t || !verdict_type_is_written(lhs_t.get(), true)) return;
    const Declaration* cls = verdict_class_of(lhs_t.get());
    if (!cls || !cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return;
    }
    std::vector<Declaration*> own;
    class_own_member_set(cls->introduced_scope, "operator=", own);
    bool user_copy = false;
    std::vector<const Declaration*> fns;
    for (const Declaration* d : own) {
        if (!d || d->kind != DeclKind::Function || d->is_template) return;
        // A using-declared base `operator=` joins the set from another
        // class: not read.
        if (d->owning_scope != cls->introduced_scope) return;
        if (is_user_copy_assignment(*d, *cls)) user_copy = true;
        fns.push_back(d);
    }
    // The receiver, as far as it is PROVEN: its cv from its written type,
    // its category from the expression.
    bool object_known = false;
    ObjectArg object;
    {
        const unsigned cv = top_cv_quals(*lhs_t);
        object.is_const = (cv & kCvConst) != 0;
        object.is_volatile = (cv & kCvVolatile) != 0;
        const refbind::Category c =
            arg_category(*args[0], lhs_t.get(), st, scope);
        if (c == refbind::Category::LValue
            && lvalue_proven_for_verdict(*args[0], st, scope)) {
            object_known = true;
        } else if (c == refbind::Category::XValue
                   || c == refbind::Category::PRValue) {
            object.is_rvalue = true;
            object_known = true;
        }
    }
    const std::vector<const Node*> rhs{args[1]};
    std::vector<NodePtr> rhs_t;
    rhs_t.push_back(infer_operand_type(*args[1], st, scope, registry));
    if (!rhs_t[0]) return;
    std::vector<std::pair<std::string, std::string>> proven;
    for (const Declaration* d : fns) {
        std::string why;
        if (object_known && object_param_rank(*d, object) == kRankIncompat) {
            why = "its implicit object parameter cannot bind "
                  + verdict_object_spelling(object);
        } else if (!candidate_provably_nonviable(*d, rhs, rhs_t, st, scope,
                                                 why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    if (!user_copy) {
        // The implicitly-declared copy / move assignment operators are
        // candidates too ([class.copy.assign]/2-4 — the copy one, maybe
        // defined as deleted, whenever no copy assignment is declared).
        // Both are non-const, unqualified members taking `[const] X&` /
        // `X&&`: refused for a const / volatile object, or when the
        // right operand does not convert to `X` at all — not `X` or a
        // class derived from it, no conversion function out of its
        // class, no converting constructor of `X`.
        std::string why;
        if (object.is_const || object.is_volatile) {
            why = std::string("its implicit object parameter cannot bind a ")
                  + (object.is_const ? "const" : "volatile") + " object";
        } else {
            const Node* rt = rhs_t[0].get();
            if (!verdict_type_is_written(rt, true)) return;
            const Declaration* rc = verdict_class_of(rt);
            if (rc && (rc == cls || is_derived_from(rc, cls))) return;
            if (rc && !class_has_no_conversion_function(*rc, 0)) return;
            if (!class_has_no_converting_ctor(*cls)) return;
            const Node* e = args[1];
            while (e->kind == NodeKind::ParenExpr && !e->children.empty()
                   && e->children[0]) {
                e = e->children[0].get();
            }
            if (e->kind == NodeKind::InitList) return;
            why = "no implicit conversion from '" + spell_for_verdict(*rt, st.target_info())
                  + "' to '" + std::string(cls->name) + "'";
        }
        const std::string cn(cls->name);
        proven.emplace_back("operator=(const " + cn + "&) (implicit)", why);
        proven.emplace_back("operator=(" + cn + "&&) (implicit)", why);
    }
    if (proven.empty()) return;
    std::string arg_list;
    if (!verdict_arg_list(rhs, rhs_t, arg_list, st.target_info())) return;
    std::string message = "no viable 'operator=' for assignment to an object of type '"
        + spell_for_verdict(*lhs_t, st.target_info()) + "' from argument type (" + arg_list
        + "); candidates: " + verdict_candidate_list(proven);
    record_or_stamp_unviable(op_node, op_node, std::move(message),
                             /*needs_use_proof=*/true);
}

// refbind S4 (#2273) — an overloaded operator (`a + b`, `-a`, `a += b`)
// none of whose candidates is viable, every refusal PROVEN. The set of
// [over.match.oper]/3 is complete only where it can be read whole:
//   * the member candidates — the left operand's class's OWN `operator@`
//     set (a class with bases that declares none is not read);
//   * the non-member candidates — `functions`, the visible + ADL set
//     `resolve_operator` ranked;
//   * no built-in candidate ([over.built]): every class operand has no
//     conversion function, so no operand converts to anything a built-in
//     operator takes;
//   * no rewritten candidate: comparisons (`==` `!=` `<` `>` `<=` `>=`
//     `<=>`, [over.match.oper]/3.4) are not judged here, nor are the
//     operators whose built-in reading needs no conversion (`,`, unary
//     `&`), the postfix forms (their dummy `int`), and `=` `->` `[]`
//     `()` `&&` `||`.
void note_unviable_operator(Node& op_node,
                            const std::vector<const Node*>& args,
                            std::string_view name,
                            const std::vector<const Declaration*>& functions,
                            SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry) {
    if (!unviable_verdict_wanted() || g_template_body_depth > 0
        || g_requirement_depth > 0 || g_verdict_mute_depth > 0) {
        return;
    }
    if (op_node.kind != NodeKind::BinaryOp && op_node.kind != NodeKind::UnaryOp) {
        return;
    }
    static const char* const kNotJudged[] = {
        "operator==", "operator!=", "operator<", "operator>", "operator<=",
        "operator>=", "operator<=>", "operator,", "operator=", "operator->",
        "operator->*", "operator[]", "operator()", "operator&&",
        "operator||", "operator++", "operator--",
    };
    for (const char* n : kNotJudged) {
        if (name == n) return;
    }
    if (op_node.kind == NodeKind::UnaryOp && name == "operator&") return;
    if (args.empty() || args.size() > 2) return;
    std::vector<NodePtr> types;
    bool any_class = false;
    for (const Node* a : args) {
        if (!a || tree_has_dependent_name_ref(*a)) return;
        NodePtr t = infer_operand_type(*a, st, scope, registry);
        if (!t || !verdict_type_is_written(t.get(), true)) return;
        if (const Declaration* c = verdict_class_of(t.get())) {
            if (!class_has_no_conversion_function(*c, 0)) return;
            any_class = true;
        }
        types.push_back(std::move(t));
    }
    if (!any_class) return;
    std::vector<std::pair<std::string, std::string>> proven;
    // The member candidates of the left operand's class.
    if (const Declaration* lc = verdict_class_of(types[0].get())) {
        if (!lc->introduced_scope
            || lc->introduced_scope->kind != ScopeKind::Class) {
            return;
        }
        std::vector<Declaration*> own;
        class_own_member_set(lc->introduced_scope, name, own);
        if (own.empty() && !lc->bases.empty()) return;
        ObjectArg object;
        bool object_known = false;
        const unsigned cv = top_cv_quals(*types[0]);
        object.is_const = (cv & kCvConst) != 0;
        object.is_volatile = (cv & kCvVolatile) != 0;
        const refbind::Category c =
            arg_category(*args[0], types[0].get(), st, scope);
        if (c == refbind::Category::LValue
            && lvalue_proven_for_verdict(*args[0], st, scope)) {
            object_known = true;
        } else if (c == refbind::Category::XValue
                   || c == refbind::Category::PRValue) {
            object.is_rvalue = true;
            object_known = true;
        }
        const std::vector<const Node*> explicit_args(args.begin() + 1,
                                                     args.end());
        std::vector<NodePtr> explicit_types;
        for (std::size_t i = 1; i < types.size(); ++i) {
            explicit_types.push_back(deep_copy(*types[i]));
        }
        for (const Declaration* d : own) {
            if (!d || d->kind != DeclKind::Function || d->is_template
                || d->owning_scope != lc->introduced_scope) {
                return;
            }
            std::string why;
            if (object_known && object_param_rank(*d, object) == kRankIncompat) {
                why = "its implicit object parameter cannot bind "
                      + verdict_object_spelling(object);
            } else if (!candidate_provably_nonviable(*d, explicit_args,
                                                     explicit_types, st,
                                                     scope, why)) {
                return;
            }
            proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
        }
    }
    // The non-member candidates.
    for (const Declaration* d : functions) {
        if (!d || d->kind != DeclKind::Function || d->is_template) return;
        if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class) {
            return;   // a member reached through lookup: not read
        }
        std::string why;
        if (!candidate_provably_nonviable(*d, args, types, st, scope, why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    if (proven.empty()) return;
    std::string arg_list;
    if (!verdict_arg_list(args, types, arg_list, st.target_info())) return;
    std::string message = "no viable '" + std::string(name)
        + "' for operand types (" + arg_list + "); candidates: "
        + verdict_candidate_list(proven);
    record_or_stamp_unviable(op_node, op_node, std::move(message),
                             /*needs_use_proof=*/true);
}

}  // namespace overload_internal
