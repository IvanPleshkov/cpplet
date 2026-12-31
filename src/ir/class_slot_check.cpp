// #810 — a class object handed to a slot of an UNRELATED class, at the
// positions `verify_class_into_scalar_stores` (lower_byval.cpp) does not
// walk: the operand of a `return`, an argument of a by-value parameter
// (a default argument and a call through a lambda included) and a default
// member initializer. [dcl.init.general]/16.7: copy-initialisation of a
// class from another class goes through a constructor or a conversion
// function, each of which lowers to a call; an operand that still has the
// SOURCE class at the slot therefore had none, and the interpreter copied
// its bytes. `B r(A a) { return a; }` is the program's error.
//
// One walk over the lowered module sees ordinary functions, lambdas and
// template instances alike. A site is filed with its function in
// `Module::deferred_error_sites`, which the driver reports only for a body
// `drop_unreferenced_instance_bodies` kept ([temp.inst]/3).
// One-sided: both types proven, by the predicates that verifier shares.
//
// The same walk finds the call of a deleted operator function (#1377): `-a`,
// `a[i]`, `a + b` are resolved like a call by name, but only that one is
// refused where it is lowered.
#include "ir/callable_select.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/lower_internal.h"
#include "parser/ast.h"

#include <cstddef>
#include <functional>
#include <string>

namespace ir {
namespace detail {
namespace {

// The type written at `t` is a class's own name (cv peeled): no `auto`,
// `decltype` or member of another class, whose lowered type may be a
// deduction this check must not judge.
bool written_as_plain_name(const ::Node* t) {
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t && (t->kind == NodeKind::NameRef || t->kind == NodeKind::TemplateId);
}

struct ClassSlotCheck {
    Module& module;
    const Function* fn = nullptr;

    // The class of the object `value` provably is; null when its type is
    // not certain. An ownership temporary (`&tmp`) is read through.
    static const Class* value_class(const IrNode* value) {
        if (value && value->kind == IrKind::UnaryOp && value->un_op == UnOp::AddrOf
            && !value->children.empty()) {
            value = value->children[0].get();
        }
        for (const IrNode* v = value; v;
             v = v->children.empty() || v->kind == IrKind::Construct
                 ? nullptr : v->children[0].get()) {
            if (v->from_cast) return nullptr;
        }
        if (!value || !value->type) return nullptr;
        TypePtr t = value->type;
        if (t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || t->kind != TypeKind::Struct) return nullptr;
        if (ir_value_type_is_certain(value)) return t->class_def;
        if (value->kind == IrKind::LValueToRValue && !value->children.empty()) {
            return value_class(value->children[0].get());
        }
        if (value->kind == IrKind::Ternary && value->children.size() == 3) {
            const Class* a = value_class(value->children[1].get());
            return a && a == value_class(value->children[2].get()) ? a : nullptr;
        }
        // A call of a function whose return type is written as a class name.
        if (value->kind == IrKind::Call && value->callee && value->callee->return_type
            && value->callee->return_type->kind == TypeKind::Struct
            && value->callee->return_type->class_def == t->class_def
            && written_as_plain_name(value->callee->ret_type_ast)) {
            return t->class_def;
        }
        return nullptr;
    }

    void check(const IrNode& at, TypePtr slot, const IrNode* value) {
        if (!slot || slot->kind != TypeKind::Struct) return;
        const Class* to = slot->class_def;
        const Class* from = value_class(value);
        // One name under two `Class*` is one type (the #1024 decoys).
        if (!to || !from || to == from || to->name == from->name) return;
        if (callable_select::class_is_base_of(to, from)
            || callable_select::class_is_base_of(from, to)
            || class_converts_somehow(from) || class_is_lambda_closure(from)
            || class_is_lambda_closure(to)
            || callable_select::class_declares_ctor_template(to)) {
            return;
        }
        file(at, "no viable conversion from '" + std::string(from->name)
            + "' to '" + std::string(to->name)
            + "' (no constructor of the destination takes it, and it has no "
              "conversion function)");
    }

