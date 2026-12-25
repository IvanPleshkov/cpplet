#include "lir/builder_internal.h"

#include <algorithm>

// Classes with virtual functions or virtual bases: vtables, thunks and RTTI
// objects as data and small functions, the vptr stores, virtual calls,
// conversions to a virtual base, `typeid` and `dynamic_cast`. Every offset
// is the C++ ABI description's (`Class::abi_vtables`, src/target/cxx_abi.h).
//
// A constructor or destructor of a class with virtual bases takes a hidden
// parameter after `this`, its construction table: null for a complete
// object (what `__most_derived` asks), else the vtables this subobject has
// while the object around it is being built ([class.cdtor]/4). The table of
// the subobject B at some offset of a D holds the address of the table of
// each non-virtual base of B that has virtual bases itself; then, for each
// vtable of B's group there (how many depends on D: a virtual base may lose
// its place as B's primary base), its address point and the offset of the
// vptr that holds it; then a null.
namespace lir {

using ::target::VTable;
using ::target::VTableEntry;
using ::target::VTableLayout;

namespace {

// The base subobject slots of `c` that are its own to initialise and need
// a construction table, in order.
std::vector<std::size_t> nested_bases(const ir::Class* c) {
    std::vector<std::size_t> out;
    for (std::size_t i = c->virtual_subobjects.size(); i < c->fields.size(); ++i)
        if (is_base_slot(c, i) && has_virtual_bases(class_of(c->fields[i].type))) out.push_back(i);
    return out;
}

const ir::Class* pointed_class(TypePtr t) {
    while (t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference) && !t->member_of) t = t->pointee;
    return class_of(t);
}

// How `to` is reached from `from` through a virtual base: the last one on
// the path, and the offset of `to` in it.
bool virtual_path(const ::target::Target& tg, const ir::Class* from, const ir::Class* to, const ir::Class*& vbase,
                  std::int64_t& rest) {
    for (const ir::Class* v : from->virtual_subobjects) {
        rest = 0;
        if (v != to && !ir::base_subobject_offset(tg, v, to, rest)) continue;
        vbase = v;
        return true;
    }
    return false;
}

// Does a base of the object under construction get its value without a
// constructor call before the vptrs are stored? 1: yes, 0: no, -1: the
// stores have been reached.
int bare_base_init(const IrNode& n) {
    switch (n.kind) {
        case IrKind::InitVPtrs: return -1;
        case IrKind::Block: case IrKind::Try: case IrKind::If:
            for (const auto& c : n.children)
                if (c && c->kind != IrKind::VarRef && c->kind != IrKind::Catch)
                    if (const int r = bare_base_init(*c); r != 0) return r;
            return 0;
        case IrKind::ExprStmt:
            return !n.children.empty() && n.children[0] && n.children[0]->kind != IrKind::Call ? 1 : 0;
        default: return 1;
    }
}

}  // namespace

bool names_this(const IrNode& n) {
    if (n.kind == IrKind::VarRef && n.var_ref && n.var_ref->name == "this") return true;
    return std::any_of(n.children.begin(), n.children.end(), [](const auto& c) { return c && names_this(*c); });
}

bool is_base_slot(const ir::Class* c, std::size_t i) {
    return i < c->field_origin.size() && c->field_origin[i] && c->field_origin[i] != c;
}

bool has_virtual_bases(const ir::Class* c) { return c && !c->virtual_subobjects.empty(); }

bool takes_table(const ir::Function& f) {
    return (f.is_constructor || f.is_destructor) && has_virtual_bases(f.owning_class) && ir::takes_this(f);
}

// ---- data -------------------------------------------------------------------

void ModuleBuilder::word(Data& d, std::uint64_t at, std::int64_t v) const {
    write(d, at, pointer_int(*out), ir::wide_wrap(Wide::from_i64(v), int_bits(pointer_int(*out)), false));
}

