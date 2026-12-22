#include "lir/builder_internal.h"

#include "ir/intrinsics.h"

// Values and places.
namespace lir {

using ir::BinOp;
using ir::UnOp;

namespace {

bool is_logical(const IrNode& n) {
    return n.kind == IrKind::BinaryOp && (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr);
}

const IrNode& child(const IrNode& n, std::size_t i) {
    if (i >= n.children.size() || !n.children[i]) unsupported(&n, "a node with a missing operand");
    return *n.children[i];
}

// Does evaluating `n` as a value read the object it names? (Every other
// node of reference type yields the address.)
bool reads_object(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef: case IrKind::GlobalRef: case IrKind::FieldAccess:
        case IrKind::Subscript: case IrKind::MemberPtrAccess: case IrKind::Materialize:
            return true;
        case IrKind::UnaryOp: return n.un_op == UnOp::Deref;
        default: return false;
    }
}

}  // namespace

Val FunctionBuilder::constant_value(TypePtr t, Wide bits) {
    return {constant(mb_.scalar(t), bits), mb_.is_signed(t)};
}

void FunctionBuilder::never_reached(const IrNode& n) {
    trap(mb_.where(n));
    throw NeverReached{};
}

Val FunctionBuilder::scalar(const IrNode& n) {
    const Val v = value(n);
    if (!v.ref) return v;
    Place p;
    p.addr = v.reg;
    p.type = v.ref;
    return load(p, &n);
}

Reg FunctionBuilder::condition(const IrNode& n) {
    try {
        const Val v = scalar(n);
        if (v.reg == kNoReg) unsupported(&n, "a condition without a value");
        return truth(v);
    } catch (const NeverReached&) {
        return constant(Ty::I8, 0);
    }
}

Reg FunctionBuilder::address(const IrNode& n) {
    if (n.type && n.type->kind == TypeKind::Reference && !reads_object(n)) {
        const Val v = value(n);
        if (v.reg == kNoReg || ty(v.reg) != Ty::Ptr) unsupported(&n, "a reference bound to no address");
        return v.reg;
    }
    return address_of(place(n));
}

void FunctionBuilder::discard(const IrNode& n) {
    if (ir::discarded_id_expression(n)) return;
    if (ir::discarded_place_expression(n)) { place(n); return; }
    value(n);
}