    // `P p(s.a)` with `P(int&)` and a bit-field `a`: the reference was given a temporary with the value, and what
    // is written through it is lost. A function called by its name is refused where it is lowered (`bind_ref`).
    void check_bit_field(const Function& callee, std::size_t i, const IrNode* arg) {
        const Variable* const p = i < callee.params.size() ? callee.params[i].get() : nullptr;
        if (!arg || !p || !p->type || p->type->kind != TypeKind::Reference || p->type->ref_is_rvalue) return;
        const auto inner = [&](IrKind kind) { return arg->kind == kind && !arg->children.empty() && arg->children[0]; };
        if (!inner(IrKind::UnaryOp) || arg->un_op != UnOp::AddrOf) return;
        arg = arg->children[0].get();
        if (!inner(IrKind::Materialize)) return;
        const IrNode& at = *arg;
        arg = arg->children[0].get();
        while (inner(IrKind::Convert)) arg = arg->children[0].get();
        if (!inner(IrKind::LValueToRValue) || !Lowerer::is_bit_field_for_nonconst_parameter(*arg->children[0], callee, i))
            return;
        file(at, "a non-const lvalue reference cannot bind a bit-field ([dcl.init.ref]/5, [class.bit]/3)", true);
    }

    void file(const IrNode& at, std::string text, bool unless_reported = false) {
        Module::UntypedSite site;
        site.line = at.start_loc.line;
        site.column = at.start_loc.column;
        site.tu_index = at.tu_index;
        site.fn = fn;
        site.needs_use_proof = true;
        site.unless_reported = unless_reported;
        site.text = std::move(text);
        for (const Module::UntypedSite& s : module.deferred_error_sites) {
            // `X g(Y{7});` whose constructor lookup failed is already filed,
            // at the `(`.
            if (fn ? s.fn == fn && s.line == site.line && s.column == site.column
                   : s.line == site.line && s.tu_index == site.tu_index) {
                return;
            }
        }
        module.deferred_error_sites.push_back(std::move(site));
    }

    void walk(const IrNode& n) {
        // A defaulted `auto operator<=>` is given a guessed category as its
        // return type (derive_comparison_ops.cpp): no proof.
        if (n.kind == IrKind::Return && !n.children.empty()
            && fn->name.find("operator<=>") == std::string_view::npos
            && written_as_plain_name(fn->ret_type_ast)) {
            check(n, fn->return_type, n.children[0].get());
        }
        if (n.kind == IrKind::Call && n.callee) {
            if (n.callee->name.substr(0, 8) == "operator" && callable_select::is_deleted_function(n.callee))
                file(n, "call to deleted function '" + std::string(n.callee->name) + "'", true);
            const std::size_t count = n.callee->params.size();
            for (std::size_t i = 0; i < n.children.size() && i < count; ++i) {
                const Variable* p = n.callee->params[i].get();
                if (p) check(n, p->type, n.children[i].get());
                check_bit_field(*n.callee, i, n.children[i].get());
            }
        }
        if (n.kind == IrKind::Construct && n.callee)
            for (std::size_t i = 0; i < n.children.size(); ++i) check_bit_field(*n.callee, i + 1, n.children[i].get());
        for (const auto& c : n.children) if (c) walk(*c);
        for (const auto& c : n.cleanup) if (c) walk(*c);
    }
};

}  // namespace

void record_unrelated_class_slots(
    Module& m, const std::function<bool(const Class*)>& origin_unproven) {
    ClassSlotCheck v{m};
    for (const auto& fn : m.functions) {
        if (!fn || !fn->body) continue;
        if (fn->ast_back && tree_has_dependent_name_ref(*fn->ast_back)) continue;
        v.fn = fn.get();
        v.walk(*fn->body);
    }
    v.fn = nullptr;
    // A default member initializer of an ordinary class. A class template's
    // is instantiated only when something uses it ([temp.inst]/3), which
    // the module does not record: not judged, nor is that of a class whose
    // origin is lost.
    for (const auto& c : m.classes) {
        if (!c || c->field_init_ir.empty()
            || c->name.find('<') != std::string_view::npos
            || origin_unproven(c.get())) {
            continue;
        }
        for (std::size_t i = 0; i < c->field_init_ir.size() && i < c->fields.size(); ++i) {
            const IrNode* init = c->field_init_ir[i].get();
            if (init) v.check(*init, c->fields[i].type, init);
        }
    }
    // A namespace-scope variable of an ordinary type, likewise.
    for (const auto& g : m.globals) {
        if (g && g->init && g->name.find('<') == std::string_view::npos) {
            v.check(*g->init, g->type, g->init.get());
        }
    }
}

}  // namespace detail
}  // namespace ir
