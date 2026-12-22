#include "lir/builder_internal.h"

#include "ir/softfloat.h"

#include <cstring>
#include <stdexcept>

namespace lir {

void unsupported(const IrNode* at, std::string what) { throw Unsupported{at, std::move(what)}; }

TypePtr strip_ref(TypePtr t) {
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    return t;
}

namespace {

std::string leaf(std::string_view name) {
    const std::size_t at = name.rfind("::");
    return std::string(at == std::string_view::npos ? name : name.substr(at + 2));
}

// The bits of an arithmetic value and the machine type they are in.
bool encode(const ir::Value& v, Ty& t, Wide& bits) {
    ir::SoftFloat x;
    if (const Wide* w = ir::get_if<Wide>(&v.payload)) { t = Ty::None; bits = *w; return true; }
    if (const bool* b = ir::get_if<bool>(&v.payload)) {
        t = Ty::None;
        bits = Wide::from_u64(*b ? 1 : 0);
        return true;
    }
    if (const float* f = ir::get_if<float>(&v.payload)) {
        std::uint32_t u = 0;
        std::memcpy(&u, f, sizeof u);
        t = Ty::F32;
        bits = Wide::from_u64(u);
        return true;
    }
    if (const double* d = ir::get_if<double>(&v.payload)) {
        std::uint64_t u = 0;
        std::memcpy(&u, d, sizeof u);
        t = Ty::F64;
        bits = Wide::from_u64(u);
        return true;
    }
    if (!ir::payload_soft(v.payload, x)) return false;
    switch (x.fmt) {
        case ::target::FloatFormat::X87DoubleExtended:
            t = Ty::F80;
            bits = ir::soft_x87_bits(x);
            return true;
        case ::target::FloatFormat::IEEEHalf: t = Ty::F16; break;
        case ::target::FloatFormat::BFloat16: t = Ty::BF16; break;
        case ::target::FloatFormat::IEEEQuad: t = Ty::F128; break;
        default: return false;
    }
    bits = ir::soft_ieee_wide(x, ir::soft_params(x.fmt));
    return true;
}

bool calls_something(const IrNode& n) {
    if (n.kind == IrKind::Call || n.kind == IrKind::VirtualCall || n.kind == IrKind::New) return true;
    for (const auto& c : n.children) if (c && calls_something(*c)) return true;
    return false;
}

}  // namespace

// ---- the module -------------------------------------------------------------

ModuleBuilder::ModuleBuilder(const ir::Module& m, ir::ConstantEvaluator& ev, std::vector<Problem>& problems)
    : ir(m), tg(m.target), ti(m.target.info), evaluator(ev), out(std::make_unique<Module>(m.target)),
      problems_(problems) {}

std::string ModuleBuilder::where(const IrNode& n) const {
    std::string s;
    if (n.kind == IrKind::Placeholder) {
        s = "not supported: Placeholder";
        if (!n.placeholder_reason.empty()) s += " \"" + std::string(n.placeholder_reason) + "\"";
    }
    return s + " (at " + ir::format_ir_loc(n, &ir) + ")";
}

// One report per construct: what is missing, at its first use.
void ModuleBuilder::report(const Unsupported& u) {
    if (!reported_.insert(u.what).second) return;
    Problem p;
    if (u.at) {
        p.line = u.at->start_loc.line;
        p.column = u.at->start_loc.column;
    }
    p.what = "the code generator does not support " + u.what + " yet";
    problems_.push_back(std::move(p));
}

Ty ModuleBuilder::format(::target::FloatKind k) const {
    switch (ti.float_format(k)) {
        case ::target::FloatFormat::IEEEHalf: return Ty::F16;
        case ::target::FloatFormat::BFloat16: return Ty::BF16;
        case ::target::FloatFormat::IEEESingle: return Ty::F32;
        case ::target::FloatFormat::IEEEDouble: return Ty::F64;
        case ::target::FloatFormat::X87DoubleExtended: return Ty::F80;
        case ::target::FloatFormat::IEEEQuad: return Ty::F128;
        default: unsupported(nullptr, "this floating format");
    }
}

Ty ModuleBuilder::scalar(TypePtr t) const {
    if (!t || t->member_of) return Ty::None;
    switch (t->kind) {
        case TypeKind::Bool: return Ty::I8;
        case TypeKind::Int: return int_of_bits(ti.int_rep(t->int_.kind).size * 8u);
        case TypeKind::Float: return format(t->float_.kind);
        case TypeKind::Pointer:
        case TypeKind::Reference: return Ty::Ptr;
        default: return Ty::None;
    }
}

bool ModuleBuilder::is_signed(TypePtr t) const {
    return t && t->kind == TypeKind::Int && ti.is_signed(t->int_.kind);
}

std::uint64_t ModuleBuilder::size_of(TypePtr t, const IrNode* at) const {
    TypePtr e = t;
    while (e && e->kind == TypeKind::Array) e = e->array.elem;
    if (e && e->kind == TypeKind::Struct) unsupported(at, "a class object");
    if (e && e->member_of) unsupported(at, "a pointer to member");
    const std::int64_t n = ir::type_byte_size(tg, t);
    if (n < 0) unsupported(at, "an object of incomplete type");
    return static_cast<std::uint64_t>(n);
}

std::uint32_t ModuleBuilder::function(const ir::Function& f, const IrNode* at) {
    if (const auto it = functions_.find(&f); it != functions_.end()) return it->second;
    if (f.owning_class && ir::takes_this(f)) unsupported(at, "a member function");
    Function shell;
    shell.name = leaf(f.name);
    for (const auto& p : f.params) {
        const Ty t = scalar(p->type);
        if (t == Ty::None) unsupported(at, "a class object as an argument");
        shell.params.push_back(static_cast<Reg>(shell.regs.size()));
        shell.regs.push_back(t);
    }
    if (!f.return_type) unsupported(at, "a function without a return type");
    if (f.return_type->kind != TypeKind::Void) {
        shell.result = scalar(f.return_type);
        if (shell.result == Ty::None) unsupported(at, "a class object as a result");
    }
    const auto id = static_cast<std::uint32_t>(out->functions.size());
    out->functions.push_back(std::move(shell));
    functions_.emplace(&f, id);
    jobs_.push_back({id, &f, nullptr, {}});
    return id;
}

std::uint32_t ModuleBuilder::add_data(std::string name, TypePtr t, std::int64_t align, const IrNode* at) {
    Data d;
    d.name = std::move(name);
    d.size = t->kind == TypeKind::Reference ? byte_size(*out, Ty::Ptr) : size_of(t, at);
    const std::int64_t natural = t->kind == TypeKind::Reference
                                     ? static_cast<std::int64_t>(d.size) : ir::type_byte_align(tg, t);
    d.align = static_cast<std::uint64_t>(std::max(align, natural));
    out->data.push_back(std::move(d));
    return static_cast<std::uint32_t>(out->data.size() - 1);
}

std::uint32_t ModuleBuilder::global(const ir::GlobalVar& g, const IrNode* at) {
    if (const auto it = globals_.find(&g); it != globals_.end()) return it->second;
    if (!g.type) unsupported(at, "a variable without a type");
    const std::uint32_t id = add_data(leaf(g.name), g.type, g.align_req, at);
    globals_.emplace(&g, id);
    if (g.init_cleanup) unsupported(g.init_cleanup.get(), "a destructor");
    out->data[id].per_thread = g.is_thread_local;
    std::string failure;
    if (g.init && (g.is_constexpr || g.is_constinit) && required_constant(*g.init, g.type, id, failure)) return id;
    if (g.init && !constant_data(*g.init, g.type, id)) {
        if (g.is_thread_local) unsupported(at, "a namespace-scope thread_local with a dynamic initialiser");
        Function shell;
        shell.name = "init_" + leaf(g.name);
        const auto fn = static_cast<std::uint32_t>(out->functions.size());
        out->functions.push_back(std::move(shell));
        init_functions_.emplace(&g, fn);
        jobs_.push_back({fn, nullptr, &g, failure});
    }
    return id;
}

std::uint32_t ModuleBuilder::static_local(const ir::Variable& v, const IrNode* at) {
    if (const auto it = statics_.find(&v); it != statics_.end()) return it->second;
    const std::uint32_t id = add_data(std::string(v.name), v.type, v.align_req, at);
    out->data[id].per_thread = v.is_thread_local;
    statics_.emplace(&v, id);
    return id;
}

std::uint32_t ModuleBuilder::static_guard(const ir::Variable& v) {
    const auto [it, fresh] = guards_.emplace(&v, 0u);
    if (fresh) {
        Data d;
        d.name = "guard_" + std::string(v.name);
        d.size = 1;
        d.per_thread = v.is_thread_local;
        it->second = static_cast<std::uint32_t>(out->data.size());
        out->data.push_back(std::move(d));
    }
    return it->second;
}

// The literal's code units (little-endian in the payload) and a zero.
std::uint32_t ModuleBuilder::string(const IrNode& n, TypePtr elem) {
    if (const auto it = strings_.find(&n); it != strings_.end()) return it->second;
    elem = strip_ref(elem);
    if (!elem || elem->kind != TypeKind::Int) unsupported(&n, "a string literal of this type");
    const std::uint64_t es = size_of(elem, &n);
    Data d;
    d.name = "str";
    d.read_only = true;
    d.align = static_cast<std::uint64_t>(ir::type_byte_align(tg, elem));
    d.size = (n.text.size() / es + 1) * es;
    d.bytes.assign(n.text.begin(), n.text.end());
    if (ti.endian != ::target::Endian::Little && es > 1) unsupported(&n, "a big-endian target");
    const auto id = static_cast<std::uint32_t>(out->data.size());
    out->data.push_back(std::move(d));
    strings_.emplace(&n, id);
    return id;
}

std::uint32_t ModuleBuilder::text(const std::string& s) {
    Data d;
    d.name = "text";
    d.read_only = true;
    d.size = s.size();
    d.bytes.assign(s.begin(), s.end());
    out->data.push_back(std::move(d));
    return static_cast<std::uint32_t>(out->data.size() - 1);
}

// ---- constants --------------------------------------------------------------

std::optional<Wide> ModuleBuilder::constant(const IrNode& n, TypePtr t, std::string* failure) {
    // `t` null: a floating constant in its own evaluation format.
    const Ty want = t ? scalar(t) : Ty::None;
    if (t && (want == Ty::None || want == Ty::Ptr)) return std::nullopt;
    if (n.kind == IrKind::IntConst && n.type && (n.type->kind == TypeKind::Int || n.type->kind == TypeKind::Bool)
        && is_int(want))
        return t->kind == TypeKind::Bool ? Wide::from_u64(n.int_value != 0 ? 1 : 0)
                                         : ir::wide_wrap(Wide::from_i64(n.int_value), int_bits(want), false);
    ir::Value v;
    try {
        v = evaluator.evaluate_expr(n);
    } catch (const std::runtime_error& e) {
        if (failure) *failure = e.what();
        return std::nullopt;   // no constant expression after all
    }
    Ty got = Ty::None;
    Wide bits;
    if (!encode(v, got, bits)) return std::nullopt;
    if (!t) return bits;
    if (is_float(got) || is_float(want)) return got == want ? std::optional<Wide>(bits) : std::nullopt;
    if (t->kind == TypeKind::Bool) return Wide::from_u64(bits.is_zero() ? 0 : 1);
    if (t->int_.field_bits != 0) return std::nullopt;
    return ir::wide_wrap(bits, int_bits(want), false);
}

// The address of a static object: a global, an element of a global array, a
// string literal or a function.
bool ModuleBuilder::constant_address(const IrNode& n, Reloc& r) {
    switch (n.kind) {
        case IrKind::StringConst:
            if (!n.type || (n.type->kind != TypeKind::Pointer && n.type->kind != TypeKind::Array)) return false;
            r.id = string(n, n.type->kind == TypeKind::Pointer ? n.type->pointee : n.type->array.elem);
            return true;
        case IrKind::FuncAddr:
            if (!n.callee || (n.type && n.type->member_of)) return false;
            r.id = function(*n.callee, &n);
            r.function = true;
            out->functions[r.id].address_taken = true;
            return true;
        case IrKind::UnaryOp:
            return n.un_op == ir::UnOp::AddrOf && n.children.size() == 1 && n.children[0]
                   && !(n.type && n.type->member_of) && constant_address(*n.children[0], r);
        case IrKind::GlobalRef:
            if (!n.global_ref || !n.global_ref->type || n.global_ref->is_thread_local
                || n.global_ref->type->kind == TypeKind::Reference)
                return false;
            r.id = global(*n.global_ref, &n);
            return true;
        case IrKind::Subscript: {
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) return false;
            const IrNode &base = *n.children[0], &index = *n.children[1];
            if (!base.type || base.type->kind != TypeKind::Array || index.kind != IrKind::IntConst
                || !constant_address(base, r))
                return false;
            r.offset += index.int_value * static_cast<std::int64_t>(size_of(base.type->array.elem, &n));
            return true;
        }
        default: return false;
    }
}

