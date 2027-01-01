// [dcl.init.aggr]/4, /5, [dcl.init.list]/3: each element of an object of a class or array type is
// copy-initialized from its clause, or from `{}` where there is none. The lowering stores what it
// gets, whether or not that converts; here the question of the standard is asked of the owner of
// the answer, overload resolution (overload.h), for each initializer that the program wrote.
//
// Asked behind the lowering, for a body of an instance is judged only if the program uses it.
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/lower_internal.h"
#include "parser/ast.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_aggregate_init.h"
#include "semantics/validate_member_access.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ir {
namespace detail {
namespace {

using ast_helpers::child_at;

struct InitializerCheck {
    Module& module;
    SymbolTable& st;
    const Function* fn = nullptr;   // the instance that is read; null: the code outside of templates
    std::unordered_set<const ::Node*> read_bodies;
    CopyErrors copy_errors = {};
    std::unordered_map<std::string, bool> ambiguous_calls = {};
    const ::Node* tried = nullptr;   // the innermost try block around what is read, in the same function

    void report(const ::Node& at, std::string text) {
        Module::UntypedSite site;
        site.line = at.start_loc.line;
        site.column = at.start_loc.column;
        site.tu_index = at.tu_index;
        site.fn = fn;
        site.needs_use_proof = true;
        site.unless_reported = true;
        site.text = std::move(text);
        module.deferred_error_sites.push_back(std::move(site));
    }

    // `T x init`, `T init`, `new T init`: an object of the type `written` from `init`.
    void judge(const ::Node* written, const ::Node* init, const Scope* s, bool returned = false, bool base = false) {
        if (!written || !init) return;
        const ::Node* const at = init;
        ::Node one;   // `T x(e)` has a ParenExpr
        if (init->kind == NodeKind::ParenExpr && init->children.size() == 1 && init->children[0]) {
            one.kind = NodeKind::ArgList;
            one.children.push_back(deep_copy(*init->children[0]));
            init = &one;
        } else if (init->kind == NodeKind::ParenGroup && init->children.size() == 1) {
            init = child_at(*init, 0);
        }
        if (!init || (init->kind != NodeKind::InitList && init->kind != NodeKind::ArgList)) return;
        const bool braced = init->kind == NodeKind::InitList;
        const ::Node* const bare = ast_helpers::peel_cv(peel_type_alias_chain(
            ast_helpers::peel_cv(written), st, s, st.instance_registry()));
        if (!bare) return;
        const Declaration* const cls = class_decl_for_type(*bare, st, s, st.instance_registry());
        if (made_directly(*bare, cls, *init, *at, s, base ? By::Base : By::Direct)) return;
        const bool aggregate = bare->kind == NodeKind::ArrayType || semantics::is_aggregate_class(cls);
        if (init->children.empty() && !(braced && aggregate)) return value_initialized(*at, *bare, s, braced);
        if (bare->kind == NodeKind::ReferenceType) return;
        // Where a constructor makes the object, the call of it has been resolved.
        if (!aggregate && !is_initializer_list(*bare, st, s)) return;
        ::Node made;
        made.kind = NodeKind::CallExpr;
        made.children.push_back(deep_copy(*bare));
        made.children.push_back(deep_copy(*init));
        const char* error = nullptr;
        if (braced) {
            error = call_braced_initialization_error(st, made, const_cast<Scope*>(s));
            if (!error) error = explicit_list_constructor_error(*init, *bare, returned, st, s);
        }
        const bool unmade = (error ? error == kNoConstructorForList
                                   : !braced && construction_provably_ill_formed(st, made, s))
            && !may_convert_privately(*init, s);
        if (unmade)
            report(*at, "no initialization of " + (cls ? "'" + std::string(cls->name) + "'" : std::string("the array"))
                            + " from this initializer");
        else if (error)
            report(*at, error);
    }

    // The judge asks from outside of a class; a member or a friend may use its private conversion functions.
    bool may_convert_privately(const ::Node& init, const Scope* s) {
        return std::any_of(init.children.begin(), init.children.end(), [&](const NodePtr& e) {
            const NodePtr type = e ? probed_operand_type(*e, st, s) : nullptr;
            const Declaration* const from = type ? class_decl_for_type(*type, st, s, st.instance_registry()) : nullptr;
            return from && !context_is_unprivileged(*from, s) && !class_provably_has_no_conversion_function(*from, st);
        });
    }

