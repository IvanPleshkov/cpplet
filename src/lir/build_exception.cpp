#include "lir/builder_internal.h"

#include "ir/exception_rules.h"
#include "ir/result_lend.h"

#include <algorithm>
#include <utility>

// Exceptions (docs/design/codegen.md §6.1). A call that lets one out leaves
// it pending; its edge leads to a landing pad, which takes the exception and
// ends the scopes up to the innermost handlers. A cleanup runs with no
// exception pending, so the calls in it are calls like any other. Which
// handler takes what is decided here, by ir/exception_rules.h: a handler's
// table lists the thrown types it catches (src/rt/runtime.cpp `ExcMatch`).
namespace lir {

using ir::HandlerValue;

namespace {

// `ExcMatch::how`.
constexpr std::int64_t kPointer = 1, kVirtualBase = 2, kNull = 4;

const ir::Class* behind(TypePtr t) {
    if (t && t->exc_cv_of) t = t->exc_cv_of;
    return class_of(t && t->kind == TypeKind::Pointer && !t->member_of ? t->pointee : t);
}

bool guarded_inside(const IrNode& n) {
    for (const auto& c : n.children)
        if (c && (c->ctor_progress_guard || guarded_inside(*c))) return true;
    return false;
}

// The statements of a landing pad, blocks of them opened.
void statements(const IrNode& n, std::vector<const IrNode*>& out) {
    if (n.kind == IrKind::Block && n.cleanup.empty() && !n.ctor_progress_guard) {
        for (const auto& c : n.children) if (c) statements(*c, out);
        return;
    }
    if (guarded_inside(n)) unsupported(&n, "this cleanup of a partly built object");
    out.push_back(&n);
}

}  // namespace

// ---- types and handlers -----------------------------------------------------

std::uint32_t ModuleBuilder::thrown_type(TypePtr t) {
    for (const auto& [type, id] : thrown_) if (type == t) return id;
    const std::string name = ir::type_name(t);
    const std::uint64_t ptr = byte_size(*out, Ty::Ptr);
    const std::uint32_t id = reserve_data("thrown_" + leaf(name), 2 * ptr);
    thrown_.emplace_back(t, id);
    Data d;
    std::string spelled = name;
    spelled.push_back('\0');
    address(d, 0, false, text(spelled));
    if (const ir::Function* f = destructor(class_of(t)); f && !does_nothing(*f)) {
        const ir::Class* c = class_of(t);
        auto it = destroyers_.find(c);
        if (it == destroyers_.end()) {
            Function shell;
            shell.name = "destroy_" + leaf(name);
            shell.params.push_back(0);
            shell.regs.push_back(Ty::Ptr);
            it = destroyers_.emplace(c, add_function(std::move(shell), [t](FunctionBuilder& b) { return b.destroyer(t); })).first;
            out->functions[it->second].address_taken = true;
        }
        address(d, ptr, true, it->second);
    }
    fill_data(id, std::move(d));
    return id;
}

std::uint32_t ModuleBuilder::handler_table(const IrNode& handler) {
    const auto [it, fresh] = handlers_.emplace(&handler, 0u);
    if (fresh) it->second = reserve_data("catch", 0);
    return it->second;
}

void ModuleBuilder::fill_handlers() {
    const std::uint64_t ptr = byte_size(*out, Ty::Ptr);
    for (const auto& [handler, id] : handlers_) {
        Data d;
        std::uint64_t to = 0;
        for (const auto& [t, type] : thrown_) {
            if (!ir::handler_catches(t, *handler)) continue;
            const HandlerValue v = ir::handler_value(t, *handler);
            address(d, to, false, type);
            word(d, to + ptr, (v.kind == HandlerValue::Null ? kNull : v.kind == HandlerValue::Pointer ? kPointer : 0)
                                  | (v.path.vbase ? kVirtualBase : 0));
            word(d, to + 2 * ptr, v.path.vbase ? vbase_position(behind(t), v.path.vbase, handler) : 0);
            word(d, to + 3 * ptr, v.path.found ? v.path.rest : 0);
            to += 4 * ptr;
        }
        out->data[id].size = to + ptr;   // and a null type
        fill_data(id, std::move(d));
    }
}

Function FunctionBuilder::destroyer(TypePtr t) {
    at(block());
    Place p;
    p.addr = f_.params[0];
    p.type = t;
    destroy(p, nullptr);
    emit(Op::Ret, Ty::None, kNoReg);
    return finish();
}

// ---- where an exception goes ------------------------------------------------

Reg FunctionBuilder::exception() {
    if (exc_ == kNoReg) exc_ = reg(Ty::Ptr);
    return exc_;
}

BlockId FunctionBuilder::unwind_target() {
    Unwind& u = unwinds_.back();
    u.used = true;
    if (u.dispatch == kNoBlock) {
        const BlockId to = block(), here = cur_;
        u.dispatch = to;
        const ir::Function* const f = u.noexcept_function;
        const bool leaves = u.kind == Unwind::Leave;
        at(to);
        if (leaves) {
            emit(Op::Resume, Ty::None, kNoReg, exception());
        } else {
            Reg name = kNoReg;
            if (f) {
                std::string text(f->name);
                text.push_back('\0');
                name = data_address(mb_.text(text));
            } else {
                name = constant(Ty::Ptr, 0);
            }
            call_runtime("cpl_exc_terminate", {exception(), name});
            emit(Op::Unreachable, Ty::None, kNoReg);
        }
        at(here);
    }
    const Unwind& now = unwinds_.back();
    return now.kind == Unwind::EndAtOnce ? now.dispatch : leave(now.scopes, now.dispatch, true);
}

BlockId FunctionBuilder::landing() {
    const BlockId to = unwind_target(), here = cur_;
    const bool with_result = leaving_ && result_built_ != kNoReg && unwinds_.back().kind != Unwind::EndAtOnce;
    if (!with_result && unwinds_.back().kind == Unwind::Leave && to == unwinds_.back().dispatch) {
        // Nothing to end: it stays pending.
        if (resume_ == kNoBlock) {
            resume_ = block();
            at(resume_);
            emit(Op::Resume, Ty::None, kNoReg);
            at(here);
        }
        return resume_;
    }
    const auto [it, fresh] = landings_.emplace(std::make_tuple(to, exception(), with_result), kNoBlock);
    if (!fresh) return it->second;
    const BlockId pad = it->second = block();
    at(pad);
    emit(Op::ExcTake, Ty::Ptr, exception());
    if (with_result) result_exists();
    jump(to);
    at(here);
    return pad;
}

void FunctionBuilder::unwind(Reg thrown) {
    emit(Op::Copy, Ty::Ptr, exception(), thrown);
    const BlockId to = unwind_target();
    jump(to);
    at(block());
    throw NeverReached{};
}

void FunctionBuilder::contained(const std::function<void()>& body) {
    const Reg outer = std::exchange(exc_, kNoReg);
    unwinds_.push_back({scopes_.size(), kNoBlock, Unwind::EndAtOnce});
    try { body(); } catch (const NeverReached&) {}
    unwinds_.pop_back();
    exc_ = outer;
}

void FunctionBuilder::guarded(std::function<void()> undo, const std::function<void()>& body) {
    std::vector<std::function<void()>> all;
    all.push_back(std::move(undo));
    guarded_parts(std::move(all), [&](const Done& done) {
        done(0);
        body();
    });
}

void FunctionBuilder::guarded_parts(std::vector<std::function<void()>> undo,
                                    const std::function<void(const Done&)>& body) {
    std::vector<Cleanup> steps(undo.size());
    for (std::size_t k = 0; k < undo.size(); ++k) steps[k].run = std::move(undo[k]);
    guarded_steps(std::move(steps), body);
}

void FunctionBuilder::guarded_steps(std::vector<Cleanup> steps, const std::function<void(const Done&)>& body) {
    Scope s;
    s.depth = conditional_;
    s.unwind_only = true;
    s.items.assign(std::make_move_iterator(steps.rbegin()), std::make_move_iterator(steps.rend()));
    for (const Cleanup& c : s.items)
        if (c.shared)
            for (Scope& outer : scopes_)
                for (Cleanup& other : outer.items)
                    if (other.built == c.built) other.shared = true;
    std::vector<std::size_t> parts;
    for (std::size_t i = s.items.size(); i-- > 0;)
        if (s.items[i].run) parts.push_back(i);
    const std::size_t at_depth = scopes_.size();
    scopes_.push_back(std::move(s));
    try {
        body([&](std::size_t k) { scopes_[at_depth].items[parts[k]].state = Cleanup::State::Yes; });
    } catch (const NeverReached&) {
        close_scope();
        throw;
    }
    close_scope();
}

// [except.ctor]/3: when the initialisation of an object is left by an
// exception, its parts and the temporaries of their initialisers end in the
// reverse of the order in which they were made. The temporaries stand in the
// scope of the full-expression; this is the same cleanup once more, to stand
// between the parts.
std::vector<Cleanup> FunctionBuilder::temporaries_of(const IrNode& init) {
    std::vector<Cleanup> out;
    const auto theirs = [](const Scope& s, const Cleanup& c) {
        if (!c.target || c.run || c.built == kNoReg || (s.unwind_only && c.shared)) return false;
        // (the array of a static list ends here only by an exception)
        return c.progress || !(s.unwind_only || c.target->is_static || c.target->is_thread_local);
    };
    const auto any = [&](const Scope& s) {
        return std::any_of(s.items.begin(), s.items.end(), [&](const Cleanup& c) { return theirs(s, c); });
    };
    if (std::none_of(scopes_.begin(), scopes_.end(), any)) return out;
    const auto made = ir::objects_made_in(init);
    if (made.empty()) return out;
    for (std::size_t d = scopes_.size(); d-- > 0;)
        for (const Cleanup& c : scopes_[d].items) {
            if (!theirs(scopes_[d], c) || !made.count(c.target)) continue;
            Cleanup copy = c;
            copy.state = Cleanup::State::No;
            copy.tested[0] = copy.tested[1] = false;
            copy.shared = true;
            out.push_back(std::move(copy));
        }
    const auto rank = [&](const Cleanup& c) {
        const ir::MadeAt& at = made.at(c.target);
        return c.progress && ir::marks_whole_array(*c.progress, c.index) ? at.whole : at.begun;
    };
    std::stable_sort(out.begin(), out.end(), [&](const Cleanup& a, const Cleanup& b) {
        return rank(a) < rank(b);
    });
    std::reverse(out.begin(), out.end());
    return out;
}

// A temporary whose lifetime a reference extends stands in the scope of the
// declaration, behind all those of the full-expression that made it.
bool FunctionBuilder::in_two_scopes(const std::vector<Cleanup>& temporaries) const {
    if (temporaries.size() < 2) return false;
    for (const Scope& s : scopes_) {
        const auto here = std::count_if(temporaries.begin(), temporaries.end(), [&](const Cleanup& t) {
            return std::any_of(s.items.begin(), s.items.end(), [&](const Cleanup& c) {
                return c.built == t.built && !(s.unwind_only && c.shared);
            });
        });
        if (here) return static_cast<std::size_t>(here) != temporaries.size();
    }
    return false;
}

bool FunctionBuilder::needs_destruction(TypePtr t) {
    const ir::Function* f = mb_.destructor(class_of(element_of(t)));
    return f && !mb_.does_nothing(*f);
}

Reg FunctionBuilder::throwing_runtime(const char* name, Ty result, std::vector<Reg> args) {
    const BlockId out = landing();
    const Reg r = result == Ty::None ? kNoReg : reg(result);
    Inst& i = emit(Op::CallRt, result, r);
    i.text = name;
    i.args = std::move(args);
    i.to = out;
    return r;
}

// ---- throw ------------------------------------------------------------------

// The storage of an exception object of type `t`, caught as a `thrown`.
Reg FunctionBuilder::exception_storage(TypePtr t, TypePtr thrown, const IrNode* at) {
    const Ty pint = pointer_int(*mb_.out);
    const Reg size = constant(pint, static_cast<std::int64_t>(mb_.size_of(t, at)));
    const Reg align = constant(pint, static_cast<std::int64_t>(mb_.align_of(t)));
    const Reg type = data_address(mb_.thrown_type(thrown));
    const Reg r = reg(Ty::Ptr);
    Inst& i = emit(Op::CallRt, Ty::Ptr, r);
    i.text = "cpl_exc_allocate";
    i.args = {size, align, type};
    return r;
}

// [except.throw]/3: the exception object is initialised from the operand in
// storage of its own; the runtime keeps it from then on.
void FunctionBuilder::throw_(const IrNode& n) {
    if (n.children.empty() || !n.children[0]) {
        const Reg r = reg(Ty::Ptr);
        emit(Op::CallRt, Ty::Ptr, r).text = "cpl_exc_rethrow";
        unwind(r);
    }
    const IrNode& e = *n.children[0];
    if (n.int_value == 1) {   // built already, in the storage of a `New` of mode 7
        const Reg p = scalar(e).reg;
        call_runtime("cpl_exc_throw", {p});
        unwind(p);
    }
    Place p;
    p.type = strip_ref(e.type);
    if (e.kind == IrKind::Placeholder) never_reached(e);
    if (!p.type) unsupported(&n, "a `throw` of no type");
    // (what its operand's type cannot say: a null pointer constant's, and
    // the const of what a pointer points to)
    const TypePtr thrown = n.type && (n.type->is_nullptr_t || n.type->exc_cv_of) ? n.type : p.type;
    p.addr = exception_storage(p.type, thrown, &n);
    guarded([&] { call_runtime("cpl_exc_free", {p.addr}); }, [&] { initialise(p, e); });
    call_runtime("cpl_exc_throw", {p.addr});
    unwind(p.addr);
}

// ---- try --------------------------------------------------------------------

void FunctionBuilder::try_(const IrNode& n) {
    const IrNode* body = n.children.empty() ? nullptr : n.children[0].get();
    if (n.children.size() == 2 && n.children[1] && n.children[1]->int_value == ir::kUnwindCleanupCatch) {
        // No handler: what an exception destroys on its way.
        std::vector<const IrNode*> cleanup;
        for (const auto& c : n.children[1]->children) if (c) statements(*c, cleanup);
        open_scope(body, cleanup, true);
        if (body) stmt(*body);
        close_scope();
        return;
    }
    const BlockId dispatch = block(), done = block();
    unwinds_.push_back({scopes_.size(), dispatch, Unwind::Handlers});
    const Conditional c(conditional_);
    if (body) stmt(*body);
    const bool used = unwinds_.back().used;
    unwinds_.pop_back();
    jump(done);
    if (!used) { at(done); return; }
    at(dispatch);
    bool open = true;   // some exception gets past the handlers so far
    for (std::size_t i = 1; open && i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        const IrNode& h = *n.children[i];
        if (h.int_value == ir::kUnwindCleanupCatch) unsupported(&h, "a cleanup among handlers");
        if (!h.type) {
            handler(h, kNoReg, done);
            open = false;
            break;
        }
        // Where the runtime puts the handler's value when it is not the
        // exception object or a part of it: a converted pointer.
        Reg value = kNoReg;
        if (h.type->kind == TypeKind::Pointer || h.type->member_of) {
            const Place t = temporary(h.type->exc_cv_of ? h.type->exc_cv_of : h.type, &h);
            null_pointer(t, &h);
            value = t.addr;
        } else {
            value = constant(Ty::Ptr, 0);
        }
        const Reg table = data_address(mb_.handler_table(h));
        const Reg found = reg(Ty::Ptr);
        Inst& m = emit(Op::CallRt, Ty::Ptr, found);
        m.text = "cpl_exc_match";
        m.args = {exception(), table, value};
        const BlockId yes = block(), no = block();
        branch(compare(Op::Ne, found, constant(Ty::Ptr, 0)), yes, no);
        at(yes);
        handler(h, found, done);
        at(no);
    }
    if (open) jump(unwind_target());
    at(done);
}

// The null value of a pointer or a pointer to member.
void FunctionBuilder::null_pointer(const Place& p, const IrNode* n) {
    if (is_member_function_pointer(p.type)) {
        zero(p, n);
        return;
    }
    store(p, constant_value(p.type, Wide::from_i64(is_data_member_pointer(p.type) ? -1 : 0)), n);
}

// Handler `h` takes the exception; `found`: what its variable is.
void FunctionBuilder::handler(const IrNode& h, Reg found, BlockId done) {
    Scope s;
    s.block = &h;
    s.depth = conditional_;
    const Reg caught = exception();
    if (const ir::Variable* v = found == kNoReg ? nullptr : h.var_ref; v && v->type) {
        const Place p = variable(*v, &h);
        if (v->type->kind == TypeKind::Reference) {
            emit(Op::Copy, Ty::Ptr, p.addr, found);
        } else {
            Place from;
            from.addr = found;
            from.type = p.type;
            if (const ir::Function* copy = ir::handler_copy_constructor(h))
                contained([&] {   // [except.terminate]/1
                    set_storage(p, ir::NsdmiMode::CtorOwned, false, &h);
                    emit_call(*copy, {address_of(p), found}, &h);
                });
            else if (is_object(p.type)) copy_object(p, from, &h);
            else store(p, load(from, &h), &h);
            // [except.handle]/15: it dies before the exception object.
            if (needs_destruction(p.type)) {
                Cleanup c;
                c.state = Cleanup::State::Yes;
                c.run = [this, v, &h] { destroy(variable(*v, &h), &h); };
                s.items.push_back(std::move(c));
            }
        }
    }
    call_runtime("cpl_catch_begin", {caught});
    Cleanup c;
    c.state = Cleanup::State::Yes;
    c.run = [this] { throwing_runtime("cpl_catch_end", Ty::None, {}); };
    s.items.push_back(std::move(c));
    scopes_.push_back(std::move(s));
    for (const auto& b : h.children) if (b) stmt(*b);
    close_scope();
    jump(done);
}

}  // namespace lir
