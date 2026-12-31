#include "lir/builder_internal.h"

#include "ir/result_lend.h"

#include <algorithm>
#include <stdexcept>

// Statements and declarations.
namespace lir {

using ir::UnOp;

void FunctionBuilder::statement_or_value(const IrNode* n) {
    if (!n) return;
    switch (n->kind) {
        case IrKind::Block: case IrKind::ExprStmt: case IrKind::VarDecl: case IrKind::If:
        case IrKind::While: case IrKind::DoWhile: case IrKind::For: case IrKind::Label: stmt(*n); break;
        default: discard(*n);
    }
}

// std/contracts: `(int kind, int semantic, int detection, const char*
// comment, const char* file, int line)`.
void FunctionBuilder::call_contract_handler(const IrNode& n, const ir::Function& h, bool predicate_threw) {
    if (const std::string why = ir::contract_handler_refusal(mb_.tg, h); !why.empty()) {
        trap(why);
        return;
    }
    const auto number = [&](std::size_t i, std::int64_t v) {
        const Ty t = mb_.scalar(h.params[i]->type);
        if (!is_int(t)) unsupported(&n, "a contract-violation handler with this parameter");
        return constant(t, v);
    };
    const auto text = [&](std::string s) {
        s.push_back('\0');
        const Reg p = reg(Ty::Ptr);
        emit(Op::DataAddr, Ty::Ptr, p).id = mb_.text(s);
        return p;
    };
    const int semantic = mb_.ir.contracts_semantic;
    std::vector<Reg> args;
    args.push_back(number(0, n.int_value + 1));
    args.push_back(number(1, ir::contract_semantic_tag(semantic)));
    args.push_back(number(2, predicate_threw ? 2 : 1));   // `evaluation_exception`, `predicate_false`
    args.push_back(text(std::string(n.text)));
    args.push_back(text(mb_.ir.source_file_path));
    args.push_back(number(5, n.start_loc.line));
    if (h.return_type && h.return_type->kind != TypeKind::Void)
        unsupported(&n, "a contract-violation handler that returns a value");
    const std::uint32_t id = mb_.function(h, &n);
    contained([&] {
        Inst& c = emit(Op::Call, Ty::None, kNoReg);
        c.id = id;
        c.args = std::move(args);
    });
    if (semantic == 1) return;
    // `enforce`: a handler that returns does not save the program.
    trap(ir::contract_violation_text(n, &mb_.ir));
}

void FunctionBuilder::contract_violated(const IrNode& n, bool predicate_threw) {
    const int semantic = mb_.ir.contracts_semantic;
    if (const ir::Function* h = mb_.ir.contract_violation_handler; h && h->body && semantic != 3) {
        call_contract_handler(n, *h, predicate_threw);
        return;
    }
    const std::string text = ir::contract_violation_text(n, &mb_.ir);
    if (semantic != 1) { trap(text); return; }
    // `observe`: report and go on.
    const std::string line = "cpplet: " + text + "\n";
    const Reg p = data_address(mb_.text(line));
    call_runtime("cpl_write_stderr", {p, constant(Ty::I64, static_cast<std::int64_t>(line.size()))});
}

// [basic.contract.eval]: a predicate that throws is a violation too, and the
// exception is handled by the check.
void FunctionBuilder::contract_check(const IrNode& n) {
    if (mb_.ir.contracts_semantic == 0 || n.children.empty() || !n.children[0]) return;
    const BlockId dispatch = block(), bad = block(), rest = block();
    unwinds_.push_back({scopes_.size(), dispatch, Unwind::Handlers});
    const Reg ok = condition(*n.children[0]);
    const bool threw = unwinds_.back().used;
    unwinds_.pop_back();
    branch(ok, rest, bad);
    const Conditional c(conditional_);
    at(bad);
    contract_violated(n, false);
    jump(rest);
    if (threw) {
        at(dispatch);
        call_runtime("cpl_catch_begin", {exception()});
        contract_violated(n, true);
        throwing_runtime("cpl_catch_end", Ty::None, {});
        jump(rest);
    }
    at(rest);
}

void FunctionBuilder::stmt(const IrNode& n) {
    try { stmt_body(n); } catch (const NeverReached&) {}
}

void FunctionBuilder::stmt_body(const IrNode& n) {
    const auto child = [&](std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; };
    if (n.requires_constant_init && n.kind != IrKind::VarDecl) unsupported(&n, "a block-scope `constinit` class object");
    switch (n.kind) {
        case IrKind::Block:
            if (!n.cleanup.empty()) {
                std::vector<const IrNode*> cleanup;
                for (const auto& c : n.cleanup) cleanup.push_back(c.get());
                open_scope(&n, cleanup);
            }
            for (const auto& c : n.children) if (c) stmt(*c);
            if (!n.cleanup.empty()) close_scope();
            break;
        case IrKind::ExprStmt:
            if (child(0)) discard(*child(0));
            completed(n);
            break;
        case IrKind::Return: {
            const IrNode* e = child(0);
            Reg r = kNoReg;
            if (e && result_.type) return_value(n, *e);
            else if (e && f_.result != Ty::None) r = argument(*e, returns_);
            else if (e) discard(*e);
            else if (f_.result != Ty::None) unsupported(&n, "a return without a value");
            // With objects to destroy: through one block for the function.
            const bool plain = std::all_of(scopes_.begin(), scopes_.end(), [](const Scope& s) {
                return s.unwind_only || std::all_of(s.items.begin(), s.items.end(),
                                   [](const Cleanup& c) { return c.state == Cleanup::State::No; });
            });
            if (plain) {
                emit(Op::Ret, f_.result, kNoReg, r);
            } else {
                if (e && result_.type && needs_destruction(result_.type)) {
                    if (result_built_ == kNoReg) result_built_ = own_flag();
                    emit(Op::Const, Ty::I8, result_built_).imm = Wide::from_u64(1);
                }
                if (return_block_ == kNoBlock) {
                    return_block_ = block();
                    const BlockId here = cur_;
                    at(return_block_);
                    if (r != kNoReg) {
                        return_reg_ = reg(f_.result);
                        entry_zeros_.push_back(return_reg_);
                    }
                    emit(Op::Ret, f_.result, kNoReg, return_reg_);
                    at(here);
                }
                if (r != kNoReg) emit(Op::Copy, f_.result, return_reg_, r);
                jump(leave(0, return_block_));
            }
            at(block());
            break;
        }
        case IrKind::VarDecl: var_decl(n); break;
        case IrKind::If: {
            const BlockId yes = block(), no = block(), done = child(2) ? block() : no;
            if (!child(0)) unsupported(&n, "an `if` without a condition");
            branch(condition(*child(0)), yes, no);
            const Conditional c(conditional_);
            // An arm `if constexpr` discards ([stmt.if]/2) need not make sense.
            const auto arm = [&](std::size_t i) { if (child(i) && n.int_value != static_cast<std::int64_t>(i)) stmt(*child(i)); };
            at(yes);
            arm(1);
            jump(done);
            if (child(2)) {
                at(no);
                arm(2);
                jump(done);
            }
            at(done);
            break;
        }
        case IrKind::While: case IrKind::DoWhile: case IrKind::For: loop(n); break;
        case IrKind::Break: case IrKind::Continue:
            if (loops_.empty()) unsupported(&n, "a jump out of no loop");
            jump(leave(loops_.back().scopes, n.kind == IrKind::Break ? loops_.back().brk : loops_.back().cont));
            at(block());
            break;
        case IrKind::Goto:
            go(n.label_name);
            at(block());
            break;
        case IrKind::Label: {
            const auto [it, fresh] = labels_.emplace(n.label_name, kNoBlock);
            if (fresh) it->second = block();
            const BlockId b = it->second;
            jump(b);
            at(b);
            if (const auto jumps = unbuilt_at_.find(n.label_name); jumps != unbuilt_at_.end())
                for (Scope& s : scopes_)
                    for (Cleanup& c : s.items)
                        if (c.state == Cleanup::State::Yes && jumps->second.count(c.built) != 0)
                            c.state = Cleanup::State::Maybe;
            if (child(0)) stmt(*child(0));
            break;
        }
        case IrKind::Placeholder:
            trap(mb_.where(n));
            break;
        case IrKind::Throw: throw_(n);
        case IrKind::Try: try_(n); break;
        case IrKind::ContractCheck: contract_check(n); break;
        case IrKind::InitVPtrs:
            if (child(0) && n.class_ref) store_vptrs(scalar(*child(0)).reg, n.class_ref, &n);
            break;
        case IrKind::ZeroFill: break;   // see ModuleBuilder::wants_zero
        case IrKind::NsdmiInit: {
            const ir::Class* c = n.class_ref;
            if (!c || !n.var_ref || !(c->nsdmi_ctor_owned || n.bool_value) || n.field_index >= c->field_init_ir.size()
                || !c->field_init_ir[n.field_index])
                break;
            Place object;
            object.addr = load(variable(*n.var_ref, &n), &n).reg;
            object.type = n.var_ref->type->pointee;
            member_initialiser(object, c, n.field_index, &n);
            break;
        }
        default: discard(n);
    }
}

void FunctionBuilder::loop(const IrNode& n) {
    const auto child = [&](std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; };
    const bool is_for = n.kind == IrKind::For;
    if (is_for && child(0)) stmt(*child(0));
    expect_built_in(n);
    const IrNode* cond = child(is_for ? 1 : 0);
    const IrNode* body = child(is_for ? 3 : 1);
    const BlockId head = block(), inside = block(), done = block(), step = is_for ? block() : head;
    jump(n.kind == IrKind::DoWhile ? inside : head);
    at(head);
    if (cond) branch(condition(*cond), inside, done);
    else jump(inside);
    const Conditional c(conditional_);
    at(inside);
    loops_.push_back({done, step, scopes_.size()});
    if (body) stmt(*body);
    loops_.pop_back();
    jump(step);
    if (is_for) {
        at(step);
        statement_or_value(child(2));
        jump(head);
    }
    at(done);
}

void FunctionBuilder::var_decl(const IrNode& n) {
    if (!n.var_ref) unsupported(&n, "a declaration of no variable");
    const ir::Variable& v = *n.var_ref;
    const IrNode* init = n.children.empty() ? nullptr : n.children[0].get();
    if (!v.type) {   // no storage: a use of it is refused
        if (init) statement_or_value(init);
        return;
    }
    const bool ref = v.type->kind == TypeKind::Reference;
    const bool persistent = v.is_static || v.is_thread_local;

    // The address a reference holds is stored where the variable is.
    const auto bind = [&](const IrNode& e) {
        const Reg a = address(e);
        if (!persistent) {
            const Place p = variable(v, &n);
            emit(Op::Copy, Ty::Ptr, p.addr, a);
            return;
        }
        const Reg slot = reg(Ty::Ptr);
        emit(Op::DataAddr, Ty::Ptr, slot).id = mb_.static_local(v, &n);
        emit(Op::Store, Ty::Ptr, kNoReg, slot, a);
    };
    if (persistent) {
        // The initialiser may name the object it builds by a declaration of
        // its own (a constructor template's call): that is the storage alone.
        if (std::find(initialising_.begin(), initialising_.end(), &v) != initialising_.end()) return;
        // Such storage is zero; what has a constant initialiser starts with
        // it, anything else is initialised on the (thread's) first pass.
        const std::uint32_t id = mb_.static_local(v, &n);
        if (init && n.requires_constant_init) {
            std::string failure;
            if (mb_.required_constant(*init, v.type, id, failure)) return;
            if (!failure.empty()) { trap(failure); return; }
        }
        if (n.requires_constant_init && is_object(v.type)) unsupported(&n, "a block-scope `constinit` class object");
        const ir::NsdmiMode mode = ir::declared_storage_mode(n);
        const bool dynamic = init ? !mb_.constant_data(*init, v.type, id, v.is_constexpr) : mb_.has_defaults(v.type, mode);
        const bool ends = mb_.exit_function(&v) != kNoReg;
        if (!dynamic && !ends) return;
        if (!dynamic && mb_.exit_guard(&v)) { reached_statics_.push_back(&v); return; }
        // One thread initialises it; others wait ([stmt.dcl]/3).
        const Reg todo = reg(Ty::I8);
        {
            const Reg guard = data_address(mb_.static_guard(v));
            Inst& i = emit(Op::CallRt, Ty::I8, todo);
            i.text = "cpl_guard_acquire";
            i.args = {guard};
        }
        const auto guard_becomes = [&](int to) {
            const Reg guard = data_address(mb_.static_guard(v));
            call_runtime("cpl_guard_set", {guard, constant(Ty::I8, to)});
        };
        const BlockId first = block(), rest = block();
        branch(todo, first, rest);
        at(first);
        {
            const Conditional c(conditional_);
            // [stmt.dcl]/3: an exception leaves it uninitialised.
            guarded([&] { guard_becomes(0); }, [&] {
                initialising_.push_back(&v);
                try {
                    if (dynamic && ref) bind(*init);
                    else if (dynamic && init) initialise(variable(v, &n), *init, ir::construct_calls_ctor(*init) ? init->var_ref : nullptr);
                    else if (dynamic) defaults(variable(v, &n), mode, false, &n);
                } catch (const NeverReached&) {}
                initialising_.pop_back();
            });
            if (ends && mb_.exit_guard(&v)) reached_statics_.push_back(&v);
            else if (ends) at_exit(&v, v.is_thread_local);
            guard_becomes(1);
        }
        jump(rest);
        at(rest);
        return;
    }
    if (ref) {
        if (init) bind(*init);
        completed(n);
        return;
    }
    // [expr.const]/20 (#691) — the initialiser of a `constexpr` variable is
    // evaluated at compile time where it can be.
    if (v.is_constexpr && init && !is_object(v.type) && ir::const_evaluable_init(*init, false) && ir::init_has_call(*init))
        if (const std::optional<Wide> bits = mb_.constant(*init, v.type)) {
            const Place p = variable(v, &n);
            store(p, constant_value(v.type, *bits), &n);
            return;
        }
    const Place p = variable(v, &n);
    if (init) {
        initialise(p, *init, ir::construct_calls_ctor(*init) ? init->var_ref : nullptr);
    } else {
        const bool zeroed = !n.children.empty() || n.bool_value || zero_filled_.count(&v) != 0;
        set_storage(p, ir::declared_storage_mode(n), zeroed, &n);
    }
    built(&v);
    completed(n);
}

// Which variables need an address. `use` is how `n` is evaluated: for its
// value, as the object a load or a store names directly, or for its
// address. Mirrors what value() and place() do with each node.
void FunctionBuilder::find_addressed(const IrNode& n) { find_addressed(n, Use::Value); }
void FunctionBuilder::find_addressed(const IrNode& n, Use use) {
    const auto visit = [&](std::size_t i, Use u) {
        if (i < n.children.size() && n.children[i]) find_addressed(*n.children[i], u);
    };
    const auto rest = [&](std::size_t from) {
        for (std::size_t i = from; i < n.children.size(); ++i) visit(i, Use::Value);
    };
    for (const auto& c : n.cleanup) if (c) find_addressed(*c);
    const auto arguments = [&](const std::vector<std::unique_ptr<ir::Variable>>& params, std::size_t first, std::size_t param) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (i < first || !n.children[i]) { visit(i, Use::Value); continue; }
            const TypePtr t = param < params.size() ? params[param]->type : nullptr;
            ++param;
            visit(i, t && t->kind == TypeKind::Reference ? Use::Address : Use::Value);
        }
    };
    switch (n.kind) {
        case IrKind::ZeroFill: {
            const IrNode* o = n.children.empty() ? nullptr : n.children[0].get();
            while (o && (o->kind == IrKind::FieldAccess || o->kind == IrKind::Subscript) && !o->children.empty())
                o = o->children[0].get();
            if (o && o->kind == IrKind::VarRef) zero_filled_.insert(o->var_ref);
            break;
        }
        case IrKind::Construct:
            if (n.callee) {
                arguments(n.callee->params, 0, 1);
            } else if (n.class_ref) {
                const std::vector<int> slots = ir::result_lend::aggregate_child_slots(n);
                std::size_t k = 0;
                for (std::size_t i = 0; i < n.children.size(); ++i) {
                    if (!n.children[i]) continue;
                    const int f = k < slots.size() ? slots[k] : -1;
                    ++k;
                    const TypePtr t = f >= 0 && static_cast<std::size_t>(f) < n.class_ref->fields.size()
                                          ? n.class_ref->fields[static_cast<std::size_t>(f)].type : nullptr;
                    visit(i, t && t->kind == TypeKind::Reference ? Use::Address : Use::Value);
                }
            } else {
                rest(0);
            }
            break;
        case IrKind::New:
            if (n.callee && (n.int_value == 3 || n.int_value == 4)) arguments(n.callee->params, n.int_value == 4 ? 1 : 0, 1);
            else rest(0);
            break;
        case IrKind::VarRef:
            if (use == Use::Address && n.var_ref) addressed_.insert(n.var_ref);
            break;
        case IrKind::Materialize:
            if (use == Use::Address && n.var_ref) addressed_.insert(n.var_ref);
            rest(0);
            break;
        case IrKind::LValueToRValue: visit(0, Use::Direct); break;
        case IrKind::UnaryOp:
            if (n.un_op == UnOp::AddrOf)
                visit(0, use == Use::Direct && n.type && n.type->kind == TypeKind::Reference
                             ? Use::Direct : Use::Address);
            else if (n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec || n.un_op == UnOp::PostInc
                     || n.un_op == UnOp::PostDec)
                visit(0, use == Use::Address ? Use::Address : Use::Direct);
            else
                visit(0, Use::Value);
            break;
        case IrKind::Assign:
            visit(0, use == Use::Address ? Use::Address : Use::Direct);
            visit(1, n.children.size() == 2 && n.children[0] && n.children[1] && binds_member(n)
                         ? Use::Address : Use::Value);
            break;
        case IrKind::Subscript: visit(0, Use::Address); visit(1, Use::Value); break;
        case IrKind::FieldAccess: visit(0, Use::Address); break;
        case IrKind::MemberPtrAccess: visit(0, Use::Address); visit(1, Use::Value); break;
        // (their operand is a pointer, or a reference to the object)
        case IrKind::TypeId: case IrKind::DynCast:
            visit(0, !n.children.empty() && n.children[0] && n.children[0]->type
                             && n.children[0]->type->kind == TypeKind::Reference ? Use::Address : Use::Value);
            rest(1);
            break;
        case IrKind::Ternary: {
            const bool ref = n.type && n.type->kind == TypeKind::Reference;
            const Use arm = use == Use::Value && !ref ? Use::Value : Use::Address;
            visit(0, Use::Value);
            visit(1, arm);
            visit(2, arm);
            break;
        }
        case IrKind::ExprStmt:
            // A discarded glvalue is evaluated as a place.
            visit(0, !n.children.empty() && n.children[0] && ir::discarded_place_expression(*n.children[0])
                         ? Use::Direct : Use::Value);
            break;
        case IrKind::ExprBlock:
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i) visit(i, Use::Value);
            if (!n.children.empty()) visit(n.children.size() - 1, use);
            break;
        case IrKind::Convert:
            visit(0, n.type && n.type->kind == TypeKind::Reference ? Use::Address
                     : n.type && n.type->kind == TypeKind::Void ? Use::Direct : Use::Value);
            break;
        case IrKind::VarDecl:
            visit(0, n.var_ref && n.var_ref->type && n.var_ref->type->kind == TypeKind::Reference
                         ? Use::Address : Use::Value);
            break;
        case IrKind::Return:
            visit(0, returns_ && returns_->kind == TypeKind::Reference ? Use::Address : Use::Value);
            break;
        case IrKind::Call: case IrKind::VirtualCall:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                TypePtr t = nullptr;
                if (n.callee) t = i < n.callee->params.size() ? n.callee->params[i]->type : nullptr;
                else if (i > 0 && n.children[0]) {
                    TypePtr ft = strip_ref(n.children[0]->type);
                    if (ft && ft->kind == TypeKind::Pointer) ft = ft->pointee;
                    if (ft && ft->kind == TypeKind::Function && i - 1 < ft->param_types.size())
                        t = ft->param_types[i - 1];
                }
                visit(i, t && t->kind == TypeKind::Reference ? Use::Address : Use::Value);
            }
            break;
        default: rest(0);
    }
}

}  // namespace lir
