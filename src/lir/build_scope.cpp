#include "lir/builder_internal.h"

#include <algorithm>
#include <iterator>
#include <utility>

// What the end of a scope destroys. The falling-off end runs the cleanup in
// line; every jump out (`return`, `break`, `continue`, `goto`) goes through
// a second copy, entered at the first object that exists where it jumps, and
// every exception through a third, so a scope's cleanup is emitted at most
// three times however many ways lead out of it.
namespace lir {

namespace {

bool reads_variable(const IrNode& n) {
    return n.kind == IrKind::VarRef
           || (n.kind == IrKind::LValueToRValue && !n.children.empty() && n.children[0]->kind == IrKind::VarRef);
}

// The steps of one cleanup statement. Each destruction is one of its own,
// as the next has to run when it exits by an exception: the elements of an
// array, the virtual bases a complete object destroys.
void add_cleanup(const IrNode& stmt, const ir::Variable* target, const IrNode* only_if, std::vector<Cleanup>& out) {
    if (stmt.kind == IrKind::Block && stmt.cleanup.empty() && !stmt.ctor_progress_guard
        && std::none_of(stmt.children.begin(), stmt.children.end(),
                        [](const auto& c) { return c && c->kind == IrKind::VarDecl; })) {
        for (const auto& c : stmt.children)
            if (c) add_cleanup(*c, c->ctor_progress_guard ? ir::cleanup_target(c.get()) : target, only_if, out);
        return;
    }
    if (stmt.kind == IrKind::If && !only_if && !stmt.ctor_progress_guard && stmt.children.size() == 2
        && stmt.children[1]->kind == IrKind::Block && reads_variable(*stmt.children[0])) {
        add_cleanup(*stmt.children[1], target, stmt.children[0].get(), out);
        return;
    }
    Cleanup c;
    c.stmt = &stmt;
    c.only_if = only_if;
    c.target = target;
    if (stmt.ctor_progress_guard && stmt.ctor_progress_var) {
        c.progress = stmt.ctor_progress_var;
        c.index = stmt.ctor_progress_index;
    }
    out.push_back(c);
}

}  // namespace

void FunctionBuilder::open_scope(const IrNode* block, const std::vector<const IrNode*>& cleanup, bool unwind_only) {
    Scope s;
    s.block = block;
    s.depth = conditional_;
    s.unwind_only = unwind_only;
    std::vector<Cleanup> all;
    for (const IrNode* c : cleanup)
        if (c) add_cleanup(*c, ir::cleanup_target(c), nullptr, all);
    for (Cleanup& c : all) {
        if (mb_.does_nothing(*c.stmt)) continue;
        // A parameter exists throughout, and so does what a landing pad of
        // the lowering destroys without asking, or an object in static storage:
        // a temporary of the array of a list, which another function made.
        if (!c.progress && (unwind_only || !c.target || c.target->is_static || params_.count(c.target) != 0))
            c.state = Cleanup::State::Yes;
        c.built = own_flag();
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
            if (c.target == v && !c.progress && (!s.unwind_only || c.shared)) set_built(s, c);
}

void FunctionBuilder::completed(const IrNode& n) {
    if (!n.ctor_progress_var || n.ctor_progress_guard) return;
    const int whole = n.ctor_progress_whole;
    for (Scope& s : scopes_)
        for (Cleanup& c : s.items) {
            if (c.progress != n.ctor_progress_var) continue;
            if (whole ? c.index >= whole : c.index == n.ctor_progress_index) { set_built(s, c); continue; }
            if (!whole) continue;
            emit(Op::Const, Ty::I8, c.built);
            c.state = conditional_ > s.depth ? Cleanup::State::Maybe : Cleanup::State::No;
        }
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

// (An object whose destructor exits by an exception is gone too, and a
// loop's next turn starts over.)
void FunctionBuilder::run_cleanup(const Cleanup& c) {
    if (c.built != kNoReg) emit(Op::Const, Ty::I8, c.built);
    if (c.only_if) {
        const BlockId yes = block(), rest = block();
        branch(truth(value(*c.only_if)), yes, rest);
        at(yes);
        stmt(*c.stmt);
        jump(rest);
        at(rest);
        return;
    }
    if (!c.run) { stmt(*c.stmt); return; }
    try { c.run(); } catch (const NeverReached&) {}
}

void FunctionBuilder::run_if_built(const Cleanup& c, BlockId rest) {
    const BlockId yes = block();
    branch(c.built, yes, rest);
    at(yes);
    run_cleanup(c);
    jump(rest);
}

// The scope is open while its cleanup runs: an exception out of a
// destructor destroys the rest of it ([except.ctor]/2).
void FunctionBuilder::close_scope() {
    const std::size_t d = scopes_.size() - 1;
    const std::size_t n = scopes_[d].items.size();
    using State = Cleanup::State;
    if (!scopes_[d].unwind_only) {
        for (std::size_t i = 0; i < n; ++i) {
            const Cleanup c = scopes_[d].items[i];
            scopes_[d].items[i].state = State::No;
            if (c.state == State::Yes) run_cleanup(c);
            if (c.state != State::Maybe) continue;
            const BlockId rest = block();
            run_if_built(c, rest);
            at(rest);
        }
    }
    const BlockId here = cur_;
    if (!scopes_[d].exits[0].to.empty()) {
        for (Cleanup& c : scopes_[d].items) c.state = c.tested[0] ? State::Maybe : State::Yes;
        const bool outer = std::exchange(leaving_, true);
        const Scope::Exits out = scopes_[d].exits[0];
        for (std::size_t i = 0; i < n; ++i) {
            const Cleanup c = scopes_[d].items[i];
            scopes_[d].items[i].state = State::No;
            at(out.chain[i]);
            if (c.tested[0]) { run_if_built(c, out.chain[i + 1]); continue; }
            run_cleanup(c);
            jump(out.chain[i + 1]);
        }
        leaving_ = outer;
        choose_exit(out);
    }
    const Scope s = std::move(scopes_.back());
    scopes_.pop_back();
    if (const Scope::Exits& out = s.exits[1]; !out.to.empty()) {
        contained([&] {
            for (std::size_t i = 0; i < n; ++i) {
                at(out.chain[i]);
                if (s.items[i].tested[1]) { run_if_built(s.items[i], out.chain[i + 1]); continue; }
                run_cleanup(s.items[i]);
                jump(out.chain[i + 1]);
            }
        });
        choose_exit(out);
    }
    at(here);
}

// The end of a chain: on to where `selector` says.
void FunctionBuilder::choose_exit(const Scope::Exits& out) {
    at(out.chain.back());
    for (std::size_t k = 0; k + 1 < out.to.size(); ++k) {
        const BlockId next = block();
        branch(compare(Op::Eq, out.selector, constant(Ty::I32, static_cast<std::int64_t>(k))), out.to[k], next);
        at(next);
    }
    jump(out.to.back());
}

BlockId FunctionBuilder::leave(std::size_t keep, BlockId to, bool unwinding) {
    for (std::size_t d = keep; d < scopes_.size(); ++d) {
        Scope& s = scopes_[d];
        if (s.unwind_only && !unwinding) continue;
        std::size_t first = 0;
        while (first < s.items.size() && s.items[first].state == Cleanup::State::No) ++first;
        if (first == s.items.size()) continue;
        for (std::size_t i = first; i < s.items.size(); ++i)
            if (s.items[i].state != Cleanup::State::Yes || (unwinding && s.items[i].shared)) {
                if (s.items[i].built == kNoReg) unsupported(nullptr, "internal: a cleanup that may not be due");
                s.items[i].tested[unwinding] = true;
            }
        Scope::Exits& out = s.exits[unwinding];
        if (out.chain.empty()) {
            for (std::size_t i = 0; i <= s.items.size(); ++i) out.chain.push_back(block());
            out.selector = reg(Ty::I32);
            bookkeeping_.insert(out.selector);
            entry_zeros_.push_back(out.selector);
        }
        const std::size_t k = static_cast<std::size_t>(std::find(out.to.begin(), out.to.end(), to) - out.to.begin());
        if (k == out.to.size()) out.to.push_back(to);
        const auto [it, fresh] = out.entries.emplace(std::make_pair(k, first), kNoBlock);
        if (fresh) {
            it->second = block();
            const BlockId here = cur_;
            at(it->second);
            emit(Op::Const, Ty::I32, out.selector).imm = Wide::from_u64(k);
            jump(out.chain[first]);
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
    for (std::size_t d = 0; d < keep; ++d)
        for (const Cleanup& c : scopes_[d].items)
            if (c.state != Cleanup::State::Yes) unbuilt_at_[label].insert(c.built);
    std::vector<std::size_t> later;
    if (keep > 0) {
        const std::uint32_t from = order.labels.at(label);
        const std::vector<Cleanup>& items = scopes_[keep - 1].items;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto d = order.decls.find(items[i].target);
            if (items[i].state != Cleanup::State::No && d != order.decls.end() && d->second > from) later.push_back(i);
        }
    }
    if (later.empty()) { jump(leave(keep, it->second)); return; }
    const BlockId home = block();
    jump(leave(keep, home));
    // `home` is in the scope `keep - 1`, with the inner ones ended.
    std::vector<Scope> inner(std::make_move_iterator(scopes_.begin() + static_cast<std::ptrdiff_t>(keep)),
                             std::make_move_iterator(scopes_.end()));
    scopes_.resize(keep);
    const auto outside = std::find_if(unwinds_.begin() + 1, unwinds_.end(), [&](const Unwind& u) { return u.scopes >= keep; });
    const std::vector<Unwind> inside(outside, unwinds_.end());
    unwinds_.erase(outside, unwinds_.end());
    const std::vector<Cleanup> now = scopes_[keep - 1].items;
    at(home);
    for (const std::size_t i : later) {
        scopes_[keep - 1].items[i].state = Cleanup::State::No;
        const BlockId rest = block();
        run_if_built(now[i], rest);
        at(rest);
    }
    for (const std::size_t i : later) scopes_[keep - 1].items[i].state = now[i].state;
    for (Scope& s : inner) scopes_.push_back(std::move(s));
    unwinds_.insert(unwinds_.end(), inside.begin(), inside.end());
    jump(it->second);
}

void FunctionBuilder::full_expression(const IrNode* cleanup, const std::function<void()>& body) {
    if (!cleanup) { body(); return; }
    std::vector<const IrNode*> all;
    if (cleanup->kind == IrKind::Block) for (const auto& c : cleanup->children) all.push_back(c.get());
    else all.push_back(cleanup);
    open_scope(nullptr, all);
    try { body(); } catch (const NeverReached&) { close_scope(); throw; }
    close_scope();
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