Val FunctionBuilder::value(const IrNode& n) {
    switch (n.kind) {
        case IrKind::IntConst:
        case IrKind::FloatConst:
        case IrKind::BoolConst: {
            // A floating constant keeps its evaluation format.
            if (n.kind == IrKind::FloatConst && n.type && n.type->kind == TypeKind::Float) {
                const Ty t = mb_.format(mb_.ti.evaluation_float_kind(n.type->float_.kind));
                const std::optional<Wide> bits = mb_.constant(n, nullptr);
                if (!bits) unsupported(&n, "a floating constant without a value");
                return {constant(t, *bits)};
            }
            if (n.type && mb_.scalar(n.type) == Ty::Ptr) return {constant(Ty::Ptr, n.int_value)};
            const std::optional<Wide> bits = mb_.constant(n, n.type);
            if (!bits) unsupported(&n, "a constant without an arithmetic type");
            return constant_value(n.type, *bits);
        }
        case IrKind::IsConstantEvaluated: return constant_value(n.type, Wide{});
        case IrKind::NullPtrConst:
            if (mb_.scalar(n.type) == Ty::None) unsupported(&n, "a null pointer to member");
            return {constant(Ty::Ptr, 0)};
        case IrKind::StringConst: {
            if (!n.type || n.type->kind != TypeKind::Pointer) unsupported(&n, "a string literal of this type");
            const Reg r = reg(Ty::Ptr);
            emit(Op::DataAddr, Ty::Ptr, r).id = mb_.string(n, n.type->pointee);
            return {r};
        }
        case IrKind::VarRef: case IrKind::GlobalRef: case IrKind::FieldAccess:
        case IrKind::Subscript: case IrKind::MemberPtrAccess: case IrKind::Materialize:
            return load(place(n), &n);
        case IrKind::LValueToRValue: {
            const Place p = place(child(n, 0));
            // An array or a function read as a pointer is its address.
            if (p.type && (p.type->kind == TypeKind::Array || p.type->kind == TypeKind::Function)
                && n.type && n.type->kind == TypeKind::Pointer)
                return {address_of(p)};
            return load(p, &n);
        }
        case IrKind::FuncAddr: {
            if (!n.callee || (n.type && n.type->member_of)) unsupported(&n, "a pointer to member function");
            const Reg r = reg(Ty::Ptr);
            const std::uint32_t id = mb_.function(*n.callee, &n);
            mb_.out->functions[id].address_taken = true;
            emit(Op::FuncAddr, Ty::Ptr, r).id = id;
            return {r, false, n.type && n.type->kind == TypeKind::Reference ? n.type->pointee : nullptr};
        }
        case IrKind::Convert: {
            const IrNode& e = child(n, 0);
            if (n.type && n.type->kind == TypeKind::Void) { discard(e); return {}; }
            if (n.int_value == 1) return bit_cast(scalar(e), n.type, n);
            if (n.int_value != 0 && n.int_value != 5) unsupported(&n, "a conversion between a class and its base");
            if (n.type && n.type->kind == TypeKind::Reference) return {address(e), false, n.type->pointee};
            const Val v = scalar(e);
            if (v.reg == kNoReg) unsupported(&n, "a conversion of no value");
            return convert(v, n.type, &n);
        }
        case IrKind::BinaryOp: {
            const IrNode &l = child(n, 0), &r = child(n, 1);
            if (is_logical(n)) {
                const bool conj = n.bin_op == BinOp::LogicalAnd;
                const Reg out = reg(Ty::I8);
                const BlockId rest = block(), done = block();
                const Reg a = condition(l);
                emit(Op::Copy, Ty::I8, out, a);
                branch(a, conj ? rest : done, conj ? done : rest);
                at(rest);
                const Reg b = condition(r);
                emit(Op::Copy, Ty::I8, out, b);
                jump(done);
                at(done);
                return flag(out);
            }
            const Val a = scalar(l);
            const Val b = scalar(r);
            return binary(n.bin_op, a, l.type, b, r.type, n.type, n);
        }
        case IrKind::UnaryOp:
            switch (n.un_op) {
                case UnOp::Neg: case UnOp::BitNot: case UnOp::LogicalNot:
                    child(n, 0);
                    return unary(n);
                case UnOp::PreInc: case UnOp::PreDec: case UnOp::PostInc: case UnOp::PostDec: {
                    child(n, 0);
                    Val v;
                    step(n, v);
                    return v;
                }
                case UnOp::AddrOf:
                    if (n.type && n.type->kind == TypeKind::Reference)
                        return {address_of(place(child(n, 0))), false, n.type->pointee};
                    if (n.type && n.type->member_of) unsupported(&n, "a pointer to member");
                    return {address_of(place(child(n, 0)))};
                case UnOp::Deref: return load(place(n), &n);
            }
            unsupported(&n, "this unary operation");
        case IrKind::Assign: {
            Val v;
            assign(n, v);
            return v;
        }
        case IrKind::Ternary: return ternary(n);
        case IrKind::Construct:
            // `T()` and `T(x)` of a scalar type.
            if (n.class_ref || n.callee || mb_.scalar(n.type) == Ty::None)
                unsupported(&n, "a class object or an array as a value");
            if (n.children.empty()) return constant_value(n.type, Wide{});
            return convert(scalar(child(n, 0)), n.type, &n);
        case IrKind::ExprBlock:
            if (n.children.empty()) unsupported(&n, "an empty expression block");
            if (n.new_array_init_block) unsupported(&n, "`new` with a brace list");
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (n.children[i]) stmt(*n.children[i]);
            return value(child(n, n.children.size() - 1));
        case IrKind::Call: return call(n);
        case IrKind::VirtualCall: unsupported(&n, "a virtual call");
        case IrKind::New: unsupported(&n, "`new`");
        case IrKind::Delete: unsupported(&n, "`delete`");
        case IrKind::Throw: unsupported(&n, "`throw`");
        case IrKind::DynCast: unsupported(&n, "`dynamic_cast`");
        case IrKind::TypeId: unsupported(&n, "`typeid`");
        case IrKind::MemberOffsetConst: unsupported(&n, "a pointer to data member");
        case IrKind::Placeholder: never_reached(n);
        default: unsupported(&n, "a statement where a value is expected");
    }
}

