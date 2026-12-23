#include "lir/builder_internal.h"

#include "ir/intrinsics.h"
#include "ir/result_lend.h"

#include <algorithm>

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

}  // namespace

bool binds_member(const IrNode& assign) {
    const IrNode &l = *assign.children[0], &r = *assign.children[1];
    return l.kind == IrKind::FieldAccess && l.type && l.type->kind == TypeKind::Reference && r.type
           && r.type->kind == TypeKind::Reference && !reads_object(r) && r.kind != IrKind::LValueToRValue;
}

bool reads_object(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef: case IrKind::GlobalRef: case IrKind::FieldAccess:
        case IrKind::Subscript: case IrKind::MemberPtrAccess: case IrKind::Materialize:
            return true;
        case IrKind::UnaryOp: return n.un_op == UnOp::Deref;
        default: return false;
    }
}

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
        if (is_member_pointer(strip_ref(n.type))) return member_truth(n);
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
    // (the address of an object, spelled as a pointer)
    if (n.kind == IrKind::UnaryOp && n.un_op == UnOp::AddrOf) return value(n).reg;
    return address_of(place(n));
}

void FunctionBuilder::discard(const IrNode& n) {
    if (n.kind == IrKind::Throw) throw_(n);
    if (ir::discarded_id_expression(n)) return;
    if (ir::discarded_place_expression(n)) { place(n); return; }
    if (discard_object(n)) return;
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
            if (n.type && n.type->kind == TypeKind::Void) return {};   // a pseudo-destructor call
            if (n.kind == IrKind::IntConst && n.type && n.type->kind == TypeKind::Float)
                return convert({constant(Ty::I64, n.int_value), true}, n.type, &n);
            const std::optional<Wide> bits = mb_.constant(n, n.type);
            if (!bits) unsupported(&n, "a constant without an arithmetic type");
            return constant_value(n.type, *bits);
        }
        case IrKind::IsConstantEvaluated: return constant_value(n.type, Wide{});
        case IrKind::NullPtrConst:
            if (is_data_member_pointer(n.type)) return {constant(pointer_int(*mb_.out), -1)};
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
            if (!n.callee || is_member_pointer(n.type)) unsupported(&n, "a pointer to member function as a value");
            const Reg r = reg(Ty::Ptr);
            const std::uint32_t id = mb_.function_value(*n.callee, &n);
            mb_.out->functions[id].address_taken = true;
            emit(Op::FuncAddr, Ty::Ptr, r).id = id;
            return {r, false, n.type && n.type->kind == TypeKind::Reference ? n.type->pointee : nullptr};
        }
        case IrKind::Convert: {
            const IrNode& e = child(n, 0);
            if (n.type && n.type->kind == TypeKind::Void) { discard(e); return {}; }
            if (n.int_value == 1) {
                if (!is_object(strip_ref(e.type))) return bit_cast(scalar(e), n.type, n);
                Place p = object_value(e);
                if (mb_.size_of(p.type, &n) != mb_.size_of(n.type, &n)) unsupported(&n, "this conversion of a class object");
                p.type = n.type;
                p.object = nullptr;
                return load(p, &n);
            }
            if (is_data_member_pointer(n.type)) return convert_data_member(n, e);
            if (n.type && n.type->kind == TypeKind::Bool && is_member_pointer(strip_ref(e.type))) return flag(member_truth(e));
            if (n.int_value == 6) return convert_to_virtual_base(n, e);
            if (n.int_value == 2 || n.int_value == 3) {
                // Derived to base, or back: the subobject's offset. A null
                // pointer stays null; a reference is never null.
                const std::int64_t d = n.int_value == 2 ? n.field_index : -static_cast<std::int64_t>(n.field_index);
                const Ty pint = pointer_int(*mb_.out);
                if (n.type && n.type->kind == TypeKind::Reference)
                    return {op(Op::PtrAdd, Ty::Ptr, address(e), constant(pint, d)), false, n.type->pointee};
                const Reg p = scalar(e).reg;
                if (p == kNoReg || ty(p) != Ty::Ptr) unsupported(&n, "this conversion of a class object");
                const Reg out = reg(Ty::Ptr);
                emit(Op::Copy, Ty::Ptr, out, p);
                const BlockId some = block(), done = block();
                branch(compare(Op::Ne, p, constant(Ty::Ptr, 0)), some, done);
                at(some);
                emit(Op::PtrAdd, Ty::Ptr, out, p, constant(pint, d));
                jump(done);
                at(done);
                return {out};
            }
            if (n.int_value != 0 && n.int_value != 5) unsupported(&n, "this conversion");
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
                const Conditional c(conditional_);
                const Reg b = condition(r);
                emit(Op::Copy, Ty::I8, out, b);
                jump(done);
                at(done);
                return flag(out);
            }
            if (is_member_pointer(strip_ref(l.type)) || is_member_pointer(strip_ref(r.type))) return compare_members(n, l, r);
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
                    if (is_member_pointer(n.type)) unsupported(&n, "the address of this member");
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
            if (n.type && n.type->kind == TypeKind::Void) {   // `void(e)`
                for (const auto& c : n.children) if (c) discard(*c);
                return {};
            }
            if (n.class_ref || n.callee || mb_.scalar(n.type) == Ty::None)
                unsupported(&n, "a class object or an array as a value");
            if (is_data_member_pointer(n.type))
                return n.children.empty() ? Val{constant(pointer_int(*mb_.out), -1)} : convert_data_member(n, child(n, 0));
            if (n.children.empty()) return constant_value(n.type, Wide{});
            return convert(scalar(child(n, 0)), n.type, &n);
        case IrKind::ExprBlock:
            if (n.children.empty()) unsupported(&n, "an empty expression block");
            if (n.new_array_init_block) return braced_new_array(n);
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (n.children[i]) stmt(*n.children[i]);
            return value(child(n, n.children.size() - 1));
        case IrKind::Call: return call(n);
        case IrKind::VirtualCall: return virtual_call(n);
        case IrKind::New: return new_object(n);
        case IrKind::Delete: delete_object(n); return {};
        case IrKind::Throw: throw_(n);
        case IrKind::DynCast: return dynamic_cast_(n);
        case IrKind::TypeId: return type_id(n);
        case IrKind::MemberOffsetConst: return {constant(pointer_int(*mb_.out), n.int_value)};
        case IrKind::Placeholder: never_reached(n);
        default: unsupported(&n, "a statement where a value is expected");
    }
}