std::uint32_t ModuleBuilder::reserve_data(std::string name, std::uint64_t size) {
    Data d;
    d.name = std::move(name);
    d.size = size;
    d.align = byte_size(*out, Ty::Ptr);
    d.read_only = true;
    out->data.push_back(std::move(d));
    return static_cast<std::uint32_t>(out->data.size() - 1);
}

void ModuleBuilder::fill_data(std::uint32_t id, Data d) {
    std::sort(d.relocs.begin(), d.relocs.end(), [](const Reloc& a, const Reloc& b) { return a.at < b.at; });
    Data& to = out->data[id];
    to.bytes = std::move(d.bytes);
    to.relocs = std::move(d.relocs);
}

void ModuleBuilder::address(Data& d, std::uint64_t at, bool function, std::uint32_t id, std::int64_t offset) {
    Reloc r;
    r.at = at;
    r.function = function;
    r.id = id;
    r.offset = offset;
    if (function) out->functions[id].address_taken = true;
    d.relocs.push_back(r);
}

// The vtables of the `c` subobject at `offset` of an object of class
// `complete` under construction; of a complete `c` when they are the same.
const ModuleBuilder::VTables& ModuleBuilder::vtables(const ir::Class* complete, const ir::Class* c,
                                                     std::int64_t offset, const IrNode* at) {
    const auto [it, fresh] = vtables_.emplace(std::make_tuple(complete, c, offset), VTables{});
    VTables& v = it->second;
    if (!fresh) return v;
    if (!c->abi_virtuals_built || !complete->abi_virtuals_built) unsupported(at, "a class with virtual functions and no layout");
    v.layout = complete == c && offset == 0
                   ? c->abi_vtables
                   : tg.cxx_abi().construction_vtable_layout(complete->layout.shape, complete->layout.record,
                                                             complete->abi_virtuals, &c->layout.shape, offset);
    const VTableLayout& l = v.layout;
    const std::uint64_t es = byte_size(*out, Ty::Ptr);
    if (!l.valid || l.size <= 0 || static_cast<std::uint64_t>(l.entry_size) != es)
        unsupported(at, "a class with virtual functions and no layout");
    v.data = reserve_data("vtable_" + leaf(c->name), static_cast<std::uint64_t>(l.size));
    Data d;
    const std::uint32_t type = rtti(std::string(c->name), nullptr, at);
    for (const VTable& t : l.vtables) {
        const std::uint64_t point = static_cast<std::uint64_t>(t.address_point);
        word(d, point - 2 * es, -t.offset);
        address(d, point - es, false, type);
        for (std::size_t k = 0; k < t.offsets.size(); ++k) word(d, point - (k + 3) * es, t.offsets[k]);
        for (std::size_t k = 0; k < t.functions.size(); ++k)
            address(d, point + k * es, true, vtable_function(t.functions[k], at));
    }
    fill_data(v.data, std::move(d));
    return v;
}