Val FunctionBuilder::ternary(const IrNode& n) {
    const IrNode &c = child(n, 0), &yes = child(n, 1), &no = child(n, 2);
    const bool ref = n.type && n.type->kind == TypeKind::Reference;
    const TypePtr t = n.type;
    Ty rt = Ty::None;
    if (ref) rt = Ty::Ptr;
    else if (t && t->kind == TypeKind::Float) rt = mb_.format(mb_.ti.evaluation_float_kind(t->float_.kind));
    else if (t && t->kind != TypeKind::Void) {
        rt = mb_.scalar(t);
        if (rt == Ty::None) unsupported(&n, "a class object as a value");
    }
    const BlockId a = block(), b = block(), done = block();
    branch(condition(c), a, b);
    const Reg out = rt == Ty::None ? kNoReg : reg(rt);
    const auto arm = [&](BlockId at_block, const IrNode& e) {
        at(at_block);
        try {
            if (rt == Ty::None) {
                discard(e);
            } else {
                Val v;
                if (ref) v = {address(e)};
                else if (t->kind == TypeKind::Float) v = convert_float(scalar(e), rt);
                else v = convert(scalar(e), t, &e);
                if (v.reg == kNoReg) unsupported(&e, "an operand without a value");
                emit(Op::Copy, rt, out, v.reg);
            }
        } catch (const NeverReached&) {}
        jump(done);
    };
    arm(a, yes);
    arm(b, no);
    at(done);
    return {out, !ref && mb_.is_signed(t), ref ? t->pointee : nullptr};
}

// ---- places -----------------------------------------------------------------

Place FunctionBuilder::variable(const ir::Variable& v, const IrNode* at) {
    Place p;
    p.type = strip_ref(v.type);
    if (!v.type) unsupported(at, "a variable without a type");
    const bool ref = v.type->kind == TypeKind::Reference;
    if (v.is_static || v.is_thread_local) {
        p.addr = reg(Ty::Ptr);
        const std::uint32_t id = mb_.static_local(v, at);
        emit(Op::DataAddr, Ty::Ptr, p.addr).id = id;
        if (ref) {
            const Reg slot = p.addr;
            p.addr = reg(Ty::Ptr);
            emit(Op::Load, Ty::Ptr, p.addr, slot);
        }
        return p;
    }
    const Ty t = mb_.scalar(v.type);
    if (t != Ty::None && (ref || addressed_.count(&v) == 0)) {
        const auto [it, fresh] = var_regs_.emplace(&v, kNoReg);
        if (fresh) {
            it->second = reg(t);
            entry_zeros_.push_back(it->second);
        }
        (ref ? p.addr : p.var) = it->second;
        return p;
    }
    const auto [it, fresh] = var_slots_.emplace(&v, 0u);
    if (fresh) {
        Slot s;
        s.size = mb_.size_of(v.type, at);
        s.align = static_cast<std::uint64_t>(std::max(v.align_req, ir::type_byte_align(mb_.tg, v.type)));
        s.name = std::string(v.name);
        it->second = static_cast<std::uint32_t>(f_.slots.size());
        f_.slots.push_back(std::move(s));
    }
    p.addr = reg(Ty::Ptr);
    emit(Op::SlotAddr, Ty::Ptr, p.addr).id = it->second;
    return p;
}

Reg FunctionBuilder::address_of(const Place& p) {
    if (p.var != kNoReg) unsupported(nullptr, "internal: the address of a variable held in a register");
    if (p.off == 0) return p.addr;
    return op(Op::PtrAdd, Ty::Ptr, p.addr, constant(pointer_int(*mb_.out), p.off));
}

