#include "lir/builder_internal.h"

#include <array>

// Pointers to members, in the C++ ABI's encoding
// (`CXXABI::encode_member_pointer`). One to a data member is an integer,
// the member's offset, and -1 is null. One to a member function is an
// object of two words that travels by address, as a class object does:
// `code`, the function or its offset in the vtable, and `adj`, what to add
// to `this`. Which word's low bit says "virtual" is the target's.
namespace lir {

using ir::BinOp;
using ::target::MemberKind;
using ::target::MemberPointer;

bool is_member_function_pointer(TypePtr t) { return t && t->member_of && t->kind == TypeKind::Pointer; }
bool is_data_member_pointer(TypePtr t) { return t && t->member_of && t->kind == TypeKind::Int; }
bool by_address(TypePtr t) { return t && (t->kind == TypeKind::Struct || is_member_function_pointer(t)); }

// ---- constants --------------------------------------------------------------

std::array<std::int64_t, 2> ModuleBuilder::member_words(const MemberPointer& v, const IrNode* at) const {
    const std::uint64_t w = byte_size(*out, Ty::Ptr);
    std::array<std::uint8_t, 32> b{};
    if (ti.endian != ::target::Endian::Little || tg.cxx_abi().member_pointer_rep(MemberKind::Function).size != 2 * w
        || !tg.cxx_abi().encode_member_pointer(MemberKind::Function, v, b.data()))
        unsupported(at, "a pointer to member function of this target");
    std::array<std::int64_t, 2> r{};
    for (std::size_t k = 0; k < 2; ++k) {
        std::uint64_t x = 0;
        for (std::uint64_t i = 0; i < w; ++i) x |= std::uint64_t{b[k * w + i]} << (8 * i);
        r[k] = static_cast<std::int64_t>(x);
    }
    return r;
}

bool ModuleBuilder::virtual_bit_in_adj(const IrNode* at) const {
    MemberPointer v;
    v.form = MemberPointer::Form::Virtual;
    return (member_words(v, at)[1] & 1) != 0;
}

std::array<std::int64_t, 2> ModuleBuilder::virtual_member_words(const ir::Function& f, const IrNode* at) const {
    MemberPointer v;
    v.form = MemberPointer::Form::Virtual;
    v.vtable_offset = ir::virtual_member_offset(&f);
    if (v.vtable_offset < 0) unsupported(at, "a virtual call of a function without a vtable slot");
    return member_words(v, at);
}

bool ModuleBuilder::constant_member(const IrNode& n, TypePtr t, Data& d, std::uint64_t at) {
    const std::uint64_t w = byte_size(*out, Ty::Ptr);
    if (is_data_member_pointer(t)) {
        if (n.kind != IrKind::MemberOffsetConst && n.kind != IrKind::NullPtrConst) return false;
        word(d, at, n.kind == IrKind::NullPtrConst ? -1 : n.int_value);
        return true;
    }
    if (n.kind == IrKind::NullPtrConst) return true;
    if (n.kind != IrKind::FuncAddr || !n.callee) return false;
    if (n.callee->is_virtual) {
        const std::array<std::int64_t, 2> v = virtual_member_words(*n.callee, &n);
        word(d, at, v[0]);
        word(d, at + w, v[1]);
        return true;
    }
    address(d, at, true, function(*n.callee, &n));
    return true;
}

// The null pointers to data members in a zero-initialised object.
void ModuleBuilder::null_members(Data& d, TypePtr t, std::uint64_t at) {
    if (!holds_data_member_pointer(t)) return;
    if (is_data_member_pointer(t)) { word(d, at, -1); return; }
    if (t->kind == TypeKind::Array) {
        const std::uint64_t es = size_of(t->array.elem, nullptr);
        for (std::uint64_t i = 0; i < t->array.size; ++i) null_members(d, t->array.elem, at + i * es);
        return;
    }
    const ir::Class* c = t->class_def;
    for (std::size_t i = 0; i < c->fields.size(); ++i)
        if (!c->is_union_shadow_slot(i))
            null_members(d, c->fields[i].type, at + static_cast<std::uint64_t>(ir::field_byte_offset(tg, c, i)));
}

bool ModuleBuilder::holds_data_member_pointer(TypePtr t) {
    t = element_of(t);
    if (is_data_member_pointer(t)) return true;
    const ir::Class* c = class_of(t);
    if (!c) return false;
    const auto [it, fresh] = holds_member_pointer_.emplace(c, false);
    if (!fresh) return it->second;
    bool any = false;
    for (std::size_t i = 0; !any && i < c->fields.size(); ++i)
        any = !c->is_union_shadow_slot(i) && holds_data_member_pointer(c->fields[i].type);
    return holds_member_pointer_[c] = any;
}

// ---- values -----------------------------------------------------------------

void FunctionBuilder::null_members(const Place& p, const IrNode* n) {
    if (!mb_.holds_data_member_pointer(p.type)) return;
    if (is_data_member_pointer(p.type)) { store(p, {constant(pointer_int(*mb_.out), -1)}, n); return; }
    if (p.type->kind == TypeKind::Array) {
        const Ty pint = pointer_int(*mb_.out);
        const Reg array = address_of(p), from = constant(pint, 0), to = constant(pint, p.type->array.size);
        each_element(array, p.type->array.elem, from, to, false, n,
                     [&](const Place& e) { null_members(e, n); });
        return;
    }
    const ir::Class* c = p.type->class_def;
    for (std::size_t i = p.base ? c->virtual_subobjects.size() : 0; i < c->fields.size(); ++i)
        if (!c->is_union_shadow_slot(i) && mb_.holds_data_member_pointer(c->fields[i].type))
            null_members(member(p, c, i, n, true), n);
}

FunctionBuilder::MemberFn FunctionBuilder::load_member_fn(const Place& p) {
    const Ty pint = pointer_int(*mb_.out);
    const Reg a = address_of(p);
    MemberFn m;
    m.code = load_at(pint, a, 0);
    m.adj = load_at(pint, a, static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr)));
    return m;
}

