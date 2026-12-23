#include "lir/lir.h"

namespace lir {

namespace {

struct Checker {
    const Module& m;
    const Function& f;
    std::string fault;
    // Per slot-address register: the slot, when the register is written
    // exactly once in the function (then a constant offset can be checked).
    std::vector<std::uint32_t> writes;
    std::vector<std::uint32_t> slot_of;

    Checker(const Module& mod, const Function& fn) : m(mod), f(fn) {}

    bool fail(const std::string& what) {
        if (fault.empty()) fault = what;
        return false;
    }
    bool reg_ok(Reg r) const { return r < f.regs.size(); }
    Ty type(Reg r) const { return f.regs[r]; }
    bool want(Reg r, Ty t, const char* what) {
        if (!reg_ok(r)) return fail(std::string(what) + " is no register");
        if (type(r) != t)
            return fail(std::string(what) + " has type " + std::string(name(type(r)))
                        + ", not " + std::string(name(t)));
        return true;
    }

    bool signature(const Inst& i, const Function& callee) {
        if (callee.params.size() != i.args.size()) return fail("a call with the wrong number of arguments");
        for (std::size_t k = 0; k < i.args.size(); ++k)
            if (!want(i.args[k], callee.regs[callee.params[k]], "an argument")) return false;
        if (i.dst == kNoReg) return true;
        if (callee.result == Ty::None) return fail("the result of a function that returns nothing");
        return want(i.dst, callee.result, "the result");
    }

    bool in_slot(const Inst& i, std::uint64_t n) {
        if (writes[i.a] != 1 || slot_of[i.a] == kNoReg) return true;
        const Slot& s = f.slots[slot_of[i.a]];
        const std::int64_t at = i.imm.low_i64();
        if (at < 0 || static_cast<std::uint64_t>(at) + n > s.size)
            return fail("an access outside slot s" + std::to_string(slot_of[i.a]));
        return true;
    }