Val FunctionBuilder::load(const Place& p, const IrNode* at) {
    if (p.type && p.type->kind == TypeKind::Function) return {address_of(p)};
    // A variable's register may change before the value is used.
    const Ty t = mb_.scalar(p.type);
    if (t == Ty::None) unsupported(at, "a class object or an array as a value");
    if (p.var != kNoReg) return {op(Op::Copy, t, p.var), mb_.is_signed(p.type)};
    const Reg r = reg(t);
    emit(Op::Load, t, r, p.addr).imm = Wide::from_i64(p.off);
    return {r, mb_.is_signed(p.type)};
}

// `v` has the place's type already.
void FunctionBuilder::store(const Place& p, Val v, const IrNode* at) {
    const Ty t = mb_.scalar(p.type);
    if (t == Ty::None) unsupported(at, "a store of a class object or an array");
    if (v.reg == kNoReg) unsupported(at, "a store of no value");
    if (p.var != kNoReg) { emit(Op::Copy, t, p.var, v.reg); return; }
    emit(Op::Store, t, kNoReg, p.addr, v.reg).imm = Wide::from_i64(p.off);
}

Place FunctionBuilder::place(const IrNode& n) {
    const auto at_address = [](Reg a, TypePtr t) {
        Place p;
        p.addr = a;
        p.type = strip_ref(t);
        return p;
    };
    switch (n.kind) {
        case IrKind::VarRef:
            if (!n.var_ref) unsupported(&n, "a reference to no variable");
            return variable(*n.var_ref, &n);
        case IrKind::GlobalRef: {
            if (!n.global_ref) unsupported(&n, "a reference to no variable");
            const ir::GlobalVar& g = *n.global_ref;
            const Reg a = reg(Ty::Ptr);
            const std::uint32_t id = mb_.global(g, &n);
            emit(Op::DataAddr, Ty::Ptr, a).id = id;
            if (g.type->kind != TypeKind::Reference) return at_address(a, g.type);
            const Reg target = reg(Ty::Ptr);
            emit(Op::Load, Ty::Ptr, target, a);
            return at_address(target, g.type);
        }
        case IrKind::StringConst: {
            if (!n.type || n.type->kind != TypeKind::Array) unsupported(&n, "a string literal of this type");
            const Reg a = reg(Ty::Ptr);
            emit(Op::DataAddr, Ty::Ptr, a).id = mb_.string(n, n.type->array.elem);
            return at_address(a, n.type);
        }
        case IrKind::Subscript: {
            const IrNode &base = child(n, 0), &index = child(n, 1);
            const Val i = scalar(index);
            if (i.reg == kNoReg || !is_int(ty(i.reg))) unsupported(&n, "a subscript that is no integer");
            const TypePtr bt = strip_ref(base.type);
            Place p;
            if (bt && bt->kind == TypeKind::Array) {
                p = place(base);
                p.type = p.type->kind == TypeKind::Array ? p.type->array.elem : nullptr;
            } else {
                p.addr = value(base).reg;
                if (p.addr == kNoReg || ty(p.addr) != Ty::Ptr) unsupported(&n, "a subscript of no pointer");
                p.type = n.type ? n.type : bt ? bt->pointee : nullptr;
            }
            p.type = strip_ref(p.type);
            const std::int64_t size = p.type ? ir::type_byte_size(mb_.tg, p.type) : -1;
            if (size <= 0) unsupported(&n, "a subscript of a pointer to an incomplete type");
            if (index.kind == IrKind::IntConst) p.off += index.int_value * size;
            else p.addr = op(Op::PtrAdd, Ty::Ptr, p.addr, scaled(i, size));
            return p;
        }
        case IrKind::Materialize: {
            if (!n.var_ref) unsupported(&n, "a temporary without storage");
            const IrNode& e = child(n, 0);
            // A function needs no temporary.
            if (n.type && n.type->kind == TypeKind::Function) return at_address(value(e).reg, n.type);
            const Place p = variable(*n.var_ref, &n);
            initialise(p, e);
            return p;
        }
        case IrKind::UnaryOp:
            if (n.un_op == UnOp::Deref) {
                // (a reference-typed operand: the object it refers to)
                const Val v = value(child(n, 0));
                if (v.reg == kNoReg || ty(v.reg) != Ty::Ptr) unsupported(&n, "an indirection through no pointer");
                return at_address(v.reg, n.type);
            }
            if (n.un_op == UnOp::AddrOf && n.type && n.type->kind == TypeKind::Reference)
                return place(child(n, 0));
            if (n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec) {
                child(n, 0);
                Val v;
                return step(n, v);
            }
            unsupported(&n, "this unary operation as an lvalue");
        case IrKind::Call: case IrKind::Convert: case IrKind::FuncAddr:
            if (n.type && n.type->kind == TypeKind::Reference) return at_address(value(n).reg, n.type);
            unsupported(&n, "a value where an object is expected");
        case IrKind::Ternary: {
            const BlockId a = block(), b = block(), done = block();
            branch(condition(child(n, 0)), a, b);
            const Reg out = reg(Ty::Ptr);
            TypePtr t = strip_ref(n.type);
            for (const std::size_t i : {std::size_t{1}, std::size_t{2}}) {
                at(i == 1 ? a : b);
                try {
                    const Place p = place(child(n, i));
                    if (!t) t = p.type;
                    emit(Op::Copy, Ty::Ptr, out, address_of(p));
                } catch (const NeverReached&) {}
                jump(done);
            }
            at(done);
            return at_address(out, t);
        }
        case IrKind::Assign: {
            Val v;
            return assign(n, v);
        }
        case IrKind::ExprBlock:
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (n.children[i]) stmt(*n.children[i]);
            return place(child(n, n.children.size() - 1));
        case IrKind::Placeholder:
            never_reached(n);
        case IrKind::FieldAccess: unsupported(&n, "a class member");
        case IrKind::MemberPtrAccess: unsupported(&n, "a pointer-to-member access");
        case IrKind::VirtualCall: unsupported(&n, "a virtual call");
        case IrKind::DynCast: unsupported(&n, "`dynamic_cast`");
        case IrKind::TypeId: unsupported(&n, "`typeid`");
        case IrKind::Throw: unsupported(&n, "`throw`");
        default: unsupported(&n, "a value where an object is expected");
    }
}

