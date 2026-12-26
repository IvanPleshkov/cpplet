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
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_aggregate_init.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_set>

namespace ir {
namespace detail {
namespace {

using ast_helpers::child_at;

struct InitializerCheck {
    Module& module;
    SymbolTable& st;
    const Function* fn = nullptr;   // the instance that is read; null: the code outside of templates
    std::unordered_set<const ::Node*> read_bodies;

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
    void judge(const ::Node* written, const ::Node* init, const Scope* s, bool returned = false) {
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
        const bool unmade = error ? error == kNoConstructorForList : !braced && construction_provably_ill_formed(st, made, s);
        if (unmade)
            report(*at, "no initialization of " + (cls ? "'" + std::string(cls->name) + "'" : std::string("the array"))
                            + " from this initializer");
        else if (error)
            report(*at, error);
    }

    // `T()`, `new T`, `T x{}`: only a default constructor makes the object ([dcl.init.general]/7, /9), and nothing a
    // reference. A class without one takes `{}` for an empty std::initializer_list ([dcl.init.list]/3.6).
    void value_initialized(const ::Node& at, const ::Node& type, const Scope* s, bool braced = false) {
        if (type.kind == NodeKind::ReferenceType)
            return braced ? void() : report(at, "a reference is initialized without a value");
        if (type.kind == NodeKind::NameRef && type.text.substr(0, 12) == "__CoroFrame_") return;
        const char* const error = semantics::default_initialization_error(type, /*const_rule=*/false, st, s);
        if (error && !(braced && error == semantics::kNoDefaultConstructor)) report(at, error);
    }

    // `returned`: what the function around `n` returns, null where that is not written.
    void read(const ::Node& n, const Scope* s, const ::Node* returned) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::DecltypeExpr) return;
        if (const Scope* const own = st.scope_for(&n)) s = own;
        switch (n.kind) {
        case NodeKind::VarDecl: {
            // `C C::one{1};` is written in the scope of the class ([class.static.data]/4).
            const ::Node* const name = child_at(n, 1);
            const bool of_class = name && name->kind == NodeKind::QualifiedName;
            const Scope* const at = !of_class ? s : name->resolved_decl ? name->resolved_decl->owning_scope : nullptr;
            if (at) judge(child_at(n, 0), child_at(n, 2), at);
            break;
        }
        case NodeKind::CallExpr:
            if (n.children.size() == 2 && names_type(child_at(n, 0))) judge(child_at(n, 0), child_at(n, 1), s);
            break;
        case NodeKind::NewExpr: {
            const std::size_t at = n.is_pack ? 1 : 0;   // behind the arguments of a placement
            if (n.children.size() == at + 2) judge(child_at(n, at), child_at(n, at + 1), s);
            else if (n.children.size() == at + 1 && child_at(n, at)) value_initialized(n, *child_at(n, at), s);
            break;
        }
        case NodeKind::ParamDecl:   // that of an instance is made where a call uses it
            if (!fn) judge(child_at(n, 0), child_at(n, 2), s);
            break;
        case NodeKind::MemInit: {
            const ::Node* const target = child_at(n, 0);
            const Declaration* const member = target ? target->resolved_decl : nullptr;
            if (member && member->kind == DeclKind::Variable && member->ast_node && member->ast_node->kind == NodeKind::VarDecl)
                judge(child_at(*member->ast_node, 0), child_at(n, 1), s);
            else if (names_type(target))
                judge(target, child_at(n, 1), s);
            break;
        }
        case NodeKind::ReturnStmt:
            if (returned && child_at(n, 0) && child_at(n, 0)->kind == NodeKind::InitList)
                judge(returned, child_at(n, 0), s, /*returned=*/true);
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
            break;
        default:
            break;
        }
        for (const auto& c : n.children)
            if (c) read(*c, s, returned);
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
        if (!body || v.read_bodies.count(body) || tree_has_dependent_name_ref(*body)) continue;
        v.fn = f.get();
        if (body->kind != NodeKind::ClassDecl) v.read(*body, st.scope_for(body), nullptr);
        // An implicit function has the class here; a constructor that copies uses no default member initializer.
        const ::Node* const cls = f->is_constructor && f->owning_class ? f->owning_class->ast_back : nullptr;
        if (cls && cls->kind == NodeKind::ClassDecl && (body->kind == NodeKind::CtorDef || f->params.size() == 1))
            v.read_members(*cls, body->kind == NodeKind::CtorDef ? body : nullptr);
    }
}

}  // namespace detail
}  // namespace ir