// What an entry holds: the final overrider, or a function that adjusts
// `this` and the result around it (Itanium 2.5.3).
std::uint32_t ModuleBuilder::vtable_function(const VTableEntry& e, const IrNode* at) {
    using Kind = VTableEntry::Kind;
    const ir::Function* f = ir::abi_virtual_function(e.overrider);
    const auto traps = [&](const char* name, std::string text) {
        const auto [it, fresh] = trap_functions_.emplace(name, 0u);
        if (fresh) {
            Function shell;
            shell.name = name;
            it->second = add_function(std::move(shell), [text](FunctionBuilder& b) { return b.trap_only(text); });
        }
        return it->second;
    };
    if (!f) return traps("no_overrider", "a virtual call: the class has no unique final overrider for the slot ([class.virtual]/2)");
    if (!f->body) return traps("pure_virtual", "pure virtual function called");
    const bool adjusts = e.this_adjustment != 0 || e.this_adjustment_virtual || e.return_adjustment != 0
                         || e.return_adjustment_virtual;
    if (!adjusts && (e.kind == Kind::Function || (e.kind == Kind::CompleteDtor && !takes_table(*f))))
        return function(*f, at);
    const ir::Function* slot = e.return_adjustment_virtual ? ir::abi_virtual_function(e.slot) : nullptr;
    const auto key = std::make_tuple(f, slot, static_cast<int>(e.kind), e.this_adjustment,
                                     e.this_adjustment_virtual ? e.this_vcall_offset : 0, e.return_adjustment);
    if (const auto it = entries_.find(key); it != entries_.end()) return it->second;
    Function shell = signature(*f, at, true, false);
    shell.name = (e.kind == Kind::DeletingDtor ? "delete_" : e.kind == Kind::CompleteDtor ? "destroy_" : "thunk_")
                 + (f->is_destructor && f->owning_class ? leaf(f->owning_class->name) : shell.name);
    const std::uint32_t id = add_function(std::move(shell), [f, e, slot](FunctionBuilder& b) {
        return b.vtable_entry(*f, e, slot);
    });
    entries_.emplace(key, id);
    return id;
}

std::uint32_t ModuleBuilder::construction_table(const ir::Class* complete, const ir::Class* c, std::int64_t offset,
                                                const IrNode* at) {
    const auto key = std::make_tuple(complete, c, offset);
    if (const auto it = tables_.find(key); it != tables_.end()) return it->second;
    const VTables& v = vtables(complete, c, offset, at);
    const std::uint64_t ptr = byte_size(*out, Ty::Ptr);
    const std::vector<std::size_t> nested = nested_bases(c);
    const std::uint32_t id = reserve_data("construct_" + leaf(c->name),
                                          (nested.size() + 2 * v.layout.vtables.size() + 1) * ptr);
    tables_.emplace(key, id);
    Data d;
    std::uint64_t to = 0;
    for (const std::size_t i : nested) {
        address(d, to, false,
                construction_table(complete, class_of(c->fields[i].type), offset + ir::field_byte_offset(tg, c, i), at));
        to += ptr;
    }
    for (const VTable& t : v.layout.vtables) {
        address(d, to, false, v.data, t.address_point);
        word(d, to + ptr, t.offset + vptr_offset(t, at));
        to += 2 * ptr;
    }
    fill_data(id, std::move(d));
    return id;
}

std::int64_t ModuleBuilder::vptr_offset(const VTable& t, const IrNode* at) {
    if (by_shape_.empty())
        for (const auto& c : ir.classes) if (c) by_shape_.emplace(&c->layout.shape, c.get());
    const auto it = by_shape_.find(t.record);
    if (it == by_shape_.end() || it->second->layout.record.vptr_offset < 0)
        unsupported(at, "a class with virtual functions and no layout");
    return it->second->layout.record.vptr_offset;
}

