#include "lir/builder_internal.h"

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

void FunctionBuilder::stmt(const IrNode& n) {
    try { stmt_body(n); } catch (const NeverReached&) {}
}

void FunctionBuilder::stmt_body(const IrNode& n) {
    const auto child = [&](std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; };
    switch (n.kind) {
        case IrKind::Block:
            if (!n.cleanup.empty()) unsupported(&n, "a destructor");
            for (const auto& c : n.children) if (c) stmt(*c);
            break;
        case IrKind::ExprStmt:
            if (child(0)) discard(*child(0));
            break;
        case IrKind::Return: {
            const IrNode* e = child(0);
            if (!e || f_.result == Ty::None) {
                if (e) discard(*e);
                if (f_.result != Ty::None) unsupported(&n, "a return without a value");
                emit(Op::Ret, Ty::None, kNoReg);
            } else {
                const Reg r = argument(*e, returns_);
                emit(Op::Ret, f_.result, kNoReg, r);
            }
            at(block());
            break;
        }
        case IrKind::VarDecl: var_decl(n); break;
        case IrKind::If: {
            const BlockId yes = block(), no = block(), done = child(2) ? block() : no;
            if (!child(0)) unsupported(&n, "an `if` without a condition");
            branch(condition(*child(0)), yes, no);
            at(yes);
            if (child(1)) stmt(*child(1));
            jump(done);
            if (child(2)) {
                at(no);
                stmt(*child(2));
                jump(done);
            }
            at(done);
            break;
        }
        case IrKind::While: case IrKind::DoWhile: case IrKind::For: loop(n); break;
        case IrKind::Break: case IrKind::Continue:
            if (loops_.empty()) unsupported(&n, "a jump out of no loop");
            jump(n.kind == IrKind::Break ? loops_.back().brk : loops_.back().cont);
            at(block());
            break;
        case IrKind::Goto: case IrKind::Label: {
            const auto [it, fresh] = labels_.emplace(n.label_name, kNoBlock);
            if (fresh) it->second = block();
            const BlockId b = it->second;
            jump(b);
            if (n.kind == IrKind::Goto) { at(block()); break; }
            at(b);
            if (child(0)) stmt(*child(0));
            break;
        }
        case IrKind::Placeholder:
            trap(mb_.where(n));
            break;
        case IrKind::Throw: unsupported(&n, "`throw`");
        case IrKind::Try: unsupported(&n, "`try`");
        case IrKind::ContractCheck: {
            if (mb_.ir.contracts_semantic == 0 || !child(0)) break;
            if (mb_.ir.contract_violation_handler) unsupported(&n, "a contract-violation handler");
            const Reg ok = condition(*child(0));
            const std::string text = ir::contract_violation_text(n, &mb_.ir);
            if (mb_.ir.contracts_semantic != 1) {
                trap_if(compare(Op::Eq, ok, constant(Ty::I8, 0)), text);
                break;
            }
            // `observe`: report and go on.
            const BlockId bad = block(), rest = block();
            branch(ok, rest, bad);
            at(bad);
            const std::string line = "cpplet: " + text + "\n";
            const Reg p = reg(Ty::Ptr);
            emit(Op::DataAddr, Ty::Ptr, p).id = mb_.text(line);
            const Ty size = pointer_int(*mb_.out);
            const Reg len = constant(size, static_cast<std::int64_t>(line.size()));
            Inst& w = emit(Op::CallRt, Ty::None, kNoReg);
            w.text = "cpl_write_stderr";
            w.args = {p, len};
            jump(rest);
            at(rest);
            break;
        }
        case IrKind::InitVPtrs: case IrKind::ZeroFill: case IrKind::NsdmiInit:
            unsupported(&n, "the construction of a class object");
        default: discard(n);
    }
}