// The right side first ([expr.ass]/1).
Place FunctionBuilder::assign(const IrNode& n, Val& stored) {
    const IrNode &l = child(n, 0), &r = child(n, 1);
    const TypePtr t = strip_ref(l.type);
    if (t && t->kind == TypeKind::Array) {
        const Place p = place(l);
        initialise(p, r);
        return p;
    }
    if (l.kind == IrKind::FieldAccess) unsupported(&l, "a class member");
    const Val v = scalar(r);
    const Place p = place(l);
    if (!p.type) unsupported(&n, "an assignment to an object without a type");
    stored = convert(v, p.type, &n);
    store(p, stored, &n);
    return p;
}

// ---- calls ------------------------------------------------------------------

// The value of an argument for a parameter of type `param`.
Reg FunctionBuilder::argument(const IrNode& n, TypePtr param) {
    if (param && param->kind == TypeKind::Reference) return address(n);
    if (!param || mb_.scalar(param) == Ty::None) unsupported(&n, "a class object as an argument");
    const Val v = convert(scalar(n), param, &n);
    if (v.reg == kNoReg) unsupported(&n, "an argument without a value");
    return v.reg;
}

Val FunctionBuilder::call(const IrNode& n) {
    std::vector<Reg> args;
    TypePtr result = nullptr;
    const auto returned = [&](Inst& i) -> Val {
        // `i` was emitted without its result; void has none.
        if (!result || result->kind == TypeKind::Void) return {};
        const Ty t = mb_.scalar(result);
        i.ty = t;
        i.dst = static_cast<Reg>(f_.regs.size());
        f_.regs.push_back(t);
        const bool ref = result->kind == TypeKind::Reference;
        return {i.dst, !ref && mb_.is_signed(result), ref ? result->pointee : nullptr};
    };
    const auto check_result = [&] {
        if (!result) unsupported(&n, "a call of a function without a return type");
        if (result->kind != TypeKind::Void && mb_.scalar(result) == Ty::None)
            unsupported(&n, "a class object as a result");
    };
    // An argument for the `...` of a function is evaluated and dropped:
    // nothing in std/ or the language here reads it.
    const auto extra = [&](TypePtr param, const IrNode& e) {
        if (param) args.push_back(argument(e, param));
        else discard(e);
    };
    if (!n.callee) {
        if (n.int_value == 1) unsupported(&n, "a call through a pointer to member function");
        const IrNode& target = child(n, 0);
        TypePtr ft = strip_ref(target.type);
        if (ft && ft->kind == TypeKind::Pointer) ft = ft->pointee;
        if (!ft || ft->kind != TypeKind::Function) unsupported(&n, "an indirect call of no function type");
        if (n.children.size() - 1 < ft->param_types.size()) unsupported(&n, "a call with missing arguments");
        result = ft->return_type;
        check_result();
        // A function lvalue, or a pointer.
        const Val v = value(target);
        Reg p = v.reg;
        if (v.ref && v.ref->kind != TypeKind::Function) {
            Place at_ref;
            at_ref.addr = v.reg;
            at_ref.type = v.ref;
            p = load(at_ref, &n).reg;
        }
        if (p == kNoReg || ty(p) != Ty::Ptr) unsupported(&n, "an indirect call through no pointer");
        args.push_back(p);
        for (std::size_t i = 1; i < n.children.size(); ++i)
            extra(i - 1 < ft->param_types.size() ? ft->param_types[i - 1] : nullptr, child(n, i));
        Inst& i = emit(Op::CallPtr, Ty::None, kNoReg);
        i.args = std::move(args);
        return returned(i);
    }
    const ir::Function& f = *n.callee;
    if (f.owning_class && ir::takes_this(f)) unsupported(&n, "a call of a member function");
    result = f.return_type;
    check_result();
    if (n.children.size() < f.params.size()) unsupported(&n, "a call with missing arguments");
    if (f.is_consteval) {
        // [expr.const]/20: an immediate invocation is a constant expression;
        // one with a value-dependent argument arrives here still a call.
        const std::optional<Wide> bits =
            result->kind == TypeKind::Void ? std::nullopt : mb_.constant(n, result);
        if (!bits) unsupported(&n, "an immediate invocation whose value is no number");
        return constant_value(result, *bits);
    }
    for (std::size_t i = 0; i < n.children.size(); ++i)
        extra(i < f.params.size() ? f.params[i]->type : nullptr, child(n, i));
    if (f.intrinsic != ir::Intrinsic::None) return intrinsic(f, args, n);
    const std::uint32_t id = mb_.function(f, &n);
    Inst& i = emit(Op::Call, Ty::None, kNoReg);
    i.id = id;
    i.args = std::move(args);
    return returned(i);
}

