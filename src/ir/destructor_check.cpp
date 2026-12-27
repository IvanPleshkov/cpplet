// [class.dtor]/15: a program that destroys an object whose destructor is deleted, or not
// accessible where that is done, is ill-formed. The lowering writes each such call down -- for a
// variable, a temporary, a member or base that a constructor or a destructor is responsible for,
// an object with static storage -- so one walk over the lowered module sees them all; it adds the
// places where the standard says "potentially invoked" and nothing is called: the result object of
// a `return` ([stmt.return]/2), an array made by `new` ([expr.new]), an exception object
// ([except.throw]), an element of an aggregate ([dcl.init.aggr]) and what `delete` destroys.
//
// Asked in bodies that the program wrote: an implicit or defaulted constructor or destructor that
// would have to call such a destructor is deleted itself, which its users are told.
#include "ir/callable_select.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/lower_internal.h"
#include "parser/ast.h"
#include "semantics/intrinsics.h"
#include "semantics/operand_validity.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_member_access.h"

#include <cstddef>
#include <functional>
#include <string>
#include <unordered_map>

namespace ir {
namespace detail {
namespace {

struct DestructionCheck {
    Module& module;
    SymbolTable& st;
    const Function* fn = nullptr;
    const Scope* from = nullptr;   // where it is written; null: not known
    bool from_class = false;       // of `fn` only the class is known

    struct Verdict {
        const Declaration* cls = nullptr;
        semantics::DestructorFacts facts;
    };
    std::unordered_map<const Class*, Verdict> verdicts;

    const Verdict& verdict(const Class& c) {
        auto [it, fresh] = verdicts.try_emplace(&c);
        Verdict& v = it->second;
        // A closure may hold a copy of what its body only names in `sizeof`.
        if (!fresh || c.incomplete || !c.ast_back || class_is_lambda_closure(&c)
            || c.leaf.substr(0, 12) == "__CoroFrame_") return v;
        const Scope* const scope = st.scope_for(c.ast_back);
        v.cls = scope ? scope->owning_decl : nullptr;
        if (v.cls) v.facts = semantics::destructor_facts(v.cls, st);
        return v;
    }

    // A step that a constructor or destructor takes for a member or a base has no place of its own.
    void report(const IrNode& at, std::string text) {
        const Class* const c = fn ? fn->owning_class : nullptr;
        const bool of_class = c && at.start_loc.line == c->start_loc.line && at.start_loc.column == c->start_loc.column;
        const SourceLocation loc = !of_class ? at.start_loc
            : fn->out_of_line_definition ? fn->out_of_line_definition->start_loc : fn->start_loc;
        Module::UntypedSite site;
        site.line = loc.line;
        site.column = loc.column;
        site.tu_index = at.tu_index;
        site.fn = fn;
        site.needs_use_proof = true;
        site.text = std::move(text);
        for (const Module::UntypedSite& s : module.deferred_error_sites)
            if (s.fn == fn && s.line == site.line && s.tu_index == site.tu_index) return;
        module.deferred_error_sites.push_back(std::move(site));
    }

    // An object of the type is destroyed at `at`; `of_base`: as a base class of one.
    void destroyed(TypePtr type, const IrNode& at, bool of_base = false) {
        while (type && type->kind == TypeKind::Array) type = type->array.elem;
        if (!type || type->kind != TypeKind::Struct || !type->class_def) return;
        const Class& c = *type->class_def;
        const Verdict& v = verdict(c);
        if (!v.cls || !v.facts.known) return;
        if (v.facts.deleted) {
            std::string text = "call to deleted destructor of '" + std::string(c.name) + "'";
            if (!v.facts.declared_deleted)
                text += " (implicitly deleted: that of a base class or a member cannot be called, "
                        "or a union would have to call it)";
            report(at, std::move(text));
        } else if (!(of_base && v.facts.access == KeywordId::Protected)
                   && !(from_class && class_has_any_friend(*v.cls->ast_node))
                   && destructor_provably_inaccessible(*v.cls, v.facts.access, from)) {
            report(at, std::string("calling a ") + (v.facts.access == KeywordId::Private ? "private" : "protected")
                           + " destructor of class '" + std::string(c.name) + "'");
        }
    }

    bool of_abstract_class() {
        const Class* const c = fn ? fn->owning_class : nullptr;
        const Declaration* const cls = c ? verdict(*c).cls : nullptr;
        bool waits = false;
        return cls && (semantics::class_is_abstract(*cls, st, waits) || waits);
    }

    // `~C(&object)`
    void call(const IrNode& n) {
        const Class* const c = n.callee->owning_class;
        if (!c) return;
        const IrNode* object = n.children.empty() ? nullptr : n.children[0].get();
        if (object && object->kind == IrKind::UnaryOp && object->un_op == UnOp::AddrOf && !object->children.empty())
            object = object->children[0].get();
        // A constructor of a union has a member destroyed by nobody.
        if (fn && fn->is_constructor && object && object->kind == IrKind::FieldAccess && object->class_ref
            && object->field_index < object->class_ref->field_union_rep.size()
            && object->class_ref->field_union_rep[object->field_index] >= 0) return;
        const bool of_base = fn && fn->owning_class && c != fn->owning_class
            && callable_select::class_is_base_of(c, fn->owning_class);
        destroyed(module.types.struct_of(const_cast<Class*>(c)), n, of_base);
    }