bool ModuleBuilder::constant_bytes(const IrNode& n, TypePtr t, Data& d, std::uint64_t at) {
    if (!t) return false;
    if (t->kind == TypeKind::Array) {
        if (n.kind != IrKind::Construct || n.class_ref || n.callee || n.children.size() > t->array.size) return false;
        const std::uint64_t es = size_of(t->array.elem, &n);
        for (std::size_t i = 0; i < n.children.size(); ++i)
            if (n.children[i] && !constant_bytes(*n.children[i], t->array.elem, d, at + i * es)) return false;
        return true;
    }
    if (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference) {
        if (n.kind == IrKind::NullPtrConst) return true;
        Reloc r;
        r.at = at;
        if (n.kind == IrKind::GlobalRef || n.kind == IrKind::Subscript) return false;   // a read of a pointer
        if (scalar(t) == Ty::None || !constant_address(n, r)) return false;
        d.relocs.push_back(r);
        return true;
    }
    if (!ir::const_evaluable_init(n, true)) return false;
    const std::optional<Wide> bits = constant(n, t);
    if (!bits) return false;
    write(d, at, scalar(t), *bits);
    return true;
}

void ModuleBuilder::write(Data& d, std::uint64_t at, Ty ty, const Wide& bits) const {
    // An x87 value has 10 bytes; its padding stays zero.
    const std::uint64_t size = ty == Ty::F80 ? 10 : byte_size(*out, ty);
    if (d.bytes.size() < at + size) d.bytes.resize(at + size);
    for (std::uint64_t i = 0; i < size; ++i)
        d.bytes[at + i] = static_cast<std::uint8_t>((i < 8 ? bits.lo >> (8 * i) : bits.hi >> (8 * (i - 8))) & 0xFF);
}