// The object `typeid` yields for the type spelled `name`: the ABI's
// `std::type_info`, then what `cpl_dynamic_cast` reads of a class
// (src/rt/runtime.cpp `Rtti`): the number of its direct bases, and of each
// its object, its offset (of a virtual base: where the vtable holds it) and
// its flags.
std::uint32_t ModuleBuilder::rtti(const std::string& name, const ir::Class* type_info, const IrNode* at) {
    if (classes_by_name_.empty())
        for (const auto& c : ir.classes) if (c) classes_by_name_.emplace(std::string(c->name), c.get());
    if (const auto it = rtti_.find(name); it != rtti_.end()) return it->second;
    const auto find = [&](const std::string& n) -> const ir::Class* {
        const auto it = classes_by_name_.find(n);
        return it == classes_by_name_.end() ? nullptr : it->second;
    };
    const ir::Class* c = find(name);
    if (!type_info) type_info = find("std::type_info");
    const ::target::TypeInfoModel m = tg.cxx_abi().type_info_model();
    const std::uint64_t ptr = byte_size(*out, Ty::Ptr);
    if (!m.valid || m.vptr_offset != 0 || static_cast<std::uint64_t>(m.name_offset) != ptr
        || static_cast<std::uint64_t>(m.size) != 2 * ptr)
        unsupported(at, "the RTTI objects of this target");
    std::vector<std::size_t> bases;
    if (c) for (std::size_t i = 0; i < c->bases.size(); ++i) if (c->bases[i]) bases.push_back(i);
    const std::uint32_t id = reserve_data("type_" + leaf(name), (3 + 3 * bases.size()) * ptr);
    rtti_.emplace(name, id);
    Data d;
    if (type_info && type_info->abi_virtuals_built) {
        const VTables& v = vtables(type_info, type_info, 0, at);
        address(d, 0, false, v.data, v.layout.vtables.at(0).address_point);
    }
    std::string spelled = name;
    spelled.push_back('\0');
    address(d, ptr, false, text(spelled));
    word(d, 2 * ptr, static_cast<std::int64_t>(bases.size()));
    std::uint64_t to = 3 * ptr;
    for (std::size_t k = 0; k < bases.size(); ++k) {
        const std::size_t i = bases[k];
        const ir::Class* b = c->bases[i];
        const bool is_virtual = i < c->base_is_virtual.size() && c->base_is_virtual[i];
        const bool is_public = i < c->base_is_public.size() && c->base_is_public[i];
        std::int64_t offset = 0;
        if (is_virtual) offset = vbase_position(c, b, at);
        else if (k < c->layout.record.base_offsets.size()) offset = c->layout.record.base_offsets[k];
        else unsupported(at, "an object of a class without a layout");
        address(d, to, false, rtti(std::string(b->name), type_info, at));
        word(d, to + ptr, offset);
        word(d, to + 2 * ptr, (is_public ? 1 : 0) | (is_virtual ? 2 : 0));
        to += 3 * ptr;
    }
    fill_data(id, std::move(d));
    return id;
}

std::int64_t ModuleBuilder::vbase_position(const ir::Class* c, const ir::Class* vbase, const IrNode* at) const {
    for (const ::target::VBaseOffsetPosition& p : c->abi_vtables.vbase_offsets)
        if (p.vbase == &vbase->layout.shape) return p.position;
    unsupported(at, "an object of a class without a layout");
}

// ---- functions --------------------------------------------------------------

Reg FunctionBuilder::data_address(std::uint32_t id, std::int64_t offset) {
    const Reg r = reg(Ty::Ptr);
    Inst& i = emit(Op::DataAddr, Ty::Ptr, r);
    i.id = id;
    i.imm = Wide::from_i64(offset);
    return r;
}

Reg FunctionBuilder::load_at(Ty t, Reg p, std::int64_t offset) {
    const Reg r = reg(t);
    emit(Op::Load, t, r, p).imm = Wide::from_i64(offset);
    return r;
}

Reg FunctionBuilder::moved(Reg p, std::int64_t by) {
    return by == 0 ? p : op(Op::PtrAdd, Ty::Ptr, p, constant(pointer_int(*mb_.out), by));
}

// `f(p)`, or null where `p` is.
Reg FunctionBuilder::unless_null(Reg p, const std::function<Reg()>& f) {
    const Reg out = reg(Ty::Ptr);
    emit(Op::Copy, Ty::Ptr, out, p);
    const BlockId some = block(), done = block();
    branch(compare(Op::Ne, p, constant(Ty::Ptr, 0)), some, done);
    at(some);
    const Reg r = f();
    emit(Op::Copy, Ty::Ptr, out, r);
    jump(done);
    at(done);
    return out;
}

