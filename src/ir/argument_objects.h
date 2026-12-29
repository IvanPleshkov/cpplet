#pragma once

#include "ir/ir.h"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

namespace ir {

// Does the evaluation of a call leave alone the objects that its arguments lead to? An immediate invocation may be
// given the address of a variable whose value is no constant, or a reference to it, as long as it neither reads nor
// writes that variable ([expr.const]/5): `consteval int size(const int (&a)[N]) { return N; }`.
//
// One-sided: false where that is not proven. A pointer that is read from an object leads to any object at all.
class LeavesArgumentObjectsAlone {
public:
    // `outer[i]`: the parameter `i` is a reference or a pointer that leads to an object of the caller.
    bool operator()(const Function& f, const std::vector<bool>& outer) {
        return outer.size() == f.params.size() && call_leaves_alone(f, outer);
    }

private:
    // The activation of a function: `outer[i]` when its parameter `i` leads to an object of the caller.
    struct Activation {
        const Function& f;
        const std::vector<bool>& outer;
        bool leads_outside(const Variable& v) const {
            for (std::size_t i = 0; i < f.params.size(); ++i) if (f.params[i].get() == &v) return outer[i];
            return true;
        }
    };

    static bool leads_somewhere(const Type& t) { return t.kind == TypeKind::Reference || t.kind == TypeKind::Pointer; }
    static bool is_pointer(const IrNode& n) { return !n.type || n.type->kind == TypeKind::Pointer; }

    static bool is_place(const IrNode& n) {
        return n.kind == IrKind::VarRef || n.kind == IrKind::GlobalRef || n.kind == IrKind::FieldAccess
            || n.kind == IrKind::Subscript || n.kind == IrKind::MemberPtrAccess
            || (n.kind == IrKind::UnaryOp && n.un_op == UnOp::Deref);
    }

    // Is the object that `place` names one of the evaluation itself, or a constant?
    static bool is_own(const IrNode& place, const Activation& in) {
        const IrNode* const object = place.children.empty() ? nullptr : place.children[0].get();
        switch (place.kind) {
        case IrKind::VarRef:
            return place.var_ref && place.var_ref->type && !place.var_ref->is_static && !place.var_ref->is_thread_local
                && (place.var_ref->type->kind != TypeKind::Reference || !in.leads_outside(*place.var_ref));
        case IrKind::GlobalRef:
            return place.global_ref && place.global_ref->is_constexpr && place.global_ref->type
                && place.global_ref->type->kind != TypeKind::Reference;
        case IrKind::FieldAccess: {
            const Class* const cls = place.class_ref;
            const auto i = static_cast<std::size_t>(place.field_index);
            return object && cls && i < cls->fields.size() && cls->fields[i].type
                && cls->fields[i].type->kind != TypeKind::Reference && is_own(*object, in);
        }
        case IrKind::Subscript:
            return object && object->type && object->type->kind == TypeKind::Array && is_own(*object, in);
        case IrKind::UnaryOp:   // `this->m`
            return place.un_op == UnOp::Deref && object && object->kind == IrKind::VarRef && object->var_ref
                && object->var_ref->name == "this" && !in.leads_outside(*object->var_ref);
        case IrKind::Materialize: case IrKind::Construct:
            return true;
        default:
            return false;
        }
    }

    // Does an argument for a parameter of the type `t` lead to an object of the caller of this activation?
    static bool leads_outside(const IrNode& argument, const Type& t, const Activation& in) {
        if (t.kind == TypeKind::Reference && argument.kind != IrKind::UnaryOp) return !is_own(argument, in);
        if (argument.kind == IrKind::NullPtrConst) return false;
        if (argument.kind == IrKind::VarRef && argument.var_ref && argument.var_ref->name == "this")
            return in.leads_outside(*argument.var_ref);
        if (argument.kind == IrKind::UnaryOp && argument.un_op == UnOp::AddrOf && !argument.children.empty()
            && argument.children[0]) return !is_own(*argument.children[0], in);
        return true;
    }

