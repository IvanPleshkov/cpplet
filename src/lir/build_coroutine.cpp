#include "lir/builder_internal.h"

#include "ir/coroutine_frame_layout.h"

#include <utility>

// Coroutines (docs/design/codegen.md §6.2). The front end has made a class of
// the frame and a function of the body, entered anew at every resumption
// (semantics/lower_coroutines.cpp). A frame starts with the address of its
// class's two operations, "resume" and "destroy": the function around the body
// that takes an exception out of it to `promise.unhandled_exception()`.
// A handle is resumed by the program's one `coro_resume`, which goes on with
// the coroutine control is transferred to, so transfers nest no calls.
namespace lir {

namespace {

std::int64_t field_at(const ::target::Target& tg, const ir::Class* c, std::size_t i) {
    return ir::field_byte_offset(tg, c, i);
}

}  // namespace

std::uint32_t ModuleBuilder::coroutine_operations(const ir::Class* c, const IrNode* at) {
    if (const auto it = coroutines_.find(c); it != coroutines_.end()) return it->second;
    if (!c->coro_resume) unsupported(at, "a coroutine without a body");
    const std::uint64_t ptr = byte_size(*out, Ty::Ptr);
    const std::string name = leaf(c->coro_resume->name);
    const std::uint32_t id = reserve_data("coroutine_" + name, 2 * ptr);
    coroutines_.emplace(c, id);
    Data d;
    for (const bool destroys : {false, true}) {
        Function shell;
        shell.name = (destroys ? "destroy_" : "enter_") + name;
        shell.params.push_back(0);
        shell.regs.push_back(Ty::Ptr);
        const std::uint32_t f = add_function(std::move(shell), [c, destroys](FunctionBuilder& b) {
            return b.coroutine_operation(c, destroys);
        });
        out->functions[f].address_taken = true;
        address(d, destroys ? ptr : 0, true, f);
    }
    fill_data(id, std::move(d));
    return id;
}

std::uint32_t ModuleBuilder::coroutine_function(bool destroys) {
    std::uint32_t& id = coroutine_functions_[destroys];
    if (id == kNoReg) {
        Function shell;
        shell.name = destroys ? "coro_destroy" : "coro_resume";
        shell.params.push_back(0);
        shell.regs.push_back(Ty::Ptr);
        id = add_function(std::move(shell), [destroys](FunctionBuilder& b) { return b.coroutine_handle_function(destroys); });
    }
    return id;
}

// resume(h): while (h) { if (h has operations and is not done) resume it;
//                        h = what it transferred to; }
// destroy(h): the same for what the destruction transferred to.
Function FunctionBuilder::coroutine_handle_function(bool destroys) {
    const Reg handle = f_.params[0];
    const std::int64_t ptr = static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr));
    at(block());
    const BlockId loop = block(), some = block(), run = block(), next = block(), done = block();
    jump(loop);
    at(loop);
    const Reg ops = load_at(Ty::Ptr, handle, 0);
    branch(compare(Op::Ne, ops, constant(Ty::Ptr, 0)), some, next);
    at(some);
    if (destroys) jump(run);
    else branch(compare(Op::Ne, load_at(Ty::I32, handle, ptr), constant(Ty::I32, -1)), run, next);
    at(run);
    const Reg f = load_at(Ty::Ptr, ops, destroys ? ptr : 0);
    emit(Op::CallPtr, Ty::None, kNoReg).args = {f, handle};
    jump(next);
    at(next);
    const Reg to = reg(Ty::Ptr);
    emit(Op::CallRt, Ty::Ptr, to).text = "cpl_coro_next";
    const BlockId more = block();
    branch(compare(Op::Ne, to, constant(Ty::Ptr, 0)), more, done);
    at(more);
    if (destroys) {
        Inst& i = emit(Op::Call, Ty::None, kNoReg);
        i.id = mb_.coroutine_function(false);
        i.args = {to};
        jump(done);
    } else {
        emit(Op::Copy, Ty::Ptr, handle, to);
        jump(loop);
    }
    at(done);
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