void FunctionBuilder::store_member_fn(const Place& p, const MemberFn& m) {
    const Ty pint = pointer_int(*mb_.out);
    const Reg a = address_of(p);
    emit(Op::Store, pint, kNoReg, a, m.code);
    emit(Op::Store, pint, kNoReg, a, m.adj).imm = Wide::from_u64(byte_size(*mb_.out, Ty::Ptr));
}

// Is it a function? (Null has no code and is not virtual.)
Reg FunctionBuilder::names_member_fn(const MemberFn& m, const IrNode* n) {
    const Ty pint = pointer_int(*mb_.out);
    Reg any = m.code;
    if (mb_.virtual_bit_in_adj(n)) any = op(Op::Or, pint, any, op(Op::And, pint, m.adj, constant(pint, 1)));
    return compare(Op::Ne, any, constant(pint, 0));
}

// Builds the pointer to member function `n` yields in `p`; false: `n` names
// or copies one, as it would a class object.
bool FunctionBuilder::build_member_fn(const Place& p, const IrNode& n) {
    const Ty pint = pointer_int(*mb_.out);
    switch (n.kind) {
        case IrKind::NullPtrConst: store_member_fn(p, {constant(pint, 0), constant(pint, 0)}); return true;
        case IrKind::FuncAddr: {
            if (!n.callee) unsupported(&n, "a pointer to no member function");
            if (n.callee->is_virtual) {
                const std::array<std::int64_t, 2> v = mb_.virtual_member_words(*n.callee, &n);
                store_member_fn(p, {constant(pint, v[0]), constant(pint, v[1])});
                return true;
            }
            const std::uint32_t id = mb_.function(*n.callee, &n);
            mb_.out->functions[id].address_taken = true;
            const Reg f = reg(Ty::Ptr);
            emit(Op::FuncAddr, Ty::Ptr, f).id = id;
            store_member_fn(p, {op(Op::PtrToInt, pint, f), constant(pint, 0)});
            return true;
        }
        case IrKind::Construct:   // `T()`
            if (n.children.empty()) {
                store_member_fn(p, {constant(pint, 0), constant(pint, 0)});
                return true;
            }
            if (!n.children[0]) unsupported(&n, "a node with a missing operand");
            initialise(p, *n.children[0]);
            return true;
        case IrKind::Convert: {
            const IrNode& e = *n.children.at(0);
            if (n.int_value == 1 || (n.type && n.type->kind == TypeKind::Reference)) return false;
            if (!is_member_function_pointer(strip_ref(e.type))) {   // `nullptr`
                discard(e);
                store_member_fn(p, {constant(pint, 0), constant(pint, 0)});
                return true;
            }
            const MemberFn m = load_member_fn(object_value(e));
            if (n.int_value == 0 || n.int_value == 5) { store_member_fn(p, m); return true; }
            if (n.int_value != 2 && n.int_value != 3) unsupported(&n, "this conversion of a pointer to member");
            // [conv.mem]/2: `this` moves by the base's offset; null stays.
            std::int64_t d = n.int_value == 2 ? n.field_index : -static_cast<std::int64_t>(n.field_index);
            if (mb_.virtual_bit_in_adj(&n)) d *= 2;
            const Reg adj = reg(pint);
            emit(Op::Copy, pint, adj, m.adj);
            const BlockId some = block(), done = block();
            branch(names_member_fn(m, &n), some, done);
            at(some);
            emit(Op::Add, pint, adj, m.adj, constant(pint, d));
            jump(done);
            at(done);
            store_member_fn(p, {m.code, adj});
            return true;
        }
        default: return false;
    }
}