Function FunctionBuilder::vtable_entry(const ir::Function& f, const VTableEntry& e, const ir::Function* slot) {
    using Kind = VTableEntry::Kind;
    at(block());
    std::vector<Reg> args = f_.params;
    Reg& self = args[by_address(f.return_type) ? 1 : 0];
    self = moved(self, e.this_adjustment);
    if (e.this_adjustment_virtual)
        self = op(Op::PtrAdd, Ty::Ptr, self,
                  load_at(pointer_int(*mb_.out), load_at(Ty::Ptr, self, 0), e.this_vcall_offset));
    if (e.kind != Kind::Function) {
        const Reg object = self;
        if (e.kind != Kind::DeletingDtor) {
            emit_call(f, std::move(args), nullptr);
        } else {
            // [expr.delete]/3, [class.free]/4: the class that declares the
            // destructor is the object's own here.
            const TypePtr t = const_cast<ir::Module&>(mb_.ir).types.struct_of(f.owning_class);
            ir::Deallocation d = mb_.alloc.object_delete(t, nullptr);
            if (d.fn && !d.fn->body) d = {};
            const Reg size = constant(pointer_int(*mb_.out), static_cast<std::int64_t>(mb_.size_of(t, nullptr)));
            const auto free = [&] { call_deallocation(d, object, size, t, nullptr); };
            guarded(free, [&] { emit_call(f, std::move(args), nullptr); });
            free();
        }
        emit(Op::Ret, Ty::None, kNoReg);
        return finish();
    }
    const std::uint32_t id = mb_.function(f, nullptr);
    Reg r = f_.result == Ty::None ? kNoReg : reg(f_.result);
    Inst& i = emit(Op::Call, f_.result, r);
    i.id = id;
    i.args = std::move(args);
    if (e.return_adjustment != 0 || e.return_adjustment_virtual) {
        const Reg from = r;
        const auto adjusted = [&] {
            if (!e.return_adjustment_virtual) return moved(from, e.return_adjustment);
            return to_base(from, pointed_class(f.return_type), slot ? pointed_class(slot->return_type) : nullptr, nullptr);
        };
        r = f.return_type->kind == TypeKind::Reference ? adjusted() : unless_null(from, adjusted);
    }
    emit(Op::Ret, f_.result, kNoReg, r);
    return finish();
}

// ---- construction -----------------------------------------------------------

// The start of a constructor or destructor of a class with virtual bases.
void FunctionBuilder::enter_table(const ir::Function& f, Reg self, Reg table) {
    class_ = f.owning_class;
    given_table_ = table;
    const Reg complete = compare(Op::Eq, table, constant(Ty::Ptr, 0));
    table_ = reg(Ty::Ptr);
    emit(Op::Copy, Ty::Ptr, table_, table);
    const BlockId own = block(), rest = block();
    branch(complete, own, rest);
    at(own);
    emit(Op::Copy, Ty::Ptr, table_, data_address(mb_.construction_table(class_, class_, 0, nullptr)));
    jump(rest);
    at(rest);
    if (f.most_derived_local) {
        var_regs_.emplace(f.most_derived_local, complete);
        params_.insert(f.most_derived_local);   // (no cleanup waits for it)
    }
    // `this` may be converted to a virtual base before the bases exist
    // ([class.cdtor]/3), which reads the vptr; see `call` for an argument
    // of a base's constructor.
    if (f.is_constructor && f.body && bare_base_init(*f.body) == 1) store_vptrs(self, class_, nullptr);
}