// [dcl.fct.def.coroutine]/5: `try { body } catch (...) {
// promise.unhandled_exception(); }`, then the final await.
Function FunctionBuilder::coroutine_operation(const ir::Class* c, bool destroys) {
    const Reg self = f_.params[0];
    at(block());
    const std::int64_t state_at = field_at(mb_.tg, c, coroutine_frame::kState);
    const auto set_state = [&](Reg v) { emit(Op::Store, Ty::I32, kNoReg, moved(self, state_at), v); };
    const auto enter = [&](long long state) { set_state(constant(Ty::I32, state)); };
    const ir::Function& body = *c->coro_resume;
    const auto run = [&] {
        std::vector<Reg> args;
        if (ir::takes_this(body)) args.push_back(load_at(Ty::Ptr, self, field_at(mb_.tg, c, coroutine_frame::kThis)));
        args.push_back(self);
        emit_call(body, std::move(args), nullptr);
    };
    if (destroys) {
        // Suspended at the point K > 0 of the body, or at another.
        const Reg s = load_at(Ty::I32, self, state_at);
        const BlockId in_body = block(), elsewhere = block(), go_on = block();
        branch(compare(Op::SLt, constant(Ty::I32, 0), s), in_body, elsewhere);
        at(in_body);
        set_state(op(Op::Sub, Ty::I32, constant(Ty::I32, coroutine_frame::kStateDestroyAt), s));
        jump(go_on);
        at(elsewhere);
        enter(coroutine_frame::kStateDestroy);
        jump(go_on);
        at(go_on);
    }
    const BlockId thrown = block(), done = block();
    unwinds_.push_back({scopes_.size(), thrown, Unwind::Handlers});
    run();   // (the frame may be gone when it returns)
    unwinds_.pop_back();
    jump(done);
    at(thrown);
    const Conditional conditional(conditional_);
    // Out of the promise or a parameter copy, the body having ended: not
    // the body's (/11).
    const BlockId ours = block(), theirs = block();
    branch(compare(Op::Eq, load_at(Ty::I32, self, state_at), constant(Ty::I32, coroutine_frame::kStateDestroyed)), theirs, ours);
    at(theirs);
    jump(unwind_target());
    at(ours);
    // It leaves the body's scopes first; another one there ends the program.
    enter(coroutine_frame::kStateUnwind);
    contained(run);
    enter(-1);
    call_runtime("cpl_catch_begin", {exception()});
    Scope s;
    s.depth = conditional_;
    Cleanup end;
    end.state = Cleanup::State::Yes;
    end.run = [this] { throwing_runtime("cpl_catch_end", Ty::None, {}); };
    s.items.push_back(std::move(end));
    scopes_.push_back(std::move(s));
    if (const ir::Function* f = c->coro_unhandled_exception) {
        const ir::Class* promise = class_of(c->fields[coroutine_frame::kPromise].type);
        const Reg p = moved(self, field_at(mb_.tg, c, coroutine_frame::kPromise));
        emit_call(*f, {f->owning_class ? to_base(p, promise, f->owning_class, nullptr) : p}, nullptr);
    }
    close_scope();
    enter(coroutine_frame::kStateFinal);
    run();
    jump(done);
    at(done);
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

Val FunctionBuilder::coroutine_intrinsic(const ir::Function& f, const std::vector<Reg>& args, const IrNode& n) {
    const auto call = [&](std::uint32_t id) {
        Inst& i = emit(Op::Call, Ty::None, kNoReg);
        i.id = id;
        i.args = args;
        return Val{};
    };
    switch (f.intrinsic) {
        case ir::Intrinsic::CoroInit: {
            TypePtr t = n.children.empty() || !n.children[0] ? nullptr : strip_ref(n.children[0]->type);
            const ir::Class* c = class_of(t && t->kind == TypeKind::Pointer ? t->pointee : nullptr);
            if (!c) unsupported(&n, "a coroutine frame of no class");
            emit(Op::Store, Ty::Ptr, kNoReg, moved(args[0], field_at(mb_.tg, c, coroutine_frame::kOps)),
                 data_address(mb_.coroutine_operations(c, &n)));
            return {};
        }
        case ir::Intrinsic::CoroResume: return call(mb_.coroutine_function(false));
        case ir::Intrinsic::CoroDestroy: return call(mb_.coroutine_function(true));
        case ir::Intrinsic::CoroDone:
            return flag(compare(Op::Eq, load_at(Ty::I32, args[0], static_cast<std::int64_t>(byte_size(*mb_.out, Ty::Ptr))),
                                constant(Ty::I32, -1)));
        default: break;   // CoroPromise, CoroFromPromise
    }
    const auto align = n.children.size() == 2 && n.children[1]
                           ? mb_.constant(*n.children[1], strip_ref(n.children[1]->type)) : std::nullopt;
    if (!align || align->lo == 0) unsupported(&n, "an alignment of the promise type that is no constant");
    const auto offset = static_cast<std::int64_t>(coroutine_frame::promise_offset(mb_.ti, align->lo));
    return {moved(args[0], f.intrinsic == ir::Intrinsic::CoroPromise ? offset : -offset), false};
}

}  // namespace lir
