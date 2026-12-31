#include "lir/builder_internal.h"

#include "ir/intrinsics.h"
#include "ir/result_lend.h"
#include "ir/softfloat.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace lir {

void unsupported(const IrNode* at, std::string what) { throw Unsupported{at, std::move(what)}; }

TypePtr strip_ref(TypePtr t) {
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    return t;
}

namespace {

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

std::string ModuleBuilder::leaf(std::string_view name) {
    const std::size_t at = name.rfind("::");
    return std::string(at == std::string_view::npos ? name : name.substr(at + 2));
}

namespace {
// The flag that says the declaration of `d`'s object is complete. A
// temporary bound in one arm of a conditional has a flag of its own, and
// its destruction asks the declaration's.
const ir::Variable* once_flag(const ir::Module::StaticLocalDtor& d) {
    const IrNode* n = d.stmt.get();
    if (!d.guard || n->kind != IrKind::If || n->children.empty()) return d.guard;
    for (n = n->children[0].get(); n && n->kind == IrKind::LValueToRValue && !n->children.empty();) n = n->children[0].get();
    return n && n->kind == IrKind::VarRef ? n->var_ref : d.guard;
}
}  // namespace

ModuleBuilder::ModuleBuilder(const ir::Module& m, ir::ConstantEvaluator& ev, std::vector<Problem>& problems)
    : ir(m), tg(m.target), ti(m.target.info), evaluator(ev), out(std::make_unique<Module>(m.target)),
      replaced(ir::find_replaced_global_alloc_fns(m)), alloc(m.target, replaced), problems_(problems) {
    for (const auto& d : m.static_local_dtors) {
        if (!d.stmt || does_nothing(*d.stmt)) continue;
        exit_entries_[d.global ? static_cast<const void*>(d.global) : d.object].push_back(&d);
        if (const ir::Variable* g = once_flag(d)) exit_guards_.insert(g);
    }
}

std::string ModuleBuilder::where(const IrNode& n) const {
    std::string s;
    if (n.kind == IrKind::Placeholder) {
        s = "not supported: Placeholder";
        if (!n.placeholder_reason.empty()) s += " \"" + std::string(n.placeholder_reason) + "\"";
    }
    return s + " (at " + ir::format_ir_loc(n, &ir) + ")";
}

// One report per construct: what is missing, at its first use.
void ModuleBuilder::report(const Unsupported& u, const std::string& function) {
    if (!reported_.insert(u.what).second) return;
    Problem p;
    if (u.at) {
        p.line = u.at->start_loc.line;
        p.column = u.at->start_loc.column;
    }
    p.what = "the code generator does not support " + u.what + " yet";
    p.function = function;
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
    if (!t || is_member_function_pointer(t)) return Ty::None;
    if (is_data_member_pointer(t)) return pointer_int(*out);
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

// Not a class with an array member of no or a zero bound, or one that was
// never completed: the interpreter makes no such object either.
bool ModuleBuilder::has_layout(TypePtr t) const {
    for (; t && t->kind == TypeKind::Array; t = t->array.elem)
        if (t->array.size == 0) return false;
    const ir::Class* c = class_of(t);
    if (!c) return true;
    const auto [it, fresh] = has_layout_.emplace(c, false);
    if (!fresh) return it->second;
    bool ok = !c->incomplete && ir::class_data_size(tg, c) >= 0;
    for (std::size_t i = 0; ok && i < c->fields.size(); ++i)
        ok = c->fields[i].type && ir::field_byte_offset(tg, c, i) >= 0 && has_layout(c->fields[i].type);
    return has_layout_[c] = ok;
}

std::uint64_t ModuleBuilder::size_of(TypePtr t, const IrNode* at) const {
    if (!has_layout(t)) unsupported(at, "an object of a class or array type without a valid layout");
    const std::int64_t n = ir::type_byte_size(tg, t);
    if (n < 0) unsupported(at, "an object of incomplete type");
    return static_cast<std::uint64_t>(n);
}

// The shell of `f`: its registers for the parameters (see the calling
// convention in builder_internal.h) and its result.
Function ModuleBuilder::signature(const ir::Function& f, const IrNode* at, bool with_this, bool with_table) {
    Function shell;
    shell.name = leaf(f.name);
    const auto param = [&](Ty t) {
        shell.params.push_back(static_cast<Reg>(shell.regs.size()));
        shell.regs.push_back(t);
    };
    if (!f.return_type) unsupported(at, "a function without a return type");
    if (by_address(f.return_type)) {
        param(Ty::Ptr);
    } else if (f.return_type->kind != TypeKind::Void) {
        shell.result = scalar(f.return_type);
        if (shell.result == Ty::None) unsupported(at, "a function with this return type");
    }
    for (std::size_t i = with_this ? 0 : 1; i < f.params.size(); ++i) {
        const TypePtr t = f.params[i]->type;
        const Ty m = by_address(t) ? Ty::Ptr : scalar(t);
        if (m == Ty::None) unsupported(at, "a parameter of this type");
        param(m);
        if (i == 0 && with_table && takes_table(f)) param(Ty::Ptr);
    }
    return shell;
}

std::uint32_t ModuleBuilder::add_function(Function shell, std::function<Function(FunctionBuilder&)> build,
                                          Unwind::Kind kind) {
    const auto id = static_cast<std::uint32_t>(out->functions.size());
    out->functions.push_back(std::move(shell));
    jobs_.push_back({id, std::move(build), kind});
    return id;
}

std::uint32_t ModuleBuilder::function(const ir::Function& f, const IrNode* at) {
    if (const auto it = functions_.find(&f); it != functions_.end()) return it->second;
    const std::uint32_t id = add_function(signature(f, at, true), [&f](FunctionBuilder& b) { return b.body(f); },
                                          &f == ir.entry || f.is_noexcept ? Unwind::EndProgram : Unwind::Leave);
    functions_.emplace(&f, id);
    return id;
}

std::uint32_t ModuleBuilder::function_value(const ir::Function& f, const IrNode* at) {
    if (!ir::takes_this(f)) return function(f, at);
    if (const auto it = plain_.find(&f); it != plain_.end()) return it->second;
    const std::uint32_t id =
        add_function(signature(f, at, false), [&f](FunctionBuilder& b) { return b.without_this(f); });
    plain_.emplace(&f, id);
    return id;
}

std::uint32_t ModuleBuilder::exit_function(const void* key) {
    const auto entries = exit_entries_.find(key);
    if (entries == exit_entries_.end()) return kNoReg;
    if (const auto it = exits_.find(key); it != exits_.end()) return it->second;
    Function shell;
    shell.name = "exit";
    const auto& list = entries->second;
    const std::uint32_t id = add_function(std::move(shell), [&list](FunctionBuilder& b) { return b.run_at_exit(list); },
                                          Unwind::EndProgram);
    exits_.emplace(key, id);
    return id;
}

const ir::Variable* ModuleBuilder::exit_guard(const ir::Variable* v) const {
    const auto it = exit_entries_.find(v);
    return it == exit_entries_.end() ? nullptr : once_flag(*it->second.front());
}

std::uint32_t ModuleBuilder::add_data(std::string name, TypePtr t, std::int64_t align, const IrNode* at) {
    Data d;
    d.name = std::move(name);
    d.size = t->kind == TypeKind::Reference ? byte_size(*out, Ty::Ptr) : size_of(t, at);
    const std::int64_t natural = t->kind == TypeKind::Reference
                                     ? static_cast<std::int64_t>(d.size) : ir::type_byte_align(tg, t);
    d.align = static_cast<std::uint64_t>(std::max(align, natural));
    null_members(d, t, 0);
    out->data.push_back(std::move(d));
    return static_cast<std::uint32_t>(out->data.size() - 1);
}

std::uint32_t ModuleBuilder::global(const ir::GlobalVar& g, const IrNode* at) {
    if (const auto it = globals_.find(&g); it != globals_.end()) return it->second;
    if (!g.type) unsupported(at, "a variable without a type");
    const std::uint32_t id = add_data(leaf(g.name), g.type, g.align_req, at);
    globals_.emplace(&g, id);
    out->data[id].per_thread = g.is_thread_local;
    std::string failure;
    if (g.init && (g.is_constexpr || g.is_constinit) && required_constant(*g.init, g.type, id, failure)) return id;
    // (The address of the array of a list is constant; the temporaries the
    // elements were made with end after it.)
    if (g.init ? g.init_cleanup || !constant_data(*g.init, g.type, id, g.is_constexpr || g.is_constinit) : has_defaults(g.type, ir::NsdmiMode::Eager)) {
        if ((g.is_constexpr || g.is_constinit) && g.init && asks_constant_evaluated(*g.init))
            unsupported(at, "a constant class object whose value depends on being one");
        if (g.is_thread_local) {
            coded_.emplace(&g, failure);
        } else {
            Function shell;
            shell.name = "init_" + leaf(g.name);
            init_functions_.emplace(&g, add_function(std::move(shell), [&g, failure](FunctionBuilder& b) {
                return failure.empty() ? b.global_init(g) : b.trap_only(failure);
            }, Unwind::EndProgram));
        }
    }
    if (g.is_thread_local && (coded_.count(&g) != 0 || exit_entries_.count(&g) != 0)) {
        // [basic.start.dynamic]/7: a use of one initialises them all, in
        // order; a templated one is by itself.
        const ir::GlobalVar* const key = g.definition_on_use ? &g : nullptr;
        if (thread_inits_.count(key) == 0) {
            Function shell;
            shell.name = key ? "ready_" + leaf(g.name) : "ready";
            thread_inits_.emplace(key, add_function(std::move(shell), [this, key](FunctionBuilder& b) {
                std::vector<const ir::GlobalVar*> all;
                if (key) all.push_back(key);
                else for (const auto& t : ir.globals)
                    if (t && t->is_thread_local && !t->definition_on_use && globals_.count(t.get()) != 0) all.push_back(t.get());
                return b.thread_init(all);
            }, Unwind::EndProgram));
        }
    }
    return id;
}

std::uint32_t ModuleBuilder::static_local(const ir::Variable& v, const IrNode* at, bool per_thread) {
    if (const auto it = statics_.find(&v); it != statics_.end()) return it->second;
    const std::uint32_t id = add_data(std::string(v.name), v.type, v.align_req, at);
    out->data[id].per_thread = v.is_thread_local || per_thread;
    statics_.emplace(&v, id);
    return id;
}

std::uint32_t ModuleBuilder::thread_init(const ir::GlobalVar& g) const {
    if (!g.is_thread_local) return kNoReg;
    const auto it = thread_inits_.find(g.definition_on_use ? &g : nullptr);
    return it == thread_inits_.end() ? kNoReg : it->second;
}

std::uint32_t ModuleBuilder::guard(const void* object, std::string_view name, bool per_thread) {
    const auto [it, fresh] = guards_.emplace(object, 0u);
    if (fresh) {
        Data d;
        d.name = "guard_" + std::string(name);
        d.size = 1;
        d.per_thread = per_thread;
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
        v = failure ? evaluator.evaluate_expr(n) : evaluator.evaluate_unchanging(n);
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
                || n.global_ref->type->kind == TypeKind::Reference
                // `int* p = &g;` with `extern int g;` alone traps when it runs.
                || (n.global_ref->declared_only && !required_constant_))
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
        case IrKind::FieldAccess: {
            const TypePtr o = n.children.empty() || !n.children[0] ? nullptr : n.children[0]->type;
            const ir::Class* c = class_of(o);
            if (!c || n.class_ref != c || n.field_index >= c->fields.size()
                || n.field_index < c->virtual_subobjects.size()) return false;
            const ir::Field& f = c->fields[n.field_index];
            const std::int64_t off = ir::field_byte_offset(tg, c, n.field_index);
            if (off < 0 || f.bit_width >= 0 || !f.type || f.type->kind == TypeKind::Reference
                || !constant_address(*n.children[0], r))
                return false;
            r.offset += off;
            return true;
        }
        default: return false;
    }
}

// An aggregate whose parts are all constants.
bool ModuleBuilder::constant_class(const IrNode& n, TypePtr t, Data& d, std::uint64_t at) {
    const ir::Class* c = n.class_ref;
    if (n.kind != IrKind::Construct || n.callee || !c || c != class_of(t) || ir::class_data_size(tg, c) < 0) return false;
    for (const ir::AggregatePart& p : ir::aggregate_parts(n)) {
        const ir::Field& f = c->fields[p.field];
        const std::int64_t off = ir::field_byte_offset(tg, c, p.field);
        if (p.field < c->virtual_subobjects.size() || off < 0 || f.bit_width >= 0) return false;
        const IrNode* init = nullptr;
        if (p.kind == ir::AggregatePart::Child) init = ir::result_lend::construct_arg(n, p.child);
        else if (p.kind == ir::AggregatePart::Initialiser) init = c->field_init_ir[p.field].get();
        else if (has_defaults(f.type, ir::NsdmiMode::Eager, p.kind == ir::AggregatePart::BaseValueInit)
                 || size_of(f.type, &n) == 0)
            return false;
        if (init && !constant_bytes(*init, f.type, d, at + static_cast<std::uint64_t>(off))) return false;
    }
    return true;
}

bool ModuleBuilder::constant_bytes(const IrNode& n, TypePtr t, Data& d, std::uint64_t at) {
    if (!t) return false;
    if (is_member_pointer(t)) return constant_member(n, t, d, at);
    if (t->kind == TypeKind::Struct) return constant_class(n, t, d, at);
    if (t->kind == TypeKind::Array) {
        if (n.kind != IrKind::Construct || n.class_ref || n.callee || n.children.size() > t->array.size) return false;
        if (const TypePtr e = element_of(t);
            !e || (n.children.size() < t->array.size && has_defaults(e, ir::NsdmiMode::Eager)))
            return false;
        const std::uint64_t es = size_of(t->array.elem, &n);
        for (std::size_t i = 0; i < n.children.size(); ++i)
            if (n.children[i] && !constant_bytes(*n.children[i], t->array.elem, d, at + i * es)) return false;
        return true;
    }
    if (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference) {
        if (n.kind == IrKind::NullPtrConst) return true;
        Reloc r;
        r.at = at;
        // (a read of a pointer)
        if (n.kind == IrKind::GlobalRef || n.kind == IrKind::Subscript || n.kind == IrKind::FieldAccess) return false;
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

bool ModuleBuilder::constant_data(const IrNode& n, TypePtr t, std::uint32_t id, bool required) {
    required_constant_ = required;
    Data d = out->data[id];
    if (!constant_bytes(n, t, d, 0)) return false;   // (it may have added data)
    out->data[id] = std::move(d);
    return true;
}

// ---- the program ------------------------------------------------------------

std::unique_ptr<Module> ModuleBuilder::run() {
    const auto attempt = [&](auto&& f, std::uint32_t function = kNoReg) {
        try { f(); } catch (const Unsupported& u) {
            report(u, function == kNoReg ? std::string() : out->functions[function].name);
        }
    };
    attempt([&] {
        out->entry = function(*ir.entry, nullptr);
        out->entry_takes_args = !ir.entry->params.empty();
    });
    for (const auto& g : ir.globals)
        if (g && !g->declared_only && (!g->definition_on_use || (g->definition_needed && !g->is_thread_local)))
            attempt([&] { global(*g, g->init.get()); });
    std::unordered_map<std::uint32_t, std::unordered_set<Reg>> bookkeeping;
    const auto work = [&] {
        while (!jobs_.empty()) {
            const Job j = std::move(jobs_.front());
            jobs_.pop_front();
            attempt([&] {
                FunctionBuilder b(*this, out->functions[j.id], j.kind);
                Function f = j.build(b);
                f.address_taken = out->functions[j.id].address_taken;   // set while it was built
                out->functions[j.id] = std::move(f);
                bookkeeping[j.id] = b.bookkeeping();
            }, j.id);
        }
    };
    work();
    attempt([&] { build_init(); });
    work();   // what the objects' destruction at exit calls
    attempt([&] { fill_handlers(); });
    if (!problems_.empty()) return nullptr;
    if (ir.terminate_handler)
        if (const auto it = globals_.find(ir.terminate_handler); it != globals_.end()) out->terminate_handler = it->second;
    settle(*out, bookkeeping);
    if (const std::string fault = verify(*out); !fault.empty()) {
        problems_.push_back({0, 0, "internal: malformed LIR: " + fault, {}});
        return nullptr;
    }
    return std::move(out);
}

// The variables that are a part of the initialiser `n` of another one.
static void for_each_part(const IrNode& n, const std::function<void(const ir::GlobalVar&)>& f) {
    if (n.kind == IrKind::GlobalRef && n.global_ref && n.global_ref->part_of_initializer) f(*n.global_ref);
    for (const auto& c : n.children)
        if (c) for_each_part(*c, f);
}

// Constant initialisers are in the data already. Of the others, a
// `constexpr` or `constinit` variable comes first, the rest by position
// ([basic.start.dynamic]); one the lowering did not prove dynamic
// (`ordered_dynamic_init` unset) may still be constant, so it is
// initialised before whatever reads it.
void ModuleBuilder::build_init() {
    std::vector<InitStep> order;
    for (const auto& g : ir.globals)
        if (g && (g->is_constexpr || g->is_constinit)) initialise(*g, order);
    std::unordered_set<const ir::GlobalVar*> ended;
    const std::function<void(const ir::GlobalVar&)> enter = [&](const ir::GlobalVar& g) {
        if (!ended.insert(&g).second) return;
        // The array of a list is there before what holds its address, also when
        // that one is constant.
        if (g.init) for_each_part(*g.init, enter);
        initialise(g, order);
        // An object is destroyed in the reverse of this order, whenever its
        // bytes were set ([basic.start.term]/3).
        // (A thread's own are in its list.)
        if (!g.is_thread_local && globals_.count(&g) != 0 && exit_entries_.count(&g) != 0) order.push_back({kNoReg, &g});
    };
    for (const auto& g : ir.globals)
        if (g) enter(*g);
    Function shell;
    shell.name = "init";
    FunctionBuilder b(*this, std::move(shell));
    Function init = b.initialise_all(order);
    out->init = static_cast<std::uint32_t>(out->functions.size());
    out->functions.push_back(std::move(init));
}

void ModuleBuilder::initialise(const ir::GlobalVar& g, std::vector<InitStep>& order) {
    const auto fn = init_functions_.find(&g);
    if (fn == init_functions_.end() || !initialised_.insert(&g).second) return;
    // What the initialiser reads, itself or in what it calls. (A function
    // or class seen for an earlier global has nothing left to initialise.)
    std::vector<const IrNode*> work;
    const auto visit_class = [&](const ir::Class* c) {
        if (!c || !walked_.insert(c).second) return;
        for (const auto& i : c->field_init_ir) if (i) work.push_back(i.get());
    };
    if (g.init) work.push_back(g.init.get());
    visit_class(class_of(element_of(g.type)));
    while (!work.empty()) {
        const IrNode* n = work.back();
        work.pop_back();
        if (const ir::GlobalVar* r = n->kind == IrKind::GlobalRef ? n->global_ref : nullptr)
            if (r->is_constexpr || r->is_constinit || r->part_of_initializer
                || !(r->ordered_dynamic_init || (!r->init_ordered && r->init && calls_something(*r->init))))
                initialise(*r, order);
        if (n->callee && n->callee->body && walked_.insert(n->callee).second) work.push_back(n->callee->body.get());
        visit_class(n->class_ref);
        for (const auto& c : n->children) if (c) work.push_back(c.get());
    }
    order.push_back({fn->second, nullptr});
}

std::unique_ptr<Module> build(const ir::Module& m, ir::ConstantEvaluator& evaluator,
                              std::vector<Problem>& problems) {
    if (!m.entry) {
        problems.push_back({0, 0, "no main() entry point", {}});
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
    if (o == Op::Call || o == Op::CallPtr) i.to = landing();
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
    if (f.is_noexcept) unwinds_[0].noexcept_function = &f;
    if (!f.body && ir::is_allocation_intrinsic(f.intrinsic)) {
        const Val v = allocation_function(f, f_.params, nullptr);
        emit(Op::Ret, f_.result, kNoReg, v.reg);
        return finish();
    }
    if (!f.body) {
        emit(Op::Trap, Ty::None, kNoReg).text = "function '" + std::string(f.name) + "' has no body";
        return finish();
    }
    find_addressed(*f.body);
    std::size_t next = 0;
    Reg table = kNoReg;
    if (is_object(returns_)) {
        result_.addr = f_.params[next++];
        result_.type = returns_;
    }
    for (const auto& param : f.params) {
        const ir::Variable& p = *param;
        const Reg r = f_.params[next++];
        params_.insert(&p);
        if (param == f.params.front() && takes_table(f)) table = f_.params[next++];
        if (by_address(p.type)) {
            Place o;
            o.addr = r;
            o.type = p.type;
            o.object = &p;
            placed_.emplace(&p, o);
        } else if (addressed_.count(&p) == 0 || p.type->kind == TypeKind::Reference) {
            var_regs_.emplace(&p, r);
        } else {
            store(variable(p, nullptr), {r}, nullptr);
        }
    }
    // The object every `return` names is built where the caller wants it.
    if (result_.type) result_slot_ = ir::result_lend::return_slot(f);
    if (result_slot_ && (result_slot_->is_static || result_slot_->is_thread_local || params_.count(result_slot_) != 0))
        result_slot_ = nullptr;
    if (result_slot_) placed_.emplace(result_slot_, result_);
    if (table != kNoReg) {
        enter_table(f, f_.params[0], table);
    } else if (f.most_derived_local) {
        const Reg r = constant(Ty::I8, 1);
        bookkeeping_.insert(r);
        var_regs_.emplace(f.most_derived_local, r);
    }
    stmt(*f.body);
    // Falling off the end: 0 from main ([basic.start.main]/5), nothing the
    // caller may use from any other function.
    if (f_.result == Ty::None) emit(Op::Ret, Ty::None, kNoReg);
    else emit(Op::Ret, f_.result, kNoReg, constant(f_.result, 0));
    return finish();
}

Function FunctionBuilder::without_this(const ir::Function& f) {
    at(block());
    std::vector<Reg> args = f_.params;
    args.insert(args.begin() + (is_object(f.return_type) ? 1 : 0), constant(Ty::Ptr, 0));
    const std::uint32_t id = mb_.function(f, nullptr);
    const Reg r = f_.result == Ty::None ? kNoReg : reg(f_.result);
    Inst& i = emit(Op::Call, f_.result, r);
    i.id = id;
    i.args = std::move(args);
    emit(Op::Ret, f_.result, kNoReg, r);
    return finish();
}

Function FunctionBuilder::global_init(const ir::GlobalVar& g) {
    at(block());
    initialise_global(g);
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

// [basic.start.dynamic]/7: a thread initialises its own before its first
// use of it, and destroys it when it ends.
Function FunctionBuilder::thread_init(const std::vector<const ir::GlobalVar*>& all) {
    at(block());
    const Reg guard = reg(Ty::Ptr), done = reg(Ty::I8);
    emit(Op::DataAddr, Ty::Ptr, guard).id = mb_.thread_guard(*all.front());
    emit(Op::Load, Ty::I8, done, guard);
    const BlockId first = block(), rest = block();
    branch(done, rest, first);
    at(first);
    emit(Op::Store, Ty::I8, kNoReg, guard, constant(Ty::I8, 1));
    thread_temporaries_ = true;
    for (const ir::GlobalVar* g : all) {
        if (const std::string* failure = mb_.initialised_by_code(*g)) {
            if (failure->empty()) initialise_global(*g);
            else trap(*failure);
        }
        at_exit(g, true);
    }
    jump(rest);
    at(rest);
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

void FunctionBuilder::initialise_global(const ir::GlobalVar& g) {
    static_temporaries_ = true;
    const std::uint32_t id = mb_.global(g, g.init.get());
    const auto here = [&] {
        const Reg a = reg(Ty::Ptr);
        emit(Op::DataAddr, Ty::Ptr, a).id = id;
        return a;
    };
    Place p;
    p.type = g.type;
    if (!g.init) {
        p.addr = here();
        defaults(p, ir::NsdmiMode::Eager, false, nullptr);
    } else {
        const bool ref = g.type->kind == TypeKind::Reference;
        find_addressed(*g.init, ref ? Use::Address : Use::Value);
        if (g.init_cleanup) find_addressed(*g.init_cleanup);
        full_expression(g.init_cleanup.get(), [&] {
            try {
                if (ref) {
                    const Reg a = address(*g.init);
                    emit(Op::Store, Ty::Ptr, kNoReg, here(), a);
                } else {
                    p.addr = here();
                    initialise(p, *g.init, ir::construct_calls_ctor(*g.init) ? g.init->var_ref : nullptr);
                }
            } catch (const NeverReached&) {}
        });
    }
}

Function FunctionBuilder::trap_only(std::string text) {
    at(block());
    emit(Op::Trap, Ty::None, kNoReg).text = std::move(text);
    return finish();
}

Function FunctionBuilder::initialise_all(const std::vector<InitStep>& steps) {
    at(block());
    for (const InitStep& s : steps) {
        if (s.completed) at_exit(s.completed, false);
        else emit(Op::Call, Ty::None, kNoReg).id = s.call;
    }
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
        const BlockId from = work.back();
        std::vector<Inst>& is = f_.blocks[from].insts;
        work.pop_back();
        for (std::size_t i = 0; i < is.size(); ++i)
            if (ends_block(is[i].op)) { is.resize(i + 1); break; }
        if (is.empty() || !ends_block(is.back().op)) unsupported(nullptr, "internal: a block without an end");
        for (const Inst& i : f_.blocks[from].insts)
            for (const BlockId b : {i.to, i.other})
                if (b != kNoBlock && number[b] == kNoBlock) { number[b] = 0; work.push_back(b); }
    }
    std::vector<Block> kept;
    for (std::size_t b = 0; b < f_.blocks.size(); ++b) {
        if (number[b] == kNoBlock) continue;
        number[b] = static_cast<BlockId>(kept.size());
        kept.push_back(std::move(f_.blocks[b]));
    }
    for (Block& b : kept)
        for (Inst& i : b.insts) {
            if (i.to != kNoBlock) i.to = number[i.to];
            if (i.other != kNoBlock) i.other = number[i.other];
        }
    f_.blocks = std::move(kept);
    return std::move(f_);
}

}  // namespace lir