    // `T()`, `new T`, `T x{}`: only a default constructor makes the object ([dcl.init.general]/7, /9), and nothing a
    // reference. A class without one takes `{}` for an empty std::initializer_list ([dcl.init.list]/3.6).
    void value_initialized(const ::Node& at, const ::Node& type, const Scope* s, bool braced = false) {
        if (type.kind == NodeKind::ReferenceType)
            return braced ? void() : report(at, "a reference is initialized without a value");
        if (type.kind == NodeKind::NameRef && type.text.substr(0, 12) == "__CoroFrame_") return;
        const char* const error = semantics::default_initialization_error(type, /*const_rule=*/false, st, s);
        const Declaration* const cls = error && braced ? class_decl_for_type(type, st, s, st.instance_registry()) : nullptr;
        if (error && !(braced && error == semantics::kNoDefaultConstructor && (!cls || class_may_take_a_list(*cls, st)))) report(at, error);
    }

    // `type x = e;`, a parameter, the operand of a `return` or a `throw`: an object of the class `written` (null: that of
    // `e`), copied from the object `e` ([dcl.init.general]/16.6.2). True: refused.
    enum class By { Copy, Direct, Base, Return, Throw };
    bool copied(const ::Node* written, const Scope* written_in, const ::Node* e, const Scope* s, By by = By::Copy) {
        while (e && e->kind == NodeKind::ParenExpr && e->children.size() == 1) e = child_at(*e, 0);
        if (!e || e->kind == NodeKind::InitList || e->kind == NodeKind::ArgList || e->kind == NodeKind::LambdaExpr
            || e->kind == NodeKind::PackExpansion) return false;
        const ::Node* const type = written ? ast_helpers::peel_cv(written) : nullptr;
        if (type && type->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Decltype) return false;
        const bool deduced = type && type->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Auto;
        const std::optional<bool> moved = (by == By::Return || by == By::Throw) && e->kind == NodeKind::NameRef
            ? move_eligible(*e, by == By::Throw) : false;
        const char* const error = object_copy_error(deduced ? nullptr : type, written_in, *e, moved, by == By::Direct || by == By::Base,
                                                    st, s, copy_errors, by == By::Base);
        if (error) report(*e, error);
        if (error || by == By::Direct || by == By::Base || !type || deduced) return error != nullptr;
        const Declaration* const cls = class_decl_for_type(*ast_helpers::peel_cv(peel_type_alias_chain(type, st, written_in, st.instance_registry())),
                                                           st, written_in, st.instance_registry());
        const NodePtr given = cls && !semantics::is_aggregate_class(cls) ? infer_operand_type(*e, st, s, st.instance_registry()) : nullptr;
        if (!given || class_decl_for_type(*given, st, s, st.instance_registry())
            || !constructor_call_is_ambiguous(*cls, {e}, st, s, /*allow_explicit=*/false, ambiguous_calls)) return false;
        report(*e, "the initialization of '" + std::string(cls->name) + "' is ambiguous: no constructor is the best for the argument");
        return true;
    }

    // `T x(e)`, `T(e)`, `new T(e)`, `: m(e)`, and with braces where no constructor takes a list: an object of the class
    // `cls`, copied from an object of it, or made by a constructor that takes others by value.
    bool made_directly(const ::Node& type, const Declaration* cls, const ::Node& init, const ::Node& at, const Scope* s, By by) {
        if (!cls || init.children.empty() || (init.kind == NodeKind::InitList && class_may_take_a_list(*cls, st))) return false;
        if (init.children.size() == 1 && copied(&type, s, child_at(init, 0), s, by)) return true;
        std::vector<const ::Node*> arguments;
        for (const auto& a : init.children) {
            if (!a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::DesignatedInit) return false;
            arguments.push_back(a.get());
        }
        if (semantics::is_aggregate_class(cls)) return false;
        if (constructor_call_is_ambiguous(*cls, arguments, st, s, /*allow_explicit=*/true, ambiguous_calls)) {
            report(at, "the initialization of '" + std::string(cls->name) + "' is ambiguous: no constructor is the best for the arguments");
            return true;
        }
        passed(constructor_with_objects(*cls, arguments, st, s), arguments, s);
        return false;
    }