void FunctionBuilder::loop(const IrNode& n) {
    const auto child = [&](std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; };
    const bool is_for = n.kind == IrKind::For;
    if (is_for && child(0)) stmt(*child(0));
    const IrNode* cond = child(is_for ? 1 : 0);
    const IrNode* body = child(is_for ? 3 : 1);
    const BlockId head = block(), inside = block(), done = block(), step = is_for ? block() : head;
    jump(n.kind == IrKind::DoWhile ? inside : head);
    at(head);
    if (cond) branch(condition(*cond), inside, done);
    else jump(inside);
    at(inside);
    loops_.push_back({done, step});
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
    if (!v.type) return;   // no storage: a use of it is refused
    const IrNode* init = n.children.empty() ? nullptr : n.children[0].get();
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
        // Such storage is zero; what has a constant initialiser starts with
        // it, anything else is initialised on the (thread's) first pass.
        const std::uint32_t id = mb_.static_local(v, &n);
        if (init && n.requires_constant_init) {
            std::string failure;
            if (mb_.required_constant(*init, v.type, id, failure)) return;
            if (!failure.empty()) { trap(failure); return; }
        }
        if (!init || mb_.constant_data(*init, v.type, id)) return;
        const Reg guard = reg(Ty::Ptr), done = reg(Ty::I8);
        emit(Op::DataAddr, Ty::Ptr, guard).id = mb_.static_guard(v);
        emit(Op::Load, Ty::I8, done, guard);
        const BlockId first = block(), rest = block();
        branch(done, rest, first);
        at(first);
        emit(Op::Store, Ty::I8, kNoReg, guard, constant(Ty::I8, 1));
        if (ref) bind(*init);
        else initialise(variable(v, &n), *init);
        jump(rest);
        at(rest);
        return;
    }
    if (ref) {
        if (init) bind(*init);
        return;
    }
    // [expr.const]/20 (#691) — the initialiser of a `constexpr` variable is
    // evaluated at compile time where it can be.
    if (v.is_constexpr && init && ir::const_evaluable_init(*init, false) && ir::init_has_call(*init))
        if (const std::optional<Wide> bits = mb_.constant(*init, v.type)) {
            store(variable(v, &n), constant_value(v.type, *bits), &n);
            return;
        }
    const Place p = variable(v, &n);
    if (init) initialise(p, *init);
    else if (!n.children.empty() || n.bool_value) zero(p, &n);
}

void FunctionBuilder::zero(const Place& p, const IrNode* at) {
    if (p.var != kNoReg || mb_.scalar(p.type) != Ty::None) {
        store(p, constant_value(p.type, Wide{}), at);
        return;
    }
    const Reg a = address_of(p), z = constant(Ty::I8, 0);
    emit(Op::MemFill, Ty::None, kNoReg, a, z).imm = Wide::from_u64(mb_.size_of(p.type, at));
}

// Builds `init`'s value in `p`.
void FunctionBuilder::initialise(const Place& p, const IrNode& init) {
    if (!p.type) unsupported(&init, "an object without a type");
    if (p.type->kind != TypeKind::Array) {
        store(p, convert(scalar(init), p.type, &init), &init);
        return;
    }
    const TypePtr elem = p.type->array.elem;
    switch (init.kind) {
        case IrKind::Construct: {
            if (init.class_ref || init.callee) unsupported(&init, "a class object in an array");
            const std::uint64_t size = mb_.size_of(elem, &init);
            if (init.children.size() > p.type->array.size) unsupported(&init, "more initialisers than elements");
            if (init.children.size() < p.type->array.size) zero(p, &init);
            for (std::size_t i = 0; i < init.children.size(); ++i) {
                if (!init.children[i]) continue;
                Place e = p;
                e.off += static_cast<std::int64_t>(i * size);
                e.type = strip_ref(elem);
                initialise(e, *init.children[i]);
            }
            return;
        }
        case IrKind::ExprBlock:
            for (std::size_t i = 0; i + 1 < init.children.size(); ++i)
                if (init.children[i]) stmt(*init.children[i]);
            if (!init.children.empty() && init.children.back()) initialise(p, *init.children.back());
            return;
        case IrKind::Placeholder:
            trap(mb_.where(init));
            return;
        default: {
            // Another array's value: its bytes.
            const IrNode& from = init.kind == IrKind::LValueToRValue && !init.children.empty() && init.children[0]
                                     ? *init.children[0] : init;
            const Place q = place(from);
            if (!q.type || q.type->kind != TypeKind::Array
                || mb_.size_of(q.type, &init) != mb_.size_of(p.type, &init) || mb_.size_of(elem, &init) == 0)
                unsupported(&init, "an array initialised from this expression");
            const Reg to = address_of(p), src = address_of(q);
            emit(Op::MemMove, Ty::None, kNoReg, to, src).imm = Wide::from_u64(mb_.size_of(p.type, &init));
        }
    }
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
    switch (n.kind) {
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
            visit(1, Use::Value);
            break;
        case IrKind::Subscript: visit(0, Use::Address); visit(1, Use::Value); break;
        case IrKind::FieldAccess: visit(0, Use::Address); break;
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
        case IrKind::Call:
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