    // `value`: the expression gives a value, for which an object that it names is read.
    bool is_quiet(const IrNode* e, const Activation& in, bool value) {
        if (!e) return true;
        const IrNode& n = *e;
        if (value && is_place(n) && !is_own(n, in)) return false;
        const auto parts = [&](bool values) {
            return std::all_of(n.children.begin(), n.children.end(),
                               [&](const IrNodePtr& c) { return is_quiet(c.get(), in, values); })
                && std::all_of(n.cleanup.begin(), n.cleanup.end(),
                               [&](const IrNodePtr& c) { return is_quiet(c.get(), in, false); });
        };
        switch (n.kind) {
        case IrKind::IntConst: case IrKind::FloatConst: case IrKind::BoolConst: case IrKind::NullPtrConst:
        case IrKind::StringConst: case IrKind::IsConstantEvaluated: case IrKind::Break: case IrKind::Continue:
            return true;
        case IrKind::VarRef:
            return n.var_ref && !n.var_ref->is_static && !n.var_ref->is_thread_local;
        case IrKind::GlobalRef:
            return n.global_ref && n.global_ref->is_constexpr;
        case IrKind::FieldAccess:
            return parts(false);
        case IrKind::Subscript:
            return n.children.size() == 2 && n.children[0] && n.children[0]->type
                && n.children[0]->type->kind == TypeKind::Array && parts(false);
        case IrKind::LValueToRValue:
            return n.children.size() == 1 && is_quiet(n.children[0].get(), in, /*value=*/true);
        case IrKind::UnaryOp:
            if (n.children.size() != 1 || !n.children[0]) return false;
            if (n.un_op == UnOp::AddrOf || n.un_op == UnOp::Deref) return is_quiet(n.children[0].get(), in, false);
            return !is_pointer(*n.children[0]) && is_quiet(n.children[0].get(), in, true);
        case IrKind::BinaryOp:
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) return false;
            // The order of the addresses of two variables is not known, nor a step out of an object.
            if ((is_pointer(*n.children[0]) || is_pointer(*n.children[1])) && n.bin_op != BinOp::Eq && n.bin_op != BinOp::Ne
                && n.bin_op != BinOp::LogicalAnd && n.bin_op != BinOp::LogicalOr) return false;
            return parts(true);
        case IrKind::Convert:
            return (n.int_value == 0 || n.int_value == 2 || n.int_value == 3) && n.type && n.children.size() == 1
                && n.children[0] && n.children[0]->type && (n.type->kind == TypeKind::Bool || n.type->kind == n.children[0]->type->kind
                    || (!is_pointer(n) && !is_pointer(*n.children[0]))) && parts(false);
        case IrKind::Assign:
            return n.children.size() == 2 && n.children[0] && is_own(*n.children[0], in)
                && is_quiet(n.children[0].get(), in, true) && is_quiet(n.children[1].get(), in, true);
        case IrKind::Return:
            return n.children.empty()
                || is_quiet(n.children[0].get(), in, !in.f.return_type || in.f.return_type->kind != TypeKind::Reference);
        case IrKind::VarDecl:
            return n.var_ref && n.var_ref->type && !n.var_ref->is_static && !n.var_ref->is_thread_local
                && parts(n.var_ref->type->kind != TypeKind::Reference);
        case IrKind::Ternary: case IrKind::ExprBlock: case IrKind::Block: case IrKind::If: case IrKind::While:
        case IrKind::DoWhile: case IrKind::For: case IrKind::ExprStmt:
            return parts(value);
        case IrKind::Materialize:
            return parts(true);
        case IrKind::Call:
            return n.callee && passes(n, *n.callee, 0, {}, in);
        case IrKind::Construct:
            return n.callee ? passes(n, *n.callee, 1, {false}, in) : parts(true);
        default:
            return false;
        }
    }

    // The children of `n` are for the parameters of `f` from `first` on; `outer` says it of those before.
    bool passes(const IrNode& n, const Function& f, std::size_t first, std::vector<bool> outer, const Activation& in) {
        if (first + n.children.size() != f.params.size()) return false;
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const Variable* const p = f.params[first + i].get();
            const IrNode* const argument = n.children[i].get();
            if (!p || !p->type || !argument) return false;
            const bool leads = leads_somewhere(*p->type);
            // The caller makes the object that a parameter of class type is, and passes its address.
            const bool by_address = !leads && argument->type && argument->type->kind == TypeKind::Reference;
            if (!is_quiet(argument, in, p->type->kind != TypeKind::Reference && !by_address)) return false;
            outer.push_back(leads && leads_outside(*argument, *p->type, in));
        }
        return call_leaves_alone(f, outer);
    }

    bool call_leaves_alone(const Function& f, const std::vector<bool>& outer) {
        const auto [it, fresh] = answers_.try_emplace({&f, outer}, true);   // a recursion adds nothing
        if (!fresh) return it->second;
        const bool alone = f.body && (f.is_constexpr || f.is_consteval || f.is_compiler_defined) && !f.never_constant
            && f.intrinsic == Intrinsic::None && !f.is_deleted && is_quiet(f.body.get(), Activation{f, outer}, false);
        return answers_[{&f, outer}] = alone;
    }

    std::map<std::pair<const Function*, std::vector<bool>>, bool> answers_;
};

}  // namespace ir
