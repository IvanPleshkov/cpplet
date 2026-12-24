#include "lir/builder_internal.h"

#include "ir/result_lend.h"

#include <algorithm>

// Objects of class and array type. An initialiser is told where its object
// is built, and passes that on: to a call as the address of its result, to
// a constructor as `this`, to the elements of an aggregate as their own
// addresses. Which initialisers build in place is the interpreter's rule
// (ir/result_lend.h); what initialises a member that no initialiser names is
// ir/object_init.h.
namespace lir {

using ir::AggregatePart;
using ir::MemberDefault;
using ir::NsdmiMode;
using ir::UnOp;

namespace {

const IrNode* only_child(const IrNode& n) { return n.children.empty() ? nullptr : n.children[0].get(); }

// Is `v` given its object inside `n`?
bool builds(const IrNode& n, const ir::Variable* v) {
    if (n.var_ref == v
        && (n.kind == IrKind::VarDecl || n.kind == IrKind::Construct || n.kind == IrKind::Materialize))
        return true;
    return std::any_of(n.children.begin(), n.children.end(), [&](const auto& c) { return c && builds(*c, v); });
}

}  // namespace

// ---- facts ------------------------------------------------------------------

std::uint64_t ModuleBuilder::align_of(TypePtr t) const {
    return static_cast<std::uint64_t>(std::max<std::int64_t>(1, ir::type_byte_align(tg, t)));
}

std::uint64_t ModuleBuilder::own_size(TypePtr t, bool base, const IrNode* at) const {
    const ir::Class* c = class_of(t);
    if (!c) return size_of(t, at);
    const std::int64_t n = base && has_virtual_bases(c) ? c->layout.record.nvsize : ir::class_data_size(tg, c);
    if (n < 0) unsupported(at, "an object of a class without a layout");
    return c->layout.record.empty ? 0 : static_cast<std::uint64_t>(n);
}

bool ModuleBuilder::has_defaults(TypePtr t, NsdmiMode mode, bool as_base) {
    t = element_of(t);
    const ir::Class* c = class_of(t);
    if (!c || mode == NsdmiMode::None) return false;
    const auto [it, fresh] = has_defaults_.emplace(std::make_pair(c, static_cast<int>(mode) * 2 + as_base), false);
    if (!fresh) return it->second;
    bool any = false;
    for (std::size_t i = as_base ? c->virtual_subobjects.size() : 0; !any && i < c->fields.size(); ++i) {
        const MemberDefault d = ir::member_default(c, i, mode);
        any = d.kind == MemberDefault::Initialiser || d.kind == MemberDefault::Zero
              || (d.kind == MemberDefault::Type && has_defaults(c->fields[i].type, d.mode, d.as_base));
    }
    return has_defaults_[{c, static_cast<int>(mode) * 2 + as_base}] = any;
}

// `ZeroFill` zeroes what no initialiser has written ([dcl.init]/9), which
// generated code cannot tell: an object one may reach starts out zero.
bool ModuleBuilder::wants_zero(TypePtr t) {
    const ir::Class* c = class_of(element_of(t));
    if (!c) return false;
    const auto [it, fresh] = wants_zero_.emplace(c, false);
    if (!fresh) return it->second;
    bool any = false;
    for (const ir::Function* f : c->methods) {
        if (any || !f || !f->is_constructor || f->owning_class != c || !f->body) continue;
        std::vector<const IrNode*> work{f->body.get()};
        while (!any && !work.empty()) {
            const IrNode* n = work.back();
            work.pop_back();
            any = n->kind == IrKind::ZeroFill;
            for (const auto& ch : n->children) if (ch) work.push_back(ch.get());
        }
    }
    for (std::size_t i = 0; !any && i < c->fields.size(); ++i) any = wants_zero(c->fields[i].type);
    return wants_zero_[c] = any;
}

bool ModuleBuilder::does_nothing(const IrNode& n) {
    switch (n.kind) {
        case IrKind::Block:
            for (const auto* list : {&n.children, &n.cleanup})
                for (const auto& c : *list) if (c && !does_nothing(*c)) return false;
            return true;
        case IrKind::ExprStmt: return !only_child(n) || does_nothing(*only_child(n));
        case IrKind::Call:
            return n.callee && n.callee->is_destructor && does_nothing(*n.callee)
                   && std::all_of(n.children.begin(), n.children.end(),
                                  [](const auto& c) { return !c || ir::result_lend::pure_place(*c); });
        default: return false;
    }
}

bool ModuleBuilder::does_nothing(const ir::Function& f) {
    const auto [it, fresh] = does_nothing_.emplace(&f, false);
    if (!fresh) return it->second;
    const bool nothing = f.body && does_nothing(*f.body);
    return does_nothing_[&f] = nothing;
}

const ir::Function* ModuleBuilder::destructor(const ir::Class* c) const {
    if (c)
        for (const ir::Function* m : c->methods)
            if (m && m->is_destructor && m->owning_class == c && m->body) return m;
    return nullptr;
}

// Does `e`, or anything it calls, ask whether it is being evaluated at
// compile time, or call what only such an evaluation has?
bool ModuleBuilder::asks_constant_evaluated(const IrNode& e) {
    std::unordered_set<const ir::Function*> seen;
    std::vector<const IrNode*> work{&e};
    while (!work.empty()) {
        const IrNode* n = work.back();
        work.pop_back();
        if (n->kind == IrKind::IsConstantEvaluated) return true;
        if (n->callee && n->callee->is_consteval && !n->callee->body) return true;   // `std::meta::is_class`
        if (n->callee && n->callee->body && seen.insert(n->callee).second) work.push_back(n->callee->body.get());
        for (const auto& c : n->children) if (c) work.push_back(c.get());
    }
    return false;
}

// ---- copies and storage -----------------------------------------------------

void FunctionBuilder::copy_object(const Place& to, Place from, const IrNode* at) {
    if (same_object(to, from)) return;
    // A derived object where its base is wanted ([class.copy], slicing).
    const ir::Class *tc = class_of(to.type), *fc = class_of(from.type);
    if (tc && fc && tc != fc) {
        std::int64_t off = 0;
        // (or one seen as another class through a cast: its bytes)
        if (!ir::base_subobject_offset(mb_.tg, fc, tc, off) && mb_.size_of(to.type, at) != mb_.size_of(from.type, at))
            unsupported(at, "an object initialised from one of another class");
        from.off += off;
    } else if (!tc != !fc || mb_.size_of(to.type, at) != mb_.size_of(from.type, at)) {
        unsupported(at, "an object initialised from one of another type");
    }
    const std::uint64_t n = mb_.own_size(to.type, to.base, at);
    if (n == 0) return;
    const Reg a = address_of(to), b = address_of(from);
    emit(Op::MemMove, Ty::None, kNoReg, a, b).imm = Wide::from_u64(n);
}

// All of a complete object, a subobject's own bytes.
void FunctionBuilder::zero(const Place& p, const IrNode* at) {
    if (p.var != kNoReg || p.bits != 0 || mb_.scalar(p.type) != Ty::None) {
        if (is_data_member_pointer(p.type)) null_members(p, at);
        else store(p, constant_value(p.type, Wide{}), at);
        return;
    }
    const std::uint64_t n = p.sub ? mb_.own_size(p.type, p.base, at) : mb_.size_of(p.type, at);
    if (n == 0) return;
    const Reg a = address_of(p), z = constant(Ty::I8, 0);
    emit(Op::MemFill, Ty::None, kNoReg, a, z).imm = Wide::from_u64(n);
    null_members(p, at);
}

Place FunctionBuilder::temporary(TypePtr t, const IrNode* at) {
    Slot s;
    s.size = mb_.size_of(t, at);
    s.align = mb_.align_of(t);
    s.name = "tmp";
    Place p;
    p.type = t;
    p.addr = reg(Ty::Ptr);
    emit(Op::SlotAddr, Ty::Ptr, p.addr).id = static_cast<std::uint32_t>(f_.slots.size());
    f_.slots.push_back(std::move(s));
    return p;
}

// Member `i` of `object`, the member itself: a reference member's own
// bytes, not what it refers to.
Place FunctionBuilder::member(const Place& object, const ir::Class* c, std::size_t i, const IrNode* at, bool complete) {
    if (!c || i >= c->fields.size()) unsupported(at, "a member of no class");
    const std::int64_t off = ir::field_byte_offset(mb_.tg, c, i);
    if (off < 0) unsupported(at, "an object of a class without a layout");
    const ir::Field& f = c->fields[i];
    Place p;
    if (i < c->virtual_subobjects.size() && !complete && !(object.object && class_of(object.type) == c)) {
        // Its place depends on the object this one is a base of.
        p.addr = virtual_base(address_of(object), c, class_of(f.type), at);
    } else {
        p.addr = object.addr;
        p.off = object.off + off;
    }
    p.type = f.type;
    p.sub = true;
    p.base = is_base_slot(c, i);
    if (f.bit_width >= 0) {
        p.bits = static_cast<unsigned>(f.bit_width);
        p.shift = static_cast<unsigned>(std::max<std::int64_t>(0, ir::field_bit_shift(mb_.tg, c, i)));
    }
    return p;
}

// The storage of an object about to be initialised: zero where that is
// asked for, then the default member initialisers `mode` leaves to it.
void FunctionBuilder::set_storage(const Place& p, NsdmiMode mode, bool zeroed, const IrNode* at) {
    if (!is_object(p.type)) {
        if (zeroed) zero(p, at);
        return;
    }
    if (zeroed || mb_.wants_zero(p.type)) zero(p, at);
    defaults(p, mode, false, at);
}

void FunctionBuilder::defaults(const Place& p, NsdmiMode mode, bool as_base, const IrNode* at) {
    if (!mb_.has_defaults(p.type, mode, as_base)) return;
    if (p.type->kind == TypeKind::Array) {
        const Ty pint = pointer_int(*mb_.out);
        const Reg array = address_of(p), from = constant(pint, 0), to = constant(pint, p.type->array.size);
        each_element(array, p.type->array.elem, from, to, false,
                     at, [&](const Place& e) { defaults(e, mode, false, at); });
        return;
    }
    const ir::Class* c = p.type->class_def;
    std::vector<std::pair<std::size_t, MemberDefault>> parts;
    std::vector<std::function<void()>> undo;
    for (std::size_t i = as_base ? c->virtual_subobjects.size() : 0; i < c->fields.size(); ++i) {
        const MemberDefault d = ir::member_default(c, i, mode);
        if (d.kind == MemberDefault::Nothing
            || (d.kind == MemberDefault::Type && !mb_.has_defaults(c->fields[i].type, d.mode, d.as_base)))
            continue;
        parts.emplace_back(i, d);
        if (d.kind == MemberDefault::Initialiser && destroyed_alone(c, i))
            undo.push_back([this, p, c, i, at] { destroy(member(p, c, i, at, true), at); });
    }
    guarded_parts(std::move(undo), [&](const Done& done) {
        std::size_t built = 0;
        for (const auto& [i, d] : parts) {
            if (d.kind == MemberDefault::Initialiser) {
                member_initialiser(p, c, i, at);
                if (destroyed_alone(c, i)) done(built++);
                continue;
            }
            const Place m = member(p, c, i, at, true);
            if (d.kind == MemberDefault::Zero) zero(m, at);
            defaults(m, d.mode, d.kind == MemberDefault::Type && d.as_base, at);
        }
    });
}

// Is member `i` of a `c` an object with a destructor to run when another
// member's initialisation throws?
bool FunctionBuilder::destroyed_alone(const ir::Class* c, std::size_t i) {
    if (c->fields[i].bit_width >= 0 || c->is_union_shadow_slot(i)
        || (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0))
        return false;
    // (a base with virtual bases is destroyed with the whole object)
    return needs_destruction(c->fields[i].type) && !(is_base_slot(c, i) && has_virtual_bases(class_of(c->fields[i].type)));
}

// The default member initialiser of member `i`, a full-expression that may
// name `this`.
void FunctionBuilder::member_initialiser(const Place& object, const ir::Class* c, std::size_t i, const IrNode* at) {
    const IrNode& init = *c->field_init_ir[i];
    const IrNode* cleanup = i < c->field_init_cleanup.size() ? c->field_init_cleanup[i].get() : nullptr;
    const TypePtr t = c->fields[i].type;
    find_addressed(init, t && t->kind == TypeKind::Reference ? Use::Address : Use::Value);
    if (cleanup) find_addressed(*cleanup);
    if (c->field_init_this) {
        const Reg self = address_of(object);
        // (the initialiser may build another object of the class)
        if (addressed_.count(c->field_init_this) != 0) unsupported(at, "the address of `this`");
        Reg& bound = var_regs_.emplace(c->field_init_this, kNoReg).first->second;
        const Reg outer = bound;
        bound = self;
        full_expression(cleanup, [&] { initialise_member(member(object, c, i, at), init); });
        var_regs_[c->field_init_this] = outer;
        return;
    }
    full_expression(cleanup, [&] { initialise_member(member(object, c, i, at), init); });
}

void FunctionBuilder::initialise_member(const Place& m, const IrNode& init) {
    if (m.type && m.type->kind == TypeKind::Reference) {
        const Reg a = address(init);
        emit(Op::Store, Ty::Ptr, kNoReg, m.addr, a).imm = Wide::from_i64(m.off);
        return;
    }
    initialise(m, init, init.kind == IrKind::Construct && init.callee ? init.var_ref : nullptr);
}

void FunctionBuilder::each_element(Reg base, TypePtr elem, Reg from, Reg to, bool backwards, const IrNode* at_node,
                                   const std::function<void(const Place&)>& body) {
    const Ty pint = pointer_int(*mb_.out);
    const Reg i = reg(pint);
    emit(Op::Copy, pint, i, backwards ? to : from);
    const BlockId head = block(), inside = block(), done = block();
    jump(head);
    at(head);
    branch(compare(Op::ULt, backwards ? from : i, backwards ? i : to), inside, done);
    at(inside);
    const Reg one = constant(pint, 1);
    if (backwards) emit(Op::Sub, pint, i, i, one);
    Place e;
    e.type = elem;
    e.addr = op(Op::PtrAdd, Ty::Ptr, base,
                op(Op::Mul, pint, i, constant(pint, static_cast<std::int64_t>(mb_.size_of(elem, at_node)))));
    {
        const Conditional c(conditional_);
        // [except.ctor]/3: the elements on this side of `i` exist.
        const auto one_element = [&] { try { body(e); } catch (const NeverReached&) {} };
        if (needs_destruction(elem)) guarded([&] { destroy_elements(base, elem, from, i, at_node); }, one_element);
        else one_element();
    }
    if (!backwards) emit(Op::Add, pint, i, i, one);
    jump(head);
    at(done);
}

// ---- initialisation ---------------------------------------------------------

// Every slot in `n` that is the object `n` yields is `p` from here on, so
// what is built in the slot is built there.
void FunctionBuilder::lend(const IrNode* n, const Place& p, const ir::Variable* owned,
                           std::vector<const ir::Variable*>& lent) {
    const auto slot = [&](const ir::Variable* v) {
        if (!v || v->type != p.type || v->is_static || v->is_thread_local || placed_.count(v) != 0
            || (p.object && p.object == v))
            return;
        placed_.emplace(v, p);
        lent.push_back(v);
    };
    while (n) {
        const IrNode* c = only_child(*n);
        switch (n->kind) {
            case IrKind::LValueToRValue:
                if (c && c->kind == IrKind::VarRef && c->var_ref
                    && (c->var_ref->relocated_by_read || c->var_ref == owned))
                    slot(c->var_ref);
                return;
            case IrKind::VarRef:
                if (owned && n->var_ref == owned) slot(owned);
                return;
            case IrKind::ExprBlock: case IrKind::Block:
                n = n->children.empty() ? nullptr : n->children.back().get();
                continue;
            case IrKind::Ternary:
                if (n->children.size() < 3) return;
                lend(n->children[1].get(), p, owned, lent);
                n = n->children[2].get();
                continue;
            case IrKind::Construct:
                if (n->callee && n->var_ref && (n->var_ref->relocated_by_read || n->var_ref == owned)) slot(n->var_ref);
                return;
            default: return;
        }
    }
}

void FunctionBuilder::build_object(const Place& p, const IrNode& n, const ir::Variable* owned) {
    std::vector<const ir::Variable*> lent;
    lend(&n, p, owned, lent);
    struct Return {
        std::unordered_map<const ir::Variable*, Place>& placed;
        const std::vector<const ir::Variable*>& lent;
        ~Return() { for (const ir::Variable* v : lent) placed.erase(v); }
    } const give_back{placed_, lent};
    const auto child = [&](std::size_t i) -> const IrNode& {
        if (i >= n.children.size() || !n.children[i]) unsupported(&n, "a node with a missing operand");
        return *n.children[i];
    };
    // An object of a derived class does not fit where its base goes.
    // (A call may be typed as the base it is read as.)
    const TypePtr yields = (n.kind == IrKind::Call || n.kind == IrKind::VirtualCall) && n.callee && class_of(n.type)
                               ? n.callee->return_type : n.type;
    const auto derived = [&] {
        const ir::Class *to = class_of(p.type), *from = class_of(yields);
        return to && from && to != from;
    };
    const auto slice = [&](Place from) {
        std::int64_t off = 0;
        if (!ir::base_subobject_offset(mb_.tg, class_of(yields), class_of(p.type), off))
            unsupported(&n, "an object initialised from one of another type");
        from.off += off;
        from.type = p.type;
        copy_object(p, from, &n);
    };
    if (is_member_function_pointer(p.type) && build_member_fn(p, n)) return;
    switch (n.kind) {
        case IrKind::LValueToRValue: {
            const IrNode& c = child(0);
            const bool result = (c.kind == IrKind::Call || c.kind == IrKind::VirtualCall)
                                && !(c.type && c.type->kind == TypeKind::Reference);
            if (result) build_object(p, c, owned);
            else copy_object(p, place(c), &n);
            return;
        }
        case IrKind::ExprBlock: case IrKind::Block:
            if (n.children.empty()) unsupported(&n, "an empty expression block");
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (n.children[i]) stmt(*n.children[i]);
            build_object(p, child(n.children.size() - 1), owned);
            return;
        case IrKind::Ternary: {
            const BlockId a = block(), b = block(), done = block();
            branch(condition(child(0)), a, b);
            const Conditional c(conditional_);
            for (const std::size_t i : {std::size_t{1}, std::size_t{2}}) {
                at(i == 1 ? a : b);
                try { build_object(p, child(i), owned); } catch (const NeverReached&) {}
                jump(done);
            }
            at(done);
            return;
        }
        case IrKind::Call: case IrKind::VirtualCall:
            if (n.type && n.type->kind == TypeKind::Reference) copy_object(p, place(n), &n);
            else if (derived()) {
                const Place whole = temporary(yields, &n);
                if (n.kind == IrKind::VirtualCall) virtual_call(n, &whole);
                else call(n, &whole);
                slice(whole);
            } else if (n.kind == IrKind::VirtualCall) virtual_call(n, &p);
            else call(n, &p);
            return;
        case IrKind::Construct:
            if (ir::construct_calls_ctor(n)) copy_object(p, construct(n), &n);
            else if (derived()) slice(object_value(n));
            else aggregate(p, n);
            return;
        case IrKind::Convert: {
            const IrNode& e = child(0);
            if (n.int_value == 1) {   // `__builtin_bit_cast`
                const TypePtr from = strip_ref(e.type);
                Place q;
                if (is_object(from)) {
                    q = object_value(e);
                } else {
                    q = temporary(from, &n);
                    store(q, convert(scalar(e), from, &n), &n);
                }
                const Reg to = address_of(p), src = address_of(q);
                emit(Op::MemMove, Ty::None, kNoReg, to, src).imm = Wide::from_u64(mb_.size_of(p.type, &n));
                return;
            }
            if (n.type && n.type->kind == TypeKind::Reference) { copy_object(p, place(n), &n); return; }
            if (n.int_value == 0) { build_object(p, e, owned); return; }
            unsupported(&n, "this conversion of a class object");
        }
        case IrKind::Assign:
            copy_object(p, place(n), &n);
            return;
        case IrKind::Placeholder: never_reached(n);
        case IrKind::Throw: throw_(n);
        default: copy_object(p, place(n), &n);
    }
}

// The object an initialiser of class or array type yields.
Place FunctionBuilder::object_value(const IrNode& n) {
    if (n.kind == IrKind::LValueToRValue && only_child(n)) {
        const IrNode& c = *only_child(n);
        if ((c.kind != IrKind::Call && c.kind != IrKind::VirtualCall) || (c.type && c.type->kind == TypeKind::Reference))
            return place(c);
    }
    if (reads_object(n) || (n.type && n.type->kind == TypeKind::Reference)) return place(n);
    if (ir::construct_calls_ctor(n)) return construct(n);
    const Place p = temporary(n.type, &n);
    initialise(p, n);
    return p;
}

bool FunctionBuilder::discard_object(const IrNode& n) {
    if (n.kind == IrKind::Construct && (n.class_ref || n.callee)) {
        if (ir::construct_calls_ctor(n)) { construct(n); return true; }
        // (a discarded `(void)T{}` is typed `void`)
        TypePtr t = n.type;
        if (!is_object(t)) t = const_cast<ir::Module&>(mb_.ir).types.struct_of(n.class_ref);
        aggregate(temporary(t, &n), n);
        return true;
    }
    if (n.kind == IrKind::LValueToRValue && mb_.scalar(strip_ref(n.type)) == Ty::None && only_child(n)) {
        discard(*only_child(n));
        return true;
    }
    if (n.type && n.type->kind == TypeKind::Reference) return false;
    if (n.kind == IrKind::ExprBlock && !n.children.empty() && n.children.back()
        && !n.new_array_init_block) {
        for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
            if (n.children[i]) stmt(*n.children[i]);
        discard(*n.children.back());
        return true;
    }
    if (!is_object(n.type)) return false;
    if (n.kind == IrKind::Assign) return false;
    object_value(n);
    return true;
}

// A constructor call on the node's own variable.
Place FunctionBuilder::construct(const IrNode& n) {
    const ir::Function& f = *n.callee;
    const Place p = variable(*n.var_ref, &n);
    const bool no_args = ir::result_lend::construct_arg_count(n) == 0;
    set_storage(p, f.body ? NsdmiMode::CtorOwned : NsdmiMode::Eager, no_args && f.is_compiler_defined, &n);
    call_constructor(f, address_of(p), n, 0);
    built(n.var_ref);
    completed(n);
    return p;
}

// `f(object, the children of n from the first-th on)`.
void FunctionBuilder::call_constructor(const ir::Function& f, Reg object, const IrNode& n, std::size_t first) {
    if (!f.undefined_ctor_reason.empty()) {
        trap(f.undefined_ctor_reason);
        throw NeverReached{};
    }
    std::vector<Reg> args{object};
    std::size_t k = 0;
    for (const auto& c : n.children) {
        if (!c || k++ < first) continue;
        const std::size_t i = args.size();
        if (i < f.params.size()) args.push_back(argument(*c, f.params[i]->type));
        else discard(*c);
    }
    if (args.size() < f.params.size()) unsupported(&n, "a constructor call with missing arguments");
    emit_call(f, std::move(args), &n);
}

// [dcl.init.aggr]: each part in order, at its own address.
void FunctionBuilder::aggregate(const Place& p, const IrNode& n) {
    if (!n.class_ref) { initialise(p, n); return; }
    // `T()`: zero first, the padding too.
    if (n.bool_value || mb_.wants_zero(p.type)) zero(p, &n);
    const ir::Class* c = n.class_ref;
    if (ir::class_data_size(mb_.tg, c) < 0) unsupported(&n, "an object of a class without a layout");
    const std::vector<AggregatePart> parts = ir::aggregate_parts(n);
    std::vector<Cleanup> steps;
    // (those made before the first part end behind it, in the order of
    // their scopes)
    bool part_built = false;
    const auto scopes_order_them = [&] { return !part_built && !in_two_scopes(steps); };
    for (const AggregatePart& part : parts) {
        if (part.kind == AggregatePart::Child)
            for (Cleanup& t : temporaries_of(*ir::result_lend::construct_arg(n, part.child))) steps.push_back(std::move(t));
        if (!destroyed_alone(c, part.field)) continue;
        if (scopes_order_them()) steps.clear();
        part_built = true;
        steps.emplace_back().run = [this, p, c, &n, i = part.field] { destroy(member(p, c, i, &n, true), &n); };
    }
    if (scopes_order_them()) steps.clear();
    guarded_steps(std::move(steps), [&](const Done& done) {
    std::size_t built = 0;
    for (const AggregatePart& part : parts) {
        switch (part.kind) {
            case AggregatePart::Child:
                initialise_member(member(p, c, part.field, &n, true), *ir::result_lend::construct_arg(n, part.child));
                break;
            case AggregatePart::Initialiser: member_initialiser(p, c, part.field, &n); break;
            case AggregatePart::ValueInit: case AggregatePart::BaseValueInit: {
                const Place m = member(p, c, part.field, &n, true);
                zero(m, &n);
                defaults(m, NsdmiMode::Eager, part.kind == AggregatePart::BaseValueInit, &n);
                break;
            }
        }
        if (destroyed_alone(c, part.field)) done(built++);
    }
    });
}

// Builds `init`'s value in `p`.
void FunctionBuilder::initialise(const Place& p, const IrNode& init, const ir::Variable* owned) {
    if (!p.type) unsupported(&init, "an object without a type");
    if (by_address(p.type)) { build_object(p, init, owned); return; }
    if (p.type->kind != TypeKind::Array) {
        store(p, convert(scalar(init), p.type, &init), &init);
        return;
    }
    if (init.kind != IrKind::Construct || init.callee) { build_object(p, init, owned); return; }
    if (init.class_ref) unsupported(&init, "an array initialised from a class object");
    const TypePtr elem = p.type->array.elem;
    const std::uint64_t size = mb_.size_of(elem, &init), n = p.type->array.size;
    if (init.children.size() > n) unsupported(&init, "more initialisers than elements");
    // An element the list does not reach is initialised from `{}`.
    if (init.children.size() < n || mb_.wants_zero(elem)) zero(p, &init);
    const Ty pint = pointer_int(*mb_.out);
    const bool destroyed = needs_destruction(elem);
    const Reg made = reg(pint);   // how many elements exist
    if (destroyed) emit(Op::Const, pint, made);
    const auto elements = [&] {
        for (std::size_t i = 0; i < init.children.size(); ++i) {
            if (init.children[i]) {
                Place e = p;
                e.object = nullptr;
                e.off += static_cast<std::int64_t>(i * size);
                e.type = elem;
                initialise_member(e, *init.children[i]);
            }
            if (destroyed) emit(Op::Const, pint, made).imm = Wide::from_u64(i + 1);
        }
        if (init.children.size() < n && mb_.has_defaults(elem, NsdmiMode::Eager)) {
            const Reg array = address_of(p), from = constant(pint, static_cast<std::int64_t>(init.children.size()));
            const Reg to = constant(pint, static_cast<std::int64_t>(n));
            each_element(array, elem, from, to, false, &init, [&](const Place& e) { defaults(e, NsdmiMode::Eager, false, &init); });
        }
    };
    const auto with_temporaries = [&] {
        std::vector<Cleanup> steps;
        if (init.children.size() > 1) steps = temporaries_of(init);
        if (steps.empty() || (!destroyed && !in_two_scopes(steps))) { elements(); return; }
        guarded_steps(std::move(steps), [&](const Done&) { elements(); });
    };
    if (!destroyed) { with_temporaries(); return; }
    guarded([&] {
        const Reg array = address_of(p);
        destroy_elements(array, elem, constant(pint, 0), made, &init);
    }, with_temporaries);   // (all elements end behind the temporaries)
}

// The object a function returns, at the address its caller gave. The slot
// the statement names is that object already, or is built by the operand.
void FunctionBuilder::return_value(const IrNode& n, const IrNode& e) {
    const ir::Variable* owned = n.var_ref && n.var_ref != result_slot_ && builds(e, n.var_ref) ? n.var_ref : nullptr;
    build_object(result_, e, owned);
    // The scope's cleanup does not destroy it.
    if (n.var_ref)
        for (Scope& s : scopes_)
            for (Cleanup& c : s.items)
                if (c.target == n.var_ref && c.state != Cleanup::State::No) {
                    emit(Op::Const, Ty::I8, c.built);
                    c.tested[0] = c.tested[1] = true;
                    if (!needs_destruction(returns_)) continue;
                    if (c.returned == kNoReg) c.returned = own_flag();
                    emit(Op::Const, Ty::I8, c.returned).imm = Wide::from_u64(1);
                }
}

// A flag of the builder's own, unset at first.
Reg FunctionBuilder::own_flag() {
    const Reg r = reg(Ty::I8);
    bookkeeping_.insert(r);
    entry_zeros_.push_back(r);
    return r;
}

// An exception while the objects of a `return` are destroyed: the result
// goes as well, a variable that is the result in its turn.
void FunctionBuilder::result_exists() {
    for (std::size_t d = 0; d < scopes_.size(); ++d)
        for (std::size_t i = 0; i < scopes_[d].items.size(); ++i) {
            const Cleanup& c = scopes_[d].items[i];
            if (c.returned == kNoReg || c.state == Cleanup::State::No) continue;
            const Reg built = c.built, returned = c.returned;
            const BlockId yes = block(), rest = block();
            branch(returned, yes, rest);
            at(yes);
            emit(Op::Const, Ty::I8, built).imm = Wide::from_u64(1);
            emit(Op::Const, Ty::I8, returned);
            emit(Op::Const, Ty::I8, result_built_);
            jump(rest);
            at(rest);
        }
    const BlockId yes = block(), rest = block();
    branch(result_built_, yes, rest);
    at(yes);
    emit(Op::Const, Ty::I8, result_built_);
    contained([&] { destroy(result_, nullptr); });
    jump(rest);
    at(rest);
}

// ---- destruction ------------------------------------------------------------

void FunctionBuilder::destroy(const Place& p, const IrNode* at_node) {
    if (!p.type) return;
    if (p.type->kind == TypeKind::Array) {
        if (!needs_destruction(p.type)) return;
        const Ty pint = pointer_int(*mb_.out);
        const Reg array = address_of(p), from = constant(pint, 0), to = constant(pint, p.type->array.size);
        destroy_elements(array, p.type->array.elem, from, to, at_node);
        return;
    }
    const ir::Class* c = class_of(p.type);
    if (!c) return;
    const ir::Function* f = mb_.destructor(c);
    if (!f || mb_.does_nothing(*f)) return;
    emit_call(*f, {address_of(p)}, at_node);
}

// The elements [from, to), last first.
void FunctionBuilder::destroy_elements(Reg base, TypePtr elem, Reg from, Reg to, const IrNode* at_node) {
    each_element(base, elem, from, to, true, at_node, [&](const Place& e) { destroy(e, at_node); });
}

// ---- new and delete ---------------------------------------------------------

void FunctionBuilder::call_runtime(const char* name, std::vector<Reg> args) {
    Inst& i = emit(Op::CallRt, Ty::None, kNoReg);
    i.text = name;
    i.args = std::move(args);
}

Reg FunctionBuilder::allocate(Reg size, TypePtr t) {
    const Reg align = constant(pointer_int(*mb_.out), static_cast<std::int64_t>(std::max<std::uint64_t>(mb_.align_of(t), mb_.ti.default_new_align)));
    const Reg p = reg(Ty::Ptr);
    Inst& i = emit(Op::CallRt, Ty::Ptr, p);
    i.text = "cpl_allocate";
    i.args = {size, align};
    return p;
}

void FunctionBuilder::release(Reg p) { call_runtime("cpl_release", {p}); }

Reg FunctionBuilder::convert_to_param(Reg v, const ir::Function& f, std::size_t i) {
    if (i >= f.params.size() || !f.params[i]) unsupported(nullptr, "this allocation function");
    return convert({v}, f.params[i]->type, nullptr).reg;
}

void FunctionBuilder::call_deallocation(const ir::Deallocation& d, Reg p, Reg size, TypePtr t, const IrNode* at_node) {
    if (!d.fn) { release(p); return; }
    std::vector<Reg> args{p};
    if (d.sized) args.push_back(convert_to_param(size, *d.fn, args.size()));
    if (d.aligned)
        args.push_back(convert_to_param(constant(pointer_int(*mb_.out), static_cast<std::int64_t>(mb_.align_of(t))),
                                        *d.fn, args.size()));
    if (args.size() != d.fn->params.size()) unsupported(at_node, "this deallocation function");
    emit_call(*d.fn, std::move(args), at_node);
}

Val FunctionBuilder::new_object(const IrNode& n) {
    const TypePtr t = n.type && n.type->kind == TypeKind::Pointer ? n.type->pointee : nullptr;
    if (!t) unsupported(&n, "`new` of no type");
    const Ty pint = pointer_int(*mb_.out);
    const std::int64_t mode = n.int_value;
    if (mode == 6 || (mode < 2 && only_child(n))) return new_array(n);
    const bool constructs = n.callee && n.callee->body;
    const NsdmiMode storage = constructs ? NsdmiMode::CtorOwned : NsdmiMode::Eager;
    Place p;
    p.type = t;
    if (mode == 4) {   // placement
        mb_.size_of(t, &n);   // (refuses a class without a layout)
        if (!only_child(n)) unsupported(&n, "a placement `new` without an address");
        p.addr = scalar(*only_child(n)).reg;
        trap_if(compare(Op::Eq, p.addr, constant(Ty::Ptr, 0)), "placement-new: null place pointer");
        if (t->kind != TypeKind::Struct) return {p.addr};
        set_storage(p, n.callee || n.new_array_init_count == 0 ? storage : NsdmiMode::None, n.bool_value, &n);
        if (n.callee && (constructs || !n.callee->undefined_ctor_reason.empty()))
            call_constructor(*n.callee, p.addr, n, 1);
        return {p.addr};
    }
    if (mode == 7) {
        p.addr = exception_storage(t, t, &n);
        set_storage(p, NsdmiMode::None, false, &n);
        return {p.addr};
    }
    p.addr = allocate(constant(pint, static_cast<std::int64_t>(mb_.size_of(t, &n))), t);
    if (mode == 2 || mode == 5) {
        if (!only_child(n)) unsupported(&n, "`new` without its initialiser");
        guarded([&] { release(p.addr); }, [&] { initialise(p, *only_child(n)); });
        return {p.addr};
    }
    // #1144 — the one object std/ creates without a usable constructor.
    const ir::Class* c = class_of(t);
    const bool no_default = mode == 3 && c && c->lacks_default_ctor && ir::result_lend::construct_arg_count(n) == 0;
    guarded([&] { release(p.addr); }, [&] {
        // (`new_array_init_count`: stores that follow build the object)
        set_storage(p, mode == 3 ? storage : n.new_array_init_count != 0 ? NsdmiMode::None : NsdmiMode::Eager,
                    n.bool_value || no_default, &n);
        if (mode == 3 && n.callee && (constructs || !n.callee->undefined_ctor_reason.empty()))
            call_constructor(*n.callee, p.addr, n, 0);
    });
    return {p.addr};
}

// Elements `n.new_array_init_count` on of an array the brace list does not
// reach, `count` in all.
void FunctionBuilder::array_tail(const IrNode& n, Reg first, Reg count) {
    const TypePtr t = n.type->pointee;
    const bool constructs = n.callee && n.callee->body;
    const NsdmiMode mode = constructs ? NsdmiMode::CtorOwned : NsdmiMode::Eager;
    if (!constructs && !mb_.has_defaults(t, mode) && !(n.bool_value || mb_.wants_zero(t))) return;
    const IrNode* call = ir::new_array_element_ctor(n);
    const std::function<void(const Place&)> element = [&](const Place& e) {
        if (constructs && e.type->kind == TypeKind::Array) {
            const Ty pint = pointer_int(*mb_.out);
            each_element(e.addr, e.type->array.elem, constant(pint, 0), constant(pint, e.type->array.size), false, &n, element);
            return;
        }
        set_storage(e, mode, n.bool_value, &n);
        if (call) {
            store(variable(*n.var_ref, &n), {e.addr}, &n);
            stmt(*call);
        } else if (constructs) {
            call_constructor(*n.callee, e.addr, n, n.children.size());
        }
    };
    each_element(first, t, constant(pointer_int(*mb_.out), n.new_array_init_count), count, false, &n, element);
}

// [expr.new]/26: the storage of an array `n` whose initialisation threw.
void FunctionBuilder::free_array(const IrNode& n, Reg first, Reg count) {
    if (n.int_value == 6) return;   // placement: the caller's
    const TypePtr t = n.type->pointee;
    const Ty pint = pointer_int(*mb_.out);
    const auto cookie = mb_.alloc.array_cookie(t);
    const Reg base = moved(first, -static_cast<std::int64_t>(cookie.size));
    const Reg bytes = op_const(Op::Add, pint, op_const(Op::Mul, pint, count, static_cast<std::int64_t>(mb_.size_of(t, &n))),
                               static_cast<std::int64_t>(cookie.size));
    call_deallocation(mb_.alloc.array_delete(t), base, bytes, t, &n);
}

Val FunctionBuilder::new_array(const IrNode& n) {
    const TypePtr t = n.type->pointee;
    const Ty pint = pointer_int(*mb_.out);
    const bool placement = n.int_value == 6;
    Reg first = kNoReg;
    if (placement) {
        if (n.children.size() < 2 || !n.children[1]) unsupported(&n, "a placement `new` without an address");
        first = scalar(*n.children[1]).reg;
    }
    const Val written = scalar(*n.children[0]);
    if (written.reg == kNoReg || !is_int(ty(written.reg))) unsupported(&n, "an array `new` of no count");
    if (written.sgn) trap_if(compare(Op::SLt, written.reg, constant(ty(written.reg), 0)), "new[]: negative element count");
    const Reg count = resize(written, pint, false).reg;
    const std::uint64_t size = mb_.size_of(t, &n);
    const auto cookie = placement ? ::target::CXXABI::ArrayCookie{} : mb_.alloc.array_cookie(t);
    const BlockId done = block();
    const Reg out = reg(Ty::Ptr);
    if (placement) {
        trap_if(compare(Op::Eq, first, constant(Ty::Ptr, 0)), "placement-new: null place pointer");
    } else {
        const std::uint64_t most = int_bits(pint) == 64 ? ~std::uint64_t{0} : 0xFFFFFFFFu;
        if (size > 1 || cookie.size != 0)
            trap_if(compare(Op::ULt, constant(pint, Wide::from_u64((most - cookie.size) / std::max<std::uint64_t>(size, 1))), count),
                    "new[]: the array size overflows the address space");
        const Reg bytes = op_const(Op::Add, pint, op_const(Op::Mul, pint, count, static_cast<std::int64_t>(size)),
                                   static_cast<std::int64_t>(cookie.size));
        bool aligned = false;
        if (const ir::Function* f = mb_.alloc.array_new(t, &aligned)) {
            std::vector<Reg> args{convert_to_param(bytes, *f, 0)};
            if (aligned)
                args.push_back(convert_to_param(constant(pint, static_cast<std::int64_t>(mb_.align_of(t))), *f, 1));
            const std::uint32_t id = mb_.function(*f, &n);
            first = reg(Ty::Ptr);
            Inst& i = emit(Op::Call, Ty::Ptr, first);
            i.id = id;
            i.args = std::move(args);
            // [expr.new]/20: a non-throwing one that fails returns null, and
            // so does the new-expression.
            emit(Op::Copy, Ty::Ptr, out, first);
            const BlockId got = block();
            branch(compare(Op::Ne, first, constant(Ty::Ptr, 0)), got, done);
            at(got);
        } else {
            first = allocate(bytes, t);
        }
        if (cookie.size != 0) {
            emit(Op::Store, pint, kNoReg, first, count).imm = Wide::from_u64(cookie.count_offset);
            first = op(Op::PtrAdd, Ty::Ptr, first, constant(pint, static_cast<std::int64_t>(cookie.size)));
        }
    }
    if (!class_of(element_of(t))) {
        // (a brace list of nested arrays leaves gaps anywhere: all of it first)
        if (n.bool_value) {
            const Reg a = first, z = constant(Ty::I8, 0);
            call_runtime("cpl_memset", {a, resize({z}, Ty::I32, false).reg, op(Op::Mul, pint, count, constant(pint, static_cast<std::int64_t>(size)))});
        }
    } else if (n.new_array_init_count > 0 && !array_tails_.empty() && array_tails_.back().allocation == &n) {
        // [expr.new]/24: the elements a brace list leaves out come after
        // the ones it initialises, which the enclosing block stores.
        ArrayTail& tail = array_tails_.back();
        emit(Op::Copy, Ty::Ptr, tail.first, first);
        emit(Op::Copy, pint, tail.count, count);
    } else {
        guarded([&] { free_array(n, first, count); }, [&] { array_tail(n, first, count); });
    }
    emit(Op::Copy, Ty::Ptr, out, first);
    jump(done);
    at(done);
    return {out};
}

// `new T[n]{…}`: the allocation, a store per initialiser, the other
// elements; then the block's value, the pointer.
Val FunctionBuilder::braced_new_array(const IrNode& n) {
    const IrNode* a = n.children[0].get();
    while (a && (a->kind == IrKind::ExprStmt || a->kind == IrKind::Materialize)) a = only_child(*a);
    if (!a || a->kind != IrKind::New || !n.var_ref || n.children.size() < 2) unsupported(&n, "`new` with a brace list of this shape");
    const Ty pint = pointer_int(*mb_.out);
    const Reg first = reg(Ty::Ptr), count = reg(pint);
    entry_zeros_.push_back(first);
    entry_zeros_.push_back(count);
    array_tails_.push_back({a, first, count});
    stmt(*n.children[0]);
    array_tails_.pop_back();
    const BlockId got = block(), done = block();
    branch(compare_const(Op::Ne, load(variable(*n.var_ref, &n), &n).reg, 0), got, done);
    at(got);
    {
        const Conditional c(conditional_);
        const TypePtr t = a->type->pointee;
        const bool destroyed = needs_destruction(t);
        const Reg made = reg(pint);   // how many elements exist
        if (destroyed) emit(Op::Const, pint, made);
        const auto undo = [&] {
            const Reg p = load(variable(*n.var_ref, &n), &n).reg;
            if (destroyed) destroy_elements(p, t, constant(pint, 0), made, &n);
            free_array(*a, p, count);
        };
        guarded(undo, [&] {
            guarded_steps(destroyed ? temporaries_of(n) : std::vector<Cleanup>{}, [&](const Done&) {
                for (std::size_t i = 1; i + 1 < n.children.size(); ++i) {
                    if (n.children[i]) stmt(*n.children[i]);
                    if (destroyed) emit(Op::Const, pint, made).imm = Wide::from_u64(i);
                }
                if (class_of(element_of(t))) array_tail(*a, first, count);
            });
        });
    }
    jump(done);
    at(done);
    return value(*n.children.back());
}

void FunctionBuilder::delete_object(const IrNode& n) {
    if (!only_child(n)) unsupported(&n, "`delete` of nothing");
    TypePtr pt = strip_ref(only_child(n)->type);
    const TypePtr t = pt && pt->kind == TypeKind::Pointer ? pt->pointee : nullptr;
    const Ty pint = pointer_int(*mb_.out);
    const Reg p = scalar(*only_child(n)).reg;
    if (p == kNoReg || ty(p) != Ty::Ptr) unsupported(&n, "`delete` of no pointer");
    if (n.int_value == 2) return call_runtime("cpl_exc_free", {p});
    const BlockId some = block(), done = block();
    branch(compare(Op::Ne, p, constant(Ty::Ptr, 0)), some, done);
    at(some);
    const Conditional c(conditional_);
    if (!t || t->kind == TypeKind::Void || t->kind == TypeKind::Function) unsupported(&n, "`delete` of this pointer");
    const std::uint64_t size = mb_.size_of(t, &n);
    if (n.int_value == 1) {
        const auto cookie = mb_.alloc.array_cookie(t);
        Reg base = p, bytes = constant(pint, 0);
        if (cookie.size != 0) {
            base = op(Op::PtrAdd, Ty::Ptr, p, constant(pint, -static_cast<std::int64_t>(cookie.size)));
            const Reg count = reg(pint);
            emit(Op::Load, pint, count, base).imm = Wide::from_u64(cookie.count_offset);
            bytes = op_const(Op::Add, pint, op_const(Op::Mul, pint, count, static_cast<std::int64_t>(size)),
                             static_cast<std::int64_t>(cookie.size));
            // [expr.delete]/7: the storage goes whatever a destructor does.
            if (!n.bool_value && needs_destruction(t))
                guarded([&] { call_deallocation(mb_.alloc.array_delete(t), base, bytes, t, &n); },
                        [&] { destroy_elements(p, t, constant(pint, 0), count, &n); });
        }
        call_deallocation(mb_.alloc.array_delete(t), base, bytes, t, &n);
    } else {
        Place o;
        o.addr = p;
        o.type = t;
        const ir::Function* dtor = nullptr;
        if (const ir::Class* c = class_of(t))
            for (const ir::Function* m : c->methods)
                if (m && m->is_destructor && m->is_virtual && (!dtor || m->owning_class == c)) dtor = m;
        if (dtor) {
            if (n.field_index == 1) delete_virtual_globally(p, *dtor, t, n);
            else delete_virtual(p, *dtor, n);
            jump(done);
            at(done);
            return;
        }
        ir::Deallocation d = n.field_index == 1 ? mb_.alloc.global_object_delete(t, true)
                                                : mb_.alloc.object_delete(t, n.callee);
        if (d.fn && !d.fn->body) d = {};
        const auto free = [&] { call_deallocation(d, p, constant(pint, static_cast<std::int64_t>(size)), t, &n); };
        if (!n.bool_value) guarded(free, [&] { destroy(o, &n); });
        free();
    }
    jump(done);
    at(done);
}

}  // namespace lir
