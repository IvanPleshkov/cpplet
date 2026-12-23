#include "lir/builder_internal.h"

#include <algorithm>

// What is left to do once every function is there: which of them let an
// exception out is a fact of the program, not of the declaration.
namespace lir {

namespace {

template <class Fn>
void each_successor(const Inst& i, Fn fn) {
    if (i.to != kNoBlock) fn(i.to);
    if (i.other != kNoBlock) fn(i.other);
}

class Settler {
public:
    explicit Settler(Module& m) : m_(m), throws_(m.functions.size(), false) {}

    void run(const std::unordered_map<std::uint32_t, std::unordered_set<Reg>>& bookkeeping) {
        // The least fixpoint: a function throws when a `resume` is reached
        // through the edges of calls that throw.
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t k = m_.functions.size(); k-- > 0;) {   // (callees come later)
                Function& f = m_.functions[k];
                if (throws_[k] || f.blocks.empty()) continue;
                const std::vector<bool> live = reached(f);
                for (std::size_t b = 0; b < live.size() && !throws_[k]; ++b)
                    if (live[b] && f.blocks[b].insts.back().op == Op::Resume) throws_[k] = true;
                if (!throws_[k]) continue;
                changed = true;
                indirect_ = indirect_ || f.address_taken;
            }
        }
        static const std::unordered_set<Reg> none;
        for (std::uint32_t k = 0; k < m_.functions.size(); ++k) {
            const auto own = bookkeeping.find(k);
            if (!m_.functions[k].blocks.empty()) prune(m_.functions[k], own == bookkeeping.end() ? none : own->second);
        }
    }

private:
    // (the runtime calls functions by their address too)
    bool may_throw(const Inst& i) const { return i.op == Op::Call ? throws_[i.id] : indirect_; }
    bool follows(const Inst& i) const { return ends_block(i.op) || may_throw(i); }

    std::vector<bool> reached(const Function& f) const {
        std::vector<bool> live(f.blocks.size(), false);
        std::vector<BlockId> work{0};
        live[0] = true;
        while (!work.empty()) {
            const BlockId b = work.back();
            work.pop_back();
            for (const Inst& i : f.blocks[b].insts)
                if (follows(i))
                    each_successor(i, [&](BlockId to) { if (!live[to]) { live[to] = true; work.push_back(to); } });
        }
        return live;
    }

    void prune(Function& f, const std::unordered_set<Reg>& bookkeeping) {
        const std::vector<bool> live = reached(f);
        std::vector<BlockId> number(f.blocks.size(), kNoBlock);
        std::vector<Block> kept;
        for (std::size_t b = 0; b < f.blocks.size(); ++b) {
            if (!live[b]) continue;
            number[b] = static_cast<BlockId>(kept.size());
            kept.push_back(std::move(f.blocks[b]));
        }
        f.blocks = std::move(kept);
        std::vector<bool> read(f.regs.size(), false);
        const auto reads = [&](Reg r) { if (r != kNoReg) read[r] = true; };
        for (Block& b : f.blocks)
            for (Inst& i : b.insts) {
                if (!follows(i)) i.to = kNoBlock;
                if (i.to != kNoBlock) i.to = number[i.to];
                if (i.other != kNoBlock) i.other = number[i.other];
                reads(i.a);
                reads(i.b);
                for (const Reg r : i.args) reads(r);
            }
        // What the builder kept for itself and nobody asks.
        std::vector<Reg> reg(f.regs.size(), kNoReg);
        std::vector<std::uint32_t> slot(f.slots.size(), kNoReg);
        for (const Reg p : f.params) reg[p] = 0;
        for (Block& b : f.blocks) {
            b.insts.erase(std::remove_if(b.insts.begin(), b.insts.end(), [&](const Inst& i) {
                return i.op == Op::Const && !read[i.dst] && bookkeeping.count(i.dst) != 0;
            }), b.insts.end());
            for (const Inst& i : b.insts) {
                if (i.dst != kNoReg) reg[i.dst] = 0;
                if (i.op == Op::SlotAddr) slot[i.id] = 0;
            }
        }
        std::vector<Ty> regs;
        for (std::size_t r = 0; r < reg.size(); ++r)
            if (reg[r] != kNoReg || read[r]) { reg[r] = static_cast<Reg>(regs.size()); regs.push_back(f.regs[r]); }
        std::vector<Slot> slots;
        for (std::size_t s = 0; s < slot.size(); ++s)
            if (slot[s] != kNoReg) { slot[s] = static_cast<std::uint32_t>(slots.size()); slots.push_back(std::move(f.slots[s])); }
        f.regs = std::move(regs);
        f.slots = std::move(slots);
        const auto renumber = [&](Reg& r) { if (r != kNoReg) r = reg[r]; };
        for (Reg& p : f.params) renumber(p);
        for (Block& b : f.blocks)
            for (Inst& i : b.insts) {
                renumber(i.dst);
                renumber(i.a);
                renumber(i.b);
                for (Reg& r : i.args) renumber(r);
                if (i.op == Op::SlotAddr) i.id = slot[i.id];
            }
    }

    Module& m_;
    std::vector<bool> throws_;
    bool indirect_ = false;
};

// The texts only a dropped edge named.
void drop_unread_texts(Module& m) {
    std::vector<bool> named(m.data.size());
    const auto name = [&](std::uint32_t id) { if (id != kNoReg) named[id] = true; };
    name(m.terminate_handler);
    for (const Function& f : m.functions)
        for (const Block& b : f.blocks)
            for (const Inst& i : b.insts) if (i.op == Op::DataAddr) name(i.id);
    for (const Data& d : m.data)
        for (const Reloc& r : d.relocs) if (!r.function) name(r.id);
    std::vector<std::uint32_t> number(m.data.size(), kNoReg);
    std::uint32_t kept = 0;
    for (std::uint32_t d = 0; d < number.size(); ++d) {
        if (!named[d] && m.data[d].name == "text") continue;
        if (kept != d) m.data[kept] = std::move(m.data[d]);
        number[d] = kept++;
    }
    if (kept == number.size()) return;
    m.data.erase(m.data.begin() + static_cast<std::ptrdiff_t>(kept), m.data.end());
    if (m.terminate_handler != kNoReg) m.terminate_handler = number[m.terminate_handler];
    for (Function& f : m.functions)
        for (Block& b : f.blocks)
            for (Inst& i : b.insts) if (i.op == Op::DataAddr) i.id = number[i.id];
    for (Data& d : m.data)
        for (Reloc& r : d.relocs) if (!r.function) r.id = number[r.id];
}

}  // namespace

void settle(Module& m, const std::unordered_map<std::uint32_t, std::unordered_set<Reg>>& bookkeeping) {
    Settler(m).run(bookkeeping);
    drop_unread_texts(m);
}

}  // namespace lir