Val FunctionBuilder::convert_data_member(const IrNode& n, const IrNode& e) {
    const Ty pint = pointer_int(*mb_.out);
    if (!is_data_member_pointer(strip_ref(e.type))) {   // `nullptr`
        discard(e);
        return {constant(pint, -1)};
    }
    const Reg v = scalar(e).reg;
    if (n.int_value == 0 || n.int_value == 5) return {v};
    if (n.int_value != 2 && n.int_value != 3) unsupported(&n, "this conversion of a pointer to member");
    const std::int64_t d = n.int_value == 2 ? n.field_index : -static_cast<std::int64_t>(n.field_index);
    const Reg out = reg(pint);
    emit(Op::Copy, pint, out, v);
    const BlockId some = block(), done = block();
    branch(compare(Op::Ne, v, constant(pint, -1)), some, done);
    at(some);
    emit(Op::Add, pint, out, v, constant(pint, d));
    jump(done);
    at(done);
    return {out};
}

// [conv.bool]/1.
Reg FunctionBuilder::member_truth(const IrNode& n) {
    const TypePtr t = strip_ref(n.type);
    if (is_member_function_pointer(t)) return names_member_fn(load_member_fn(object_value(n)), &n);
    return compare(Op::Ne, scalar(n).reg, constant(pointer_int(*mb_.out), -1));
}

// [expr.eq]/4: equal when both are null or name the same member.
Val FunctionBuilder::compare_members(const IrNode& n, const IrNode& l, const IrNode& r) {
    if (n.bin_op != BinOp::Eq && n.bin_op != BinOp::Ne) unsupported(&n, "this operation on a pointer to member");
    const Ty pint = pointer_int(*mb_.out);
    const TypePtr lt = strip_ref(l.type), rt = strip_ref(r.type);
    const bool fn = is_member_function_pointer(lt) || is_member_function_pointer(rt);
    Reg equal = kNoReg;
    if (!fn) {
        const auto one = [&](const IrNode& e, TypePtr t) {
            if (is_data_member_pointer(t)) return scalar(e).reg;
            discard(e);   // `nullptr`
            return constant(pint, -1);
        };
        const Reg a = one(l, lt);
        equal = compare(Op::Eq, a, one(r, rt));
    } else {
        const auto one = [&](const IrNode& e, TypePtr t) {
            if (is_member_function_pointer(t)) return load_member_fn(object_value(e));
            discard(e);
            return MemberFn{constant(pint, 0), constant(pint, 0)};
        };
        const MemberFn a = one(l, lt), b = one(r, rt);
        const Reg a_names = names_member_fn(a, &n), b_names = names_member_fn(b, &n);
        const Reg either = op(Op::Or, Ty::I8, a_names, b_names);
        const Reg code = compare(Op::Eq, a.code, b.code), adj = compare(Op::Eq, a.adj, b.adj);
        const Reg same = op(Op::And, Ty::I8, code, adj);
        equal = op(Op::Or, Ty::I8, same, compare_const(Op::Eq, either, 0));
    }
    return flag(n.bin_op == BinOp::Eq ? equal : compare(Op::Eq, equal, constant(Ty::I8, 0)));
}