    // Is the name `e` that a `return` or a `throw` gives an xvalue: that of an automatic object, or an rvalue reference,
    // of this function, for a `throw` one of the innermost try block ([expr.prim.id.unqual]/4.2)?
    std::optional<bool> move_eligible(const ::Node& e, bool thrown) const {
        const Declaration* const d = e.resolved_decl;
        if (!d || d->kind != DeclKind::Variable || !d->owning_scope) return std::nullopt;
        if (d->is_static_local || (d->owning_scope->kind != ScopeKind::Function && d->owning_scope->kind != ScopeKind::Block))
            return false;
        if (!d->ast_node || (d->ast_node->kind != NodeKind::VarDecl && d->ast_node->kind != NodeKind::ParamDecl)) return std::nullopt;
        const ::Node* type = child_at(*d->ast_node, 0);
        if (type) type = peel_type_alias_chain(type, st, d->owning_scope, st.instance_registry());
        if (!type || type->kind == NodeKind::DecltypeExpr) return std::nullopt;
        if (type->kind == NodeKind::ReferenceType && type->punct_id != PunctuatorId::LogicalAnd) return false;
        if (type->kind == NodeKind::ReferenceType) type = child_at(*type, 0);
        if (value_category::is_cv_qualified_type(type, KeywordId::Volatile, {})) return false;
        if (!thrown || !tried) return true;
        const Scope* const block = st.scope_for(tried);
        if (!block) return std::nullopt;
        for (const Scope* at = d->owning_scope; at; at = at->parent) if (at == block) return true;
        return false;
    }

    static const ::Node* parameters_of(const ::Node& function) {
        for (const auto& c : function.children) if (c && c->kind == NodeKind::ParamList) return c.get();
        return nullptr;
    }

    // The parameters of the function `d` that are objects, from `arguments`.
    void passed(const Declaration* d, const std::vector<const ::Node*>& arguments, const Scope* s) {
        const ::Node* const list = d && d->kind == DeclKind::Function && d->ast_node && !d->is_template
            && !ast_helpers::has_explicit_object_parameter(*d->ast_node) ? parameters_of(*d->ast_node) : nullptr;
        if (!list) return;
        for (std::size_t i = 0; i < arguments.size() && i < list->children.size(); ++i) {
            const ::Node* const p = child_at(*list, i);
            if (!p || p->kind != NodeKind::ParamDecl || p->is_pack) return;
            if (const ::Node* const type = child_at(*p, 0)) copied(type, d->owning_scope, arguments[i], s);
        }
    }

    void called(const ::Node& n, const Scope* s) {
        const ::Node* const callee = child_at(n, 0);
        const ::Node* const list = child_at(n, 1);
        if (!callee || !list || list->kind != NodeKind::ArgList) return;
        std::vector<const ::Node*> arguments;
        for (const auto& a : list->children) {
            if (!a || a->kind == NodeKind::PackExpansion) return;
            arguments.push_back(a.get());
        }
        passed(n.resolved_decl ? n.resolved_decl : callee->resolved_decl, arguments, s);
    }

    // `a + b` and `a[b]` of an operator function: a member takes the first operand as its object.
    void operated(const ::Node& n, const Scope* s) {
        const Declaration* const d = n.resolved_decl;
        if (!d || d->kind != DeclKind::Function || !d->owning_scope || n.children.size() != 2) return;
        std::vector<const ::Node*> operands;
        if (d->owning_scope->kind != ScopeKind::Class) operands.push_back(child_at(n, 0));
        operands.push_back(child_at(n, 1));
        const ::Node* const list = d->ast_node ? parameters_of(*d->ast_node) : nullptr;
        if (list && list->children.size() == operands.size()) passed(d, operands, s);
    }

    // `c ? a : K()`: the operand that is a glvalue makes an object too ([expr.cond]/4, /7).
    void chosen(const ::Node& n, const Scope* s) {
        if (n.children.size() != 3) return;
        for (std::size_t i = 1; i < 3; ++i) {
            const ::Node* const other = child_at(n, 3 - i);
            bool prvalue = false;
            const NodePtr type = other ? probed_operand_type(*other, st, s, &prvalue) : nullptr;
            if (type && prvalue) copied(child_at(*type, 0), s, child_at(n, i), s);
        }
    }