    bool inst(const Inst& i) {
        const Ty pint = pointer_int(m);
        if (i.to != kNoBlock && i.to >= f.blocks.size()) return fail("a jump to no block");
        if (i.to != kNoBlock && !ends_block(i.op) && i.op != Op::Call && i.op != Op::CallPtr && i.op != Op::CallRt)
            return fail("a jump out of no call");
        switch (i.op) {
            case Op::Const:
                if (i.ty == Ty::None) return fail("a constant of no type");
                return want(i.dst, i.ty, "dst");
            case Op::Copy: return want(i.dst, i.ty, "dst") && want(i.a, i.ty, "a");
            case Op::Load:
                return want(i.dst, i.ty, "dst") && want(i.a, Ty::Ptr, "the address")
                       && in_slot(i, byte_size(m, i.ty));
            case Op::Store:
                return want(i.a, Ty::Ptr, "the address") && want(i.b, i.ty, "the value")
                       && in_slot(i, byte_size(m, i.ty));
            case Op::MemCopy: case Op::MemMove:
                return want(i.a, Ty::Ptr, "a") && want(i.b, Ty::Ptr, "b");
            case Op::MemFill: return want(i.a, Ty::Ptr, "a") && want(i.b, Ty::I8, "b");
            case Op::SlotAddr:
                if (i.id >= f.slots.size()) return fail("no such slot");
                return want(i.dst, Ty::Ptr, "dst");
            case Op::DataAddr:
                if (i.id >= m.data.size()) return fail("no such data object");
                return want(i.dst, Ty::Ptr, "dst");
            case Op::FuncAddr:
                if (i.id >= m.functions.size()) return fail("no such function");
                if (!m.functions[i.id].address_taken) return fail("the address of a function not marked address_taken");
                return want(i.dst, Ty::Ptr, "dst");
            case Op::PtrAdd:
                return want(i.dst, Ty::Ptr, "dst") && want(i.a, Ty::Ptr, "a") && want(i.b, pint, "b");
            case Op::Add: case Op::Sub: case Op::Mul: case Op::SDiv: case Op::UDiv:
            case Op::SRem: case Op::URem: case Op::And: case Op::Or: case Op::Xor:
            case Op::Shl: case Op::LShr: case Op::AShr:
                if (!is_int(i.ty)) return fail("integer arithmetic on no integer");
                return want(i.dst, i.ty, "dst") && want(i.a, i.ty, "a") && want(i.b, i.ty, "b");
            case Op::Not: case Op::Neg:
                if (!is_int(i.ty)) return fail("integer arithmetic on no integer");
                return want(i.dst, i.ty, "dst") && want(i.a, i.ty, "a");
            case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv:
                if (!is_float(i.ty)) return fail("floating arithmetic on no floating value");
                return want(i.dst, i.ty, "dst") && want(i.a, i.ty, "a") && want(i.b, i.ty, "b");
            case Op::FNeg:
                if (!is_float(i.ty)) return fail("floating arithmetic on no floating value");
                return want(i.dst, i.ty, "dst") && want(i.a, i.ty, "a");
            case Op::Eq: case Op::Ne: case Op::SLt: case Op::SLe: case Op::ULt: case Op::ULe:
                if (!is_int(i.ty) && i.ty != Ty::Ptr) return fail("an integer comparison of no integer");
                return want(i.dst, Ty::I8, "dst") && want(i.a, i.ty, "a") && want(i.b, i.ty, "b");
            case Op::FEq: case Op::FNe: case Op::FLt: case Op::FLe: case Op::FGt: case Op::FGe:
                if (!is_float(i.ty)) return fail("a floating comparison of no floating value");
                return want(i.dst, Ty::I8, "dst") && want(i.a, i.ty, "a") && want(i.b, i.ty, "b");
            case Op::Trunc: case Op::SExt: case Op::ZExt:
                if (!is_int(i.ty) || !is_int(i.from)
                    || (i.op == Op::Trunc) != (int_bits(i.ty) < int_bits(i.from))
                    || i.ty == i.from)
                    return fail("a conversion between the wrong widths");
                return want(i.dst, i.ty, "dst") && want(i.a, i.from, "a");
            case Op::FpToS: case Op::FpToU:
                if (!is_int(i.ty) || !is_float(i.from)) return fail("a conversion between the wrong types");
                return want(i.dst, i.ty, "dst") && want(i.a, i.from, "a");
            case Op::SToFp: case Op::UToFp:
                if (!is_float(i.ty) || !is_int(i.from)) return fail("a conversion between the wrong types");
                return want(i.dst, i.ty, "dst") && want(i.a, i.from, "a");
            case Op::FpConv:
                if (!is_float(i.ty) || !is_float(i.from) || i.ty == i.from)
                    return fail("a conversion between the wrong types");
                return want(i.dst, i.ty, "dst") && want(i.a, i.from, "a");
            case Op::PtrToInt: return want(i.dst, pint, "dst") && want(i.a, Ty::Ptr, "a");
            case Op::IntToPtr: return want(i.dst, Ty::Ptr, "dst") && want(i.a, pint, "a");
            case Op::Call:
                if (i.id >= m.functions.size()) return fail("no such function");
                if (m.functions[i.id].blocks.empty())
                    return fail("a call of '" + m.functions[i.id].name + "', which has no body");
                return signature(i, m.functions[i.id]);
            case Op::CallPtr:
                if (i.args.empty()) return fail("a call through no pointer");
                for (std::size_t k = 1; k < i.args.size(); ++k)
                    if (!reg_ok(i.args[k])) return fail("an argument is no register");
                if ((i.dst == kNoReg) != (i.ty == Ty::None)) return fail("a call's result against its type");
                return want(i.args[0], Ty::Ptr, "the callee")
                       && (i.dst == kNoReg || want(i.dst, i.ty, "the result"));
            case Op::CallRt:
                if (i.text.empty()) return fail("a runtime call of no function");
                for (const Reg r : i.args)
                    if (!reg_ok(r)) return fail("an argument is no register");
                return i.dst == kNoReg || want(i.dst, i.ty, "the result");
            case Op::Br:
                return i.to < f.blocks.size() || fail("a jump to no block");
            case Op::CondBr:
                if (i.to >= f.blocks.size() || i.other >= f.blocks.size()) return fail("a jump to no block");
                return want(i.a, Ty::I8, "the condition");
            case Op::Ret:
                if ((i.a == kNoReg) != (f.result == Ty::None)) return fail("a return against the function's result");
                return i.a == kNoReg || want(i.a, f.result, "the returned value");
            case Op::ExcTake: return want(i.dst, Ty::Ptr, "dst");
            case Op::Resume: return i.a == kNoReg || want(i.a, Ty::Ptr, "the exception");
            case Op::Trap: case Op::Unreachable: return true;
        }
        return fail("an unknown operation");
    }

    template <class Fn>
    static void each_read(const Inst& i, Fn fn) {
        if (i.a != kNoReg) fn(i.a);
        if (i.b != kNoReg) fn(i.b);
        for (const Reg r : i.args) fn(r);
    }