// ---- use --------------------------------------------------------------------

// `obj.*mp`: the pointer is evaluated first, as the interpreter does.
Place FunctionBuilder::member_access(const IrNode& n, const IrNode& object, const IrNode& pointer) {
    const TypePtr pt = strip_ref(pointer.type);
    if (!is_data_member_pointer(pt)) unsupported(&n, "an access through no pointer to data member");
    const Reg m = scalar(pointer).reg;
    const Place o = place(object);
    trap_if(compare(Op::Eq, m, constant(pointer_int(*mb_.out), -1)), "access through a null pointer to member");
    const Reg a = to_base(address_of(o), class_of(o.type), pt->member_of, &n);
    Place p;
    p.addr = op(Op::PtrAdd, Ty::Ptr, a, m);
    p.type = strip_ref(n.type);
    p.sub = true;
    return p;
}

// `(obj.*mp)(args)`: children are the pointer, the object's address, args.
Val FunctionBuilder::member_call(const IrNode& n, const Place* built_at) {
    const auto child = [&](std::size_t i) -> const IrNode& {
        if (i >= n.children.size() || !n.children[i]) unsupported(&n, "a node with a missing operand");
        return *n.children[i];
    };
    const Ty pint = pointer_int(*mb_.out);
    const TypePtr mt = strip_ref(child(0).type);
    const TypePtr ft = is_member_function_pointer(mt) ? mt->pointee : nullptr;
    if (!ft || ft->kind != TypeKind::Function || ft->param_types.empty())
        unsupported(&n, "a call through no pointer to member function");
    if (n.children.size() - 1 < ft->param_types.size()) unsupported(&n, "a call with missing arguments");
    const MemberFn m = load_member_fn(object_value(child(0)));
    trap_if(compare_const(Op::Eq, names_member_fn(m, &n), 0),
            "call through a null pointer to member function");
    std::vector<Reg> args{kNoReg};
    result_argument(ft->return_type, args, built_at, n);
    const std::size_t self = args.size();
    for (std::size_t i = 1; i < n.children.size(); ++i) {
        if (i - 1 < ft->param_types.size()) args.push_back(argument(child(i), ft->param_types[i - 1]));
        else discard(child(i));
    }
    const bool in_adj = mb_.virtual_bit_in_adj(&n);
    const Reg one = constant(pint, 1);
    const Reg by = in_adj ? op(Op::AShr, pint, m.adj, one) : m.adj;
    args[self] = op(Op::PtrAdd, Ty::Ptr, args[self], by);
    const Reg f = reg(Ty::Ptr);
    const BlockId virt = block(), plain = block(), go = block();
    branch(compare_const(Op::Ne, op(Op::And, pint, in_adj ? m.adj : m.code, one), 0), virt, plain);
    at(virt);
    const Reg entry = in_adj ? m.code : op(Op::Sub, pint, m.code, one);
    emit(Op::Load, Ty::Ptr, f, op(Op::PtrAdd, Ty::Ptr, load_at(Ty::Ptr, args[self], 0), entry));
    jump(go);
    at(plain);
    emit(Op::IntToPtr, Ty::Ptr, f, m.code);
    jump(go);
    at(go);
    args[0] = f;
    Inst& i = emit(Op::CallPtr, Ty::None, kNoReg);
    i.args = std::move(args);
    return returned(i, ft->return_type);
}

}  // namespace lir
