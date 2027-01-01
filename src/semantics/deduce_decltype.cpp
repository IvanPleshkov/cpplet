// Types of expressions and deduction: `decltype` (`infer_decltype_type`), whether its operand is dependent, and
// the type of an operand for overload resolution (`infer_operand_type`).
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"

namespace deduce_internal {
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
}  // namespace deduce_internal

// Is `s` in a template, or in a lambda with an `auto` parameter?
static bool written_in_template(const Scope* s) {
    for (; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
        if (s->kind == ScopeKind::TemplateParams
            || (s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr && semantics::is_generic_lambda(*s->ast_node))) return true;
    return false;
}

bool declared_in_template(const Declaration& d) {
    return !d.owning_scope || written_in_template(d.owning_scope);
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

namespace deduce_internal {
namespace {

// The variable that `[x]` or `[&]` holds, in the body of the lambda or in its closure class.
const Declaration* variable_captured_as(const Declaration& d) {
    const Node& held = *d.ast_node;
    const Scope* const in = d.owning_scope;
    const Scope* const around = !in ? nullptr
        : held.kind == NodeKind::Capture && held.children.size() == 1 ? in->parent
        : held.kind == NodeKind::VarDecl && held.children.size() == 2 && in->kind == ScopeKind::Class ? in->lambda_enclosing : nullptr;
    const Scope* const where = around ? scope_where_found(around, d.name, false) : nullptr;
    const auto* const found = where ? where->find_direct(d.name) : nullptr;
    return found && found->size() == 1 && found->front() != &d && found->front()->ast_node ? found->front() : nullptr;
}

bool operand_is_type_dependent(const Node& n, int depth = 0, const SymbolTable* st = nullptr,
                               const Scope* scope = nullptr, bool names_count = true);
bool variable_is_type_dependent(const Declaration& d, int depth, const SymbolTable* st);

// Does `n` name, in `scope`, something dependent by a name that is not bound yet? The aliases are asked before all names are
// bound, and the closure class of a lambda is bound before the template that the lambda is written in.
bool names_dependent_unbound(const Node& n, int depth, const SymbolTable* st, const Scope* scope) {
    if (!scope || depth >= 8) return false;
    if (n.kind == NodeKind::NameRef) {
        const Scope* const where = n.resolved_decl || n.is_dependent || n.text.empty() ? nullptr : scope_where_found(scope, n.text, false);
        const auto* const found = where ? where->find_direct(n.text) : nullptr;
        if (!found || found->empty()) return false;
        if (std::all_of(found->begin(), found->end(), [](const Declaration* d) { return d->is_dependent; })) return true;
        const Declaration& d = *found->front();
        return found->size() == 1 && d.kind == DeclKind::Variable && !d.is_template && d.ast_node
            && variable_is_type_dependent(d, depth + 1, st);
    }
    // Of `a.b` and `A::b` the first name is looked up here.
    const bool path = n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess;
    for (std::size_t i = 0; i < n.children.size() && !(path && i > 0); ++i)
        if (n.children[i] && names_dependent_unbound(*n.children[i], depth, st, scope)) return true;
    return false;
}

// The names that `n` declares, a lambda or a part of it.
void collect_declared_names(const Node& n, std::unordered_set<std::string_view>& out) {
    std::size_t at = 1;
    switch (n.kind) {
        case NodeKind::UsingAliasDecl: case NodeKind::ClassDecl: case NodeKind::EnumDecl: case NodeKind::TemplateTypeParam: at = 0; break;
        case NodeKind::TypedefDecl: at = n.children.empty() ? 0 : n.children.size() - 1; break;
        case NodeKind::VarDecl: case NodeKind::ParamDecl: case NodeKind::TemplateNonTypeParam: case NodeKind::FuncDef: case NodeKind::FuncDecl: break;
        default: at = n.children.size(); break;
    }
    if (at < n.children.size() && n.children[at] && n.children[at]->kind == NodeKind::NameRef) out.insert(n.children[at]->text);
    for (const auto& c : n.children)
        if (c) collect_declared_names(*c, out);
}

// A lambda in the operand that is asked about, around the place where the walk is. What it declares is the operand's own: the type of
// `with([](auto z) { using Q = decltype(z); return Q(z); })` depends on no `z` and no `Q`.
struct LambdaInOperand {
    const Node& lambda;
    const LambdaInOperand* const around;
    mutable std::unordered_set<std::string_view> names;
    bool declares(std::string_view name) const {
        if (names.empty()) collect_declared_names(lambda, names);
        return names.count(name) != 0;
    }
};
thread_local const LambdaInOperand* t_lambda_in_operand = nullptr;

bool declared_in_lambda_of_operand(const Declaration& d) {
    for (const LambdaInOperand* l = t_lambda_in_operand; l; l = l->around)
        for (const Scope* s = d.owning_scope; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
            if (s->ast_node.get() == &l->lambda) return true;
    return false;
}
bool named_in_lambda_of_operand(const Node& name) {
    if (name.resolved_decl) return declared_in_lambda_of_operand(*name.resolved_decl);
    for (const LambdaInOperand* l = t_lambda_in_operand; l; l = l->around)
        if (l->declares(name.text)) return true;
    return false;
}

// Is `lambda` written outside every template? `decltype([](auto x) { using T = decltype(x); return T(x); })` is one type there,
// although `x` and `T` have none ([temp.dep.type]). `n` is a part of it with names that know where they are declared: the operand
// may be a copy, so the lambda is known by its place in the program.
bool lambda_outside_templates(const Node& lambda, const Node& n, const SymbolTable* st) {
    const auto around = [](const Scope& s) { return s.lambda_enclosing ? s.lambda_enclosing : s.lambda_site ? s.lambda_site : s.parent; };
    const Scope* const own = st && &n == &lambda ? st->scope_for(&lambda) : nullptr;
    if (own) return !written_in_template(around(*own));
    if (n.kind == NodeKind::NameRef && n.resolved_decl)
        for (const Scope* s = n.resolved_decl->owning_scope; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
            const bool body = s->ast_node && s->ast_node->kind == NodeKind::LambdaExpr && lambda.tu_order && s->ast_node->tu_order == lambda.tu_order;
            const bool closure = s->kind == ScopeKind::Class && s->owning_decl && !lambda.text.empty() && s->owning_decl->name == lambda.text;
            if (body || closure) return !written_in_template(around(*s));
        }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && lambda_outside_templates(lambda, *c, st); });
}

// Is the type of the variable `d` a dependent one?
bool variable_is_type_dependent(const Declaration& d, int depth, const SymbolTable* st) {
    const Node& an = *d.ast_node;
    // A parameter whose type is substituted already (constraint.cpp `parameter_scope_of_atom`).
    if (an.kind == NodeKind::ParamDecl && d.synthesized_type && !c6f4b_any_dependent(*d.synthesized_type)) return false;
    // (The declaration itself is a part of the operand, and the walk sees it. A copy that a lambda holds is asked about below.)
    if (t_lambda_in_operand && an.kind != NodeKind::Capture && d.owning_scope && d.owning_scope->kind != ScopeKind::Class
        && declared_in_lambda_of_operand(d)) return false;
    // `auto x` of a generic lambda, in the expression that is written in the program.
    if (an.kind == NodeKind::ParamDecl && !an.children.empty() && an.children[0] && type_contains_auto_anchor(*an.children[0])) return true;
    if ((an.kind == NodeKind::VarDecl || an.kind == NodeKind::ParamDecl || an.kind == NodeKind::FieldDecl)
        && !an.children.empty() && an.children[0]
        && (c6f4b_any_dependent(*an.children[0]) || names_enclosing_class_template(*an.children[0], d.owning_scope))) {
        return true;
    }
    if (depth >= 8 || !declared_in_template(d)) return false;
    if (an.kind != NodeKind::Capture && !an.children.empty() && an.children[0]
        && names_dependent_unbound(*an.children[0], depth, st, d.owning_scope)) return true;
    if (const Declaration* const outer = variable_captured_as(d)) return variable_is_type_dependent(*outer, depth + 1, st);
    if (an.kind == NodeKind::Capture)
        return an.children.size() > 1 && an.children[1]
            && operand_is_type_dependent(*an.children[1], depth + 1, st, d.owning_scope ? d.owning_scope->parent : nullptr);
    // A structured binding ([dcl.struct.bind]) is declared the same
    // way — `auto& [c, n] = t;` — its slot and initializer at the
    // VarDecl's indices. A variable outside every template has a type
    // that depends on nothing, whatever names the initializer declares
    // itself: `auto f = []<class A>(A) {};`.
    return (an.kind == NodeKind::VarDecl || an.kind == NodeKind::StructuredBindingDecl)
        && an.children.size() >= 3 && an.children[0] && an.children[2]
        // (`auto l = [](T) {};` is declared with the closure of the template, which has no parameter that is known.)
        && (type_contains_auto_anchor(*an.children[0]) || an.children[2]->kind == NodeKind::LambdaExpr)
        && operand_is_type_dependent(*an.children[2], depth + 1, st, d.owning_scope);
}

// `st` / `scope` (#2729): the symbol table and the scope `n` was
// written in, for `names_value_dependent_only_nttp`; null keeps every
// dependent name type-dependent.
// `names_count` false: only the VARIABLE arms below decide — the
// question `substitute` asks of a pattern operand (a dependent name is
// replaced by substitution; a variable's pin is the pattern's until the
// instance is re-marked).
bool operand_is_type_dependent(const Node& n, int depth, const SymbolTable* st, const Scope* scope, bool names_count) {
    if (n.kind == NodeKind::LambdaExpr && semantics::is_generic_lambda(n) && lambda_outside_templates(n, n, st)) return false;
    if (names_count && n.is_dependent
        && !names_value_dependent_only_nttp(n, st, scope)
        // A `decltype` in a lambda of the operand has its mark from a name in it, which is asked about by itself.
        && !(t_lambda_in_operand && (n.kind == NodeKind::DecltypeExpr || (n.kind == NodeKind::NameRef && named_in_lambda_of_operand(n))))) {
        return true;
    }
    // The declared type of a variable template is over the template's own
    // parameters: `vt<args>` is type-dependent when `args` is.
    if (n.kind == NodeKind::NameRef && n.resolved_decl
        && n.resolved_decl->is_template
        && n.resolved_decl->kind == DeclKind::Variable) {
        return false;
    }
    if (n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->ast_node
        && variable_is_type_dependent(*n.resolved_decl, depth, st)) return true;
    if (n.kind == NodeKind::NameRef) return names_dependent_unbound(n, depth, st, scope);
    if (n.kind == NodeKind::LambdaExpr) {
        const LambdaInOperand lambda{n, t_lambda_in_operand, {}};
        t_lambda_in_operand = &lambda;
        const bool dependent = std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && operand_is_type_dependent(*c, depth, st, scope, names_count); });
        t_lambda_in_operand = lambda.around;
        return dependent;
    }
    if (n.kind == NodeKind::DecltypeExpr && n.decltype_definition_scope) scope = n.decltype_definition_scope;
    const bool path = n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* const c = n.children[i].get();
        // The `t` of `h.t` and of `A::t` is no name to look up here.
        if (!c || (path && i > 0 && c->kind == NodeKind::NameRef && !c->resolved_decl && !c->is_dependent)) continue;
        if (operand_is_type_dependent(*c, depth, st, scope, names_count)) return true;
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
}  // namespace deduce_internal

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
bool expr_is_dependent_in_pattern(const Node& n, const Scope* scope) {
    return operand_is_type_dependent(n, 0, nullptr, scope);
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
    // The closure of `[](T) {}` in the template: each instance has its own, with another `operator()`.
    const Node* object = ast_helpers::peel_cv(answer);
    if (object && object->kind == NodeKind::ReferenceType && !object->children.empty()) object = ast_helpers::peel_cv(object->children[0].get());
    if (object && object->kind == NodeKind::NameRef && object->text.substr(0, 8) == "__lambda"
        && operand_is_type_dependent(decltype_expr)) return true;
    return (names_unlooked_member(*answer) || spells_decltype(*answer)
            || spells_alias_template_id(*answer))
        && typed_through_unpinned_call(decltype_expr, 0);
}

// #2868 — see deduce.h.
bool decltype_type_in_progress(const Node& decltype_expr) {
    for (const DecltypeInProgress* f = t_decltype_in_progress; f;
         f = f->outer) {
        if (f->node == &decltype_expr) return true;
    }
    return false;
}

namespace deduce_internal {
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
// `f(std::declval<X>())`, copied out of the class or the namespace that declares `f`: the scope where it was written, of
// the instance when that is a class template. Null when it names a variable, or an `f` that is no function to call there.
const Scope* scope_of_unqualified_call(const Node& call, SymbolTable& st, const Scope* at) {
    const Node* callee = at && !call.children.empty() ? call.children[0].get() : nullptr;
    if (callee && callee->kind == NodeKind::TemplateId && !callee->children.empty()) callee = callee->children[0].get();
    if (!callee || callee->kind != NodeKind::NameRef || callee->is_dependent) return nullptr;
    at = scope_in_instance(at, current_substitution_scope());
    while (at && at->kind == ScopeKind::TemplateParams) at = at->parent;
    if (!at || scope_inside_template(at)) return nullptr;
    for (std::size_t i = 1; i < call.children.size(); ++i)
        if (call.children[i] && !names_the_same_everywhere(*call.children[i], st, at)) return nullptr;
    LookupRequest name;
    name.path.push_back(callee->text);
    name.from_scope = const_cast<Scope*>(at);
    name.kind = LookupKind::Ordinary;
    const LookupResult found = lookup(st, name);
    return found.found_any() && std::all_of(found.candidates.begin(), found.candidates.end(), [](const Declaration* d) {
               return d && d->kind == DeclKind::Function
                   && (d->is_static_member || !d->owning_scope || d->owning_scope->kind != ScopeKind::Class);
           }) ? at : nullptr;
}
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
}  // namespace deduce_internal

DecltypeAnswersKept::DecltypeAnswersKept() {
    if (t_decltype_answers.users++ == 0) ++t_decltype_answers.question;
}
bool decltype_answer_being_reduced() { return t_reducing_answer != 0; }
unsigned long DecltypeAnswersKept::question() { return t_decltype_answers.users ? t_decltype_answers.question : 0; }
DecltypeAnswersKept::~DecltypeAnswersKept() {
    if (--t_decltype_answers.users == 0) t_decltype_answers.known.clear();
}

NodePtr infer_decltype_type(const Node& decltype_expr, SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry) {
    if (decltype_expr.kind != NodeKind::DecltypeExpr) return nullptr;
    if (!st.functions_of_objects.empty() && decltype_expr.children.size() == 1 && decltype_expr.children[0]
        && decltype_expr.children[0]->kind == NodeKind::MemberAccess) {
        if (NodePtr f = static_function_of_object(*decltype_expr.children[0], st, scope, false)) {
            const NodePtr named = deep_copy(decltype_expr);
            named->children[0] = std::move(f);
            return infer_decltype_type(*named, st, scope, registry);
        }
    }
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

namespace deduce_internal {
namespace {

// Is `a` the specifier `b`, copied to another place?
bool is_copy_of(const Node& a, const Node& b) {
    if (a.tu_index != b.tu_index || a.start_loc.line != b.start_loc.line || a.start_loc.column != b.start_loc.column) return false;
    std::string x, y;
    append_node_shape(a, x);
    append_node_shape(b, y);
    return x == y;
}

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
    // The class template's scope reads it. `decltype(views::all(declval<R>()))` of an alias template of
    // `std::ranges` is read where it is written: the scope that asks may not see `views`.
    if (!ty && inner->kind == NodeKind::CallExpr) {
        const Scope* at = scope ? nullptr : scope_of_static_member_call(*inner);
        const bool of_member = at != nullptr;
        if (!at && calls_function_of_namespace(*inner, st, decltype_expr.decltype_definition_scope))
            at = decltype_expr.decltype_definition_scope;
        if (!at && !scope) at = scope_of_unqualified_call(*inner, st, decltype_expr.decltype_definition_scope);
        if (at) {
            UnevaluatedOperandScope there(at);
            ty = infer_type(*inner, st, at, registry ? registry : st.instance_registry());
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
        if ((*core)->kind == NodeKind::DecltypeExpr) {
            // `decltype(U<char>().h()) U<char>::h()`: the function has this type.
            if (is_copy_of(**core, decltype_expr)) {
                note_cut_evaluation();
                return nullptr;
            }
            if (NodePtr denoted = infer_decltype_type(**core, st, scope, registry))
                *core = std::move(denoted);
        }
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
    // `{ p } -> C;` with `requires(T&& p)`: no pin says that `p` is a variable, an lvalue whatever its declared type.
    if (entity && !inner->resolved_decl && inner != &operand && inner->kind == NodeKind::NameRef
        && entity->kind == DeclKind::Variable && ty->kind == NodeKind::ReferenceType) ty->punct_id = PunctuatorId::Amp;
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

// time7 — see `OperandTypeMemoScope` in deduce.h.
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

}  // namespace

bool operand_type_memo_verify() {
    static const bool v = [] {
        const char* e = std::getenv("CPPLET_INFER_MEMO_VERIFY");
        return e && *e == '1';
    }();
    return v;
}

namespace {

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

}  // namespace

bool same_inferred_type(const Node* a, const Node* b) {
    if (!a || !b) return a == b;
    std::ostringstream sa, sb;
    print_ast(*a, sa);
    print_ast(*b, sb);
    return sa.str() == sb.str() && same_inferred_tree(*a, *b);
}

}  // namespace deduce_internal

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

namespace deduce_internal {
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

}  // namespace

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

namespace {

NodePtr infer_operand_type_core(const Node& expr,
                                SymbolTable& st,
                                const Scope* scope,
                                const InstanceRegistry* registry);

}  // namespace
}  // namespace deduce_internal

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

namespace deduce_internal {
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
        overload_internal::name_decltypes(t, st, scope);   // `bare<decltype(c)>&`: `c` is found from here only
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
}  // namespace deduce_internal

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
