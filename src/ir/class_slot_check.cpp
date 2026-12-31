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
//
// And a scoped enumeration (#3447): it converts to no other type, and the built-in
// operators but the comparison of two values of one enumeration take none
// ([conv.prom], [conv.integral]). The value of a cast has the type of the cast here,
// so a value that still has the enumeration's type was not cast.
#include "ir/callable_select.h"
#include "ir/exception_rules.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/lower_internal.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"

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

    // ---- enumerations ------------------------------------------------

    static TypePtr number_type(TypePtr t) {
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && !t->member_of && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool || t->kind == TypeKind::Float)
            ? t : nullptr;
    }
    // The type of the arithmetic or enumeration value `v`, null where it is another or not known.
    static TypePtr number_of(const IrNode* v) {
        return v && v->kind != IrKind::Placeholder ? number_type(v->type) : nullptr;
    }
    static bool scoped(TypePtr t) { return t && t->enum_of && !callable_select::is_unscoped_enumeration(t); }
    static std::string named(TypePtr t) {
        const ::Node* const name = t->enum_of ? ast_helpers::enum_decl_parts(*static_cast<const ::Node*>(t->enum_of)).name : nullptr;
        return "'" + (name ? std::string(name->text) : type_name(t)) + "'";
    }

    // `value` becomes an object of the type `slot`. `known`: the place takes no `{1}`, which names a value of an enumeration.
    void check_number(const IrNode& at, TypePtr slot, const IrNode* value, bool known = false) {
        const TypePtr to = number_type(slot), from = number_of(value);
        if (!to || !from || callable_select::maybe_same_enumeration(from, to) || !(scoped(from) || (known && to->enum_of))) return;
        file(at, "no viable conversion from " + named(from) + " to " + named(to), true);
    }
    static bool initialized_without_braces(const Variable& v) {
        const ::Node* const d = v.ast_back;
        return d && d->kind == NodeKind::VarDecl && d->children.size() > 2 && d->children[2]
            && d->children[2]->kind != NodeKind::InitList;
    }
    // `e = 1;` and `new (p) E(1)`, not `e = {1};` nor `new (p) E{1}`.
    static bool assigned_without_braces(const IrNode& n) {
        const ::Node* const a = n.ast_back;
        if (!a) return false;
        return std::none_of(a->children.begin(), a->children.end(), [](const NodePtr& c) {
            return c && (c->kind == NodeKind::InitList || c->kind == NodeKind::Block); });
    }
    void check_condition(const IrNode& n) {
        const IrNode* const e = n.children.empty() ? nullptr : n.children[n.kind == IrKind::For ? 1 : 0].get();
        if (const TypePtr t = number_of(e); scoped(t)) file(*e, "no viable conversion from " + named(t) + " to 'bool'", true);
    }
    void check_operator(const IrNode& n) {
        const TypePtr l = number_of(n.children[0].get());
        if (n.kind == IrKind::UnaryOp) {
            const bool steps = n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec || n.un_op == UnOp::PostInc || n.un_op == UnOp::PostDec;
            if (l && n.un_op != UnOp::AddrOf && n.un_op != UnOp::Deref && (scoped(l) || (steps && l->enum_of)))
                file(n, "invalid operand of the type " + named(l) + ": no built-in operator takes " + (scoped(l) ? "a scoped " : "this ")
                    + "enumeration", true);
            return;
        }
        const TypePtr r = number_of(n.children[1].get());
        const bool compares = n.bin_op == BinOp::Eq || n.bin_op == BinOp::Ne || n.bin_op == BinOp::Lt || n.bin_op == BinOp::Le
            || n.bin_op == BinOp::Gt || n.bin_op == BinOp::Ge;
        if (compares ? !l || !r || !(scoped(l) || scoped(r)) || callable_select::maybe_same_enumeration(l, r)
                     : !scoped(l) && !scoped(r)) return;
        const auto say = [](TypePtr t) { return t ? named(t) : std::string("this type"); };
        file(n, "invalid operands of the types " + say(l) + " and " + say(r)
            + ": a scoped enumeration is only compared, with a value of its own type", true);
    }
    // `e += 1` is `e = e + 1`, a number that no enumeration takes ([expr.assign]/6). True: said.
    bool check_compound(const IrNode& n) {
        const ::Node* const a = n.ast_back;
        if (!a || a->kind != NodeKind::BinaryOp || a->punct_id == PunctuatorId::Assign || n.children.size() != 2) return false;
        const TypePtr to = number_of(n.children[0].get());
        const IrNode* value = n.children[1].get();
        while (value && value->kind == IrKind::Convert && !value->from_cast && value->children.size() == 1)
            value = value->children[0].get();
        if (!to || !to->enum_of || !value || value->kind != IrKind::BinaryOp || value->ast_back != a) return false;
        const TypePtr from = number_of(value);
        if (!from || from->enum_of) return false;
        file(n, "no viable conversion from " + named(from) + " to " + named(to), true);
        return true;
    }
    void check_enumerations(const IrNode& n) {
        const auto child = [&](std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; };
        switch (n.kind) {
        case IrKind::BinaryOp:
            if (n.children.size() == 2) check_operator(n);
            break;
        case IrKind::UnaryOp:
            if (n.children.size() == 1) check_operator(n);
            break;
        case IrKind::If: case IrKind::While: case IrKind::DoWhile: case IrKind::For:
            if (n.children.size() > 1) check_condition(n);
            break;
        case IrKind::Ternary: {
            if (n.children.size() != 3) break;
            check_condition(n);
            const TypePtr a = number_of(child(1)), b = number_of(child(2));
            if (a && b && (scoped(a) || scoped(b)) && !callable_select::maybe_same_enumeration(a, b))
                file(n, "the operands of `? :` have the types " + named(a) + " and " + named(b), true);
            break;
        }
        case IrKind::Subscript:
            if (const TypePtr t = number_of(child(1)); scoped(t))
                file(*child(1), "a subscript of the type " + named(t) + " is no integer", true);
            break;
        case IrKind::VarDecl: case IrKind::Materialize:
            if (n.var_ref) check_number(n, n.var_ref->type, child(0), n.kind == IrKind::VarDecl && initialized_without_braces(*n.var_ref));
            break;
        case IrKind::Assign:
            if (check_compound(n)) break;
            check_number(n, number_of(child(0)), child(1),
                         !n.ctor_init_storage && fn && !fn->is_constructor && assigned_without_braces(n));
            break;
        case IrKind::Convert:
            // One that no cast has written.
            if (!n.from_cast) check_number(n, n.type, child(0));
            break;
        case IrKind::Return:
            check_number(n, fn ? fn->return_type : nullptr, child(0), true);
            break;
        case IrKind::Call: case IrKind::VirtualCall:
            for (std::size_t i = 0; n.callee && n.callee->intrinsic == Intrinsic::None && i < n.children.size()
                     && i < n.callee->params.size(); ++i)
                if (n.callee->params[i]) check_number(n, n.callee->params[i]->type, child(i), true);
            break;
        default:
            break;
        }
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

    // `auto x = S::f;`: a non-static member function is named for a call or for `&S::f` alone ([expr.prim.id.general]/3),
    // whose value has the type of a pointer to a member (not that of an instance, `&S::f<int>`). The operator of a closure
    // stands for its conversion.
    void check_function_name(const IrNode& n) {
        const Function* const f = n.kind == IrKind::FuncAddr ? n.callee : nullptr;
        if (!f || !f->owning_class || f->is_static || f->is_constructor || f->name.find('<') != std::string_view::npos
            || !f->ast_back || !n.type
            || n.type->kind != TypeKind::Pointer || n.type->member_of || f->name.substr(0, 8) == "operator"
            || ast_helpers::has_explicit_object_parameter(*f->ast_back)) return;
        file(n, "invalid use of the non-static member function '" + std::string(f->name) + "'");
    }

    void walk(const IrNode& n) {
        check_enumerations(n);
        check_function_name(n);
        // The arms of an `if constexpr` whose condition has no value here: one of them is discarded.
        if (n.kind == IrKind::If && n.bool_value) {
            if (!n.children.empty() && n.children[0]) walk(*n.children[0]);
            return;
        }
        // A defaulted `auto operator<=>` is given a guessed category as its
        // return type (derive_comparison_ops.cpp): no proof.
        if (n.kind == IrKind::Return && !n.children.empty()
            && fn->name.find("operator<=>") == std::string_view::npos
            && written_as_plain_name(fn->ret_type_ast)) {
            check(n, fn->return_type, n.children[0].get());
        }
        if (n.kind == IrKind::Call && n.callee) {
            // An instance is called `S::operator+=<int>`.
            if (n.callee->name.find("operator") != std::string_view::npos
                && callable_select::is_deleted_function(n.callee))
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