Val FunctionBuilder::intrinsic(const ir::Function& f, const std::vector<Reg>& args, const IrNode& n) {
    const char* rt = nullptr;
    switch (f.intrinsic) {
        case ir::Intrinsic::BuiltinUnreachable:
        case ir::Intrinsic::BuiltinTrap:
            trap(std::string(f.name) + "() reached" + mb_.where(n));
            return {};
        case ir::Intrinsic::Terminate: rt = "cpl_terminate"; break;
        case ir::Intrinsic::Memmove: rt = "cpl_memmove"; break;
        case ir::Intrinsic::Memcpy: rt = "cpl_memcpy"; break;
        case ir::Intrinsic::Memset: rt = "cpl_memset"; break;
        case ir::Intrinsic::WriteStdout: rt = "cpl_write_stdout"; break;
        case ir::Intrinsic::WriteStderr: rt = "cpl_write_stderr"; break;
        case ir::Intrinsic::ReadStdinByte: rt = "cpl_read_stdin_byte"; break;
        default: unsupported(&n, "the runtime function `" + std::string(f.name) + "`");
    }
    const TypePtr t = f.return_type;
    const Ty ty = t->kind == TypeKind::Void ? Ty::None : mb_.scalar(t);
    const Reg dst = ty == Ty::None ? kNoReg : reg(ty);
    Inst& i = emit(Op::CallRt, ty, dst);
    i.text = rt;
    i.args = args;
    return {dst, dst != kNoReg && mb_.is_signed(t)};
}

}  // namespace lir