bool ModuleBuilder::required_constant(const IrNode& n, TypePtr t, std::uint32_t id, std::string& failure) {
    if (!t || (t->kind != TypeKind::Int && t->kind != TypeKind::Bool && t->kind != TypeKind::Float) || t->member_of)
        return false;
    const std::optional<Wide> bits = constant(n, t, &failure);
    if (bits) write(out->data[id], 0, scalar(t), *bits);
    return bits.has_value();
}

bool ModuleBuilder::constant_data(const IrNode& n, TypePtr t, std::uint32_t id) {
    Data d = out->data[id];
    if (!constant_bytes(n, t, d, 0)) return false;   // (it may have added data)
    out->data[id] = std::move(d);
    return true;
}

// ---- the program ------------------------------------------------------------

std::unique_ptr<Module> ModuleBuilder::run() {
    const auto attempt = [&](auto&& f) {
        try { f(); } catch (const Unsupported& u) { report(u); }
    };
    attempt([&] {
        out->entry = function(*ir.entry, nullptr);
        out->entry_takes_args = !ir.entry->params.empty();
    });
    for (const auto& g : ir.globals)
        if (g && !g->definition_on_use && !g->declared_only)
            attempt([&] { global(*g, g->init.get()); });
    while (!jobs_.empty()) {
        const Job j = jobs_.front();
        jobs_.pop_front();
        attempt([&] {
            FunctionBuilder b(*this, out->functions[j.id]);
            Function f = j.body ? b.body(*j.body)
                       : j.trap.empty() ? b.global_init(*j.init) : b.trap_only(j.trap);
            f.address_taken = out->functions[j.id].address_taken;   // set while it was built
            out->functions[j.id] = std::move(f);
        });
    }
    attempt([&] { build_init(); });
    if (!problems_.empty()) return nullptr;
    if (const std::string fault = verify(*out); !fault.empty()) {
        problems_.push_back({0, 0, "internal: malformed LIR: " + fault});
        return nullptr;
    }
    return std::move(out);
}