void FunctionBuilder::store_vptrs(Reg self, const ir::Class* c, const IrNode* n) {
    const Ty pint = pointer_int(*mb_.out);
    if (!has_virtual_bases(c)) {
        const ModuleBuilder::VTables& v = mb_.vtables(c, c, 0, n);
        for (const VTable& t : v.layout.vtables)
            emit(Op::Store, Ty::Ptr, kNoReg, self, data_address(v.data, t.address_point)).imm =
                Wide::from_i64(t.offset + mb_.vptr_offset(t, n));
        return;
    }
    if (c != class_ || table_ == kNoReg) unsupported(n, "the vtables of another class's object");
    const std::int64_t ptr = static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr));
    const Reg entry = reg(Ty::Ptr);
    emit(Op::Copy, Ty::Ptr, entry, moved(table_, static_cast<std::int64_t>(nested_bases(c).size()) * ptr));
    const BlockId head = block(), inside = block(), done = block();
    jump(head);
    at(head);
    const Reg v = load_at(Ty::Ptr, entry, 0);
    branch(compare(Op::Ne, v, constant(Ty::Ptr, 0)), inside, done);
    at(inside);
    emit(Op::Store, Ty::Ptr, kNoReg, op(Op::PtrAdd, Ty::Ptr, self, load_at(pint, entry, ptr)), v);
    emit(Op::Copy, Ty::Ptr, entry, moved(entry, 2 * ptr));
    jump(head);
    at(done);
}

// The base subobject the call `n` of a constructor or destructor is for.
const IrNode* FunctionBuilder::base_access(const IrNode& n) {
    const IrNode* o = n.children.empty() ? nullptr : n.children[0].get();
    while (o && o->children.size() == 1 && o->children[0]
           && (o->kind == IrKind::Convert || (o->kind == IrKind::UnaryOp && o->un_op == ir::UnOp::AddrOf)))
        o = o->children[0].get();
    return o && o->kind == IrKind::FieldAccess && o->class_ref && is_base_slot(o->class_ref, o->field_index) ? o : nullptr;
}

// The construction table for that call.
Reg FunctionBuilder::table_argument(const IrNode& n, const ir::Function& f) {
    // (A delegating constructor destroys the object its target has built.)
    const bool same_object = n.ctor_delegating_call
                             || (n.ctor_subobject_call && f.owning_class == class_ && !n.children.empty() && n.children[0]
                                 && names_this(*n.children[0]));
    if (same_object) return given_table_ == kNoReg ? constant(Ty::Ptr, 0) : given_table_;
    const IrNode* o = base_access(n);
    if (!o) {
        if (n.ctor_subobject_call) unsupported(&n, "the construction of this base class");
        return constant(Ty::Ptr, 0);
    }
    const ir::Class* c = o->class_ref;
    if (c != class_ || table_ == kNoReg || class_of(c->fields[o->field_index].type) != f.owning_class)
        unsupported(&n, "the construction of this base class");
    if (o->field_index < c->virtual_subobjects.size())   // (only a complete object's)
        return data_address(mb_.construction_table(c, f.owning_class, ir::field_byte_offset(mb_.tg, c, o->field_index), &n));
    const std::vector<std::size_t> nested = nested_bases(c);
    const std::size_t k = static_cast<std::size_t>(std::find(nested.begin(), nested.end(), o->field_index) - nested.begin());
    return load_at(Ty::Ptr, table_, static_cast<std::int64_t>(k * byte_size(*mb_.out, Ty::Ptr)));
}

// ---- virtual bases ----------------------------------------------------------

Reg FunctionBuilder::virtual_base(Reg object, const ir::Class* c, const ir::Class* vbase, const IrNode* n) {
    const std::int64_t at_vptr = c->layout.record.vptr_offset;
    if (at_vptr < 0) unsupported(n, "an object of a class without a layout");
    const Reg vptr = load_at(Ty::Ptr, object, at_vptr);
    return op(Op::PtrAdd, Ty::Ptr, object, load_at(pointer_int(*mb_.out), vptr, mb_.vbase_position(c, vbase, n)));
}

// The unique `to` subobject of the `from` object at `p` (not null).
Reg FunctionBuilder::to_base(Reg p, const ir::Class* from, const ir::Class* to, const IrNode* n) {
    if (!from || !to) unsupported(n, "a conversion between these classes");
    if (from == to) return p;
    std::int64_t rest = 0;
    if (ir::base_subobject_offset(mb_.tg, from, to, rest)) return moved(p, rest);
    const ir::Class* vbase = nullptr;
    if (!virtual_path(mb_.tg, from, to, vbase, rest)) unsupported(n, "a conversion between these classes");
    return moved(virtual_base(p, from, vbase, n), rest);
}