    // `[x]`, `[y = x]`: the name `x` of the first is pinned to the member of the closure.
    void captured(const ::Node& n, const Scope* s) {
        if (n.children.size() > 1) {   // `[y(x)]` is written like it
            copied(nullptr, s, child_at(n, 1), s, By::Direct);
            return;
        }
        const ::Node* const name = child_at(n, 0);
        if (!name || name->kind != NodeKind::NameRef) return;
        LookupRequest request;
        request.path.push_back(name->text);
        request.from_scope = const_cast<Scope*>(s);
        request.kind = LookupKind::Ordinary;
        const LookupResult found = lookup_declared_before(st, request, name->tu_order);
        if (found.is_ambiguous || found.candidates.size() != 1 || !found.candidates[0]
            || found.candidates[0]->kind != DeclKind::Variable) return;
        const NodePtr variable = deep_copy(*name);
        variable->resolved_decl = found.candidates[0];
        copied(nullptr, s, variable.get(), s, By::Direct);   // [expr.prim.lambda.capture]/15
    }

    // The last operand `list` of an operator that is a function initializes its last parameter. False: it is none.
    bool taken_by_operator(const ::Node& n, const ::Node& list, const Scope* s) {
        const Declaration* const d = n.resolved_decl;
        if (!d || d->kind != DeclKind::Function || !d->owning_scope || !d->ast_node) return false;
        const ::Node* const parameters = d->is_template ? nullptr : parameters_of(*d->ast_node);
        const std::size_t at = d->owning_scope->kind == ScopeKind::Class ? 0 : 1;
        const ::Node* const p = parameters && at + 1 == parameters->children.size() ? child_at(*parameters, at) : nullptr;
        if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || !child_at(*p, 0)) return true;
        if (const char* const error = braced_argument_initialization_error(list, *child_at(*p, 0), st, s, d->owning_scope,
                                                                           st.instance_registry())) report(list, error);
        return true;
    }

    // `a[{…}]`: only an operator function takes a list ([expr.sub]/2).
    void indexed(const ::Node& n, const Scope* s) {
        const ::Node* const list = child_at(n, 1);
        if (n.children.size() != 2 || !list || list->kind != NodeKind::InitList || !child_at(n, 0)
            || taken_by_operator(n, *list, s)) return;
        bool waits = false;
        if (operands_provably_refused(n, st, s, nullptr, nullptr, waits) && !waits)
            report(*list, "a braced list is only an index of a class with an 'operator[]'");
    }

    // `x = {…}`, `x += {…}`: an operator function takes the list for its parameter; otherwise it makes an object of the
    // type of `x`, which is assigned ([expr.assign]/8).
    void assigned(const ::Node& n, const Scope* s) {
        const ::Node* const list = child_at(n, 1);
        if (n.is_init_assign || !list || list->kind != NodeKind::InitList || !child_at(n, 0)) return;
        if (taken_by_operator(n, *list, s)) return;
        if (n.punct_id != PunctuatorId::Assign) return;
        const NodePtr target = probed_operand_type(*child_at(n, 0), st, s);
        const ::Node* type = target ? ast_helpers::peel_cv(target.get()) : nullptr;
        if (type && type->kind == NodeKind::ReferenceType) type = ast_helpers::peel_cv(child_at(*type, 0));
        if (!type) return;
        if (type->kind != NodeKind::BuiltinType && type->kind != NodeKind::PointerType)
            return judge(type, list, s, /*returned=*/true);
        if (list->children.size() > 1)
            report(*list, "a scalar takes no list of more than one value");
        else if (const char* const error = braced_argument_initialization_error(*list, *type, st, s, s, st.instance_registry()))
            report(*list, error);
    }

