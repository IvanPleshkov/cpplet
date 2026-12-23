#include "lir/lir.h"

#include <ostream>

namespace lir {

namespace {

std::string reg(Reg r) { return r == kNoReg ? "_" : "%" + std::to_string(r); }
std::string block(BlockId b) { return b == kNoBlock ? "bb?" : "bb" + std::to_string(b); }

// `imm` as a constant of type `t` reads: signed decimal for an integer,
// the encoding in hexadecimal for a floating value.
std::string constant(Ty t, const Wide& w) {
    if (is_int(t)) return ir::wide_to_string(ir::wide_wrap(w, int_bits(t), true), true);
    if (t == Ty::Ptr && w.is_zero()) return "null";
    static const char* const digits = "0123456789abcdef";
    std::string s;
    for (int k = 31; k >= 0; --k) {
        const std::uint64_t word = k >= 16 ? w.hi : w.lo;
        const unsigned d = static_cast<unsigned>(word >> ((k % 16) * 4)) & 15u;
        if (d == 0 && s.empty() && k > 0) continue;
        s += digits[d];
    }
    return "0x" + s;
}

std::string offset(const Wide& w) {
    const std::int64_t n = w.low_i64();
    if (n == 0) return {};
    return (n < 0 ? " - " : " + ") + std::to_string(n < 0 ? -n : n);
}

std::string arguments(const Inst& i, std::size_t from) {
    std::string s = "(";
    for (std::size_t k = from; k < i.args.size(); ++k) {
        if (k > from) s += ", ";
        s += reg(i.args[k]);
    }
    return s + ")";
}

std::string function_ref(const Module& m, std::uint32_t id) {
    return "@" + std::to_string(id)
           + (id < m.functions.size() ? ":" + m.functions[id].name : std::string());
}
std::string data_ref(const Module& m, std::uint32_t id) {
    return "$" + std::to_string(id)
           + (id < m.data.size() ? ":" + m.data[id].name : std::string());
}

void dump_inst(std::ostream& out, const Module& m, const Inst& i) {
    out << "  ";
    if (i.dst != kNoReg) out << reg(i.dst) << " = ";
    out << name(i.op);
    switch (i.op) {
        case Op::Const:
            out << ' ' << name(i.ty) << ' ' << constant(i.ty, i.imm);
            break;
        case Op::Load:
            out << ' ' << name(i.ty) << " [" << reg(i.a) << offset(i.imm) << ']';
            break;
        case Op::Store:
            out << ' ' << name(i.ty) << " [" << reg(i.a) << offset(i.imm) << "], " << reg(i.b);
            break;
        case Op::MemCopy: case Op::MemMove: case Op::MemFill:
            out << ' ' << reg(i.a) << ", " << reg(i.b) << ", " << i.imm.low_i64();
            break;
        case Op::SlotAddr: out << " s" << i.id; break;
        case Op::DataAddr: out << ' ' << data_ref(m, i.id) << offset(i.imm); break;
        case Op::FuncAddr: out << ' ' << function_ref(m, i.id); break;
        case Op::Call: out << ' ' << function_ref(m, i.id) << arguments(i, 0); break;
        case Op::CallPtr: out << ' ' << reg(i.args.empty() ? kNoReg : i.args[0]) << arguments(i, 1); break;
        case Op::CallRt: out << ' ' << i.text << arguments(i, 0); break;
        case Op::Br: out << ' ' << block(i.to); break;
        case Op::CondBr:
            out << ' ' << reg(i.a) << ", " << block(i.to) << ", " << block(i.other);
            break;
        case Op::ExcTake: break;
        case Op::Ret: case Op::Resume: if (i.a != kNoReg) out << ' ' << reg(i.a); break;
        case Op::Trap: out << " \"" << i.text << '"'; break;
        case Op::Unreachable: break;
        default:
            if (i.from != Ty::None) out << ' ' << name(i.from) << ' ' << reg(i.a) << " to " << name(i.ty);
            else {
                out << ' ' << name(i.ty) << ' ' << reg(i.a);
                if (i.b != kNoReg) out << ", " << reg(i.b);
            }
    }
    if (!ends_block(i.op) && i.to != kNoBlock) out << " unwind " << block(i.to);
    out << '\n';
}

}  // namespace

void dump(std::ostream& out, const Module& m) {
    for (std::size_t k = 0; k < m.data.size(); ++k) {
        const Data& d = m.data[k];
        out << (d.read_only ? "const $" : d.per_thread ? "thread $" : "data $") << k << ':' << d.name << " size " << d.size
            << " align " << d.align << " =";
        std::size_t n = d.bytes.size();
        while (n > 0 && d.bytes[n - 1] == 0) --n;
        static const char* const digits = "0123456789abcdef";
        for (std::size_t b = 0; b < n; ++b)
            out << ' ' << digits[d.bytes[b] >> 4] << digits[d.bytes[b] & 15];
        if (n < d.size) out << (n ? " 0.." : " 0");
        for (const Reloc& r : d.relocs)
            out << " [" << r.at << ": " << (r.function ? function_ref(m, r.id) : data_ref(m, r.id))
                << offset(Wide::from_i64(r.offset)) << ']';
        out << '\n';
    }
    for (std::size_t k = 0; k < m.functions.size(); ++k) {
        const Function& f = m.functions[k];
        if (f.blocks.empty()) continue;
        out << "func @" << k << ':' << f.name << '(';
        for (std::size_t p = 0; p < f.params.size(); ++p)
            out << (p ? ", " : "") << reg(f.params[p]) << ": " << name(f.regs[f.params[p]]);
        out << ')';
        if (f.result != Ty::None) out << " -> " << name(f.result);
        out << '\n';
        for (std::size_t s = 0; s < f.slots.size(); ++s)
            out << "  slot s" << s << " size " << f.slots[s].size << " align "
                << f.slots[s].align << " ; " << f.slots[s].name << '\n';
        for (std::size_t b = 0; b < f.blocks.size(); ++b) {
            out << "bb" << b << ":\n";
            for (const Inst& i : f.blocks[b].insts) dump_inst(out, m, i);
        }
    }
    out << "init " << function_ref(m, m.init) << "\nentry " << function_ref(m, m.entry) << '\n';
}

}  // namespace lir