// Constant initialisers are in the data already. Then what may still be
// constant (`ordered_dynamic_init` unset), each after the variables its
// initialiser names, then the rest by position ([basic.start.dynamic]).
void ModuleBuilder::build_init() {
    std::vector<std::uint32_t> order, rest;
    std::unordered_set<const ir::GlobalVar*> early;
    for (const auto& g : ir.globals) {
        const auto it = init_functions_.find(g.get());
        if (it == init_functions_.end()) continue;
        if (g->ordered_dynamic_init || (!g->init_ordered && calls_something(*g->init))) rest.push_back(it->second);
        else early.insert(g.get());
    }
    for (const auto& g : ir.globals) initialise_early(g.get(), early, order);
    order.insert(order.end(), rest.begin(), rest.end());
    Function shell;
    shell.name = "init";
    FunctionBuilder b(*this, std::move(shell));
    out->init = static_cast<std::uint32_t>(out->functions.size());
    out->functions.push_back(b.call_all(order));
}

void ModuleBuilder::initialise_early(const ir::GlobalVar* g, std::unordered_set<const ir::GlobalVar*>& early,
                                     std::vector<std::uint32_t>& order) {
    if (early.erase(g) == 0) return;
    std::vector<const IrNode*> work{g->init.get()};
    while (!work.empty()) {
        const IrNode* n = work.back();
        work.pop_back();
        if (n->kind == IrKind::GlobalRef && n->global_ref) initialise_early(n->global_ref, early, order);
        for (const auto& c : n->children) if (c) work.push_back(c.get());
    }
    order.push_back(init_functions_.at(g));
}