    // `returned`: what the function around `n` returns, null where that is not written.
    void read(const ::Node& n, const Scope* s, const ::Node* returned) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::DecltypeExpr) return;
        const Scope* const around = s;
        if (const Scope* const own = st.scope_for(&n)) s = own;
        if (fn) {   // (in ordinary code `validate_template_arguments` has asked)
            if (const ::Node* const type = ambiguous_specialization_in(n, st, s)) report(*type, kAmbiguousSpecialization);
            if (n.kind == NodeKind::TemplateId && class_constraints_fail(n, st, s)) report(n, constraints_not_satisfied(n, st));
        }
        switch (n.kind) {
        case NodeKind::VarDecl: {
            // `C C::one{1};` is written in the scope of the class ([class.static.data]/4).
            const ::Node* const name = child_at(n, 1);
            const bool of_class = name && name->kind == NodeKind::QualifiedName;
            const Scope* const at = !of_class ? s : name->resolved_decl ? name->resolved_decl->owning_scope : nullptr;
            if (at) judge(child_at(n, 0), child_at(n, 2), at);
            const ::Node* const init = child_at(n, 2);   // `T x(e)` has a ParenExpr
            if (at && child_at(n, 0) && init && init->kind != NodeKind::ParenExpr) copied(child_at(n, 0), at, init, at);
            break;
        }
        case NodeKind::CallExpr:
            if (n.children.size() == 2 && names_type(child_at(n, 0))) judge(child_at(n, 0), child_at(n, 1), s);
            else called(n, s);
            break;
        case NodeKind::BinaryOp: case NodeKind::SubscriptExpr:
            if (n.kind == NodeKind::BinaryOp && !n.is_init_assign && object_assignment_refused(n, st, s))
                report(n, "no assignment operator of the class takes these operands");
            if (n.kind == NodeKind::BinaryOp) assigned(n, s);
            else indexed(n, s);
            operated(n, s);
            break;
        case NodeKind::TernaryExpr:
            chosen(n, s);
            break;
        case NodeKind::ThrowExpr:
            copied(nullptr, s, child_at(n, 0), s, By::Throw);
            break;
        case NodeKind::TryStmt:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                const ::Node* const block = i == 0 ? std::exchange(tried, child_at(n, 0)) : tried;
                if (n.children[i]) read(*n.children[i], s, returned);
                tried = block;
            }
            return;
        case NodeKind::NewExpr: {
            const std::size_t at = n.is_pack ? 1 : 0;   // behind the arguments of a placement
            if (n.children.size() == at + 2) judge(child_at(n, at), child_at(n, at + 1), s);
            else if (n.children.size() == at + 1 && child_at(n, at)) value_initialized(n, *child_at(n, at), s);
            break;
        }
        case NodeKind::ParamDecl:
            if (fn) return;   // the default argument of an instance is made where a call uses it ([temp.inst]/13)
            judge(child_at(n, 0), child_at(n, 2), s);
            if (child_at(n, 0)) copied(child_at(n, 0), s, child_at(n, 2), s);
            break;
        case NodeKind::MemInit: {
            const ::Node* const target = child_at(n, 0);
            const Declaration* const member = target ? target->resolved_decl : nullptr;
            if (member && member->kind == DeclKind::Variable && member->ast_node && member->ast_node->kind == NodeKind::VarDecl)
                judge(child_at(*member->ast_node, 0), child_at(n, 1), s);
            else if (names_type(target))
                judge(target, child_at(n, 1), s, /*returned=*/false, /*base=*/true);
            break;
        }
        case NodeKind::ReturnStmt:
            if (returned && child_at(n, 0) && child_at(n, 0)->kind == NodeKind::InitList)
                judge(returned, child_at(n, 0), s, /*returned=*/true);
            else if (returned && child_at(n, 0) && !child_at(n, 0)->is_init_assign)   // (not the result of a coroutine, made in place)
                copied(returned, s, child_at(n, 0), s, By::Return);
            break;
        case NodeKind::FuncDef:
            returned = child_at(n, 0);
            read_bodies.insert(&n);
            break;
        case NodeKind::CtorDef: case NodeKind::DtorDef: case NodeKind::OutOfLineDtorDef:
            read_bodies.insert(&n);
            returned = nullptr;
            break;
        case NodeKind::LambdaExpr:
            if (semantics::is_generic_lambda(n)) return;   // its types are there with a call
            returned = nullptr;
            if (const ::Node* const captures = child_at(n, 0))
                for (const auto& c : captures->children)
                    if (c && c->kind == NodeKind::Capture && !c->is_pack && c->keyword_id != KeywordId::This) captured(*c, around);
            break;
        default:
            break;
        }
        const bool body = n.kind == NodeKind::FuncDef || n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::CtorDef
            || n.kind == NodeKind::DtorDef || n.kind == NodeKind::OutOfLineDtorDef;
        const ::Node* const block = body ? std::exchange(tried, nullptr) : tried;
        for (const auto& c : n.children)
            if (c) read(*c, s, returned);
        tried = block;
    }

    // `void m() noexcept(T::value)` of `W<int>`: what the exception specification of a function that is used names
    // ([except.spec]/13). Anything else that is ill-formed in it is not seen.
    void excepted(const ::Node& f, const Scope* s) {
        const ::Node* const spec = semantics::exception_spec_of(f);
        const ::Node* const condition = spec ? child_at(*spec, 0) : nullptr;
        if (condition) names_members(*condition, s);
    }

    void names_members(const ::Node& e, const Scope* s) {
        if (e.kind == NodeKind::RequiresExpr || e.kind == NodeKind::LambdaExpr) return;
        const ::Node* const of = e.kind == NodeKind::QualifiedName && e.children.size() == 2 ? child_at(e, 0) : nullptr;
        if (of && !e.resolved_decl && !tree_has_dependent_name_ref(e)) {
            std::string type;
            const bool spelled = canonical::spell(*of, type, st.target_info());
            if (of->kind == NodeKind::BuiltinType || of->kind == NodeKind::PointerType) {
                if (spelled) report(e, "type '" + type + "' cannot be used prior to '::' because it has no members");
                return;
            }
            if (spelled && member_named(e, MemberWanted::Any, st, s, s, /*make_classes=*/false) == MemberAnswer::No) {
                report(e, "'" + type + "' has no member '" + std::string(e.children[1]->text) + "'");
                return;
            }
        }
        for (const NodePtr& c : e.children)
            if (c) names_members(*c, s);
    }

    // The default member initializers of the class `cls` that its constructor `made_by` uses: not that of a member which
    // it initializes itself, and none where it calls another one ([class.base.init]/6, /10).
    void read_members(const ::Node& cls, const ::Node* made_by) {
        const Scope* const inside = st.scope_for(&cls);
        const auto body = std::find_if(cls.children.begin(), cls.children.end(),
                                       [](const NodePtr& c) { return c && c->kind == NodeKind::ClassBody; });
        if (!inside || body == cls.children.end()) return;
        std::unordered_set<std::string_view> initialized;
        if (made_by)
            for (const auto& part : made_by->children) {
                if (!part || part->kind != NodeKind::MemInitList) continue;
                for (const auto& init : part->children) {
                    const ::Node* const target = init ? child_at(*init, 0) : nullptr;
                    if (!target) return;
                    initialized.insert(target->text);
                    if (!names_type(target)) continue;
                    const Declaration* const named = class_decl_for_type(*target, st, inside, st.instance_registry());
                    if (!named || named->ast_node == &cls) return;
                }
            }
        for (const auto& m : (*body)->children) {
            const ::Node* const member = m && m->kind == NodeKind::DeclModifierList && !m->children.empty()
                ? m->children.back().get() : m.get();
            const ::Node* const name = member && member->kind == NodeKind::VarDecl && member->children.size() == 3
                ? child_at(*member, 1) : nullptr;
            const auto* const found = name && !initialized.count(name->text) ? inside->find_direct(name->text) : nullptr;
            if (found && std::any_of(found->begin(), found->end(), [&](const Declaration* d) {
                    return d && d->ast_node == member && !d->is_static_member; })) read(*member, inside, nullptr);
        }
    }

    // The members and bases that the constructor `made_by` of `cls` leaves to a default constructor that they do not have,
    // or without the value that a reference or a const needs ([class.base.init]/9).
    void read_left_out(const ::Node& cls, const ::Node& made_by) {
        const Scope* const inside = st.scope_for(&cls);
        const Declaration* const of = inside ? inside->owning_decl : nullptr;
        if (!of || cls.keyword_id == KeywordId::Union || made_by.is_defaulted || made_by.is_deleted) return;
        std::unordered_set<std::string_view> members;
        std::vector<const Declaration*> bases;
        bool bases_known = true;
        const auto is_member = [&](const ::Node& name) {
            const auto* const found = name.kind == NodeKind::NameRef ? inside->find_direct(name.text) : nullptr;
            return found && std::any_of(found->begin(), found->end(),
                                        [](const Declaration* d) { return d && d->kind == DeclKind::Variable; });
        };
        const auto read_list = [&](const ::Node& list) {
            for (const auto& init : list.children) {
                const ::Node* const target = init ? child_at(*init, 0) : nullptr;
                if (!target || init->is_pack || init->kind != NodeKind::MemInit) return false;
                if (is_member(*target)) {
                    members.insert(target->text);
                    continue;
                }
                const Declaration* const named = names_type(target)
                    ? class_decl_for_type(*target, st, inside, st.instance_registry()) : nullptr;
                if (named == of || target->text == of->name) return false;   // another constructor does it
                // `TB(42)` for the base `TB<int>`: the injected name.
                if (!named || named->is_template) bases_known = false;
                else bases.push_back(named);
            }
            return true;
        };
        for (const auto& part : made_by.children) {
            if (part && part->kind == NodeKind::MemInitList && !read_list(*part)) return;
            if (part && part->kind == NodeKind::TryStmt)   // `D() try : B(1) { … } catch (…) { … }`
                for (const auto& inner : part->children)
                    if (inner && inner->kind == NodeKind::MemInitList && !read_list(*inner)) return;
        }
        const auto left_out = [&](const ::Node& type, const std::string& what) {
            const char* const error = type.kind == NodeKind::ReferenceType ? "a reference is initialized without a value"
                : semantics::default_initialization_error(type, /*const_rule=*/true, st, inside);
            if (error) report(made_by, "the constructor does not initialize " + what + ": " + error);
        };
        // (A virtual base is initialized by the class of the whole object.)
        const auto read_base = [&](const ::Node& spec) {
            const ::Node* const type = child_at(spec, 0);
            const Declaration* const base = bases_known && type && !spec.is_pack && !spec.int_value
                ? class_decl_for_type(*type, st, inside, st.instance_registry()) : nullptr;
            if (base && std::find(bases.begin(), bases.end(), base) == bases.end())
                left_out(*type, "the base '" + std::string(base->name) + "'");
        };
        for (const auto& part : cls.children) {
            if (part && part->kind == NodeKind::BaseSpec) read_base(*part);
            if (part && part->kind == NodeKind::BaseSpecList)
                for (const auto& spec : part->children)
                    if (spec && spec->kind == NodeKind::BaseSpec) read_base(*spec);
            if (!part || part->kind != NodeKind::ClassBody) continue;
            for (const auto& m : part->children) {
                const ::Node* const member = m && m->kind == NodeKind::DeclModifierList && !m->children.empty()
                    ? m->children.back().get() : m.get();
                const ::Node* const name = member && member->kind == NodeKind::VarDecl && member->children.size() == 2
                    ? child_at(*member, 1) : nullptr;
                const auto* const found = name && !members.count(name->text) ? inside->find_direct(name->text) : nullptr;
                if (found && std::any_of(found->begin(), found->end(), [&](const Declaration* d) {
                        return d && d->ast_node == member && !d->is_static_member; }) && child_at(*member, 0))
                    left_out(*child_at(*member, 0), "the member '" + std::string(name->text) + "'");
            }
        }
    }

    static bool names_type(const ::Node* n) {
        if (!n) return false;
        if (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName)
            return n->resolved_decl && !n->resolved_decl->is_template
                && (n->resolved_decl->kind == DeclKind::Type || n->resolved_decl->kind == DeclKind::TypeAlias);
        return n->kind == NodeKind::TemplateId && class_template_named(*n);
    }

    static bool class_template_named(const ::Node& id) {
        const ::Node* const name = child_at(id, 0);
        const Declaration* const d = name ? name->resolved_decl : id.resolved_decl;
        return d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias);
    }
};

}  // namespace