    // Every register is written before it is read, on every path: forward
    // "definitely written" sets, met by intersection.
    bool written_before_read() {
        const std::size_t nb = f.blocks.size(), words = (f.regs.size() + 63) / 64;
        std::vector<std::vector<std::uint64_t>> in(nb);
        std::vector<std::uint64_t> start(words, 0);
        const auto set = [](std::vector<std::uint64_t>& s, Reg r) { s[r / 64] |= std::uint64_t{1} << (r % 64); };
        for (const Reg p : f.params) set(start, p);
        in[0] = start;
        std::vector<BlockId> work{0};
        const auto flow = [&](BlockId to, const std::vector<std::uint64_t>& out) {
            if (in[to].empty() && words != 0) { in[to] = out; work.push_back(to); return; }
            bool changed = false;
            for (std::size_t w = 0; w < words; ++w) {
                const std::uint64_t v = in[to][w] & out[w];
                if (v != in[to][w]) { in[to][w] = v; changed = true; }
            }
            if (changed) work.push_back(to);
        };
        while (!work.empty()) {
            const BlockId b = work.back();
            work.pop_back();
            std::vector<std::uint64_t> s = in[b];
            for (const Inst& i : f.blocks[b].insts) {
                if (i.to != kNoBlock) flow(i.to, s);   // (a call's result is not written)
                if (i.other != kNoBlock) flow(i.other, s);
                if (i.dst != kNoReg) set(s, i.dst);
            }
        }
        for (std::size_t b = 0; b < nb; ++b) {
            if (in[b].empty()) continue;   // unreachable
            std::vector<std::uint64_t> s = in[b];
            for (const Inst& i : f.blocks[b].insts) {
                each_read(i, [&](Reg r) {
                    if (!((s[r / 64] >> (r % 64)) & 1))
                        fail("bb" + std::to_string(b) + ": register %" + std::to_string(r)
                             + " is read before it is written");
                });
                if (!fault.empty()) return false;
                if (i.dst != kNoReg) set(s, i.dst);
            }
        }
        return true;
    }

    bool run() {
        for (const Reg p : f.params)
            if (!reg_ok(p)) return fail("a parameter is no register");
        writes.assign(f.regs.size(), 0);
        slot_of.assign(f.regs.size(), kNoReg);
        for (const Block& b : f.blocks)
            for (const Inst& i : b.insts)
                if (i.dst != kNoReg) {
                    if (!reg_ok(i.dst)) return fail("dst is no register");
                    ++writes[i.dst];
                    if (i.op == Op::SlotAddr) slot_of[i.dst] = i.id;
                }
        for (std::size_t b = 0; b < f.blocks.size(); ++b) {
            const std::vector<Inst>& is = f.blocks[b].insts;
            const std::string where = "bb" + std::to_string(b) + ": ";
            if (is.empty() || !ends_block(is.back().op)) return fail(where + "the block has no end");
            for (std::size_t k = 0; k < is.size(); ++k) {
                if (k + 1 < is.size() && ends_block(is[k].op)) return fail(where + "an instruction after the block's end");
                if (!inst(is[k])) {
                    fault = where + std::string(name(is[k].op)) + ": " + fault;
                    return false;
                }
            }
        }
        return written_before_read();
    }
};

}  // namespace

std::string verify(const Module& m) {
    for (std::size_t k = 0; k < m.functions.size(); ++k) {
        if (m.functions[k].blocks.empty()) continue;
        Checker c(m, m.functions[k]);
        if (!c.run()) return "@" + std::to_string(k) + ":" + m.functions[k].name + ": " + c.fault;
    }
    for (const Data& d : m.data) {
        if (d.bytes.size() > d.size) return "data " + d.name + ": more bytes than its size";
        for (const Reloc& r : d.relocs) {
            if (r.at + byte_size(m, Ty::Ptr) > d.size) return "data " + d.name + ": a relocation outside it";
            if (r.id >= (r.function ? m.functions.size() : m.data.size()))
                return "data " + d.name + ": a relocation to nothing";
            if (!r.function && m.data[r.id].per_thread)
                return "data " + d.name + ": a relocation to a per-thread object";
            if (r.function && !m.functions[r.id].address_taken)
                return "data " + d.name + ": the address of a function not marked address_taken";
        }
    }
    if (m.entry >= m.functions.size() || m.functions[m.entry].blocks.empty()) return "no entry function";
    if (m.terminate_handler != kNoReg
        && (m.terminate_handler >= m.data.size() || m.data[m.terminate_handler].size != byte_size(m, Ty::Ptr)))
        return "no terminate handler object";
    if (m.init >= m.functions.size() || m.functions[m.init].blocks.empty()) return "no init function";
    return {};
}

}  // namespace lir