std::unique_ptr<Module> build(const ir::Module& m, ir::ConstantEvaluator& evaluator,
                              std::vector<Problem>& problems) {
    if (!m.entry) {
        problems.push_back({0, 0, "no main() entry point"});
        return nullptr;
    }
    return ModuleBuilder(m, evaluator, problems).run();
}

// ---- instructions -----------------------------------------------------------

Reg FunctionBuilder::reg(Ty t) {
    f_.regs.push_back(t);
    return static_cast<Reg>(f_.regs.size() - 1);
}
Inst& FunctionBuilder::emit(Op o, Ty t, Reg dst, Reg a, Reg b) {
    Inst i;
    i.op = o;
    i.ty = t;
    i.dst = dst;
    i.a = a;
    i.b = b;
    std::vector<Inst>& is = f_.blocks[cur_].insts;
    is.push_back(std::move(i));
    return is.back();
}
Reg FunctionBuilder::op(Op o, Ty t, Reg a, Reg b) {
    const Reg r = reg(t);
    emit(o, t, r, a, b);
    return r;
}
Reg FunctionBuilder::compare(Op o, Reg a, Reg b) {
    const Reg r = reg(Ty::I8);
    emit(o, ty(a), r, a, b);
    return r;
}
BlockId FunctionBuilder::block() {
    f_.blocks.emplace_back();
    return static_cast<BlockId>(f_.blocks.size() - 1);
}
void FunctionBuilder::jump(BlockId b) { emit(Op::Br, Ty::None, kNoReg).to = b; }
void FunctionBuilder::branch(Reg cond, BlockId yes, BlockId no) {
    Inst& i = emit(Op::CondBr, Ty::None, kNoReg, cond);
    i.to = yes;
    i.other = no;
}
void FunctionBuilder::trap(std::string text) {
    emit(Op::Trap, Ty::None, kNoReg).text = std::move(text);
    at(block());
}
void FunctionBuilder::trap_if(Reg cond, std::string text) {
    const BlockId bad = block(), good = block();
    branch(cond, bad, good);
    at(bad);
    emit(Op::Trap, Ty::None, kNoReg).text = std::move(text);
    at(good);
}

// ---- functions --------------------------------------------------------------