void record_ill_formed_initializers(Module& m, SymbolTable& st, const ::Node& root) {
    InitializerCheck v{m, st};
    v.read(root, &st.root(), nullptr);
    for (const auto& f : m.functions) {
        const ::Node* const body = !f ? nullptr : f->out_of_line_definition ? f->out_of_line_definition : f->ast_back;
        if (body && body->kind == NodeKind::CtorDef && f->is_constructor && f->owning_class && f->owning_class->ast_back
            && f->owning_class->ast_back->kind == NodeKind::ClassDecl && !tree_has_dependent_name_ref(*body)) {
            v.fn = f.get();
            v.read_left_out(*f->owning_class->ast_back, *body);
        }
        if (!body || v.read_bodies.count(body) || tree_has_dependent_name_ref(*body)) continue;
        v.fn = f.get();
        if (body->kind != NodeKind::ClassDecl) {
            v.excepted(*body, st.scope_for(body));
            v.read(*body, st.scope_for(body), nullptr);
        }
        // An implicit function has the class here; a constructor that copies uses no default member initializer.
        const ::Node* const cls = f->is_constructor && f->owning_class ? f->owning_class->ast_back : nullptr;
        if (cls && cls->kind == NodeKind::ClassDecl && (body->kind == NodeKind::CtorDef || f->params.size() == 1))
            v.read_members(*cls, body->kind == NodeKind::CtorDef ? body : nullptr);
    }
}

}  // namespace detail
}  // namespace ir