Val FunctionBuilder::convert_to_virtual_base(const IrNode& n, const IrNode& e) {
    const ir::Class *from = pointed_class(e.type), *to = pointed_class(n.type);
    if (n.type->kind == TypeKind::Reference)
        return {to_base(address(e), from, to, &n), false, n.type->pointee};
    const Reg p = scalar(e).reg;
    if (p == kNoReg || ty(p) != Ty::Ptr) unsupported(&n, "this conversion of a class object");
    return {unless_null(p, [&] { return to_base(p, from, to, &n); })};
}

// ---- calls ------------------------------------------------------------------

Val FunctionBuilder::virtual_call(const IrNode& n, const Place* built_at) {
    if (!n.callee || n.children.empty() || !n.children[0] || n.callee->params.empty())
        unsupported(&n, "a virtual call of no function");
    const ir::Function& f = *n.callee;
    const std::int64_t slot = ir::virtual_member_offset(&f);
    if (slot < 0 || !f.owning_class) unsupported(&n, "a virtual call of a function without a vtable slot");
    std::vector<Reg> args{kNoReg};
    result_argument(f.return_type, args, built_at, n);
    const bool right_first = n.right_operand_first && n.children[1] && f.params.size() == 2;
    const Reg right = right_first ? argument(*n.children[1], f.params[1]->type) : kNoReg;
    const Reg self = argument(*n.children[0], f.params[0]->type);
    args.push_back(self);
    if (right_first) args.push_back(right);
    for (std::size_t i = right_first ? 2 : 1; i < n.children.size(); ++i) {
        if (!n.children[i]) unsupported(&n, "a node with a missing operand");
        if (i < f.params.size()) args.push_back(argument(*n.children[i], f.params[i]->type));
        else discard(*n.children[i]);
    }
    if (n.children.size() < f.params.size()) unsupported(&n, "a call with missing arguments");
    args[0] = load_at(Ty::Ptr, load_at(Ty::Ptr, self, f.owning_class->layout.record.vptr_offset), slot);
    Inst& i = emit(Op::CallPtr, Ty::None, kNoReg);
    i.args = std::move(args);
    return returned(i, f.return_type);
}

// `delete p` through a virtual destructor `d` (p is not null).
void FunctionBuilder::delete_virtual(Reg p, const ir::Function& d, const IrNode& n) {
    const ir::Class* c = d.owning_class;
    const std::int64_t slot = ir::virtual_member_offset(&d);
    if (slot < 0 || !c) unsupported(&n, "a virtual call of a function without a vtable slot");
    // The deleting destructor follows the complete one (Itanium 2.5.2).
    const Reg f = load_at(Ty::Ptr, load_at(Ty::Ptr, p, c->layout.record.vptr_offset), slot + c->abi_vtables.entry_size);
    emit(Op::CallPtr, Ty::None, kNoReg).args = {f, p};
}

void FunctionBuilder::delete_virtual_globally(Reg p, const ir::Function& d, TypePtr t, const IrNode& n) {
    const ir::Class* c = d.owning_class;
    const std::int64_t slot = ir::virtual_member_offset(&d);
    if (slot < 0 || !c) unsupported(&n, "a virtual call of a function without a vtable slot");
    const Reg vptr = load_at(Ty::Ptr, p, c->layout.record.vptr_offset);
    const Reg whole = op(Op::PtrAdd, Ty::Ptr, p,
                         load_at(pointer_int(*mb_.out), vptr, -2 * static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr))));
    ir::Deallocation dealloc = mb_.alloc.global_object_delete(t, false);
    if (dealloc.fn && !dealloc.fn->body) dealloc = {};
    // The dynamic type's size is not known here.
    if (dealloc.sized) unsupported(&n, "`::delete` through a virtual destructor with only a sized `operator delete`");
    const auto free = [&] { call_deallocation(dealloc, whole, constant(pointer_int(*mb_.out), 0), t, &n); };
    guarded(free, [&] {
        emit(Op::CallPtr, Ty::None, kNoReg).args = {load_at(Ty::Ptr, vptr, slot), p};
    });
    free();
}

