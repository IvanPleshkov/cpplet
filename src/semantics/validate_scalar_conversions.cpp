#include "semantics/validate_scalar_conversions.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/builtin_kinds.h"
#include "semantics/canonical_name.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/overload_internal.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_member_access.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using ast_helpers::child_at;
using ast_helpers::peel_cv;

class ScalarConversions {
public:
    ScalarConversions(SymbolTable& st, Diagnostics& diag) : st_(st), diag_(diag) {}

    // `returned`: what the function around `n` returns, null where that is not written.
    void read(const Node& n, const Scope* s, const Node* returned) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::DecltypeExpr) return;
        // The body of a lambda is read where it is written; the class may be one of an instance.
        if (n.kind == NodeKind::ClassDecl && is_closure_class_decl(n)) return;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        switch (n.kind) {
        case NodeKind::VarDecl: case NodeKind::ParamDecl:
            members_can_be_formed(n, s);
            // A declaration that is not written: a range-based `for` declares `auto&& __range_N`, whose type is `V&`
            // though the range is an rvalue, and `auto [x, y] = p;` an `x` like it.
            if (n.is_tuple_like_binding || is_made_up(child_at(n, 1))) break;
            if (const Scope* const cls = class_around(n, s)) {   // `T S::m = x;`
                initialise(child_at(n, 0), child_at(n, 2), cls, /*copy=*/true, /*cast=*/false, s);
                if (child_at(n, 0)) read(*child_at(n, 0), s, returned);
                if (child_at(n, 2)) read(*child_at(n, 2), cls, returned);
                return;
            }
            // (`template <> T n::S<int>::m = x;`: the class is not looked up.)
            if (const Node* const name = child_at(n, 1); name && name->kind == NodeKind::QualifiedName
                && std::any_of(name->children.begin(), name->children.end(),
                               [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; })) break;
            initialise(child_at(n, 0), child_at(n, 2), s, /*copy=*/true);
            break;
        // `L* p` with `using L = int&;`
        case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::ArrayType:
        case NodeKind::MemberPointerType: case NodeKind::FunctionType:
            if (overload_internal::compound_type_cannot_be_formed(n, st_, s))
                error(n, "the type " + spelling(n) + " cannot be formed");
            break;
        case NodeKind::NewExpr: {
            const std::size_t at = n.is_pack ? 1 : 0;   // behind the arguments of a placement
            const Node* const type = child_at(n, at);
            if (type && n.children.size() == at + 2) initialise(type, child_at(n, at + 1), s, /*copy=*/false);
            if (type && type->kind == NodeKind::ArrayType) index(child_at(*type, 1), s);
            break;
        }
        case NodeKind::SubscriptExpr:
            // `a[i]` and `i[a]`; an operator of a class takes what it declares.
            if (n.children.size() == 2 && !n.resolved_decl) {
                if (is_array_or_pointer(child_at(n, 0), s)) index(child_at(n, 1), s);
                else if (is_array_or_pointer(child_at(n, 1), s)) index(child_at(n, 0), s);
            }
            break;
        case NodeKind::IfStmt: case NodeKind::WhileStmt: case NodeKind::TernaryExpr:
            condition(child_at(n, 0), s);
            break;
        case NodeKind::CallExpr:
            if (n.children.size() != 2) break;
            object_of_a_cast(n, s);
            initialise(child_at(n, 0), child_at(n, 1), s, /*copy=*/false, /*cast=*/true);
            arguments(n, s);
            break;
        case NodeKind::NamedCast:
            if (n.keyword_id != KeywordId::StaticCast) break;
            initialise(child_at(n, 0), child_at(n, 1), s, /*copy=*/false, /*cast=*/true);
            if (child_at(n, 1) && !diag_.has_error_at(location(*child_at(n, 1)))) cast(n, s);
            break;
        case NodeKind::CastExpr:
            object_of_a_cast(n, s);
            initialise(child_at(n, 0), child_at(n, 1), s, /*copy=*/false, /*cast=*/true);
            break;
        case NodeKind::BinaryOp:
            // (`__frame->self = this` in a coroutine is not written.)
            if (n.punct_id == PunctuatorId::Assign && !n.resolved_decl && !is_made_up(child_at(n, 0)))
                if (const NodePtr to = child_at(n, 0) ? probed_operand_type(*child_at(n, 0), st_, s) : nullptr)
                    if (const Node* const type = peel_type_alias_chain(peel_cv(unwrap(*to)), st_, s, st_.instance_registry()))
                        // (`using R = S&; R r = x; r = y;` binds nothing.)
                        initialise(type->kind == NodeKind::ReferenceType ? unwrap(*type) : unwrap(*to), child_at(n, 1), s, /*copy=*/true);
            break;
        case NodeKind::MemInit:
            if (const Node* const member = child_at(n, 0); member && member->resolved_decl
                && member->resolved_decl->kind == DeclKind::Variable && member->resolved_decl->ast_node
                && member->resolved_decl->ast_node->kind == NodeKind::VarDecl)
                initialise(child_at(*member->resolved_decl->ast_node, 0), child_at(n, 1), s, /*copy=*/false);
            break;
        case NodeKind::ReturnStmt:
            if (returned) initialise(returned, child_at(n, 0), s, /*copy=*/true, /*cast=*/false, nullptr, /*moves=*/true);
            break;
        case NodeKind::FuncDef:
            returned = child_at(n, 0);
            break;
        case NodeKind::LambdaExpr:
            returned = n.children.size() >= 2 ? n.children[n.children.size() - 2].get() : nullptr;
            break;
        case NodeKind::CtorDef: case NodeKind::DtorDef:
            returned = nullptr;
            break;
        default:
            break;
        }
        for (const NodePtr& c : n.children)
            if (c) read(*c, s, returned);
    }

    std::string no_binding(const Node& var, const Scope* s) {
        const Node* const type = child_at(var, 0);
        const Node* from = child_at(var, 2);
        const Scope* const cls = class_around(var, s);
        return type && from && is_reference(type, s) ? no_binding(*type, from, cls ? cls : s, /*copy=*/true, s, false)
                                                     : std::string{};
    }