Function FunctionBuilder::body(const ir::Function& f) {
    at(block());
    returns_ = f.return_type;
    if (!f.body) {
        emit(Op::Trap, Ty::None, kNoReg).text = "function '" + std::string(f.name) + "' has no body";
        return finish();
    }
    find_addressed(*f.body);
    for (std::size_t i = 0; i < f.params.size(); ++i) {
        const ir::Variable& p = *f.params[i];
        if (addressed_.count(&p) == 0 || p.type->kind == TypeKind::Reference) {
            var_regs_.emplace(&p, f_.params[i]);
            continue;
        }
        store(variable(p, nullptr), {f_.params[i]}, nullptr);
    }
    stmt(*f.body);
    // Falling off the end: 0 from main ([basic.start.main]/5), nothing the
    // caller may use from any other function.
    if (f_.result == Ty::None) emit(Op::Ret, Ty::None, kNoReg);
    else emit(Op::Ret, f_.result, kNoReg, constant(f_.result, 0));
    return finish();
}

Function FunctionBuilder::global_init(const ir::GlobalVar& g) {
    at(block());
    find_addressed(*g.init, g.type->kind == TypeKind::Reference ? Use::Address : Use::Value);
    Place p;
    p.type = g.type;
    const std::uint32_t id = mb_.global(g, g.init.get());
    if (g.type->kind == TypeKind::Reference) {
        try {
            const Reg a = address(*g.init);
            p.addr = reg(Ty::Ptr);
            emit(Op::DataAddr, Ty::Ptr, p.addr).id = id;
            emit(Op::Store, Ty::Ptr, kNoReg, p.addr, a);
        } catch (const NeverReached&) {}
    } else {
        p.addr = reg(Ty::Ptr);
        emit(Op::DataAddr, Ty::Ptr, p.addr).id = id;
        try { initialise(p, *g.init); } catch (const NeverReached&) {}
    }
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

Function FunctionBuilder::trap_only(std::string text) {
    at(block());
    emit(Op::Trap, Ty::None, kNoReg).text = std::move(text);
    return finish();
}

Function FunctionBuilder::call_all(const std::vector<std::uint32_t>& ids) {
    at(block());
    for (const std::uint32_t id : ids) emit(Op::Call, Ty::None, kNoReg).id = id;
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

// Variables start at zero (a loop may pass their declaration twice, a jump
// may skip it), blocks nothing reaches go, and each block keeps one end.
Function FunctionBuilder::finish() {
    std::vector<Inst> zeros;
    for (const Reg r : entry_zeros_) {
        Inst i;
        i.op = Op::Const;
        i.ty = ty(r);
        i.dst = r;
        zeros.push_back(std::move(i));
    }
    std::vector<Inst>& entry = f_.blocks[0].insts;
    entry.insert(entry.begin(), std::make_move_iterator(zeros.begin()), std::make_move_iterator(zeros.end()));

    std::vector<BlockId> number(f_.blocks.size(), kNoBlock);
    std::vector<BlockId> work{0};
    number[0] = 0;
    while (!work.empty()) {
        std::vector<Inst>& is = f_.blocks[work.back()].insts;
        work.pop_back();
        for (std::size_t i = 0; i < is.size(); ++i)
            if (ends_block(is[i].op)) { is.resize(i + 1); break; }
        if (is.empty() || !ends_block(is.back().op)) unsupported(nullptr, "internal: a block without an end");
        for (const BlockId b : {is.back().to, is.back().other})
            if (b != kNoBlock && number[b] == kNoBlock) { number[b] = 0; work.push_back(b); }
    }
    std::vector<Block> kept;
    for (std::size_t b = 0; b < f_.blocks.size(); ++b) {
        if (number[b] == kNoBlock) continue;
        number[b] = static_cast<BlockId>(kept.size());
        kept.push_back(std::move(f_.blocks[b]));
    }
    for (Block& b : kept) {
        Inst& last = b.insts.back();
        if (last.to != kNoBlock) last.to = number[last.to];
        if (last.other != kNoBlock) last.other = number[last.other];
    }
    f_.blocks = std::move(kept);
    return std::move(f_);
}

}  // namespace lir