// ---- RTTI -------------------------------------------------------------------

Val FunctionBuilder::type_id(const IrNode& n) {
    const TypePtr result = n.type && n.type->kind == TypeKind::Reference ? n.type->pointee : nullptr;
    if (n.int_value != 1) return {data_address(mb_.rtti(std::string(n.text), n.class_ref, &n)), false, result};
    if (n.children.empty() || !n.children[0]) unsupported(&n, "`typeid` of nothing");
    const IrNode& e = *n.children[0];
    const ir::Class* c = pointed_class(e.type);
    if (!c || c->layout.record.vptr_offset < 0) unsupported(&n, "`typeid` of this operand");
    const Reg p = e.type->kind == TypeKind::Reference ? address(e) : scalar(e).reg;
    if (n.children.size() > 1 && n.children[1]) {
        const BlockId null = block(), some = block();
        branch(compare(Op::Eq, p, constant(Ty::Ptr, 0)), null, some);
        at(null);
        stmt(*n.children[1]);
        jump(some);
        at(some);
    } else {
        trap_if(compare(Op::Eq, p, constant(Ty::Ptr, 0)), "typeid of null glvalue (std::bad_typeid)");
    }
    const Reg vptr = load_at(Ty::Ptr, p, c->layout.record.vptr_offset);
    return {load_at(Ty::Ptr, vptr, -static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr))), false, result};
}

Val FunctionBuilder::dynamic_cast_(const IrNode& n) {
    if (n.children.empty() || !n.children[0]) unsupported(&n, "`dynamic_cast` of nothing");
    const IrNode& e = *n.children[0];
    const ir::Class* c = pointed_class(e.type);
    if (!c || c->layout.record.vptr_offset < 0) unsupported(&n, "`dynamic_cast` of this operand");
    const bool ref = n.int_value == 1;
    const Reg p = e.type->kind == TypeKind::Reference ? address(e) : scalar(e).reg;
    const Reg found = unless_null(p, [&] {
        if (!n.class_ref) {   // `void*`: the whole object
            const Reg vptr = load_at(Ty::Ptr, p, c->layout.record.vptr_offset);
            return op(Op::PtrAdd, Ty::Ptr, p,
                      load_at(pointer_int(*mb_.out), vptr, -2 * static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr))));
        }
        const Reg from = data_address(mb_.rtti(std::string(c->name), nullptr, &n));
        const Reg to = data_address(mb_.rtti(std::string(n.class_ref->name), nullptr, &n));
        const Reg vptr = load_at(Ty::Ptr, p, c->layout.record.vptr_offset);
        const Reg r = reg(Ty::Ptr);
        Inst& i = emit(Op::CallRt, Ty::Ptr, r);
        i.text = "cpl_dynamic_cast";
        i.args = {p, vptr, from, to};
        return r;
    });
    if (!ref) return {found};
    const Reg failed = compare(Op::Eq, found, constant(Ty::Ptr, 0));
    if (n.children.size() > 1 && n.children[1]) {
        const BlockId bad = block(), good = block();
        branch(failed, bad, good);
        at(bad);
        stmt(*n.children[1]);
        jump(good);
        at(good);
    } else {
        trap_if(failed, "dynamic_cast to reference failed (std::bad_cast)");
    }
    return {found, false, n.type && n.type->kind == TypeKind::Reference ? n.type->pointee : nullptr};
}

}  // namespace lir