private:
    SymbolTable& st_;
    Diagnostics& diag_;
    std::unordered_set<const Declaration*> formed_;   // classes whose members were read

    // The scope of `S` for `T S::m = x;`, which its initializer is in ([class.static.data]/3); null for another variable.
    const Scope* class_around(const Node& var, const Scope* s) const {
        const Node* const name = child_at(var, 1);
        if (!name || name->kind != NodeKind::QualifiedName || name->children.size() < 2) return nullptr;
        LookupRequest member;
        member.from_scope = const_cast<Scope*>(s);
        member.global_qualified = name->is_global_qualified;
        member.tu = name->tu_index;
        for (const NodePtr& part : name->children) {
            const Node* const id = part && part->kind == NodeKind::TemplateId ? child_at(*part, 0) : part.get();
            if (!id || id->kind != NodeKind::NameRef || (id != part.get() && name->children.size() > 2)) return nullptr;
            member.path.push_back(id->text);
        }
        const Declaration* cls = nullptr;
        if (name->children[0]->kind == NodeKind::TemplateId) {   // `template <> int S<int>::m = 1;`
            cls = class_decl_for_type(*name->children[0], st_, s, st_.instance_registry());
        } else if (const LookupResult found = lookup(st_, member); found.candidates.size() == 1 && found.candidates[0]) {
            const Scope* const owner = found.candidates[0]->owning_scope;
            if (owner && owner->kind == ScopeKind::Class) return owner;
        }
        return cls ? overload_internal::probe_class_body_scope(*cls) : nullptr;
    }

    // `Box<int&> b;` with a member `T* p;`
    void members_can_be_formed(const Node& var, const Scope* s) {
        const Node* const type = child_at(var, 0) ? scalar_type(*child_at(var, 0), s) : nullptr;
        const Declaration* const cls = type && type->kind == NodeKind::TemplateId
            ? class_instance_for_type(*type, st_, s, st_.instance_registry()) : nullptr;
        if (!cls || cls->is_template || !cls->ast_node || !formed_.insert(cls).second) return;
        for (const NodePtr& body : cls->ast_node->children) {
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const NodePtr& m : body->children) {
                const Node* const t = m && m->kind == NodeKind::VarDecl ? child_at(*m, 0) : nullptr;
                const Node* const part = t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType)
                    ? child_at(*t, 0) : nullptr;
                if (part && part->kind == NodeKind::ReferenceType)
                    error(var, "the type " + spelling(*t) + " of a member of '" + std::string(cls->name) + "' cannot be formed");
            }
        }
    }

    // An object of a class as an index or as a bound converts to an integer, and as a condition to `bool`.
    void index(const Node* e, const Scope* s) {
        if (e) initialise(semantics::int_kind_type_node(st_.target_info().ptrdiff_type, *e).get(), e, s, /*copy=*/true,
                          /*cast=*/true);
    }

    void condition(const Node* e, const Scope* s) {
        if (!e || e->kind == NodeKind::VarDecl || e->kind == NodeKind::DeclModifierList) return;   // `if (int n = f())`
        initialise(semantics::int_kind_type_node(target::IntKind::Bool, *e).get(), e, s, /*copy=*/false, /*cast=*/true);
    }

    // `static_cast<B&>(a)` of an unrelated `A`, `static_cast<int A::*>(p)` through a virtual base.
    void cast(const Node& n, const Scope* s) {
        bool waits = false;
        if (n.children.size() != 2 || !n.children[0] || !n.children[1] || type_awaits_arguments(*n.children[0], st_, s)
            || !operands_provably_refused(n, st_, s, nullptr, nullptr, waits) || waits) return;
        const NodePtr of = probed_operand_type(*n.children[1], st_, s);
        error(n, "no static_cast from " + (of ? spelling(*unwrap(*of)) : "this operand") + " to " + spelling(*n.children[0]));
    }

    bool is_array_or_pointer(const Node* e, const Scope* s) const {
        const NodePtr type = e ? probed_operand_type(*e, st_, s) : nullptr;
        const Node* const bare = type ? unwrap(*type) : nullptr;
        return bare && (bare->kind == NodeKind::ArrayType || bare->kind == NodeKind::PointerType);
    }

    // The parameters of the function that a call was resolved to.
    void arguments(const Node& call, const Scope* s) {
        const Declaration* const f = call.resolved_decl;
        const Node* const args = child_at(call, 1);
        if (!f || f->kind != DeclKind::Function || f->is_template || !f->ast_node || !args
            || args->kind != NodeKind::ArgList || ast_helpers::has_explicit_object_parameter(*f->ast_node)) return;
        const Node* params = nullptr;
        for (const NodePtr& c : f->ast_node->children)
            if (c && c->kind == NodeKind::ParamList) params = c.get();
        const Scope* const written_in = f->introduced_scope ? f->introduced_scope : f->owning_scope;
        for (std::size_t i = 0; params && i < params->children.size() && i < args->children.size(); ++i) {
            const Node* const p = params->children[i].get();
            const Node* const a = args->children[i].get();
            if (!p || !a || p->kind != NodeKind::ParamDecl || p->is_pack || a->is_pack
                || a->kind == NodeKind::PackExpansion) return;
            initialise(child_at(*p, 0), a, s, /*copy=*/true, /*cast=*/false, written_in);
        }
    }

    bool is_scalar(const Node* type, const Scope* s) const {
        for (int hops = 0; type && hops < 16; ++hops) {
            type = peel_cv(type);
            if (!type || type->kind == NodeKind::ReferenceType || tree_has_dependent_name_ref(*type)) return false;
            if (type->kind == NodeKind::PointerType || type->kind == NodeKind::MemberPointerType) return true;
            if (enumeration(*type, s)) return true;
            if (type->kind == NodeKind::BuiltinType)
                return type->keyword_id != KeywordId::Void && type->keyword_id != KeywordId::Auto;
            const Node* const named = peel_type_alias_chain(type, st_, s, st_.instance_registry());
            if (named == type) return false;
            type = named;
        }
        return false;
    }

    // `written_in`: where `type` is written, null for `s`. `moves`: `return x;` takes an object with a name
    // as an rvalue ([expr.prim.id.unqual]/4).
    void initialise(const Node* type, const Node* from, const Scope* s, bool copy, bool cast = false,
                    const Scope* written_in = nullptr, bool moves = false) {
        if (type && from && !cast && is_reference(type, written_in ? written_in : s)) {
            if (std::string why = no_binding(*type, from, s, copy, written_in ? written_in : s, moves); !why.empty())
                error(*from, why);
            return;
        }
        if (type && from && !cast) make_object(*type, from, s, copy, written_in ? written_in : s, moves);
        if (!type || !from || !is_scalar(type, written_in ? written_in : s)
            || type_awaits_arguments(*type, st_, written_in ? written_in : s)) return;
        // `long n(m);`, `long n{m};`, `new long(m)`
        bool braced = false;
        while (from->kind == NodeKind::ArgList || from->kind == NodeKind::InitList
               || from->kind == NodeKind::ParenExpr || from->kind == NodeKind::ParenGroup) {
            if (from->children.size() != 1 || !from->children[0]) return;
            braced = braced || from->kind == NodeKind::InitList;
            from = from->children[0].get();
            copy = false;
        }
        const Node* const bare_type = peel_cv(type);
        if (from->kind == NodeKind::StringLit && from->ud_suffix.empty() && !cast
            && bare_type->kind == NodeKind::BuiltinType && bare_type->keyword_id != KeywordId::Bool)
            return report(*from, "a string literal", *type);
        const NodePtr of = probed_operand_type(*from, st_, s);
        const Node* const bare = of ? unwrap(*of) : nullptr;
        if (!bare || tree_has_dependent_name_ref(*bare) || type_awaits_arguments(*bare, st_, s)) return;
        const Declaration* const cls = class_instance_for_type(*bare, st_, s, st_.instance_registry());
        const bool object = cls && cls->ast_node && cls->ast_node->kind != NodeKind::EnumDecl;
        // A closure's conversion to a pointer to a function is no declared member.
        if (object && !cast && is_closure_class_decl(*cls->ast_node)) {
            if ((from->kind == NodeKind::LambdaExpr || from->kind == NodeKind::NameRef)
                && no_closure_converts_to(*type, written_in ? written_in : s)) report(*from, "a closure object", *type);
            return;
        }
        if (object && (cls->kind != DeclKind::Type || cls->is_template || cls->template_decl_node
                       || cls->ast_node->kind != NodeKind::ClassDecl || is_closure_class_decl(*cls->ast_node))) return;
        if (!object) {
            // `(int)x` can do more than initialise; `bool b(nullptr);` is direct-initialization.
            if (cast || (!copy && bare_type->kind == NodeKind::BuiltinType
                         && bare_type->keyword_id == KeywordId::Bool)) return;
            if (!is_read(*bare, s) || converts_unread(*bare, *type, *from, s, written_in ? written_in : s)) return;
            // `E e{1};` names a value of an enumeration with a fixed underlying type ([dcl.init.list]/3.8).
            if (braced && may_be_enumeration(*type, written_in ? written_in : s)) return;
        }
        bool undecided = false;
        if (can_construct_type(*type, {of.get()}, st_, written_in ? written_in : s, false, false, copy, &undecided)
            || undecided) return;
        if (moves && object && moves_from(*from) && of->kind == NodeKind::ReferenceType) {
            of->punct_id = PunctuatorId::LogicalAnd;
            if (can_construct_type(*type, {of.get()}, st_, s, false, false, copy, &undecided) || undecided) return;
        }
        // `D*` to a private base: another judge knows from where it is asked.
        if (!object && points_to_a_derived_class(*bare, s, *type, written_in ? written_in : s)) return;
        // Not read: a conversion function that is a template, and `float` as a `_Float32`.
        if (object && (class_may_convert_by_template(*cls, st_) || is_extended_float(*bare_type))) return;
        // The judge asks from outside of the class; a member or a friend may use what is private.
        if (object && (!context_is_unprivileged(*cls, s) || imports_an_unread_conversion_function(*cls))
            && !class_provably_has_no_conversion_function(*cls, st_)) return;
        report(*from, spelling(*bare), *type);
    }

    // An object of a class from a value of a type that is no class, `std::string s = 'a';`, or from an object of a class
    // that has nothing to do with it ([dcl.init.general]/16.6).
    void make_object(const Node& type, const Node* from, const Scope* s, bool copy, const Scope* written_in, bool moves) {
        while (from->kind == NodeKind::ArgList || from->kind == NodeKind::ParenExpr || from->kind == NodeKind::ParenGroup) {
            if (from->children.size() != 1 || !from->children[0]) return;
            copy = false;
            from = from->children[0].get();
        }
        // (A string literal may be the value of an array in an aggregate.)
        if (from->kind == NodeKind::InitList || from->kind == NodeKind::StringLit || tree_has_dependent_name_ref(type)
            || type_awaits_arguments(type, st_, written_in)) return;
        const Node* const to = scalar_type(type, written_in);
        const Declaration* const target = to ? class_instance_for_type(*to, st_, written_in, st_.instance_registry()) : nullptr;
        if (!target || !target->ast_node || !is_whole_class(*target) || !context_is_unprivileged(*target, s)) return;
        bool prvalue = false;
        const NodePtr of = probed_operand_type(*from, st_, s, &prvalue);
        const Node* const bare = of ? unwrap(*of) : nullptr;
        if (!bare || tree_has_dependent_name_ref(*bare) || type_awaits_arguments(*bare, st_, s)) return;
        const Declaration* const cls = class_instance_for_type(*bare, st_, s, st_.instance_registry());
        const bool object = cls && cls->ast_node && cls->ast_node->kind != NodeKind::EnumDecl;
        if (object ? !is_unrelated_class(*cls, *target, s) : !is_read(*bare, s)) return;
        // Of constructors that a using-declaration brings others judge which is the best.
        const std::vector<const Declaration*> constructors = overload_internal::class_constructor_candidates(*target, &st_);
        if (std::any_of(constructors.begin(), constructors.end(), [&](const Declaration* c) {
                return c && c->owning_scope && c->owning_scope->owning_decl != target; })) return;
        bool undecided = false;
        if (can_construct_type(*to, {of.get()}, st_, written_in, false, false, copy, &undecided) || undecided) return;
        if (prvalue && object && constructs_of_prvalues(*to, *target, {of.get()}, {true}, st_, written_in, copy)) return;
        if (moves && moves_from(*from) && of->kind == NodeKind::ReferenceType) {
            of->punct_id = PunctuatorId::LogicalAnd;
            if (can_construct_type(*to, {of.get()}, st_, written_in, false, false, copy, &undecided) || undecided) return;
        }
        overload_internal::PickProbe probe;
        const std::vector<const Node*> given{from};
        (void)overload_internal::pick_best(constructors, given, st_, s,
                                           /*explicit_template_args=*/nullptr, st_.instance_registry(), &probe);
        // A `long b : 3` is promoted to `int` ([conv.prom]/5), and only the wider type is known here.
        if (probe.viable && bit_field_named_by(*from, st_, s, st_.instance_registry())) return;
        if (!probe.undecided && (probe.ambiguous || (!copy && probe.viable > 1)))
            error(*from, "the initialization of " + spelling(*to) + " is ambiguous: no constructor is the best for the argument");
        else if (copy) report(*from, spelling(*bare), *to);
        else error(*from, "no constructor of " + spelling(*to) + " takes an argument of type " + spelling(*bare));
    }

    // An object of `from` is none of `to`, and every function that could convert it is read.
    bool is_unrelated_class(const Declaration& from, const Declaration& to, const Scope* s) const {
        return is_whole_class(from) && !may_be_one_class(&from, &to) && &from != &to && !derives_from(&from, &to, st_)
            && !derives_from(&to, &from, st_) && !class_may_convert_by_template(from, st_)
            && !imports_an_unread_conversion_function(from) && !may_convert_to_derived(from, to)
            && context_is_unprivileged(from, s);
    }

    // A function of `from` that gives an object of a class derived from `to` converts it, too ([over.match.copy]/1.2).
    bool may_convert_to_derived(const Declaration& from, const Declaration& to) const {
        const InstanceRegistry* const registry = st_.instance_registry();
        for (const Declaration* d : declarations_in_order(*from.introduced_scope, "operator ")) {
            const Node* const type = d->kind == DeclKind::Function && d->ast_node && !d->ast_node->children.empty()
                ? d->ast_node->children[0].get() : nullptr;
            const Declaration* const given = type
                ? class_instance_for_type(*unwrap(*type), st_, from.introduced_scope, registry) : nullptr;
            if (given && derives_from(given, &to, st_)) return true;
        }
        for (const Declaration* base : concrete_member_bases(&from, st_, registry))
            if (!base || !base->introduced_scope || may_convert_to_derived(*base, to)) return true;
        return false;
    }

    // `D(1.5)`, `(D)1.5` and `D{1.5}` initialize the object as `D d(1.5);` does ([expr.static.cast]/4).
    void object_of_a_cast(const Node& n, const Scope* s) {
        const Node* const type = child_at(n, 0);
        const Node* from = child_at(n, 1);
        if (!type || !from || is_reference(type, s)) return;
        // (`f(1.5)` for a function or an object.)
        if (n.kind == NodeKind::CallExpr && (!rules::is_type_kind(type->kind) || (n.resolved_decl
                && n.resolved_decl->kind != DeclKind::Type && n.resolved_decl->kind != DeclKind::TypeAlias))) return;
        if (from->kind == NodeKind::InitList) {
            if (from->children.size() != 1 || !from->children[0] || !only_constructors_take_a_list(*type, s)) return;
            from = from->children[0].get();
        }
        make_object(*type, from, s, /*copy=*/false, s, /*moves=*/false);
    }

    // Is a list with one element for the class `type` the argument of a constructor, no value of a member
    // ([dcl.init.aggr]) and no `initializer_list` (`std::initializer_list<int>{1}` is one)?
    bool only_constructors_take_a_list(const Node& type, const Scope* s) const {
        const Node* const to = tree_has_dependent_name_ref(type) ? nullptr : scalar_type(type, s);
        const Declaration* const cls = to ? class_instance_for_type(*to, st_, s, st_.instance_registry()) : nullptr;
        if (!cls || !cls->ast_node || !is_whole_class(*cls) || semantics::is_aggregate_class(cls)
            || is_initializer_list(*to, st_, s)) return false;
        for (const Declaration* const c : overload_internal::class_constructor_candidates(*cls, &st_)) {
            if (!c || !c->ast_node) return false;
            for (const NodePtr& list : c->ast_node->children) {
                if (!list || list->kind != NodeKind::ParamList) continue;
                for (const NodePtr& p : list->children)
                    if (const Node* const t = p ? child_at(*p, 0) : nullptr;
                        t && is_initializer_list(*unwrap(*t), st_, c->owning_scope ? c->owning_scope : s)) return false;
            }
        }
        return true;
    }

    // `struct H* h` in a block: one of the two may be the declaration of the other that the name has made.
    static bool may_be_one_class(const Declaration* a, const Declaration* b) {
        return a && b && a->name == b->name && (!semantics::class_body_of(a) || !semantics::class_body_of(b));
    }

    // Is `from` a `D*` and `to` a `B*` for a base `B` of `D`, where no qualifier is lost, or may the two be one class?
    bool points_to_a_derived_class(const Node& from, const Scope* s, const Node& to, const Scope* to_scope) const {
        const Declaration* cls[2] = {nullptr, nullptr};
        unsigned cv[2] = {0, 0};
        for (int i = 0; i < 2; ++i) {
            const Scope* const at = i ? to_scope : s;
            const Node* const pointer = scalar_type(i ? to : from, at);
            const Node* const pointee = pointer && pointer->kind == NodeKind::PointerType ? child_at(*pointer, 0) : nullptr;
            if (!pointee) return false;
            cv[i] = overload_internal::top_cv_quals(*pointee);
            cls[i] = class_instance_for_type(*peel_cv(pointee), st_, at, st_.instance_registry());
        }
        return cls[0] && cls[1] && (cv[0] & ~cv[1]) == 0
            && (may_be_one_class(cls[0], cls[1]) || derives_from(cls[0], cls[1], st_));
    }

    // `Cat` in the body of a lambda and in the copy of that body: one enumeration, declared at one place.
    bool one_enumeration(const Node& a, const Scope* of_a, const Node& b, const Scope* of_b) const {
        const Node* const x = enumeration(a, of_a);
        const Node* const y = enumeration(b, of_b);
        return x && y && x->start_loc.line == y->start_loc.line && x->start_loc.column == y->start_loc.column
            && x->tu_index == y->tu_index;
    }

    bool is_reference(const Node* type, const Scope* s) const {
        type = peel_type_alias_chain(peel_cv(type), st_, s, st_.instance_registry());
        return type && type->kind == NodeKind::ReferenceType;
    }

    // A reference binds an object of its own type, of a class derived from it, or what `from` converts to
    // ([dcl.init.ref]/5). What is wrong, empty when it may bind; `from` becomes the operand in the parentheses.
    std::string no_binding(const Node& type, const Node*& from, const Scope* s, bool copy, const Scope* written_in,
                           bool moves) {
        // `{x}` may make an aggregate.
        while (from->kind == NodeKind::ArgList || from->kind == NodeKind::ParenExpr || from->kind == NodeKind::ParenGroup) {
            if (from->children.size() != 1 || !from->children[0]) return {};
            copy = false;   // `T& r(x);`
            from = from->children[0].get();
        }
        if (from->kind == NodeKind::StringLit || tree_has_dependent_name_ref(type)
            || type_awaits_arguments(type, st_, written_in)) return {};
        bool prvalue = false;
        const NodePtr of = probed_operand_type(*from, st_, s, &prvalue);
        const Node* const bare = of ? unwrap(*of) : nullptr;
        if (!bare || tree_has_dependent_name_ref(*bare) || type_awaits_arguments(*bare, st_, s)) return {};
        const Declaration* const cls = class_instance_for_type(*bare, st_, s, st_.instance_registry());
        const bool object = cls && cls->ast_node && cls->ast_node->kind != NodeKind::EnumDecl;
        if (object ? !is_whole_class(*cls) : !is_read(*bare, s)) return {};
        const Node* const to = scalar_type(type, written_in);
        const Declaration* const target = to ? class_instance_for_type(*to, st_, written_in, st_.instance_registry())
                                             : nullptr;
        const bool to_object = target && target->ast_node && target->ast_node->kind != NodeKind::EnumDecl;
        if (to_object ? !is_whole_class(*target) : !is_read(type, written_in)) return {};
        if (may_be_one_class(cls, target) || (to && one_enumeration(*bare, s, *to, written_in))) return {};
        bool undecided = false, unread = false;
        const auto binds = [&] {
            return can_construct_type(type, {of.get()}, st_, written_in, false, false, copy, &undecided, &unread)
                || undecided || unread;
        };
        if (binds()) return {};
        // `const M& m = X();` for `template <class T> M(T);`: the parameter is made in place, though `X` cannot be moved.
        if (prvalue && object && to_object && binds_a_temporary(type, written_in)
            && constructs_of_prvalues(*to, *target, {of.get()}, {true}, st_, written_in, /*copy_init=*/true)) return {};
        if (moves && moves_from(*from) && of->kind == NodeKind::ReferenceType) {
            of->punct_id = PunctuatorId::LogicalAnd;
            if (binds()) return {};
        }
        if (object && (class_may_convert_by_template(*cls, st_) || imports_an_unread_conversion_function(*cls))) return {};
        for (const Declaration* const c : {object ? cls : nullptr, to_object ? target : nullptr})
            if (c && !context_is_unprivileged(*c, s)) return {};
        return "cannot bind a reference of type " + spelling(type) + (of->kind == NodeKind::ReferenceType
            ? (of->punct_id == PunctuatorId::Amp ? " to an lvalue of type " : " to an rvalue of type ") + spelling(*of->children[0])
            : " to an operand of type " + spelling(*of));
    }

    // `T&&` and `const T&`
    bool binds_a_temporary(const Node& type, const Scope* s) const {
        const Node* const reference = peel_type_alias_chain(peel_cv(&type), st_, s, st_.instance_registry());
        if (!reference || reference->kind != NodeKind::ReferenceType) return false;
        if (reference->punct_id == PunctuatorId::LogicalAnd) return true;
        const Node* const object = child_at(*reference, 0);
        return object && overload_internal::top_cv_quals(*object) == overload_internal::kCvConst;
    }

    // The name of an object or of an rvalue reference, and no `T&`.
    static bool moves_from(const Node& name) {
        const Declaration* const d = name.kind == NodeKind::NameRef ? name.resolved_decl : nullptr;
        const Node* const type = d && d->ast_node && d->kind == DeclKind::Variable ? child_at(*d->ast_node, 0) : nullptr;
        return name.kind == NodeKind::NameRef
            && !(type && type->kind == NodeKind::ReferenceType && type->punct_id == PunctuatorId::Amp);
    }

    // A class whose members were all read, and no closure.
    static bool is_whole_class(const Declaration& cls) {
        return cls.kind == DeclKind::Type && !cls.is_template && !cls.template_decl_node
            && cls.ast_node->kind == NodeKind::ClassDecl && !is_closure_class_decl(*cls.ast_node);
    }

    void report(const Node& at, const std::string& from, const Node& to) {
        error(at, "no viable conversion from " + from + " to " + spelling(to));
    }

    static bool is_made_up(const Node* name) {
        while (name && name->kind == NodeKind::MemberAccess) name = child_at(*name, 0);
        return name && name->kind == NodeKind::NameRef && name->text.substr(0, 2) == "__";
    }

    static DiagnosticLocation location(const Node& at) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        loc.tu_index = at.tu_index;
        return loc;
    }

    void error(const Node& at, const std::string& text) {
        const DiagnosticLocation loc = location(at);
        if (diag_.has_error_at(loc)) return;
        diag_.error(loc, text);
    }

    // Is it known what `type`, which names no class, is? A name behind which nothing was found, like the
    // `reference` of a class that has none, says that the type was not read, and nothing about a conversion.
    bool is_read(const Node& type, const Scope* s) const {
        const Node* const named = scalar_type(type, s);
        if (!named) return false;
        return named->kind == NodeKind::BuiltinType || named->kind == NodeKind::PointerType
            || named->kind == NodeKind::MemberPointerType || named->kind == NodeKind::ArrayType
            || named->kind == NodeKind::FunctionType || enumeration(*named, s);
    }

    // Conversions between scalars that others judge, or where the type inferred for `at` may be another.
    bool converts_unread(const Node& from, const Node& to, const Node& at, const Scope* s, const Scope* to_scope) const {
        const Node* const target = scalar_type(to, to_scope);
        const Node* const source = scalar_type(from, s);
        if (!target || !source) return false;
        if (spelling(*source) == spelling(*target)) return true;   // one type, though a name may not be found from `s`
        const auto to_function = [&](const Node& p) {
            const Node* const pointee = p.children.empty() || !p.children[0] ? nullptr
                : peel_cv(peel_type_alias_chain(p.children[0].get(), st_, &p == target ? to_scope : s,
                                                st_.instance_registry()));
            return pointee && pointee->kind == NodeKind::FunctionType;
        };
        if (target->kind == NodeKind::PointerType) {
            // `&S::f` may be one of several, a static one among them.
            return at.kind == NodeKind::UnaryOp && source->kind != NodeKind::PointerType && to_function(*target);
        }
        if (const Node* const e = enumeration(*source, s)) {
            const Node* const other = enumeration(*target, to_scope);
            // The body of a lambda is moved into its class, and an enumeration declared there is named from two places.
            if (other && other->tu_index == e->tu_index && other->start_loc.line == e->start_loc.line
                && other->start_loc.column == e->start_loc.column) return true;
            return !other && e->keyword_id != KeywordId::Class && e->keyword_id != KeywordId::Struct
                               && target->kind == NodeKind::BuiltinType;
        }
        return false;
    }

    // A closure without captures converts to a pointer to a function, and from there to `bool` ([expr.prim.lambda.closure]/11).
    bool no_closure_converts_to(const Node& type, const Scope* s) const {
        const Node* const to = scalar_type(type, s);
        if (!to) return false;
        if (to->kind == NodeKind::BuiltinType) return to->keyword_id != KeywordId::Bool;
        if (to->kind != NodeKind::PointerType) return to->kind == NodeKind::MemberPointerType || enumeration(*to, s);
        const Node* const pointee = child_at(*to, 0) ? scalar_type(*child_at(*to, 0), s) : nullptr;
        return pointee && pointee->kind != NodeKind::FunctionType
            && (pointee->kind == NodeKind::BuiltinType || pointee->kind == NodeKind::PointerType);
    }

    const Node* scalar_type(const Node& type, const Scope* s) const {
        const Node* const bare = unwrap(type);
        return bare ? peel_cv(peel_type_alias_chain(bare, st_, s, st_.instance_registry())) : nullptr;
    }

    // Its declaration, null for another type.
    const Node* enumeration(const Node& type, const Scope* s) const {
        const Declaration* const named = type.kind == NodeKind::BuiltinType || type.kind == NodeKind::PointerType
                || type.kind == NodeKind::MemberPointerType || type.kind == NodeKind::FunctionType
            ? nullptr : class_decl_for_type(type, st_, s, st_.instance_registry());
        return named && named->ast_node && named->ast_node->kind == NodeKind::EnumDecl ? named->ast_node.get() : nullptr;
    }

    static bool is_extended_float(const Node& type) {
        return type.kind == NodeKind::BuiltinType && type.keyword_id >= KeywordId::Float16
            && type.keyword_id <= KeywordId::BFloat16;
    }

    bool may_be_enumeration(const Node& type, const Scope* s) const {
        const Node* const bare = scalar_type(type, s);
        return bare && enumeration(*bare, s);
    }

    std::string spelling(const Node& type) const {
        std::string text;
        return canonical::spell(type, text, st_.target_info()) ? "'" + text + "'" : "this type";
    }

    static const Node* unwrap(const Node& type) {
        const Node* t = &type;
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)) t = child_at(*t, 0);
        return t;
    }
};

}  // namespace

void validate_scalar_conversions(SymbolTable& st, Diagnostics& diag, const Node& root) {
    if (diag.has_errors()) return;
    ScalarConversions(st, diag).read(root, &st.root(), nullptr);
}

std::string reference_binds_nothing(const Node& var, SymbolTable& st, const Scope* scope, Diagnostics& diag) {
    return ScalarConversions(st, diag).no_binding(var, scope);
}