    static bool frees_without_destroying(const Class& c) {
        for (const Function* m : c.methods)
            if (m && m->name == "operator delete" && m->params.size() > 1 && m->params[1] && m->params[1]->type
                && m->params[1]->type->kind == TypeKind::Struct) return true;
        return false;
    }

    void walk(const IrNode& n) {
        switch (n.kind) {
        case IrKind::Call:
            if (n.callee && n.callee->is_destructor) call(n);
            break;
        case IrKind::VarDecl:
            if (n.var_ref && n.var_ref->name.substr(0, 2) != "__") destroyed(n.var_ref->type, n);
            break;
        case IrKind::Catch:
            if (n.var_ref) destroyed(n.var_ref->type, n);
            break;
        case IrKind::Return:
            if (fn && !n.children.empty() && n.children[0]) destroyed(fn->return_type, n);
            break;
        case IrKind::Throw:
            if (!n.children.empty()) destroyed(n.type, n);
            break;
        case IrKind::Delete: {
            const TypePtr p = n.children.empty() || !n.children[0] ? nullptr : n.children[0]->type;
            if (n.int_value == 2 || !p || p->kind != TypeKind::Pointer || !p->pointee) break;
            if (p->pointee->kind == TypeKind::Struct && p->pointee->class_def && n.int_value == 0
                && n.field_index != 1 && frees_without_destroying(*p->pointee->class_def)) break;
            destroyed(p->pointee, n);
            break;
        }
        case IrKind::New:
            if ((n.int_value == 0 || n.int_value == 6) && !n.children.empty() && n.type) destroyed(n.type->pointee, n);
            break;
        case IrKind::Construct:
            if (n.callee || !n.class_ref || class_is_lambda_closure(n.class_ref)) break;
            for (std::size_t i = 0; i < n.class_ref->fields.size(); ++i)
                if (i >= n.class_ref->field_union_rep.size() || n.class_ref->field_union_rep[i] < 0)
                    destroyed(n.class_ref->fields[i].type, n, !n.class_ref->fields[i].type_ast);
            break;
        case IrKind::If:
            // The virtual bases of an abstract class belong to the object that it is a base of ([class.dtor]/15).
            if (!n.children.empty() && n.children[0] && n.children[0]->kind == IrKind::VarRef && n.children[0]->var_ref
                && n.children[0]->var_ref->name == "__most_derived" && of_abstract_class()) return;
            // The arms of an `if constexpr` that are, or may be, discarded.
            for (std::size_t i = 0; i < n.children.size(); ++i)
                if (n.children[i] && (i == 0 || i > 2 || !(n.int_value & (std::int64_t{1} << (i - 1))))) walk(*n.children[i]);
            for (const auto& c : n.cleanup) if (c) walk(*c);
            return;
        default:
            break;
        }
        for (const auto& c : n.children) if (c) walk(*c);
        for (const auto& c : n.cleanup) if (c) walk(*c);
    }
};

// Where the function is written.
void place(DestructionCheck& v, const Function& f) {
    v.fn = &f;
    v.from = v.st.scope_for(f.ast_back);
    v.from_class = !v.from && f.owning_class && f.owning_class->ast_back;
    if (v.from_class) v.from = v.st.scope_for(f.owning_class->ast_back);
}

// A body that the program wrote, not one the class gets nor that of a template.
bool judged(const Function& f) {
    return f.ast_back && f.ast_back->kind != NodeKind::ClassDecl && !f.implicitly_deleted
        && !f.ast_back->is_deleted && !callable_select::is_explicitly_defaulted(&f)
        && !tree_has_dependent_name_ref(*f.ast_back);
}

}  // namespace

void record_invalid_destructions(
    Module& m, SymbolTable& st, const std::function<const Declaration*(const ::Node&)>& declaration_of) {
    DestructionCheck v{m, st};
    for (const auto& f : m.functions) {
        if (!f || !f->body || !judged(*f)) continue;
        place(v, *f);
        v.walk(*f->body);
    }
    // Objects with static storage: that of a function is judged with it.
    std::unordered_map<const Variable*, const Function*> declared_in;
    for (const auto& d : m.static_local_dtors) if (d.object) declared_in.emplace(d.object, nullptr);
    if (!declared_in.empty())
        for (const auto& f : m.functions)
            if (f)
                for (const auto& l : f->locals)
                    if (const auto it = declared_in.find(l.get()); it != declared_in.end()) it->second = f.get();
    for (const auto& d : m.static_local_dtors) {
        if (!d.stmt) continue;
        v.fn = nullptr;
        v.from = nullptr;
        v.from_class = false;
        if (d.object) {
            const Function* const f = declared_in[d.object];
            if (!f || !judged(*f)) continue;
            place(v, *f);
        } else if (!d.global || d.global->definition_on_use || d.global->declared_only
                   || d.global->name.find('<') != std::string_view::npos) {
            continue;
        } else if (d.global->ast_back) {
            const Declaration* const var = declaration_of(*d.global->ast_back);
            v.from = var ? var->owning_scope : nullptr;
        }
        v.walk(*d.stmt);
    }
}

}  // namespace detail
}  // namespace ir