Val FunctionBuilder::ternary(const IrNode& n) {
    const IrNode &c = child(n, 0), &yes = child(n, 1), &no = child(n, 2);
    const bool function = n.type && n.type->kind == TypeKind::Function;
    const bool ref = function || (n.type && n.type->kind == TypeKind::Reference);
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
    const Conditional inside(conditional_);
    bool reached = false;
    const auto arm = [&](BlockId at_block, const IrNode& e) {
        at(at_block);
        try {
            if (rt == Ty::None) {
                discard(e);
            } else {
                Val v;
                if (function) v = {value(e).reg};
                else if (ref) v = {address(e)};
                else if (t->kind == TypeKind::Float) v = convert_float(scalar(e), rt);
                else v = convert(scalar(e), t, &e);
                if (v.reg == kNoReg) unsupported(&e, "an operand without a value");
                emit(Op::Copy, rt, out, v.reg);
            }
            reached = true;
        } catch (const NeverReached&) {}
        jump(done);
    };
    arm(a, yes);
    arm(b, no);
    at(done);
    if (!reached) throw NeverReached{};
    return {out, !ref && mb_.is_signed(t), function ? t : ref ? t->pointee : nullptr};
}

// ---- places -----------------------------------------------------------------

Place FunctionBuilder::variable(const ir::Variable& v, const IrNode* at) {
    Place p;
    p.type = strip_ref(v.type);
    if (!v.type) unsupported(at, "a variable without a type");
    if (const auto it = placed_.find(&v); it != placed_.end()) return it->second;
    p.object = &v;
    const bool ref = v.type->kind == TypeKind::Reference;
    if (v.is_static || v.is_thread_local) {
        p.addr = reg(Ty::Ptr);
        const std::uint32_t id = mb_.static_local(v, at);
        emit(Op::DataAddr, Ty::Ptr, p.addr).id = id;
        if (ref) {
            p.object = nullptr;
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
        if (ref) p.object = nullptr;
        return p;
    }
    if (static_temporaries_) {
        p.addr = reg(Ty::Ptr);
        const std::uint32_t id = mb_.static_local(v, at, thread_temporaries_);
        emit(Op::DataAddr, Ty::Ptr, p.addr).id = id;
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
    if (p.bits != 0 || p.yes) unsupported(nullptr, "internal: the address of a bit-field");
    if (p.off == 0) return p.addr;
    return op(Op::PtrAdd, Ty::Ptr, p.addr, constant(pointer_int(*mb_.out), p.off));
}

Val FunctionBuilder::load(const Place& p, const IrNode* at) {
    if (p.type && p.type->kind == TypeKind::Function) return {address_of(p)};
    // A variable's register may change before the value is used.
    const Ty t = mb_.scalar(p.type);
    if (t == Ty::None) unsupported(at, "a class object or an array as a value");
    if (p.yes) {
        const Reg out = reg(t);
        each_choice(p, [&](const Place& one) { emit(Op::Copy, t, out, load(one, at).reg); });
        return {out, mb_.is_signed(p.type)};
    }
    if (p.var != kNoReg) return {op(Op::Copy, t, p.var), mb_.is_signed(p.type)};
    if (p.bits != 0) return load_bits(p);
    const Reg r = reg(t);
    emit(Op::Load, t, r, p.addr).imm = Wide::from_i64(p.off);
    return {r, mb_.is_signed(p.type)};
}

// `v` has the place's type already.
void FunctionBuilder::store(const Place& p, Val v, const IrNode* at) {
    const Ty t = mb_.scalar(p.type);
    if (t == Ty::None) unsupported(at, "a store of a class object or an array");
    if (v.reg == kNoReg) unsupported(at, "a store of no value");
    if (p.yes) { each_choice(p, [&](const Place& one) { store(one, v, at); }); return; }
    if (p.var != kNoReg) { emit(Op::Copy, t, p.var, v.reg); return; }
    if (p.bits != 0) { store_bits(p, v.reg); return; }
    emit(Op::Store, t, kNoReg, p.addr, v.reg).imm = Wide::from_i64(p.off);
}

void FunctionBuilder::each_choice(const Place& p, const std::function<void(const Place&)>& f) {
    const BlockId a = block(), b = block(), done = block();
    branch(p.chosen, a, b);
    at(a);
    f(*p.yes);
    jump(done);
    at(b);
    f(*p.no);
    jump(done);
    at(done);
}

// Is the lvalue `n` a bit-field, or a choice with one in it?
static bool names_bit_field(const IrNode& n) {
    const auto of = [&](std::size_t i) { return i < n.children.size() && n.children[i] && names_bit_field(*n.children[i]); };
    switch (n.kind) {
        case IrKind::FieldAccess: {
            const ir::Class* c = n.class_ref ? n.class_ref : n.children.empty() || !n.children[0]
                                     ? nullptr : class_of(strip_ref(n.children[0]->type));
            return c && n.field_index < c->fields.size() && c->fields[n.field_index].bit_width >= 0;
        }
        case IrKind::Ternary: return of(1) || of(2);
        case IrKind::Assign: case IrKind::UnaryOp: return of(0);
        case IrKind::ExprBlock: return of(n.children.size() - 1);
        default: return false;
    }
}

// The lvalue `c ? a : b` with a bit-field among them.
Place FunctionBuilder::chosen(const IrNode& n) {
    // (zero on entry: a choice inside an arm is read where only the outer
    // one says that it was made)
    const auto kept = [&](Ty t) {
        entry_zeros_.push_back(reg(t));
        return entry_zeros_.back();
    };
    const Reg c = kept(Ty::I8), addr = kept(Ty::Ptr);
    emit(Op::Copy, Ty::I8, c, condition(child(n, 0)));
    const BlockId a = block(), b = block(), done = block();
    branch(c, a, b);
    const Conditional inside(conditional_);
    std::optional<Place> arm[2];
    // The address both arms leave; a bit-field's is that of its class.
    const auto leave = [&](Place& p) {
        if (p.yes) return;
        if (p.var != kNoReg) unsupported(&n, "internal: the address of a variable held in a register");
        if (p.bits == 0) { const Reg whole = address_of(p); p.off = 0; p.addr = whole; }
        emit(Op::Copy, Ty::Ptr, addr, p.addr);
        p.addr = addr;
        p.object = nullptr;
    };
    for (const int i : {0, 1}) {
        at(i == 0 ? a : b);
        try {
            Place p = place(child(n, i + 1));
            leave(p);
            arm[i] = p;
        } catch (const NeverReached&) {}
        jump(done);
    }
    at(done);
    if (!arm[0] && !arm[1]) throw NeverReached{};
    if (!arm[0]) return *arm[1];
    if (!arm[1]) return *arm[0];
    Place p;
    p.type = n.type ? strip_ref(n.type) : arm[0]->type;
    p.chosen = c;
    p.yes = std::make_shared<const Place>(*arm[0]);
    p.no = std::make_shared<const Place>(*arm[1]);
    return p;
}

// A bit-field occupies the bytes from its first bit's to its last bit's;
// only those are touched, by power-of-two pieces ([intro.memory]/3).
namespace {
std::vector<unsigned> pieces(unsigned bytes) {
    std::vector<unsigned> sizes;
    while (bytes > 0) {
        unsigned n = 8;
        while (n > bytes) n /= 2;
        sizes.push_back(n);
        bytes -= n;
    }
    return sizes;
}
}  // namespace

Val FunctionBuilder::load_bits(const Place& p) {
    const unsigned end = p.shift + p.bits;
    if (end > 128) unsupported(nullptr, "a bit-field of this width");
    const Ty w = end > 64 ? Ty::I128 : Ty::I64;
    const bool sgn = mb_.is_signed(p.type);
    Reg all = kNoReg;
    unsigned done = 0;
    for (const unsigned size : pieces((end + 7) / 8)) {
        const Ty t = int_of_bits(size * 8);
        const Reg r = reg(t);
        emit(Op::Load, t, r, p.addr).imm = Wide::from_i64(p.off + done);
        Reg part = resize({r}, w, false).reg;
        if (done != 0) part = op(Op::Shl, w, part, constant(w, done * 8));
        all = all == kNoReg ? part : op(Op::Or, w, all, part);
        done += size;
    }
    const unsigned n = int_bits(w);
    if (n != end) all = op(Op::Shl, w, all, constant(w, n - end));
    if (n != p.bits) all = op(sgn ? Op::AShr : Op::LShr, w, all, constant(w, n - p.bits));
    return {resize({all, sgn}, mb_.scalar(p.type), sgn).reg, sgn};
}

void FunctionBuilder::store_bits(const Place& p, Reg v) {
    const unsigned end = p.shift + p.bits;
    if (end > 128) unsupported(nullptr, "a bit-field of this width");
    const Ty w = end > 64 ? Ty::I128 : Ty::I64;
    Reg all = resize({v}, w, false).reg;
    if (p.shift != 0) all = op(Op::Shl, w, all, constant(w, p.shift));
    unsigned done = 0;
    for (const unsigned size : pieces((end + 7) / 8)) {
        const Ty t = int_of_bits(size * 8);
        const unsigned from = std::max(p.shift, done * 8) - done * 8, to = std::min(end, (done + size) * 8) - done * 8;
        Reg part = done == 0 ? all : op(Op::LShr, w, all, constant(w, done * 8));
        part = resize({part}, t, false).reg;
        if (from != 0 || to != size * 8) {
            const std::uint64_t mask = (to - from == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << (to - from)) - 1) << from;
            const Reg old = reg(t);
            emit(Op::Load, t, old, p.addr).imm = Wide::from_i64(p.off + done);
            const Reg keep = op(Op::And, t, old, constant(t, Wide::from_u64(~mask)));
            part = op(Op::Or, t, keep, op(Op::And, t, part, constant(t, Wide::from_u64(mask))));
        }
        emit(Op::Store, t, kNoReg, p.addr, part).imm = Wide::from_i64(p.off + done);
        done += size;
    }
}

Val FunctionBuilder::fit(const Place& p, Val v) {
    if (p.yes && v.reg != kNoReg) {
        const Ty t = ty(v.reg);
        const Reg out = reg(t);
        each_choice(p, [&](const Place& one) { emit(Op::Copy, t, out, fit(one, v).reg); });
        return {out, v.sgn};
    }
    if (p.bits == 0 || v.reg == kNoReg) return v;
    const Ty t = ty(v.reg);
    const unsigned n = int_bits(t);
    if (p.bits >= n) return v;
    const Reg by = constant(t, n - p.bits);
    return {op(v.sgn ? Op::AShr : Op::LShr, t, op(Op::Shl, t, v.reg, by), by), v.sgn};
}

Place FunctionBuilder::place(const IrNode& n) {
    // A class prvalue is an object of its own.
    if (is_object(n.type) && (n.kind == IrKind::Call || n.kind == IrKind::VirtualCall || n.kind == IrKind::Construct
                              || n.kind == IrKind::LValueToRValue || n.kind == IrKind::Convert
                              || n.kind == IrKind::NullPtrConst || n.kind == IrKind::FuncAddr))
        return object_value(n);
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
            if (const std::uint32_t ready = mb_.thread_init(g); ready != kNoReg)
                emit(Op::Call, Ty::None, kNoReg).id = ready;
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
            initialise(p, e, ir::construct_calls_ctor(e) ? e.var_ref : nullptr);
            built(n.var_ref);
            completed(n);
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
        case IrKind::Call: case IrKind::VirtualCall: case IrKind::Convert: case IrKind::FuncAddr:
        case IrKind::DynCast: case IrKind::TypeId:
            if (n.type && n.type->kind == TypeKind::Reference) return at_address(value(n).reg, n.type);
            unsupported(&n, "a value where an object is expected");
        case IrKind::Ternary: {
            if (names_bit_field(n)) return chosen(n);
            const BlockId a = block(), b = block(), done = block();
            branch(condition(child(n, 0)), a, b);
            const Conditional inside(conditional_);
            const Reg out = reg(Ty::Ptr);
            TypePtr t = strip_ref(n.type);
            bool reached = false;
            for (const std::size_t i : {std::size_t{1}, std::size_t{2}}) {
                at(i == 1 ? a : b);
                try {
                    const Place p = place(child(n, i));
                    if (!t) t = p.type;
                    emit(Op::Copy, Ty::Ptr, out, address_of(p));
                    reached = true;
                } catch (const NeverReached&) {}
                jump(done);
            }
            at(done);
            if (!reached) throw NeverReached{};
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
        case IrKind::FieldAccess: {
            const Place o = place(child(n, 0));
            const ir::Class* c = n.class_ref ? n.class_ref : class_of(o.type);
            Place p = member(o, c, n.field_index, &n, n.bool_value || &n == complete_base_);
            if (p.type && p.type->kind == TypeKind::Reference) {
                const Reg target = reg(Ty::Ptr);
                emit(Op::Load, Ty::Ptr, target, p.addr).imm = Wide::from_i64(p.off);
                return at_address(target, p.type);
            }
            return p;
        }
        case IrKind::MemberPtrAccess: return member_access(n, child(n, 0), child(n, 1));
        case IrKind::Throw: throw_(n);
        default: unsupported(&n, "a value where an object is expected");
    }
}

// The right side first ([expr.ass]/1).
Place FunctionBuilder::assign(const IrNode& n, Val& stored) {
    const IrNode &l = child(n, 0), &r = child(n, 1);
    const TypePtr t = strip_ref(l.type);
    // A mem-initialiser binds a reference member.
    if (binds_member(n)) {
        const Reg a = address(r);
        const Place o = place(child(l, 0));
        const Place m = member(o, l.class_ref ? l.class_ref : class_of(o.type), l.field_index, &l);
        emit(Op::Store, Ty::Ptr, kNoReg, m.addr, a).imm = Wide::from_i64(m.off);
        Place p;
        p.addr = a;
        p.type = strip_ref(l.type);
        return p;
    }
    if (t && t->kind == TypeKind::Array) {
        const Place p = place(l);
        initialise(p, r);
        return p;
    }
    if (by_address(t)) {
        namespace rl = ir::result_lend;
        if (!rl::is_assignment_store(n) && (rl::is_placement_store(n) || rl::pure_place(l))) {
            Place p = place(l);
            p.sub = p.sub || !rl::is_placement_store(n);
            initialise(p, r);
            return p;
        }
        const Place from = object_value(r);
        const Place p = place(l);
        copy_object(p, from, &n);
        return p;
    }
    const Val v = scalar(r);
    const Place p = place(l);
    if (!p.type) unsupported(&n, "an assignment to an object without a type");
    stored = fit(p, convert(v, p.type, &n));
    store(p, stored, &n);
    if (l.kind == IrKind::VarRef && l.var_ref && r.kind == IrKind::BoolConst && r.bool_value
        && mb_.is_exit_guard(l.var_ref))
        guard_set(*l.var_ref);
    return p;
}

// ---- calls ------------------------------------------------------------------

// The value of an argument for a parameter of type `param`.
Reg FunctionBuilder::argument(const IrNode& n, TypePtr param) {
    if (param && param->kind == TypeKind::Reference) return address(n);
    if (by_address(param)) {
        // Its class says who makes the parameter's object: the lowering
        // (the argument is its address) or this call.
        const ir::Class* c = class_of(param);
        if (c && c->passed_by_address == 1 && n.type && n.type->kind == TypeKind::Reference) return address(n);
        const Place p = temporary(param, &n);
        initialise(p, n);
        return address_of(p);
    }
    if (!param || mb_.scalar(param) == Ty::None) unsupported(&n, "an argument of this type");
    const Val v = convert(scalar(n), param, &n);
    if (v.reg == kNoReg) unsupported(&n, "an argument without a value");
    return v.reg;
}

void FunctionBuilder::emit_call(const ir::Function& f, std::vector<Reg> args, const IrNode* at) {
    const std::uint32_t id = mb_.function(f, at);
    if (takes_table(f) && args.size() == f.params.size()) args.insert(args.begin() + 1, constant(Ty::Ptr, 0));
    Inst& i = emit(Op::Call, Ty::None, kNoReg);
    i.id = id;
    i.args = std::move(args);
}

Val FunctionBuilder::returned(Inst& i, TypePtr result) {
    // `i` was emitted without its result; void has none.
    if (!result || result->kind == TypeKind::Void || by_address(result)) return {};
    const Ty t = mb_.scalar(result);
    i.ty = t;
    i.dst = static_cast<Reg>(f_.regs.size());
    f_.regs.push_back(t);
    const bool ref = result->kind == TypeKind::Reference;
    return {i.dst, !ref && mb_.is_signed(result), ref ? result->pointee : nullptr};
}

void FunctionBuilder::result_argument(TypePtr result, std::vector<Reg>& args, const Place* built_at, const IrNode& n) {
    if (!result) unsupported(&n, "a call of a function without a return type");
    if (by_address(result)) args.push_back(address_of(built_at ? *built_at : temporary(result, &n)));
    else if (result->kind != TypeKind::Void && mb_.scalar(result) == Ty::None)
        unsupported(&n, "a function with this return type");
}

Val FunctionBuilder::call(const IrNode& n, const Place* built_at) {
    std::vector<Reg> args;
    // An argument for the `...` of a function is evaluated and dropped:
    // nothing in std/ or the language here reads it.
    const auto extra = [&](TypePtr param, const IrNode& e) {
        if (param) args.push_back(argument(e, param));
        else discard(e);
    };
    if (!n.callee) {
        if (n.int_value == 1) return member_call(n, built_at);
        const IrNode& target = child(n, 0);
        TypePtr ft = strip_ref(target.type);
        if (ft && ft->kind == TypeKind::Pointer) ft = ft->pointee;
        if (!ft || ft->kind != TypeKind::Function) unsupported(&n, "an indirect call of no function type");
        if (n.children.size() - 1 < ft->param_types.size()) unsupported(&n, "a call with missing arguments");
        const TypePtr result = ft->return_type;
        result_argument(result, args, built_at, n);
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
        args.insert(args.begin(), p);
        for (std::size_t i = 1; i < n.children.size(); ++i)
            extra(i - 1 < ft->param_types.size() ? ft->param_types[i - 1] : nullptr, child(n, i));
        Inst& i = emit(Op::CallPtr, Ty::None, kNoReg);
        i.args = std::move(args);
        return returned(i, result);
    }
    const ir::Function& f = *n.callee;
    if (f.is_destructor && mb_.does_nothing(f)) {
        for (const auto& c : n.children) if (c) discard(*c);
        return {};
    }
    if (!f.body && !f.undefined_ctor_reason.empty()) {
        trap(f.undefined_ctor_reason);
        throw NeverReached{};
    }
    const TypePtr result = f.return_type;
    result_argument(result, args, built_at, n);
    // Only a complete object constructs or destroys its virtual bases; the
    // vptr may be one of theirs meanwhile.
    if (class_ && (f.is_constructor || f.is_destructor))
        if (const IrNode* b = base_access(n); b && b->class_ref == class_) complete_base_ = b;
    // [class.cdtor]/3: an argument of a base's constructor may convert
    // `this`, whose vptr is not stored yet or another base's.
    if (class_ && f.is_constructor && base_access(n))
        for (std::size_t i = 1; i < n.children.size(); ++i)
            if (n.children[i] && names_this(*n.children[i])) { store_vptrs(f_.params[0], class_, &n); break; }
    if (f.is_consteval) {
        // [expr.const]/20: an immediate invocation is a constant expression;
        // one with a value-dependent argument arrives here still a call.
        const std::optional<Wide> bits =
            mb_.scalar(result) == Ty::None ? std::nullopt : mb_.constant(n, result);
        if (bits) return constant_value(result, *bits);
        // Evaluated when the program runs, unless that shows.
        if (mb_.scalar(result) != Ty::None || mb_.asks_constant_evaluated(n))
            unsupported(&n, "an immediate invocation whose value is no number");
    }
    for (std::size_t i = 0; i < n.children.size(); ++i)
        extra(i < f.params.size() ? f.params[i]->type : nullptr, child(n, i));
    // (`x++` calls `operator++(T&, int)` without its second argument)
    for (std::size_t i = n.children.size(); i < f.params.size(); ++i) {
        const Ty t = mb_.scalar(f.params[i]->type);
        if (!is_int(t)) unsupported(&n, "a call with missing arguments");
        args.push_back(constant(t, 0));
    }
    if (ir::is_allocation_intrinsic(f.intrinsic) && !f.body) {
        std::size_t align_arg = 0;
        const bool frees = f.intrinsic == ir::Intrinsic::OperatorDelete || f.intrinsic == ir::Intrinsic::OperatorDeleteArray;
        if (args.empty()) unsupported(&n, "this allocation function");
        if (const ir::Function* to = ir::forwarded_alloc_fn(f, mb_.replaced, align_arg)) {
            std::vector<Reg> passed{args[0]};
            if (align_arg != 0) passed.push_back(args.at(align_arg));
            if (passed.size() != to->params.size()) unsupported(&n, "this allocation function");
            const std::uint32_t id = mb_.function(*to, &n);
            Inst& i = emit(Op::Call, Ty::None, kNoReg);
            i.id = id;
            i.args = std::move(passed);
            return returned(i, result);
        }
        if (frees) { release(args[0]); return {}; }
        const Ty pint = pointer_int(*mb_.out);
        Reg align = constant(pint, static_cast<std::int64_t>(mb_.ti.default_new_align));
        for (std::size_t i = 1; i < f.params.size() && i < args.size(); ++i)
            if (is_int(ty(args[i]))) align = resize({args[i]}, pint, false).reg;
        const Reg p = reg(Ty::Ptr);
        Inst& i = emit(Op::CallRt, Ty::Ptr, p);
        i.text = "cpl_allocate";
        i.args = {args[0], align};
        return {p};
    }
    if (f.intrinsic != ir::Intrinsic::None) return intrinsic(f, args, n);
    const std::uint32_t id = mb_.function(f, &n);
    if (takes_table(f)) args.insert(args.begin() + 1, table_argument(n, f));
    Inst& i = emit(Op::Call, Ty::None, kNoReg);
    i.id = id;
    i.args = std::move(args);
    return returned(i, result);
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
        case ir::Intrinsic::CurrentException: rt = "cpl_exc_current"; break;
        case ir::Intrinsic::UncaughtExceptions: rt = "cpl_exc_uncaught"; break;
        case ir::Intrinsic::ExceptionPtrAddref: rt = "cpl_exc_addref"; break;
        case ir::Intrinsic::ExceptionPtrRelease: throwing_runtime("cpl_exc_release", Ty::None, args); return {};
        case ir::Intrinsic::RethrowException: {
            const Reg e = reg(Ty::Ptr);
            Inst& i = emit(Op::CallRt, Ty::Ptr, e);
            i.text = "cpl_exc_rethrow_handle";
            i.args = args;
            unwind(e);
        }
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
