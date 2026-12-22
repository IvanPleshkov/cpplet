#include "lir/builder_internal.h"

#include <algorithm>

// What the end of a scope destroys. The falling-off end runs the cleanup in
// line; every jump out (`return`, `break`, `continue`, `goto`) goes through
// a second copy, entered at the first object that exists where it jumps, so
// a scope's cleanup is emitted at most twice however many jumps leave it.
namespace lir {

namespace {

// The statements of a cleanup list: a Block of guarded ones (an array's
// elements) is its members.
void add_cleanup(const IrNode& stmt, std::vector<Cleanup>& out) {
    if (stmt.kind == IrKind::Block && stmt.cleanup.empty() && !stmt.children.empty()
        && std::all_of(stmt.children.begin(), stmt.children.end(),
                       [](const auto& c) { return c && c->ctor_progress_guard; })) {
        for (const auto& c : stmt.children) add_cleanup(*c, out);
        return;
    }
    Cleanup c;
    c.stmt = &stmt;
    c.target = ir::cleanup_target(&stmt);
    if (stmt.ctor_progress_guard && stmt.ctor_progress_var) {
        c.progress = stmt.ctor_progress_var;
        c.index = stmt.ctor_progress_index;
    }
    out.push_back(c);
}

}  // namespace

void FunctionBuilder::open_scope(const IrNode* block, const std::vector<ir::IrNodePtr>& cleanup) {
    Scope s;
    s.block = block;
    s.depth = conditional_;
    std::vector<Cleanup> all;
    for (const auto& c : cleanup)
        if (c) add_cleanup(*c, all);
    for (Cleanup& c : all) {
        if (mb_.does_nothing(*c.stmt)) continue;
        // A parameter exists throughout.
        if (!c.progress && (!c.target || params_.count(c.target) != 0)) c.state = Cleanup::State::Yes;
        c.built = reg(Ty::I8);
        bookkeeping_.insert(c.built);
        entry_zeros_.push_back(c.built);
        s.items.push_back(c);
    }
    scopes_.push_back(std::move(s));
}

void FunctionBuilder::set_built(Scope& s, Cleanup& c) {
    emit(Op::Const, Ty::I8, c.built).imm = Wide::from_u64(1);
    if (c.state != Cleanup::State::No) return;
    c.state = conditional_ > s.depth ? Cleanup::State::Maybe : Cleanup::State::Yes;
}

void FunctionBuilder::built(const ir::Variable* v) {
    if (!v) return;
    for (Scope& s : scopes_)
        for (Cleanup& c : s.items)
            if (c.target == v && !c.progress) set_built(s, c);
}

void FunctionBuilder::completed(const IrNode& n) {
    if (!n.ctor_progress_var || n.ctor_progress_guard) return;
    for (Scope& s : scopes_)
        for (Cleanup& c : s.items)
            if (c.progress == n.ctor_progress_var && c.index == n.ctor_progress_index) set_built(s, c);
}

// An object of an enclosing scope that is built in a loop may exist at the
// start of a later turn.
void FunctionBuilder::expect_built_in(const IrNode& loop) {
    if (std::none_of(scopes_.begin(), scopes_.end(), [](const Scope& s) { return !s.items.empty(); })) return;
    std::vector<const IrNode*> work{&loop};
    while (!work.empty()) {
        const IrNode* n = work.back();
        work.pop_back();
        for (Scope& s : scopes_)
            for (Cleanup& c : s.items) {
                if (c.state != Cleanup::State::No) continue;
                if (c.progress ? c.progress == n->ctor_progress_var && !n->ctor_progress_guard
                               : c.target && c.target == n->var_ref
                                     && (n->kind == IrKind::VarDecl || n->kind == IrKind::Materialize
                                         || n->kind == IrKind::Construct))
                    c.state = Cleanup::State::Maybe;
            }
        for (const auto& c : n->children) if (c) work.push_back(c.get());
    }
}

void FunctionBuilder::run_cleanup(const Cleanup& c) {
    stmt(*c.stmt);
    emit(Op::Const, Ty::I8, c.built);   // a loop's next turn starts over
}

void FunctionBuilder::close_scope() {
    Scope s = std::move(scopes_.back());
    scopes_.pop_back();
    const auto run_if_built = [&](const Cleanup& c, BlockId rest) {
        const BlockId yes = block();
        branch(c.built, yes, rest);
        at(yes);
        run_cleanup(c);
        jump(rest);
    };
    for (const Cleanup& c : s.items) {
        if (c.state == Cleanup::State::No) continue;
        if (c.state == Cleanup::State::Yes) { run_cleanup(c); continue; }
        const BlockId rest = block();
        run_if_built(c, rest);
        at(rest);
    }
    if (s.exits.empty()) return;
    const BlockId after = block();
    jump(after);
    for (std::size_t i = 0; i < s.items.size(); ++i) {
        const Cleanup& c = s.items[i];
        at(s.chain[i]);
        if (c.tested) { run_if_built(c, s.chain[i + 1]); continue; }
        run_cleanup(c);
        jump(s.chain[i + 1]);
    }
    at(s.chain.back());
    for (std::size_t k = 0; k + 1 < s.exits.size(); ++k) {
        const BlockId next = block();
        branch(compare(Op::Eq, s.selector, constant(Ty::I32, static_cast<std::int64_t>(k))), s.exits[k], next);
        at(next);
    }
    jump(s.exits.back());
    at(after);
}

BlockId FunctionBuilder::leave(std::size_t keep, BlockId to) {
    for (std::size_t d = keep; d < scopes_.size(); ++d) {
        Scope& s = scopes_[d];
        std::size_t first = 0;
        while (first < s.items.size() && s.items[first].state == Cleanup::State::No) ++first;
        if (first == s.items.size()) continue;
        for (std::size_t i = first; i < s.items.size(); ++i)
            if (s.items[i].state != Cleanup::State::Yes) s.items[i].tested = true;
        if (s.chain.empty()) {
            for (std::size_t i = 0; i <= s.items.size(); ++i) s.chain.push_back(block());
            s.selector = reg(Ty::I32);
            bookkeeping_.insert(s.selector);
            entry_zeros_.push_back(s.selector);
        }
        const std::size_t k = static_cast<std::size_t>(std::find(s.exits.begin(), s.exits.end(), to) - s.exits.begin());
        if (k == s.exits.size()) s.exits.push_back(to);
        const auto [it, fresh] = s.entries.emplace(std::make_pair(k, first), kNoBlock);
        if (fresh) {
            it->second = block();
            const BlockId here = cur_;
            at(it->second);
            emit(Op::Const, Ty::I32, s.selector).imm = Wide::from_u64(k);
            jump(s.chain[first]);
            at(here);
        }
        to = it->second;
    }
    return to;
}

// A `goto` ends the scopes its label is outside of and, in the one that has
// both, the objects declared after the label ([stmt.jump]/2).
void FunctionBuilder::go(std::string_view label) {
    const auto [it, fresh] = labels_.emplace(label, kNoBlock);
    if (fresh) it->second = block();
    std::size_t keep = scopes_.size();
    ir::BlockOrder order;
    for (; keep > 0; --keep) {
        if (!scopes_[keep - 1].block) continue;
        order = ir::block_order(*scopes_[keep - 1].block);
        if (order.labels.count(label) != 0) break;
    }
    std::vector<Cleanup> later;
    if (keep > 0) {
        const std::uint32_t from = order.labels.at(label);
        for (const Cleanup& c : scopes_[keep - 1].items) {
            const auto d = order.decls.find(c.target);
            if (c.state != Cleanup::State::No && d != order.decls.end() && d->second > from) later.push_back(c);
        }
    }
    if (later.empty()) { jump(leave(keep, it->second)); return; }
    const BlockId home = block();
    jump(leave(keep, home));
    at(home);
    for (const Cleanup& c : later) {
        const BlockId yes = block(), rest = block();
        branch(c.built, yes, rest);
        at(yes);
        run_cleanup(c);
        jump(rest);
        at(rest);
    }
    jump(it->second);
}

void FunctionBuilder::full_expression(const IrNode* cleanup, const std::function<void()>& body) {
    if (!cleanup) { body(); return; }
    if (cleanup->kind == IrKind::Block) {
        open_scope(nullptr, cleanup->children);
        try { body(); } catch (const NeverReached&) { close_scope(); throw; }
        close_scope();
        return;
    }
    body();
    stmt(*cleanup);
}

// ---- the end of the program -------------------------------------------------

void FunctionBuilder::at_exit(const void* key, bool per_thread) {
    const std::uint32_t id = mb_.exit_function(key);
    if (id == kNoReg) return;
    const Reg f = reg(Ty::Ptr);
    mb_.out->functions[id].address_taken = true;
    emit(Op::FuncAddr, Ty::Ptr, f).id = id;
    call_runtime(per_thread ? "cpl_at_thread_exit" : "cpl_at_exit", {f});
}

// `wrap_static_local_once` sets a declaration's once-flag before its
// initialisation and again when that is complete: then the objects declared
// under it are to be destroyed at exit ([basic.start.term]/3).
void FunctionBuilder::guard_set(const ir::Variable& guard) {
    if (++guard_sets_[&guard] != 2) return;
    for (const ir::Variable* v : reached_statics_) at_exit(v, v->is_thread_local);
    reached_statics_.clear();
}

Function FunctionBuilder::run_at_exit(const std::vector<const ir::Module::StaticLocalDtor*>& entries) {
    at(block());
    for (const auto* d : entries) find_addressed(*d->stmt);
    for (const auto* d : entries) {
        if (!d->guard) { stmt(*d->stmt); continue; }
        const BlockId yes = block(), rest = block();
        branch(truth(load(variable(*d->guard, d->stmt.get()), d->stmt.get())), yes, rest);
        at(yes);
        stmt(*d->stmt);
        jump(rest);
        at(rest);
    }
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

}  // namespace lir
