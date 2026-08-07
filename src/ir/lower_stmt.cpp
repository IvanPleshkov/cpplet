#include "ir/lower_internal.h"

// Statement + variable-declaration lowering.
//
//   lower_stmt                  — top-level dispatcher.
//   lower_block / _if / _while  — composite stmt nodes.
//     / _for / _try / _catch_clause / _for_init
//   lower_break / _continue     — control flow stoppers.
//     / _goto / _label
//   lower_return                — propagates scope-exit dtor tails.
//   lower_expr_stmt / _throw    — expression-as-statement wrappers.
//   emit_local_dtor_call        — single-local dtor emission used
//                                 by `lower_return` and scope-exit.
//   lower_var_decl              — by far the biggest of the group;
//                                 picks ctor / aggregate-init /
//                                 default-init path for each VarDecl.
//   emit_array_assigns          — element-wise init for array
//                                 VarDecls with brace-init lists.
//   ctor_param_score            — per-arg scoring used by
//                                 `pick_constructor`.
//   lower_structured_binding_decl — `auto [a, b, c] = init;`
//                                 desugar.
//   unwrap_for_match            — peel cv/ref for catch-clause type
//                                 matching.
//   class_of_catch_type         — receiver class from a catch-clause
//                                 type spec.

namespace ir {
namespace detail {

IrNodePtr Lowerer::lower_stmt(const Node& n) {
    Scope* saved = current_scope_;
    if (Scope* s = st_.scope_for(&n)) current_scope_ = s;
    IrNodePtr out;
    switch (n.kind) {
        case NodeKind::Block:        out = lower_block(n); break;
        case NodeKind::IfStmt:       out = lower_if(n); break;
        case NodeKind::WhileStmt:    out = lower_while(n); break;
        case NodeKind::DoStmt:       out = lower_do(n); break;
        case NodeKind::ForStmt:      out = lower_for(n); break;
        case NodeKind::ReturnStmt:   out = lower_return(n); break;
        case NodeKind::BreakStmt:    out = lower_break(n); break;
        case NodeKind::ContinueStmt: out = lower_continue(n); break;
        case NodeKind::GotoStmt:     out = lower_goto(n); break;
        case NodeKind::LabelStmt:    out = lower_label(n); break;
        case NodeKind::TryStmt:      out = lower_try(n); break;
        case NodeKind::ExprStmt:     out = lower_expr_stmt(n); break;
        case NodeKind::NewExpr: {
            // CB-149 — `::new (buf) T(args);` at statement position
            // sometimes appears as a bare `NewExpr` child of the
            // enclosing Block (no `expr-stmt` wrapper). Wrap on the
            // fly: lower the expression, discard its value.
            auto wrap = make_node(IrKind::ExprStmt, n);
            wrap->children.push_back(lower_expr(n));
            out = std::move(wrap);
            break;
        }
        case NodeKind::VarDecl: {
            // Full-expression temp destruction for decl statements
            // (#460 follow-up): temps materialised while lowering
            // the initializer (`shared_ptr<T> x(f());`) die at the
            // end of THIS statement — unless the declared variable
            // is reference-typed, where the standard extends the
            // temp's lifetime to the reference's. The declared
            // variable itself is re-registered with the enclosing
            // frame so its dtor stays a block-exit cleanup.
            if (block_locals_.empty()) { out = lower_var_decl(n); break; }
            block_locals_.emplace_back();
            out = lower_var_decl(n);
            std::vector<Variable*> frame = std::move(block_locals_.back());
            block_locals_.pop_back();
            // Reference declarations (`const T& r = f();`) extend the
            // materialized temp's lifetime to the reference's — keep
            // their temps on the enclosing frame. Class-typed
            // direct-init lowers to a synthesized Block{VarDecl;
            // ExprStmt(ctor)} whose declared var is never a
            // reference, so only the plain VarDecl shape needs the
            // check.
            const bool ref_decl = out && out->kind == IrKind::VarDecl
                && out->var_ref && out->var_ref->type
                && out->var_ref->type->kind == TypeKind::Reference;
            std::vector<Variable*> temps;
            for (Variable* v : frame) {
                if (v && v->is_temp && !ref_decl) temps.push_back(v);
                else block_locals_.back().push_back(v);
            }
            if (!temps.empty()) {
                auto wrap = make_node(IrKind::Block, n);
                wrap->children.push_back(std::move(out));
                for (auto it = temps.rbegin(); it != temps.rend(); ++it) {
                    if (auto dtor = emit_local_dtor_call(*it, n)) {
                        wrap->cleanup.push_back(std::move(dtor));
                    }
                }
                out = std::move(wrap);
            }
            break;
        }
        case NodeKind::DeclModifierList: {
            // In-body modified declaration — `static int x;`,
            // `constexpr int _42 = ...;`, etc. The wrapper is
            // produced by `decl-modifier` when it fires inside
            // a function Block. Lower the wrapped decl directly;
            // modifiers we care about for compile-time semantics
            // (constexpr / static / consteval) are tracked
            // separately via the inner Variable's flags or via
            // the constexpr-local init map. Lifetime / dtor
            // behaviour is unchanged.
            const Node* w = nullptr;
            bool has_static_kw = false;
            bool has_thread_local_kw = false;
            if (!n.children.empty()) {
                for (std::size_t k = n.children.size(); k > 0; --k) {
                    if (n.children[k - 1]
                        && n.children[k - 1]->kind != NodeKind::TokenKw) {
                        w = n.children[k - 1].get();
                        break;
                    }
                }
                for (const auto& c : n.children) {
                    if (!c || c->kind != NodeKind::TokenKw) continue;
                    if (c->keyword_id == KeywordId::Static) has_static_kw = true;
                    if (c->keyword_id == KeywordId::ThreadLocal) has_thread_local_kw = true;
                }
            }
            if (w) {
                out = lower_stmt(*w);
                // `static T x;` inside a function body — promote
                // the resulting Variable to persistent storage.
                // The interpreter routes its slot through a per-
                // Variable map instead of the call-frame env so
                // the address stays stable across calls and the
                // initializer runs exactly once. Required for the
                // per-template-instance tag idiom (CB-145).
                if (has_static_kw && out && out->kind == IrKind::VarDecl
                    && out->var_ref) {
                    out->var_ref->is_static = true;
                }
                // `thread_local T x;` — same stable-cell discipline
                // as `static`, but the cell lives on the Machine
                // (per-thread) rather than Shared (per-process). At
                // function scope, plain `thread_local` is implicitly
                // static-storage too; the interp's `var_slot` checks
                // `is_thread_local` first so the per-thread cell wins
                // over the per-process one.
                if (has_thread_local_kw && out && out->kind == IrKind::VarDecl
                    && out->var_ref) {
                    out->var_ref->is_thread_local = true;
                }
            } else {
                out = make_node(IrKind::Block, n);
            }
            break;
        }
        case NodeKind::StructuredBindingDecl:
            out = lower_structured_binding_decl(n); break;
        case NodeKind::StaticAssertDecl: {
            // `static_assert` inside a function body. Collect it
            // into `module_->static_asserts` so the compile-time
            // check still fires, and emit a no-op IR Block for
            // the runtime — `static_assert`'s operand is an
            // unevaluated operand per [dcl.pre]/11, no side
            // effects to execute. The condition's lookups
            // resolve through `current_scope_` (the enclosing
            // Block's scope), matching how top-level
            // `static_assert`s capture their declaration scope.
            //
            // Local constexpr variables referenced inside the
            // condition need to be folded to their initializers
            // before lowering — the compile-time evaluator runs
            // outside main()'s flow and can't read a runtime
            // local's storage. Clone the condition AST and
            // substitute every `NameRef` whose `resolved_decl`
            // is a `DeclKind::Variable` marked `is_constexpr`
            // with a deep copy of its initializer expression.
            if (!n.children.empty() && n.children[0]) {
                NodePtr cond_clone = deep_copy(*n.children[0]);
                substitute_constexpr_locals(*cond_clone);
                StaticAssert sa;
                sa.loc = n.start_loc;
                sa.ast_back = &n;
                sa.cond = to_rvalue(lower_expr(*cond_clone));
                // C14 / P2741 — StringLit fast-path or lowered IR.
                if (n.children.size() >= 2 && n.children[1]) {
                    const Node& m = *n.children[1];
                    if (m.kind == NodeKind::StringLit) {
                        sa.message = m.text;
                    } else {
                        NodePtr msg_clone = deep_copy(m);
                        substitute_constexpr_locals(*msg_clone);
                        sa.message_expr = to_rvalue(lower_expr(*msg_clone));
                    }
                }
                module_->static_asserts.push_back(std::move(sa));
            }
            out = make_node(IrKind::Block, n);
            break;
        }
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl:
        case NodeKind::UsingDirective:
            // Type aliases declared inside a function body have no
            // runtime effect — the alias is consumed by name
            // lookup / scope. Emit an empty Block so lowering
            // moves on; semantics already registered the alias.
            // Same for a block-scope `using namespace N;` /
            // `using N::f;` / `using enum E;` (#384): scope_builder
            // consumed it, nothing is left to run.
            out = make_node(IrKind::Block, n);
            break;
        case NodeKind::ContractAssertStmt: {
            // C2 / P2900 — `contract_assert(cond);` lowers to a
            // ContractCheck IR node (kind = 2 = assert). Backend
            // evaluates the cond on every visit; failure invokes
            // the violation handler.
            auto check = make_node(IrKind::ContractCheck, n);
            check->int_value = 2;
            if (!n.children.empty() && n.children[0]) {
                check->text = st_.intern(render_contract_predicate(*n.children[0]));
                check->children.push_back(
                    to_rvalue(lower_expr(*n.children[0])));
            }
            out = std::move(check);
            break;
        }
        case NodeKind::ClassDecl:
        case NodeKind::EnumDecl:
            // Local class/enum definition (`struct X { ... };` /
            // `enum E { ... };` inside a function body). The class's
            // members are already collected into `module_->classes`
            // by the lowering walker, so the local decl itself has no
            // runtime effect — the type comes into scope and any
            // following `X x;` lowers normally. CB-95.
            out = make_node(IrKind::Block, n);
            break;
        default:
            out = placeholder(n, "unsupported statement kind");
            break;
    }
    current_scope_ = saved;
    return out;
}

IrNodePtr Lowerer::lower_block(const Node& n) {
    auto out = make_node(IrKind::Block, n);
    block_locals_.emplace_back();
    for (const auto& c : n.children) {
        if (c) out->children.push_back(lower_stmt(*c));
    }
    // Scope-exit dtor calls — reverse declaration order. Lives in
    // `cleanup`, not in `children`: the interpreter's Block evaluator
    // runs `cleanup` on every exit path (normal completion, Return,
    // Break, Continue — and Throw / Goto once those land) so RAII
    // unwinding is uniform across flow statuses without each jump
    // needing to inline its own cleanup sequence.
    auto& locals = block_locals_.back();
    for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
        if (auto dtor = emit_local_dtor_call(*it, n)) {
            out->cleanup.push_back(std::move(dtor));
        }
    }
    block_locals_.pop_back();
    return out;
}

// If the condition's value is a class type with an `operator bool()`
// (the canonical "engaged-state" idiom for `optional` / `expected` /
// smart-pointer types), rewrite it into a `Call(operator bool, &cond)`
// so the tree-interp's `to_bool` sees a real Bool payload instead of
// silently treating the struct as false. CB-101 — `if (opt)` /
// `while (it)` / ternary cond / `!opt` etc.
IrNodePtr Lowerer::contextual_to_bool(IrNodePtr cond, const Node& src) {
    if (!cond || !cond->type) return cond;
    TypePtr ct = cond->type;
    if (ct->kind == TypeKind::Reference && ct->pointee) ct = ct->pointee;
    if (ct->kind != TypeKind::Struct || !ct->class_def) return cond;
    Class* cls = ct->class_def;
    bool ambiguous = false;
    Function* op_bool = find_method(cls, "operator bool", ambiguous,
                                     /*receiver_is_const=*/true, 0);
    if (!op_bool || ambiguous) return cond;
    // Need an addressable lvalue for the `this` arg. Materialize a
    // prvalue (class-typed call return etc.) so we can take its
    // address; existing lvalues pass through.
    cond = materialize_if_class_prvalue(std::move(cond), src);
    auto this_addr = make_node(IrKind::UnaryOp, src);
    this_addr->un_op = UnOp::AddrOf;
    this_addr->type = module_->types.pointer_to(
        module_->types.struct_of(cls));
    this_addr->children.push_back(std::move(cond));
    auto call = make_node(IrKind::Call, src);
    call->callee = op_bool;
    call->type = op_bool->return_type;
    call->children.push_back(std::move(this_addr));
    return call;
}

IrNodePtr Lowerer::lower_if(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "if missing parts");
    auto out = make_node(IrKind::If, n);
    out->children.push_back(
        contextual_to_bool(to_rvalue(lower_expr(*n.children[0])),
                            *n.children[0]));
    out->children.push_back(lower_stmt(*n.children[1]));
    if (n.children.size() >= 3 && n.children[2]) {
        out->children.push_back(lower_stmt(*n.children[2]));
    }
    return out;
}

IrNodePtr Lowerer::lower_while(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "while missing parts");
    auto out = make_node(IrKind::While, n);
    // Same contextual conversion as `lower_if` — `while (opt)` on a
    // class with `operator bool()` must call it, else the interp's
    // `to_bool` sees the raw struct payload and the loop never runs
    // (#430).
    out->children.push_back(
        contextual_to_bool(to_rvalue(lower_expr(*n.children[0])),
                            *n.children[0]));
    out->children.push_back(lower_stmt(*n.children[1]));
    return out;
}

// `do <body> while (<cond>);`. The AST holds [body, cond]; the IR
// node reuses `While`'s [cond, body] slot order so the interpreter's
// loop helpers (loop_cond / loop_body / the continue re-test) work
// unchanged — `DoWhile` differs only in running the body before the
// first condition test (#464).
IrNodePtr Lowerer::lower_do(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "do missing parts");
    auto out = make_node(IrKind::DoWhile, n);
    // Lower the body first so any temps/locals it introduces are
    // registered in AST order, then the condition — same contextual
    // conversion as `if` / `while` / `for` (#430).
    IrNodePtr body = lower_stmt(*n.children[0]);
    out->children.push_back(
        contextual_to_bool(to_rvalue(lower_expr(*n.children[1])),
                            *n.children[1]));
    out->children.push_back(std::move(body));
    return out;
}

IrNodePtr Lowerer::lower_for(const Node& n) {
    if (n.children.size() < 4) return placeholder(n, "for missing parts");
    // Push a synthetic frame so `for (T x = …; …;) { … }` scopes x
    // to the for-stmt rather than leaking it to the enclosing
    // block. If the init declares a destructible local, this
    // frame catches it; the enclosing wrap-Block emits its dtor
    // when the For exits (normally or via break).
    block_locals_.emplace_back();
    auto for_node = make_node(IrKind::For, n);
    for_node->children.push_back(lower_for_init(*n.children[0]));
    const Node& cond_ast = *n.children[1];
    const Node* cond_expr = &cond_ast;
    if (cond_ast.kind == NodeKind::ExprStmt) {
        cond_expr = cond_ast.children.empty() ? nullptr
                                              : cond_ast.children[0].get();
    } else if (cond_ast.kind == NodeKind::EmptyStmt) {
        cond_expr = nullptr;
    }
    if (cond_expr) {
        // `for (; opt; …)` needs the same contextual conversion as
        // `if` / `while` (#430); a missing condition lowers to a
        // non-class node and passes through untouched.
        for_node->children.push_back(
            contextual_to_bool(to_rvalue(lower_expr(*cond_expr)), *cond_expr));
    } else {
        // Omitted condition (`for (init; ; iter)`, `for (;;)`) —
        // [stmt.for]/1 makes the implied test always `true`. The slot
        // holds an `EmptyStmt`, which `lower_expr` turns into a
        // Placeholder that aborts the interpreter; the interpreter's
        // `loop_cond` unconditionally evaluates `children[1]`, so the
        // slot has to carry a real node. Emit the literal (CB-232).
        auto always = make_node(IrKind::BoolConst, cond_ast);
        always->bool_value = true;
        always->type = module_->types.bool_t();
        for_node->children.push_back(std::move(always));
    }
    // Iter slot: a comma-separated post-iter
    // (`for (; cond; ++i, ++j)`) parses as `CommaExpr(++i, ++j)`.
    // The standard semantics is "evaluate each for-side-effect,
    // discard the result", so lower as a `Block` of ExprStmts
    // (no rvalue read on intermediate operands) rather than
    // wrapping in `to_rvalue` (which the Block kind doesn't
    // satisfy).
    const Node& iter_ast = *n.children[2];
    if (iter_ast.kind == NodeKind::EmptyStmt
        || (iter_ast.kind == NodeKind::ExprStmt
            && iter_ast.children.empty())) {
        // Omitted iteration-expression (`for (init; cond; )`) — same
        // Placeholder trap as the condition above. `KForStep` runs a
        // Block-kinded step slot as a statement, so an empty Block is
        // the no-op form it already understands (CB-232).
        for_node->children.push_back(make_node(IrKind::Block, iter_ast));
    } else if (iter_ast.kind == NodeKind::CommaExpr) {
        auto iter_block = make_node(IrKind::Block, iter_ast);
        for (const auto& e : iter_ast.children) {
            if (!e) continue;
            IrNodePtr ir = lower_expr(*e);
            if (!ir) continue;
            auto stmt = make_node(IrKind::ExprStmt, *e);
            stmt->children.push_back(std::move(ir));
            iter_block->children.push_back(std::move(stmt));
        }
        for_node->children.push_back(std::move(iter_block));
    } else {
        for_node->children.push_back(to_rvalue(lower_expr(iter_ast)));
    }
    for_node->children.push_back(lower_stmt(*n.children[3]));

    auto& init_frame = block_locals_.back();
    if (init_frame.empty()) {
        block_locals_.pop_back();
        return for_node;
    }
    // Wrap-Block scopes the for-init local to the for-statement.
    // The dtor goes into the wrap's `cleanup`, so it fires whether
    // the For exits normally, via break, or propagates Return out.
    auto wrap = make_node(IrKind::Block, n);
    wrap->children.push_back(std::move(for_node));
    for (auto it = init_frame.rbegin(); it != init_frame.rend(); ++it) {
        if (auto dtor = emit_local_dtor_call(*it, n)) {
            wrap->cleanup.push_back(std::move(dtor));
        }
    }
    block_locals_.pop_back();
    return wrap;
}

// Break / continue / return jump nodes are emitted bare. RAII
// cleanup for any frames they unwind through is handled at
// runtime: each Block on the propagation path runs its own
// `cleanup` before passing the flow status up. The lowerer no
// longer needs to know which frames a jump traverses.
IrNodePtr Lowerer::lower_break(const Node& n) {
    return make_node(IrKind::Break, n);
}

IrNodePtr Lowerer::lower_continue(const Node& n) {
    return make_node(IrKind::Continue, n);
}

// `goto LABEL ;` → IrKind::Goto with `label_name` set. The AST
// shape is `GotoStmt(NameRef LABEL)`. If the label child is
// missing or shaped wrong we still emit a Goto with an empty
// label name — the interpreter never matches it and propagates
// out of every Block, terminating evaluation with a clean
// "label not found" diagnostic at the top.
IrNodePtr Lowerer::lower_goto(const Node& n) {
    auto out = make_node(IrKind::Goto, n);
    if (!n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef) {
        out->label_name = n.children[0]->text;
    }
    return out;
}

// `LABEL: stmt` → IrKind::Label with `label_name` set and the
// wrapped statement as its child. AST shape is
// `LabelStmt(NameRef LABEL, Stmt body)`. Executing the Label at
// runtime simply runs `body`; the label itself is a marker the
// enclosing Block targets when dispatching a Goto.
IrNodePtr Lowerer::lower_label(const Node& n) {
    auto out = make_node(IrKind::Label, n);
    if (!n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef) {
        out->label_name = n.children[0]->text;
    }
    if (n.children.size() >= 2 && n.children[1]) {
        out->children.push_back(lower_stmt(*n.children[1]));
    }
    return out;
}

// Strip top-level Reference from a catch-clause type so the
// host-side matcher compares against the bare underlying type.
// `catch (const T&)` matches the same set of thrown objects as
// `catch (T)`; the cv-qualifier doesn't survive `lower_type`
// either (we don't model cv on IR types yet).
TypePtr Lowerer::unwrap_for_match(TypePtr t) const {
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    return t;
}

// Resolve the Class* a catch-type refers to so the runtime can
// walk the is-public-base-of relation. For `catch (Base& b)`
// the unwrapped type is `Struct(Base)`; for `catch (Base* b)`
// it's `Pointer(Struct(Base))` and we still want Base's Class*.
Class* Lowerer::class_of_catch_type(const TypePtr& t) const {
    if (!t) return nullptr;
    const Type* probe = t;
    if (probe->kind == TypeKind::Pointer && probe->pointee) {
        probe = probe->pointee;
    }
    if (probe->kind == TypeKind::Struct) return probe->class_def;
    return nullptr;
}

IrNodePtr Lowerer::lower_try(const Node& n) {
    // AST shape: TryStmt(MemInitList? body CatchClause+). The
    // mem-init list only shows up for ctor function-try-blocks;
    // when present we drop it for now (ctor mem-init semantics
    // under try is a later refinement). Body is the first
    // non-MemInitList child; remaining children are catch clauses.
    auto out = make_node(IrKind::Try, n);
    std::size_t idx = 0;
    if (idx < n.children.size() && n.children[idx]
        && n.children[idx]->kind == NodeKind::MemInitList) {
        ++idx;
    }
    if (idx < n.children.size() && n.children[idx]) {
        out->children.push_back(lower_stmt(*n.children[idx]));
        ++idx;
    } else {
        out->children.push_back(make_node(IrKind::Block, n));
    }
    for (; idx < n.children.size(); ++idx) {
        const Node* cc = n.children[idx].get();
        if (!cc || cc->kind != NodeKind::CatchClause) continue;
        out->children.push_back(lower_catch_clause(*cc));
    }
    return out;
}

IrNodePtr Lowerer::lower_catch_clause(const Node& n) {
    auto out = make_node(IrKind::Catch, n);
    // Wildcard form `catch(...)`: parser tags the CatchClause node
    // with `punct_id == Ellipsis` and the only child is the body.
    const bool wildcard = (n.punct_id == PunctuatorId::Ellipsis);
    std::size_t body_idx = 0;
    if (!wildcard && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::ParamDecl) {
        const Node& pd = *n.children[0];
        // Param shape: [Type, NameRef?]. Name is optional —
        // `catch (const E&)` declares the handler param without a
        // binding name, in which case we still need the type for
        // matching but no Variable.
        TypePtr full_t = nullptr;
        if (!pd.children.empty() && pd.children[0]) {
            full_t = lower_type(*pd.children[0]);
        }
        out->type = unwrap_for_match(full_t);
        out->class_ref = class_of_catch_type(out->type);
        if (pd.children.size() >= 2 && pd.children[1]
            && pd.children[1]->kind == NodeKind::NameRef) {
            auto v = std::make_unique<Variable>();
            v->name = pd.children[1]->text;
            // Keep the declared type (Reference and all) so the
            // interpreter binds by-ref through the existing
            // Reference-auto-deref machinery. The handler's stable
            // storage lives in `Interpreter::exception_storage_`
            // for the duration of the handler body; the binding's
            // env slot stores `Value{Reference, Value*=&storage}`.
            v->type = full_t;
            v->start_loc = pd.start_loc;
            v->ast_back = &pd;
            Variable* v_ptr = v.get();
            out->var_ref = v_ptr;
            param_decl_map_.emplace(NodeKey{&pd}, v_ptr);
            current_fn_->locals.push_back(std::move(v));
            // Register in var_map_ so NameRefs inside the handler
            // body resolve to this Variable. The scope-builder
            // already declared the handler param as a Variable
            // Declaration in the CatchClause's scope; we find it
            // by walking that scope's direct entries.
            if (Scope* catch_scope = st_.scope_for(&n)) {
                const auto* decls = catch_scope->find_direct(
                    pd.children[1]->text);
                if (decls) {
                    for (Declaration* d : *decls) {
                        if (d->ast_node == &pd) {
                            var_map_[d] = v_ptr;
                            break;
                        }
                    }
                }
            }
        }
        body_idx = 1;
    }
    if (body_idx < n.children.size() && n.children[body_idx]) {
        out->children.push_back(lower_stmt(*n.children[body_idx]));
    } else {
        out->children.push_back(make_node(IrKind::Block, n));
    }
    return out;
}

IrNodePtr Lowerer::lower_for_init(const Node& n) {
    if (n.kind == NodeKind::VarDecl) return lower_var_decl(n);
    if (n.kind == NodeKind::ExprStmt) return lower_expr_stmt(n);
    // Multi-declarator init `for (int i = 0, j = 10; …; …)` —
    // the for-stmt rule wraps the N VarDecls in a `Block` so
    // ForStmt stays at 4 children. Lower each VarDecl into the
    // emitted IR Block so the locals come into scope. Without
    // this, the init Block lowered to an EMPTY IR Block and the
    // cond / iter NameRefs to `i` / `j` placeholder'd as
    // "ambiguous or unresolved name".
    if (n.kind == NodeKind::Block) {
        auto block = make_node(IrKind::Block, n);
        for (const auto& c : n.children) {
            if (!c) continue;
            if (c->kind == NodeKind::VarDecl) {
                block->children.push_back(lower_var_decl(*c));
            } else if (c->kind == NodeKind::ExprStmt) {
                block->children.push_back(lower_expr_stmt(*c));
            }
        }
        return block;
    }
    return make_node(IrKind::Block, n);
}

IrNodePtr Lowerer::lower_return(const Node& n) {
    // Bare Return node. Cleanup for every live local on the way
    // out fires automatically: each enclosing Block runs its
    // `cleanup` when this Return's Returned-flow propagates past
    // it. Any temps materialised by the return expression sit in
    // the immediately-enclosing Block's frame and so destruct
    // *after* the Return value has been evaluated — the correct
    // order, since the dtor must observe the temp's constructed
    // state.
    auto out = make_node(IrKind::Return, n);
    if (!n.children.empty() && n.children[0]) {
        // Brace-elided return: `return {a, b};` against a function
        // returning a class type T is aggregate-init of T. The
        // generic InitList lowering can't reach the return type,
        // so route through `lower_class_construct` with the
        // function's class return type when the operand is a
        // multi-element InitList.
        TypePtr ret_t = current_fn_ ? current_fn_->return_type : nullptr;
        const Node& operand = *n.children[0];
        IrNodePtr expr;
        if (operand.kind == NodeKind::InitList
            && operand.children.size() >= 2
            && ret_t && ret_t->kind == TypeKind::Struct
            && ret_t->class_def) {
            expr = lower_class_construct(operand, ret_t->class_def, ret_t);
        } else {
            expr = lower_expr(operand);
        }
        // `a <=> b` on arithmetic operands lowers to a plain int
        // (-1 / 0 / 1) — cpplet doesn't model the ordering classes in
        // the IR. That value reads fine against `< 0` / `== 0`, but a
        // function declared to RETURN one of the ordering classes needs
        // a real struct: returning the bare int makes the by-value
        // return do a FieldAccess on a non-struct ("FieldAccess parent
        // is not a struct value"). Construct the ordering struct from
        // the int here. (User `operator<=>` whose body is `x <=> y`,
        // CB-216.) Only fires for the three ordering classes and a
        // scalar operand, so other struct returns are untouched.
        if (ret_t && ret_t->kind == TypeKind::Struct && ret_t->class_def
            && expr && expr->type
            && (expr->type->kind == TypeKind::Int
                || expr->type->kind == TypeKind::Bool)) {
            std::string_view cn = ret_t->class_def->name;
            auto ends_with = [&](std::string_view s) {
                return cn.size() >= s.size()
                    && cn.compare(cn.size() - s.size(), s.size(), s) == 0;
            };
            if (ends_with("strong_ordering")
                || ends_with("weak_ordering")
                || ends_with("partial_ordering")) {
                auto ctor = make_node(IrKind::Construct, n);
                ctor->class_ref = ret_t->class_def;
                ctor->type = ret_t;
                ctor->children.push_back(std::move(expr));
                expr = std::move(ctor);
            }
        }
        if (ret_t && ret_t->kind == TypeKind::Reference) {
            // C11 / P2748 / C++26 — diagnose when the returned
            // expression is unambiguously a temporary or a local
            // variable: returning a reference to either is UB
            // today and ill-formed in C++26. Conservative
            // classification: only flag the syntactic shapes
            // where the temp / local origin is on the AST face.
            // Returning a reference parameter, a global, a
            // function-call result (which the callee guarantees
            // outlives the call), `*this` member access, or
            // anything routed through a pointer is unaffected.
            const Node* expr_ast = &operand;
            // Peel one level of ParenExpr so `return (x);` is
            // classified the same as `return x;`.
            while (expr_ast
                    && expr_ast->kind == NodeKind::ParenExpr
                    && !expr_ast->children.empty()) {
                expr_ast = expr_ast->children[0].get();
            }
            auto is_literal_kind = [](NodeKind k) {
                return k == NodeKind::IntegerLit
                    || k == NodeKind::FloatLit
                    || k == NodeKind::BoolLit
                    || k == NodeKind::CharLit
                    || k == NodeKind::NullPtrLit;
            };
            const char* reason = nullptr;
            if (expr_ast) {
                if (is_literal_kind(expr_ast->kind)) {
                    reason = "returning a reference to a literal "
                              "temporary";
                } else if (expr_ast->kind == NodeKind::NameRef
                           && expr_ast->resolved_decl
                           && expr_ast->resolved_decl->kind
                                   == DeclKind::Variable
                           && expr_ast->resolved_decl->ast_node) {
                    // Reference parameters / function-scope
                    // references survive the return. Local
                    // value-typed variables don't.
                    const Node* vast = expr_ast->resolved_decl->ast_node;
                    bool is_local_value = false;
                    if (vast->kind == NodeKind::VarDecl
                        && !vast->children.empty()
                        && vast->children[0]) {
                        // Class scope and global VarDecls have
                        // their owning_scope != Function/Block —
                        // skip the diagnostic for those.
                        const Scope* os =
                            expr_ast->resolved_decl->owning_scope;
                        const bool fn_local =
                            os && (os->kind == ScopeKind::Block
                                    || os->kind == ScopeKind::Function);
                        const Node& tn = *vast->children[0];
                        const bool is_ref_typed =
                            tn.kind == NodeKind::ReferenceType
                            || (tn.kind == NodeKind::QualifiedType
                                 && !tn.children.empty()
                                 && tn.children[0]
                                 && tn.children[0]->kind
                                         == NodeKind::ReferenceType);
                        if (fn_local && !is_ref_typed) {
                            is_local_value = true;
                        }
                    } else if (vast->kind == NodeKind::ParamDecl
                                && !vast->children.empty()
                                && vast->children[0]) {
                        // Value-by-value parameters are local to
                        // the callee — returning a reference to
                        // them dangles after the frame pops.
                        // Reference parameters are caller-owned.
                        const Node& tn = *vast->children[0];
                        const bool is_ref_typed =
                            tn.kind == NodeKind::ReferenceType
                            || (tn.kind == NodeKind::QualifiedType
                                 && !tn.children.empty()
                                 && tn.children[0]
                                 && tn.children[0]->kind
                                         == NodeKind::ReferenceType);
                        if (!is_ref_typed) {
                            is_local_value = true;
                        }
                    }
                    if (is_local_value) {
                        reason = "returning a reference to a local "
                                  "(or by-value parameter) variable";
                    }
                }
            }
            if (reason && !returns_to_temp_reported_.count(NodeKey{&n})) {
                returns_to_temp_reported_.insert(NodeKey{&n});
                DiagnosticLocation loc;
                loc.line = n.start_loc.line;
                loc.column = n.start_loc.column;
                diag_.error(loc, std::string(reason)
                                  + " ([P2748], C++26)");
            }
            // Return-by-reference: yield the bound storage as a
            // `Value*`, mirroring how reference parameters are
            // passed. The caller turns it back into a place when
            // the call result is used as an lvalue.
            out->children.push_back(bind_ref(std::move(expr), ret_t, n));
        } else {
            // NRVO-style elision (#460): `return local;` of a class
            // type hands the local's value out without a copy-ctor
            // call, so the local's scope-exit dtor must NOT run on
            // this unwind path — otherwise the one conceptual object
            // is destroyed twice (once as the callee's local, once
            // as the caller's variable) and RAII refcounts underflow.
            // Stamp the Return with the returned Variable; the
            // interpreter skips that var's cleanup entry while this
            // Return unwinds. Only genuine block-locals qualify
            // (params are not in block_locals_ and keep their
            // semantics).
            if (expr && expr->kind == IrKind::VarRef && expr->var_ref
                && ret_t && ret_t->kind == TypeKind::Struct) {
                for (const auto& frame : block_locals_) {
                    for (Variable* v : frame) {
                        if (v == expr->var_ref) {
                            out->var_ref = expr->var_ref;
                            break;
                        }
                    }
                    if (out->var_ref) break;
                }
            }
            // `return T(args...);` — the ctor temp (an
            // `IrKind::Construct` carrying `var_ref`) was registered
            // for scope-exit destruction; hand its value out and
            // suppress that cleanup via the same stamp NRVO uses.
            // Without this the returned value aliases a buffer the
            // temp's dtor frees on unwind (#451 made that free
            // real — `string::substr`'s `return basic_string(...)`
            // was the canonical victim).
            if (!out->var_ref && expr
                && expr->kind == IrKind::Construct && expr->var_ref
                && ret_t && ret_t->kind == TypeKind::Struct) {
                out->var_ref = expr->var_ref;
            }
            // #469 (return leg) — a by-value class return whose
            // source is an EXISTING object (param, member, deref,
            // ref-returning call…) must run the copy ctor: the raw
            // bitwise copy aliases the source's owned buffers, and
            // once the source is destroyed (#451 makes delete real)
            // the returned value reads freed memory — the canonical
            // victim was `return s;` of a `const string&` param.
            // Genuine locals stay on the NRVO elision path above.
            // Classes without a callable copy ctor keep the bitwise
            // status quo.
            if (!out->var_ref && expr && current_fn_
                && ret_t && ret_t->kind == TypeKind::Struct
                && ret_t->class_def) {
                const bool lvalue_shape =
                    expr->kind == IrKind::VarRef
                    || expr->kind == IrKind::GlobalRef
                    || expr->kind == IrKind::FieldAccess
                    || expr->kind == IrKind::Subscript
                    || expr->kind == IrKind::Materialize
                    || (expr->kind == IrKind::UnaryOp
                        && expr->un_op == UnOp::Deref)
                    || (expr->type
                        && expr->type->kind == TypeKind::Reference);
                Function* cc = nullptr;
                if (lvalue_shape) {
                    std::vector<TypePtr> probe{
                        module_->types.struct_of(ret_t->class_def)};
                    cc = pick_constructor(ret_t->class_def, probe);
                    if (cc && !cc->body
                        && !(cc->ast_back
                             && cc->ast_back->kind == NodeKind::CtorDef
                             && !cc->ast_back->is_deleted)) {
                        cc = nullptr;   // not callable
                    }
                }
                if (cc) {
                    auto var = std::make_unique<Variable>();
                    std::string nm = "__retcpy_";
                    nm.append(std::to_string(temp_counter_++));
                    var->name = st_.intern(nm);
                    var->type = ret_t;
                    var->start_loc = n.start_loc;
                    var->ast_back = &n;
                    Variable* tmp = var.get();
                    // Deliberately NOT registered in block_locals_:
                    // the Return hands the temp's value out by move
                    // of ownership, exactly like the NRVO path — a
                    // scope-exit dtor here would free the buffers
                    // the caller just received.
                    current_fn_->locals.push_back(std::move(var));
                    auto blk = make_node(IrKind::ExprBlock, n);
                    blk->type = ret_t;
                    auto vd = make_node(IrKind::VarDecl, n);
                    vd->var_ref = tmp;
                    blk->children.push_back(std::move(vd));
                    auto call = make_node(IrKind::Call, n);
                    call->callee = cc;
                    call->type = module_->types.void_t();
                    auto tref = make_node(IrKind::VarRef, n);
                    tref->var_ref = tmp;
                    tref->type = ret_t;
                    auto taddr = make_node(IrKind::UnaryOp, n);
                    taddr->un_op = UnOp::AddrOf;
                    taddr->type = module_->types.pointer_to(ret_t);
                    taddr->children.push_back(std::move(tref));
                    call->children.push_back(std::move(taddr));
                    call->children.push_back(bind_ref(
                        std::move(expr),
                        module_->types.reference_to(ret_t), n));
                    auto stmt = make_node(IrKind::ExprStmt, n);
                    stmt->children.push_back(std::move(call));
                    blk->children.push_back(std::move(stmt));
                    auto rd = make_node(IrKind::LValueToRValue, n);
                    rd->type = ret_t;
                    auto tref2 = make_node(IrKind::VarRef, n);
                    tref2->var_ref = tmp;
                    tref2->type = ret_t;
                    rd->children.push_back(std::move(tref2));
                    blk->children.push_back(std::move(rd));
                    out->children.push_back(std::move(blk));
                    return wrap_return_with_post_checks(std::move(out), n);
                }
            }
            IrNodePtr rv = to_rvalue(std::move(expr));
            rv = promote_integral_if_needed(ret_t, std::move(rv), n);
            out->children.push_back(std::move(rv));
        }
    }
    return wrap_return_with_post_checks(std::move(out), n);
}

// C2 / P2900 — wrap a freshly-built `Return` IR node with the
// function's `post` contract checks. When at least one post clause
// exists the original Return becomes the tail of a synthetic Block:
//
//   { auto __post_result = <ret expr>;
//     ContractCheck(post-cond)*;
//     return __post_result; }
//
// Result-name posts (`post(r: cond)`) resolve `r` references inside
// `cond` to `__post_result` via a `var_map_` entry inserted before
// the cond is lowered. For void returns and ref-typed returns the
// capture step is skipped — checks run unconditionally before the
// original Return.
IrNodePtr Lowerer::wrap_return_with_post_checks(IrNodePtr ret_node,
                                                  const Node& n) {
    if (!current_fn_) return ret_node;
    bool has_post = false;
    for (const Node* cl : current_fn_->contract_clauses) {
        if (cl && cl->text == "post") { has_post = true; break; }
    }
    if (!has_post) return ret_node;

    auto wrapper = make_node(IrKind::Block, n);
    Variable* result_local = nullptr;
    TypePtr ret_t = current_fn_->return_type;
    const bool ret_is_void = !ret_t || ret_t->kind == TypeKind::Void;
    const bool ret_is_ref = ret_t && ret_t->kind == TypeKind::Reference;
    const bool has_value = !ret_node->children.empty()
                            && ret_node->children[0];
    // Capture the return value into a synthetic local only for
    // non-ref, non-void returns with an actual expression.
    if (has_value && !ret_is_void && !ret_is_ref) {
        if (!current_fn_->contract_result_local) {
            auto v = std::make_unique<Variable>();
            v->name = "__post_result";
            v->type = ret_t;
            v->start_loc = n.start_loc;
            current_fn_->contract_result_local = v.get();
            current_fn_->locals.push_back(std::move(v));
        }
        result_local = current_fn_->contract_result_local;
        // VarDecl __post_result = <ret expr>.
        auto vd = make_node(IrKind::VarDecl, n);
        vd->var_ref = result_local;
        vd->children.push_back(std::move(ret_node->children[0]));
        wrapper->children.push_back(std::move(vd));
        // Replace the return-value child with VarRef(__post_result).
        auto vr = make_node(IrKind::VarRef, n);
        vr->var_ref = result_local;
        vr->type = result_local->type;
        ret_node->children.clear();
        ret_node->children.push_back(std::move(vr));
        // The value was COPIED into __post_result, so the original
        // local must still be destroyed — drop the NRVO stamp.
        ret_node->var_ref = nullptr;
    }

    // Emit one ContractCheck per `post` clause.
    for (const Node* cl : current_fn_->contract_clauses) {
        if (!cl || cl->text != "post") continue;
        if (cl->children.empty()) continue;
        const Node& cond = *cl->children.back();
        // For the result-name form, map `r`'s Declaration to
        // __post_result. The binding NameRef sits at child[0] of
        // the clause; we find its Declaration via the cond's
        // bound scope.
        if (cl->children.size() == 2 && result_local) {
            const Node* binding = cl->children[0].get();
            if (binding && binding->kind == NodeKind::NameRef) {
                Scope* sc = st_.scope_for(&cond);
                if (sc) {
                    const auto* decls = sc->find_direct(binding->text);
                    if (decls && !decls->empty()) {
                        var_map_[decls->front()] = result_local;
                    }
                }
            }
        }
        auto check = make_node(IrKind::ContractCheck, *cl);
        check->int_value = 1;  // post
        check->text = st_.intern(render_contract_predicate(cond));
        check->children.push_back(to_rvalue(lower_expr(cond)));
        wrapper->children.push_back(std::move(check));
    }
    wrapper->children.push_back(std::move(ret_node));
    return wrapper;
}

// Build the complete destruction sequence for a class-typed
// local. The local is the most-derived object of its scope, so
// after `Call(~T)` we emit one `Call(~V)` per virtual base
// subobject in reverse construction order. Returns null when
// the local has no resolvable dtor — implicit-dtor synthesis
// populates one for every class, so a null here points at a
// synthesis miss.
IrNodePtr Lowerer::emit_local_dtor_call(Variable* local, const Node& src) {
    if (!local || !local->type
        || local->type->kind != TypeKind::Struct
        || !local->type->class_def) {
        return nullptr;
    }
    Class* cls = local->type->class_def;
    Function* dtor = find_dtor(cls);
    if (!dtor) return nullptr;
    auto fresh_local_lvalue = [&]() -> IrNodePtr {
        auto var_ref = make_node(IrKind::VarRef, src);
        var_ref->var_ref = local;
        var_ref->type = local->type;
        return var_ref;
    };
    return build_complete_destruction(
        cls, local->type, dtor, fresh_local_lvalue, src);
}

IrNodePtr Lowerer::lower_expr_stmt(const Node& n) {
    // `throw expr;` parses as ExprStmt(ThrowExpr(expr)). At
    // statement position we lower directly to IrKind::Throw so
    // the unwinding flows up through the interpreter's host-side
    // try/catch wrappers instead of being treated as a normal
    // expression. ThrowExpr inside a sub-expression (e.g. as a
    // ternary arm) still hits the lower_expr placeholder path —
    // a rare shape, deferred.
    if (n.children.size() == 1 && n.children[0]
        && n.children[0]->kind == NodeKind::ThrowExpr) {
        return lower_throw(*n.children[0]);
    }
    // Full-expression temp destruction (#460 follow-up): class-typed
    // prvalues materialised inside a bare expression statement
    // (assignment RHS, discarded call result, receiver of a method
    // chain) die at the END OF THIS STATEMENT, not at block exit.
    // Catch them in a private frame and emit their dtors on a wrap
    // Block. Only ExprStmt gets this treatment: its value is
    // discarded, so no reference can legitimately outlive the
    // statement (VarDecl init keeps block-end lifetime to preserve
    // `const T& r = f();` extension). Before the NRVO fix this
    // over-long lifetime was masked by the returned local's spurious
    // dtor; with elision in place an assignment from a by-value call
    // (`p = make_shared<T>(...)`) visibly leaked one strong ref
    // until block exit.
    block_locals_.emplace_back();
    auto out = make_node(IrKind::ExprStmt, n);
    if (!n.children.empty() && n.children[0]) {
        out->children.push_back(lower_expr(*n.children[0]));
    }
    auto& temps = block_locals_.back();
    if (temps.empty()) {
        block_locals_.pop_back();
        return out;
    }
    auto wrap = make_node(IrKind::Block, n);
    wrap->children.push_back(std::move(out));
    for (auto it = temps.rbegin(); it != temps.rend(); ++it) {
        if (auto dtor = emit_local_dtor_call(*it, n)) {
            wrap->cleanup.push_back(std::move(dtor));
        }
    }
    block_locals_.pop_back();
    return wrap;
}

IrNodePtr Lowerer::lower_throw(const Node& n) {
    auto out = make_node(IrKind::Throw, n);
    if (!n.children.empty() && n.children[0]) {
        auto operand = to_rvalue(lower_expr(*n.children[0]));
        out->type = operand->type;
        out->children.push_back(std::move(operand));
    }
    return out;
}

// Append per-element assignment IR for an array-typed lvalue prefix
// `lhs_prefix` (e.g. `Subscript(VarRef(v), k)`). When `elem_ast` is
// itself an `InitList` and `elem_type` is an array, recurse —
// emits nested `Subscript(Subscript(v, k), j) = e_kj` for 2D / N-D
// C-array brace-init like `int a[2][3] = {{1,2,3},{4,5,6}};`.
// Otherwise builds an `Assign(lhs_prefix, lower_expr(elem_ast))`
// ExprStmt.
void Lowerer::emit_array_assigns(IrNode& block,
                          const Node& elem_ast,
                          IrNodePtr lhs_prefix,
                          TypePtr elem_type,
                          const Node& src) {
    if (elem_ast.kind == NodeKind::InitList
        && elem_type
        && elem_type->kind == TypeKind::Array) {
        TypePtr inner_type = elem_type->array.elem;
        const std::uint32_t inner_len = elem_type->array.size;
        // Save lhs_prefix's IR layout so we can reproduce it per
        // sub-index. `lhs_prefix` is consumed once; subsequent
        // siblings re-build via the helper.
        auto build_prefix = [&]() -> IrNodePtr {
            // Deep-clone the Subscript/VarRef chain. Tree-IR nodes
            // own their children, so a structural clone is needed.
            std::function<IrNodePtr(const IrNode&)> clone =
                [&](const IrNode& n) -> IrNodePtr {
                auto out = make_node(n.kind, src);
                out->type = n.type;
                out->var_ref = n.var_ref;
                out->callee = n.callee;
                out->class_ref = n.class_ref;
                out->field_index = n.field_index;
                out->int_value = n.int_value;
                out->float_value = n.float_value;
                out->un_op = n.un_op;
                out->bin_op = n.bin_op;
                for (auto& c : n.children) {
                    if (c) out->children.push_back(clone(*c));
                }
                return out;
            };
            return clone(*lhs_prefix);
        };
        for (std::size_t j = 0;
             j < elem_ast.children.size() && j < inner_len; ++j) {
            const Node* sub_ast = elem_ast.children[j].get();
            if (!sub_ast) continue;
            auto subscript = make_node(IrKind::Subscript, src);
            subscript->type = inner_type;
            subscript->children.push_back(build_prefix());
            auto idx = make_node(IrKind::IntConst, src);
            idx->int_value = static_cast<std::int64_t>(j);
            idx->type = module_->types.int_t(32, true);
            subscript->children.push_back(std::move(idx));
            emit_array_assigns(block, *sub_ast,
                                std::move(subscript), inner_type, src);
        }
        return;
    }
    auto rhs = to_rvalue(lower_expr(elem_ast));
    if (!rhs) return;
    auto assign = make_node(IrKind::Assign, src);
    assign->type = elem_type;
    assign->children.push_back(std::move(lhs_prefix));
    assign->children.push_back(std::move(rhs));
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(assign));
    block.children.push_back(std::move(stmt));
}

IrNodePtr Lowerer::lower_var_decl(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "var-decl missing parts");
    const Node& name_n = *n.children[1];
    if (name_n.kind != NodeKind::NameRef) {
        return placeholder(n, "var-decl name not NameRef");
    }
    auto v = std::make_unique<Variable>();
    v->name = name_n.text;
    v->type = lower_type(*n.children[0]);
    // `int arr[] = {…};` — size-deduced array. `lower_type`
    // returns null for an `ArrayType` without an explicit size
    // child, so we lift the count from the InitList and synthesize
    // an Array type of that size. Without this the local stays
    // typed as `?` and any subscript / element-init lowering bails.
    if (!v->type
        && n.children[0]
        && n.children[0]->kind == NodeKind::ArrayType
        && !n.children[0]->children.empty()
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::InitList) {
        TypePtr elem = lower_type(*n.children[0]->children[0]);
        if (elem) {
            v->type = module_->types.array_of(
                elem,
                static_cast<std::uint32_t>(
                    n.children[2]->children.size()));
        }
    }
    v->start_loc = n.start_loc;
    v->ast_back = &n;
    Variable* v_ptr = v.get();
    current_fn_->locals.push_back(std::move(v));

    if (current_scope_) {
        const auto* decls = current_scope_->find_direct(name_n.text);
        if (decls) {
            for (Declaration* d : *decls) {
                if (d->ast_node == &n) {
                    var_map_[d] = v_ptr;
                    // C10 / P2795 — scan annotations for the
                    // [[indeterminate]] opt-out. Each annotation entry
                    // is an AttributeList; its children are the
                    // individual attributes (NameRef "indeterminate"
                    // or namespaced QualifiedName).
                    for (const Node* al : d->annotations) {
                        if (!al || al->kind != NodeKind::AttributeList) continue;
                        for (const auto& a : al->children) {
                            if (!a) continue;
                            std::string_view name;
                            if (a->kind == NodeKind::NameRef) {
                                name = a->text;
                            } else if (a->kind == NodeKind::QualifiedName
                                       && !a->children.empty()
                                       && a->children.back()
                                       && a->children.back()->kind == NodeKind::NameRef) {
                                name = a->children.back()->text;
                            }
                            if (name == "indeterminate") {
                                v_ptr->is_indeterminate = true;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }

    // Brace-init for class types: `Point p = {7, 13};` (aggregate)
    // or `Point p = {.x = 7};` (designated). Standard says aggregate
    // init: each top-level InitList element initialises the
    // corresponding field. Desugars at the IR level into a Block of
    // (default-init VarDecl, per-field Assigns). Fires even for a
    // single-element InitList (`One x{13}`) — without this the
    // generic init-path lowers `{13}` as a scalar IntConst and the
    // VarDecl stores `13` instead of a struct value.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::InitList) {
        // Empty brace `A a{}` — value-init. If the class has a
        // user-declared default ctor, call it; otherwise leave
        // the default-init VarDecl alone (storage already zeroed
        // via `default_value`).
        if (n.children[2]->children.empty()) {
            if (auto block = build_class_ctor_call_block(
                    n, v_ptr, *n.children[2])) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
            // Fall through to the generic VarDecl emission below.
        }
    }
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::InitList
        && !n.children[2]->children.empty()) {
        // `Pair p{Pair{3,4}}` — a single-element InitList whose
        // element is already of the variable's struct type is
        // copy-initialisation, not aggregate init. Without this
        // guard we'd try to assign the Pair element to field 0
        // (an int) and silently produce wrong IR. Probe the
        // element by lowering it: its type is the most reliable
        // signal we have. If it matches the variable's class, fall
        // through to the generic init path so the value flows
        // through `to_rvalue` and copy-constructs `p`.
        bool copy_init_single = false;
        const Node& il = *n.children[2];
        if (il.children.size() == 1 && il.children[0]) {
            IrNodePtr probe = lower_expr(*il.children[0]);
            if (probe && probe->type
                && probe->type->kind == TypeKind::Struct
                && probe->type->class_def == v_ptr->type->class_def) {
                copy_init_single = true;
            }
        }
        if (!copy_init_single) {
            // CB-47: when the variable IS itself
            // `std::initializer_list<E>`, synthesise backing
            // storage and bind the IL view directly. This shape
            // would otherwise tumble through the IL-ctor-call /
            // class-ctor-call / aggregate-init fallbacks (none
            // of which know how to populate the IL's `begin_` /
            // `size_` from a brace list) and end up as a bare
            // VarDecl with default-init storage.
            {
                const std::string_view cls_name =
                    v_ptr->type->class_def->name;
                if (cls_name.size() >= 17
                    && cls_name.substr(0, 17) == "initializer_list<") {
                    if (auto block = build_il_var_init_block(
                            n, v_ptr, *n.children[2])) {
                        if (!block_locals_.empty()) {
                            block_locals_.back().push_back(v_ptr);
                        }
                        return block;
                    }
                }
            }
            // [over.match.list]/1: for brace-init, a ctor taking
            // a single `initializer_list<E>` is preferred over
            // per-element matching. Build the IL value (backing
            // array + struct holding {begin_, size_}) and emit a
            // single-arg ctor call.
            {
                Class* il_cls = nullptr;
                if (Function* ctor =
                        pick_il_constructor(v_ptr->type->class_def,
                                              il_cls)) {
                    if (auto block = build_il_ctor_call_block(
                            n, v_ptr, *n.children[2], ctor, il_cls)) {
                        if (!block_locals_.empty()) {
                            block_locals_.back().push_back(v_ptr);
                        }
                        return block;
                    }
                }
            }
            // [dcl.init.list]/3.6: aggregate init is only valid
            // when T is an aggregate — and "aggregate" excludes
            // any class with a user-declared / user-provided
            // constructor. So when a matching ctor exists for
            // this arity, prefer the ctor-call path; only fall
            // back to aggregate when no user ctor matches.
            // `A(int p, int q) : x(p*2), y(q+100) {}` followed by
            // `A a{4, 5}` previously did aggregate (assigning
            // 4 / 5 directly into the fields) — silently
            // bypassing the ctor's logic. Now the matching
            // ctor runs and the user gets `x=8, y=105`.
            if (auto block = build_class_ctor_call_block(
                    n, v_ptr, *n.children[2])) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
            if (auto block =
                    build_class_brace_init_block(n, v_ptr, *n.children[2])) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
        }
    }
    // Paren-init for class types: `A a(8, 9);` parses as
    // `VarDecl(A, a, ParenGroup(ArgList(...)))`; `A a(7);`
    // (single arg) folds to `VarDecl(A, a, ParenExpr(IntegerLit
    // 7))` because the unary-paren rule fires before arg-list
    // can wrap. Both shapes need to land on the ctor-call path.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]) {
        const Node* init = n.children[2].get();
        // ArgList nested inside ParenGroup — `A a(8, 9)`.
        if (init->kind == NodeKind::ParenGroup
            && !init->children.empty()
            && init->children[0]
            && init->children[0]->kind == NodeKind::ArgList) {
            if (auto block = build_class_ctor_call_block(
                    n, v_ptr, *init->children[0])) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
        } else if (init->kind == NodeKind::ParenExpr
                    && !init->children.empty()
                    && init->children[0]) {
            // Single-arg `A a(7)` folds the inner expression as a
            // `ParenExpr`. The helper expects a node whose
            // children are the call args, so reuse the
            // ParenExpr's children list — its single child IS the
            // sole argument.
            if (auto block = build_class_ctor_call_block(
                    n, v_ptr, *init)) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
        }
    }
    // Multi-element brace-init for arrays: `int v[3] = {1, 2, 3};`,
    // including nested forms like `int v[2][3] = {{1,2,3},{4,5,6}};`
    // and trailing-elision shapes like `int v[3][2] = {{1,2}};`
    // (missing elements zero-init via `default_value`).
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Array
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::InitList) {
        const Node& init_list = *n.children[2];
        auto block = make_node(IrKind::Block, n);
        // 1. Default-init VarDecl — gives us the array's storage.
        auto vd = make_node(IrKind::VarDecl, n);
        vd->var_ref = v_ptr;
        block->children.push_back(std::move(vd));
        // 2. Per-element Assigns: subscript[i] = init_list[i].
        //    Standard rule [dcl.init.aggr]/4: missing trailing
        //    elements value-initialise — `default_value` already
        //    zero-inits all slots, so we only emit assigns for
        //    elements actually present.
        TypePtr elem_type = v_ptr->type->array.elem;
        // Build a `Subscript(VarRef(v), k)` lvalue prefix for
        // each top-level element. Nested InitList → recursive
        // subscript chain handled by `emit_array_assigns`.
        auto make_var_ref = [&]() {
            auto vr = make_node(IrKind::VarRef, n);
            vr->var_ref = v_ptr;
            vr->type = v_ptr->type;
            return vr;
        };
        for (std::size_t k = 0;
             k < init_list.children.size()
              && k < v_ptr->type->array.size;
             ++k) {
            const Node* elem_ast = init_list.children[k].get();
            if (!elem_ast) continue;
            auto subscript = make_node(IrKind::Subscript, n);
            subscript->type = elem_type;
            subscript->children.push_back(make_var_ref());
            {
                auto idx_const = make_node(IrKind::IntConst, n);
                idx_const->int_value = static_cast<std::int64_t>(k);
                idx_const->type = module_->types.int_t(32, true);
                subscript->children.push_back(std::move(idx_const));
            }
            emit_array_assigns(*block, *elem_ast,
                                std::move(subscript), elem_type, n);
        }
        return block;
    }

    // Default-init for class-typed variables with no initializer:
    // `C c;`. The standard ([dcl.init]/7.1) requires calling C's
    // default constructor; without this `C<int> c;` silently
    // skipped the ctor body — only `C<int> c{};` worked. Mirror
    // the empty-brace path: synthesise an empty InitList and let
    // `build_class_ctor_call_block` find the no-arg ctor. Falls
    // through to the bare VarDecl emit when no ctor matches
    // (aggregate / trivially-default-constructible types stay on
    // the zero-fill path). CB-116.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() == 2) {
        Node empty_init;
        empty_init.kind = NodeKind::InitList;
        empty_init.start_loc = n.start_loc;
        empty_init.end_loc = n.end_loc;
        if (auto block = build_class_ctor_call_block(
                n, v_ptr, empty_init)) {
            if (!block_locals_.empty()) {
                block_locals_.back().push_back(v_ptr);
            }
            return block;
        }
    }
    // CB-126 — copy-init form `C<T> q = expr;` where `expr` is a
    // bare NameRef to a same-class local. The init slot here is a
    // bare NameRef (not wrapped in InitList / ParenGroup /
    // ParenExpr — those shapes were handled above). The previous
    // fallback lowered `q` as a default-init slot with the init
    // rvalue bit-copied in, skipping the user-defined copy/move
    // ctor body and forcing every `shared_ptr<T> q = p;` site to
    // fail at runtime.
    //
    // Narrowing rationale:
    //   - NameRef only: copy-init from a non-NameRef (CallExpr,
    //     cast, operator chain, etc.) lowers through the generic
    //     path. Probing the type with `lower_expr` perturbs the
    //     binding-pass / template-instantiation caches and broke
    //     std/list's range-for desugaring; reading the source
    //     variable's IR type via `var_map_[resolved_decl]` avoids
    //     the side effect entirely.
    //   - Concrete ctor required: skips when `pick_constructor`
    //     can only fall back to `try_instantiate_ctor_template`
    //     (which misfires on templated forwarding-reference
    //     ctors like `reference_wrapper(U&&)`).
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::NameRef) {
        TypePtr probe_t = nullptr;
        if (const Declaration* d = n.children[2]->resolved_decl) {
            if (auto it = var_map_.find(d); it != var_map_.end()) {
                probe_t = it->second->type;
            }
        }
        if (probe_t && probe_t->kind == TypeKind::Reference) {
            probe_t = probe_t->pointee;
        }
        if (probe_t
            && probe_t->kind == TypeKind::Struct
            && probe_t->class_def == v_ptr->type->class_def) {
            Class* cls = v_ptr->type->class_def;
            TypePtr arg_ref_t = module_->types.reference_to(probe_t);
            std::vector<TypePtr> probe_args{arg_ref_t};
            Function* ctor = pick_constructor(cls, probe_args);
            if (ctor && ctor->ast_back) {
                Node args_holder;
                args_holder.kind = NodeKind::ArgList;
                args_holder.start_loc = n.start_loc;
                args_holder.end_loc = n.end_loc;
                args_holder.children.push_back(
                    deep_copy(*n.children[2]));
                if (auto block = build_class_ctor_call_block(
                        n, v_ptr, args_holder)) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
            }
        }
    }
    // CB-188 — copy-init `T t = call(...);` where the call returns
    // `T&` / `T&&` (the canonical `std::move(x)` shape, or any
    // factory returning a reference to a same-class object). The
    // previous fallback dropped the call's value into `t`'s slot
    // via `LValueToRValue(Call …)` — a raw memcpy of the referent
    // that skipped the move/copy ctor entirely, so the source and
    // destination ended up sharing heap-owned fields and tripped a
    // double-free at dtor time. Route through `pick_constructor` +
    // `build_class_ctor_call_block` so the right T(T&&) / T(const T&)
    // ctor fires. Restricted to the case where infer_type yields a
    // Reference to the SAME class as v_ptr — a different-class call
    // return goes through the converting-ctor branch below (CB-146 /
    // CB-183.d) or stays on the bare-copy path.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && (n.children[2]->kind == NodeKind::CallExpr
             // CB-187 — same shape via `static_cast<T&&>(x)` (the
             // pre-`std::move`-existed move-init idiom). After my
             // template-id-typed reference-suffix synthesis, the
             // RHS lowers as `NamedCast(ReferenceType(T), x)`;
             // `infer_type` peels the ReferenceType wrapper for
             // value-category purposes, so we have to inspect the
             // NamedCast's target type directly to recover the
             // reference-ness here. Same fix as CB-188 — route
             // through the ctor picker so `T(T&&)` fires.
             || n.children[2]->kind == NodeKind::NamedCast)) {
        TypePtr ret_t;
        if (n.children[2]->kind == NodeKind::NamedCast
            && !n.children[2]->children.empty()
            && n.children[2]->children[0]
            && n.children[2]->children[0]->kind
                    == NodeKind::ReferenceType) {
            ret_t = lower_type(*n.children[2]->children[0]);
        } else {
            NodePtr ret_t_ast = infer_type(*n.children[2], st_,
                                             current_scope_);
            ret_t = ret_t_ast ? lower_type(*ret_t_ast)
                              : TypePtr{};
        }
        if (ret_t && ret_t->kind == TypeKind::Reference) {
            TypePtr referent = ret_t->pointee;
            if (referent
                && referent->kind == TypeKind::Struct
                && referent->class_def == v_ptr->type->class_def) {
                Class* cls = v_ptr->type->class_def;
                TypePtr arg_ref_t =
                    module_->types.reference_to(referent);
                std::vector<TypePtr> probe_args{arg_ref_t};
                Function* ctor = pick_constructor(cls, probe_args);
                if (ctor && ctor->ast_back) {
                    Node args_holder;
                    args_holder.kind = NodeKind::ArgList;
                    args_holder.start_loc = n.start_loc;
                    args_holder.end_loc = n.end_loc;
                    args_holder.children.push_back(
                        deep_copy(*n.children[2]));
                    if (auto block = build_class_ctor_call_block(
                            n, v_ptr, args_holder)) {
                        if (!block_locals_.empty()) {
                            block_locals_.back().push_back(v_ptr);
                        }
                        return block;
                    }
                }
            }
        }
    }
    // CB-146 — copy-init `T a = expr;` where `expr` needs a converting
    // CONSTRUCTOR `T(U)` (e.g. `std::string s = "abc"` → `string(const
    // char*)`, or `S a = 5` → `S(int)`). The InitList / paren / empty /
    // same-class-NameRef shapes were all handled above; what reaches
    // here is a copy-init from a differently-typed expression. Without
    // this the init lowered to a bare `VarDecl(StringConst)` (the raw
    // literal stuffed into the struct slot), which the interpreter then
    // mis-dispatched into the primary template's `operator=`/ctor body
    // (unsubstituted `?` param), tripping "FieldAccess parent is not a
    // struct value". Wrap the init as a 1-arg ArgList and reuse the
    // ctor-call path; falls through when no ctor matches (so genuine
    // aggregate / conversion-operator cases keep their existing paths).
    // Restricted to a LITERAL initialiser (`"abc"`, `5`, `'c'`, …):
    // those are unambiguous conversion sources with no value-category
    // subtlety, so routing them through the ctor picker is safe.
    // Same-class / forwarding-ref copy-init (NameRef / CallExpr inits)
    // deliberately stays on the existing CB-126 / bare-copy paths —
    // routing them here would let a greedy `template<U> T(U&&)`
    // forwarding-ref ctor capture a same-class arg (regressing CB-72).
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && (n.children[2]->kind == NodeKind::StringLit
            || n.children[2]->kind == NodeKind::IntegerLit
            || n.children[2]->kind == NodeKind::FloatLit
            || n.children[2]->kind == NodeKind::CharLit
            || n.children[2]->kind == NodeKind::BoolLit)) {
        Node args_holder;
        args_holder.kind = NodeKind::ArgList;
        args_holder.start_loc = n.start_loc;
        args_holder.end_loc = n.end_loc;
        args_holder.children.push_back(deep_copy(*n.children[2]));
        if (auto block = build_class_ctor_call_block(n, v_ptr, args_holder)) {
            if (!block_locals_.empty()) {
                block_locals_.back().push_back(v_ptr);
            }
            return block;
        }
    }
    // CB-183.a — copy-init `T t = expr;` where `expr` is a NameRef
    // resolving to a DIFFERENT-typed entity (function name, non-class
    // variable, enumerator). Route through the ctor picker so a
    // converting templated ctor like `function<R(Args...)>(F)` fires
    // instead of stuffing the raw FuncAddr / int into the class
    // slot. Restricted to non-class sources so the CB-126 same-class
    // forwarding path (which uses copy/move semantics) keeps owning
    // `T s = other_T;` shapes.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::NameRef
        && n.children[2]->resolved_decl) {
        const Declaration* src = n.children[2]->resolved_decl;
        const bool src_is_class_typed =
            (src->kind == DeclKind::Variable
             && src->ast_node
             && !src->ast_node->children.empty()
             && src->ast_node->children[0]
             && src->ast_node->children[0]->kind == NodeKind::NameRef
             && src->ast_node->children[0]->resolved_decl
             && src->ast_node->children[0]->resolved_decl
                  == v_ptr->type->class_def->ast_back->resolved_decl);
        if (!src_is_class_typed
            && (src->kind == DeclKind::Function
                || src->kind == DeclKind::Variable
                || src->kind == DeclKind::Enumerator)) {
            Node args_holder;
            args_holder.kind = NodeKind::ArgList;
            args_holder.start_loc = n.start_loc;
            args_holder.end_loc = n.end_loc;
            args_holder.children.push_back(deep_copy(*n.children[2]));
            if (auto block = build_class_ctor_call_block(n, v_ptr,
                                                          args_holder)) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
        }
    }
    // CB-183.d — copy-init `T t = lambda;` where the lambda is a
    // closure-class temporary. Route through the ctor picker so a
    // converting templated ctor like `function<R(Args...)>(F)`
    // fires (F=closure type) instead of dropping the closure value
    // directly into the target's slot.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && n.children.size() >= 3
        && n.children[2]
        && n.children[2]->kind == NodeKind::LambdaExpr) {
        Node args_holder;
        args_holder.kind = NodeKind::ArgList;
        args_holder.start_loc = n.start_loc;
        args_holder.end_loc = n.end_loc;
        args_holder.children.push_back(deep_copy(*n.children[2]));
        if (auto block = build_class_ctor_call_block(n, v_ptr,
                                                      args_holder)) {
            if (!block_locals_.empty()) {
                block_locals_.back().push_back(v_ptr);
            }
            return block;
        }
    }
    auto out = make_node(IrKind::VarDecl, n);
    out->var_ref = v_ptr;
    if (n.children.size() >= 3 && n.children[2]) {
        // `std::initializer_list<T> il = {…}` — we have no
        // backing-storage synthesis at the IR level yet, so a
        // multi-element brace init would land as a placeholder.
        // Emit a bare VarDecl (default-init) instead — the
        // static_assert path reads through `substitute_constexpr_
        // locals` and handles `.size()` / `.begin()` / subscript
        // off the InitList directly, so the runtime slot's value
        // doesn't matter for compile-time checks. Runtime uses
        // would still hit a placeholder if the variable is read,
        // making the limitation visible at the read site.
        const Node& init_ast = *n.children[2];
        // Peel `const` / `volatile` wrapper to find the
        // underlying `TemplateId initializer_list<…>` — `auto`
        // deduction adds a `QualifiedType const` shell, but the
        // backing-storage gap is the same either way.
        const Node* ty_probe = n.children[0].get();
        while (ty_probe
                && ty_probe->kind == NodeKind::QualifiedType
                && !ty_probe->children.empty()) {
            ty_probe = ty_probe->children[0].get();
        }
        auto template_head_leaf = [](const Node* tid) -> const Node* {
            // The head of a TemplateId is either a bare NameRef
            // (`initializer_list<E>`) or a QualifiedName whose
            // last component names the template
            // (`std::initializer_list<E>`). Peel to the trailing
            // NameRef.
            if (!tid || tid->kind != NodeKind::TemplateId
                || tid->children.empty()
                || !tid->children[0]) return nullptr;
            const Node* head = tid->children[0].get();
            if (head->kind == NodeKind::NameRef) return head;
            if (head->kind == NodeKind::QualifiedName
                && !head->children.empty()
                && head->children.back()
                && head->children.back()->kind == NodeKind::NameRef) {
                return head->children.back().get();
            }
            return nullptr;
        };
        const Node* il_leaf = template_head_leaf(ty_probe);
        const bool il_var = il_leaf
            && il_leaf->text == "initializer_list"
            && init_ast.kind == NodeKind::InitList
            && init_ast.children.size() >= 1;
        if (il_var
            && v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
            && v_ptr->type->class_def) {
            if (auto block = build_il_var_init_block(
                    n, v_ptr, init_ast)) {
                if (!block_locals_.empty()) {
                    block_locals_.back().push_back(v_ptr);
                }
                return block;
            }
        }
        if (!il_var) {
            auto init = lower_expr(*n.children[2]);
            // Captureless lambda → function pointer conversion
            // (C++11). When the destination is a `Pointer(Function)`
            // and the source is a closure-class lvalue whose
            // operator() body doesn't depend on `this` (no
            // captures, no `[*this]`), the standard provides an
            // implicit conversion to a static function pointer.
            // The IR-side trick is simple: take the closure's
            // operator() function as a `FuncAddr`. The call site
            // routes through the function-pointer call path,
            // which lower_call_expr emits without a `this` arg —
            // matching what the captureless body expects.
            if (v_ptr->type
                && v_ptr->type->kind == TypeKind::Pointer
                && v_ptr->type->pointee
                && v_ptr->type->pointee->kind == TypeKind::Function
                && init && init->type
                && init->type->kind == TypeKind::Struct
                && init->type->class_def
                && (init->kind == IrKind::VarRef
                     || init->kind == IrKind::Construct)) {
                Class* cls = init->type->class_def;
                if (cls->fields.empty()) {
                    // Captureless — find the operator() method
                    // and emit its address.
                    bool ambig = false;
                    Function* method = find_method(
                        cls, std::string_view("operator()"),
                        ambig, /*receiver_is_const=*/false);
                    if (method) {
                        auto out_addr = make_node(IrKind::FuncAddr, n);
                        out_addr->callee = method;
                        // Build the function-pointer type: same
                        // return / param shape as the method
                        // (minus `this`).
                        std::vector<TypePtr> param_types;
                        for (std::size_t i = 1;
                             i < method->params.size(); ++i) {
                            if (method->params[i]) {
                                param_types.push_back(
                                    method->params[i]->type);
                            }
                        }
                        TypePtr fn_t = module_->types.function_of(
                            method->return_type, param_types);
                        out_addr->type =
                            module_->types.pointer_to(fn_t);
                        init = std::move(out_addr);
                    }
                }
            }
            // User-defined conversion T → primitive when init is a
            // class-typed prvalue / lvalue and the var is a builtin
            // (int / bool / float / pointer / …). The class's
            // conversion operator (synthesised by
            // `conversion-op-decl`) has a name like `operator int` /
            // `operator bool` / `operator value_type` (alias target).
            // Iterate the class's methods and pick any whose name
            // starts with `operator ` AND whose return type lowers
            // compatible with `v_ptr->type`. Materialise the init,
            // then emit `Call(op, &temp)`. CB-54; pointer arm added
            // for CB-196 (`operator T*()` on `atomic<T*>`).
            if (init && init->type
                && init->type->kind == TypeKind::Struct
                && init->type->class_def
                && v_ptr->type
                && (v_ptr->type->kind == TypeKind::Int
                     || v_ptr->type->kind == TypeKind::Bool
                     || v_ptr->type->kind == TypeKind::Float
                     || v_ptr->type->kind == TypeKind::Pointer)) {
                Class* cls = init->type->class_def;
                Function* op_fn = nullptr;
                for (Function* m : cls->methods) {
                    if (!m || m->owning_class != cls) continue;
                    if (m->name.size() < 9) continue;
                    if (m->name.substr(0, 9) != "operator ") continue;
                    if (m->name == "operator()"
                        || m->name == "operator=") continue;
                    if (!m->return_type) continue;
                    if (m->return_type->kind != v_ptr->type->kind) continue;
                    if (m->return_type->kind == TypeKind::Int
                        && m->return_type->int_.bits
                              != v_ptr->type->int_.bits) continue;
                    if (m->return_type->kind == TypeKind::Pointer) {
                        // Pointee identity check — `operator int*()`
                        // and `operator double*()` on the same class
                        // would both kind-match but only the one
                        // whose pointee matches the variable is the
                        // correct conversion.
                        if (!m->return_type->pointee
                            || !v_ptr->type->pointee) continue;
                        if (m->return_type->pointee->kind
                              != v_ptr->type->pointee->kind) continue;
                        if (m->return_type->pointee->kind == TypeKind::Int
                            && m->return_type->pointee->int_.bits
                                  != v_ptr->type->pointee->int_.bits) continue;
                    }
                    op_fn = m; break;
                }
                if (op_fn) {
                    init = materialize_if_class_prvalue(
                        std::move(init), n);
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type = module_->types.pointer_to(
                        module_->types.struct_of(cls));
                    this_addr->children.push_back(std::move(init));
                    auto call = make_node(IrKind::Call, n);
                    call->callee = op_fn;
                    call->type = op_fn->return_type;
                    call->children.push_back(std::move(this_addr));
                    init = std::move(call);
                }
            }
            // CB-159 — user-defined conversion T → other class type
            // U via `operator U()` on T. Mirrors the class→primitive
            // path above but matches by `operator <U-class-name>`
            // and the method's struct return type. Skip when the
            // source and target are the same class (regular copy)
            // or when the target is a base/derived (slicing /
            // up-cast handled elsewhere). Required by chrono
            // `year_month_day → sys_days` and similar named-type
            // converters.
            if (init && init->type
                && init->type->kind == TypeKind::Struct
                && init->type->class_def
                && v_ptr->type
                && v_ptr->type->kind == TypeKind::Struct
                && v_ptr->type->class_def
                && init->type->class_def != v_ptr->type->class_def) {
                Class* src_cls = init->type->class_def;
                Class* dst_cls = v_ptr->type->class_def;
                std::string want = "operator ";
                want.append(dst_cls->name.data(), dst_cls->name.size());
                Function* op_fn = nullptr;
                for (Function* m : src_cls->methods) {
                    if (!m || m->owning_class != src_cls) continue;
                    if (m->name != want) continue;
                    if (!m->return_type
                        || m->return_type->kind != TypeKind::Struct
                        || m->return_type->class_def != dst_cls) continue;
                    op_fn = m; break;
                }
                if (op_fn) {
                    init = materialize_if_class_prvalue(
                        std::move(init), n);
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type = module_->types.pointer_to(
                        module_->types.struct_of(src_cls));
                    this_addr->children.push_back(std::move(init));
                    auto call = make_node(IrKind::Call, n);
                    call->callee = op_fn;
                    call->type = op_fn->return_type;
                    call->children.push_back(std::move(this_addr));
                    init = std::move(call);
                }
            }
            const bool is_ref = v_ptr->type
                && v_ptr->type->kind == TypeKind::Reference;
            if (is_ref) {
                out->children.push_back(
                    bind_ref(std::move(init), v_ptr->type, n));
            } else {
                IrNodePtr rv = to_rvalue(std::move(init));
                rv = promote_integral_if_needed(v_ptr->type, std::move(rv), n);
                out->children.push_back(std::move(rv));
            }
        }
    }
    // Register the local with the current Block so its dtor fires
    // at scope exit. Reference locals don't own their referent and
    // are excluded — the bound object's owner runs its own dtor.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && !block_locals_.empty()) {
        block_locals_.back().push_back(v_ptr);
    }
    return out;
}

// Per-arg compatibility score against a ctor's user param at
// index `param_idx` (skipping the synth `this`). Higher = better.
// Returns -1 to reject (param's type is known and incompatible).
int Lowerer::ctor_param_score(const Function& ctor,
                      std::size_t param_idx,
                      const TypePtr& arg_type) {
    if (param_idx + 1 >= ctor.params.size()) return -1;
    const Variable& pv = *ctor.params[param_idx + 1];
    TypePtr pt = pv.type;
    // Peel one level of reference on BOTH sides: `const T&` /
    // `T&&` params bind to a T arg, and an arg coming from a
    // ref-returning expression (`static_cast<T&&>(x)`) carries
    // a `Reference` type slot that we likewise need to peel
    // before comparing.
    if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
    TypePtr at = arg_type;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    // The param type didn't lower (carries the class instance's
    // own self-reference, e.g. `const vector&` inside `vector`,
    // where lower_type returns `Reference(nullptr)`). Fall back
    // to AST inspection: read the param-decl's type AST and look
    // for a NameRef matching the arg's class / BuiltinType
    // matching the arg's builtin kind.
    if (!pt && pv.ast_back
        && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]) {
        const Node* pty = pv.ast_back->children[0].get();
        // Peel QualifiedType (const / volatile) + ReferenceType.
        while (pty && (pty->kind == NodeKind::QualifiedType
                       || pty->kind == NodeKind::ReferenceType)) {
            if (pty->children.empty()) break;
            pty = pty->children[0].get();
        }
        if (!pty) return 1;
        // nullptr_t (the `using nullptr_t = decltype(nullptr);`
        // alias from <cstddef>) is structurally a NameRef whose
        // resolved decl is a UsingAliasDecl wrapping a DecltypeExpr
        // over a NullPtrLit. Without recognising this shape,
        // ctor_param_score's fallback would return its "conservative
        // accept" score 1 for any pointer/builtin arg — letting an
        // `unique_ptr(nullptr_t)` ctor falsely match `new int[3]`
        // (Pointer arg) and shadowing the template-ctor fallback that
        // would otherwise materialise `template<class U> unique_ptr(U
        // p)`. Detect the shape explicitly and only accept arg types
        // that nullptr can convert to: BuiltinType(Nullptr) (literal
        // nullptr), or — degenerately — a Pointer whose pointee is
        // void (matches the "compatible with nullptr literal" rule
        // without claiming arbitrary pointers as good matches).
        // CB-130 residual.
        auto is_nullptr_t_alias = [](const Node* nr) -> bool {
            if (!nr || nr->kind != NodeKind::NameRef) return false;
            const Declaration* d = nr->resolved_decl;
            if (!d || !d->ast_node) return false;
            if (d->ast_node->kind != NodeKind::UsingAliasDecl) return false;
            if (d->ast_node->children.size() < 2) return false;
            const Node* target = d->ast_node->children[1].get();
            if (!target) return false;
            // Strip aliases / qualifiers conservatively — at most one
            // level here. The pattern we care about is exactly
            // `decltype(nullptr)` as the alias target.
            if (target->kind != NodeKind::DecltypeExpr) return false;
            if (target->children.empty() || !target->children[0]) {
                return false;
            }
            return target->children[0]->kind == NodeKind::NullPtrLit;
        };
        if (is_nullptr_t_alias(pty)) {
            if (at && at->kind == TypeKind::Int && at->int_.bits == 0) {
                // BuiltinType(Nullptr) lowers to a zero-bit Int sentinel
                // in cpplet's IR. Exact-match for the nullptr literal.
                return 70;
            }
            // Any other arg type fails to bind to nullptr_t.
            return -1;
        }
        if (pty->kind == NodeKind::NameRef && at
            && at->kind == TypeKind::Struct
            && at->class_def) {
            std::string_view cn = at->class_def->name;
            // Same leaf identifier or matching full-instance
            // name prefix (`vector<int, allocator<int>>` vs
            // `vector`). NameRef text is the unsubstituted
            // primary's identifier; compare its prefix.
            if (cn.size() >= pty->text.size()
                && cn.substr(0, pty->text.size()) == pty->text) {
                return 90;
            }
            return -1;
        }
        // CB-180 — param is the SELF-class type. Inside `class T {
        // T(const T&); }`, the param's NameRef text matches the
        // owning class's name AND its lowered type comes back as
        // `Reference(nullptr)` (self-class not lowered yet at ctor-
        // decl time). When the call-site arg is anything other than
        // a Struct, no implicit conversion exists — reject so the
        // overload picker doesn't fall through to "conservative
        // accept = 1" and crown the deleted copy ctor over a sibling
        // template ctor. Without this, `std::thread t(&worker)`
        // picks `thread(const thread&) = delete` over the templated
        // `thread(F&&)`.
        if (pty->kind == NodeKind::NameRef
            && ctor.owning_class) {
            std::string_view cn = ctor.owning_class->name;
            if (cn.size() >= pty->text.size()
                && cn.substr(0, pty->text.size()) == pty->text) {
                return -1;
            }
        }
        if (pty->kind == NodeKind::BuiltinType && at
            && (at->kind == TypeKind::Int
                || at->kind == TypeKind::Float
                || at->kind == TypeKind::Bool)) {
            return 50;
        }
        // Conservative: param-type AST in a shape we don't yet
        // analyze (PointerType, TemplateId, etc.). Accept with
        // low score so unambiguous matches still win.
        return 1;
    }
    if (!pt) return 1;
    if (!at) return 1;
    // Both lowered. Compare structurally.
    if (pt->kind == TypeKind::Struct
        && at->kind == TypeKind::Struct
        && pt->class_def
        && pt->class_def == at->class_def) {
        // Disambiguate copy vs move ctor: cpplet's IR collapses
        // both `T&` and `T&&` to `TypeKind::Reference`, so we
        // peek the param-decl AST's `ReferenceType.punct_id` to
        // tell lvalue-ref (`&` = `Amp`) from rvalue-ref (`&&` =
        // `LogicalAnd`). The arg's value category isn't tracked
        // by the IR either; preferring lvalue-ref param matches
        // the C++ rule for the common lvalue-arg case, and
        // rvalue-arg call sites can still be supported once
        // value-category tracking lands.
        bool is_rvalue_ref = pv.is_rvalue_ref_param;  // synthesized
                                                       // move ctor (#466)
        if (!is_rvalue_ref && pv.ast_back
            && !pv.ast_back->children.empty()
            && pv.ast_back->children[0]) {
            const Node* pty = pv.ast_back->children[0].get();
            if (pty && pty->kind == NodeKind::ReferenceType
                && pty->punct_id == PunctuatorId::LogicalAnd) {
                is_rvalue_ref = true;
            }
        }
        // Detect xvalue / rref-producing arg: the un-peeled
        // arg type is `Reference(Struct)`, signalling a
        // `static_cast<T&&>(...)` or a ref-returning call's
        // result. In that case prefer the move ctor; otherwise
        // (plain Struct lvalue) prefer the copy ctor.
        const bool arg_is_rref = arg_type
            && arg_type->kind == TypeKind::Reference;
        if (is_rvalue_ref) {
            return arg_is_rref ? 110 : 80;
        }
        return arg_is_rref ? 90 : 100;
    }
    if (pt->kind == TypeKind::Struct
        && at->kind != TypeKind::Struct) {
        return -1;
    }
    if (at->kind == TypeKind::Struct
        && pt->kind != TypeKind::Struct) {
        return -1;
    }
    // Both Struct but DIFFERENT classes — no concrete ctor takes
    // `array<int,4>&` and binds via `const span&` etc. Reject so
    // the template-ctor fallback (`try_instantiate_ctor_template`)
    // gets a chance. CB-49 — `span<int> s(a)` where `a: array<int,
    // 4>` previously picked the copy ctor here, leaving the
    // matching `template<class U, size_t N> span(array<U,N>&)`
    // ctor uninstantiated.
    if (pt->kind == TypeKind::Struct
        && at->kind == TypeKind::Struct) {
        // The earlier same-class branch at line 1038 already
        // returned for matching classes; reaching here means
        // pt->class_def != at->class_def.
        return -1;
    }
    // Both builtin / pointer — trust the builtin conversion path.
    // Tie-break by param's `&&` form so a dual-ctor primitive shape
    // `H(const T&) + H(T&&)` instantiated as `H<int> h(42);` doesn't
    // score-tie and fall through to the broken "stuff IntConst into
    // struct slot" fallback. Both bodies are observationally
    // equivalent for primitives — `T&& v ; s = static_cast<T&&>(v)`
    // and `const T& v ; s = v` both copy the int value — so picking
    // the `&&` form deterministically lands a working ctor. CB-88.
    if (pt->kind == at->kind) {
        auto is_rvalue_ref_param = [&] {
            return pv.is_rvalue_ref_param
                || (pv.ast_back
                    && !pv.ast_back->children.empty()
                    && pv.ast_back->children[0]
                    && pv.ast_back->children[0]->kind
                            == NodeKind::ReferenceType
                    && pv.ast_back->children[0]->punct_id
                            == PunctuatorId::LogicalAnd);
        };
        // Tie-break by exact integer/float-width match — for a
        // partial-spec ctor pair `V(const T0&)` / `V(const T1&)`
        // with `T0=int, T1=long`, an `int` arg must prefer the T0
        // overload (exact width) over the T1 one (would require a
        // widening conversion). Without this both score 60 and
        // `pick_constructor` bails as ambiguous, leaving the
        // var-decl on the bare-init fallback. CB-115.
        const bool exact_width =
            (pt->kind == TypeKind::Int
             && pt->int_.bits == at->int_.bits
             && pt->int_.sgn == at->int_.sgn)
            || (pt->kind == TypeKind::Float
                && pt->float_.bits == at->float_.bits);
        if (exact_width) {
            // Within the exact-width band the existing CB-88
            // tiebreak still applies: prefer the `&&` form when a
            // dual-ctor primitive shape `H(const T&) + H(T&&)`
            // lands here with both same-width matches.
            return is_rvalue_ref_param() ? 66 : 65;
        }
        if (is_rvalue_ref_param()) return 61;
        return 60;
    }
    // A pointer argument can't implicitly convert to an arithmetic
    // parameter (C++ has no pointer→integer/float conversion without
    // an explicit cast). Reject so a non-template `(size_type, const
    // T&)` ctor loses to an exact-match `template<class It>(It, It)`
    // for a `(ptr, ptr)` call. CB-165.
    if (at->kind == TypeKind::Pointer
        && (pt->kind == TypeKind::Int
            || pt->kind == TypeKind::Float
            || pt->kind == TypeKind::Bool)) {
        return -1;
    }
    return 30;
}

// Lower `auto [a, b, …] = init;` per [dcl.struct.bind]. The
// produced IR is a Block:
//   1. A hidden `__sb_N` local of the initializer's type — copies
//      the source value (or binds it as a reference when the
//      binding-decl uses `auto&` / `const auto&`).
//   2. One reference-typed local per binding name. Each is
//      initialised with `AddrOf(FieldAccess(__sb, i))` for class
//      sources or `AddrOf(Subscript(__sb, i))` for array sources,
//      so reading / writing the binding flows through to the
//      element. Bindings stay references uniformly; the source-
//      level `auto` vs `auto&` distinction is captured by what
//      `__sb` holds (copy vs reference).
IrNodePtr Lowerer::lower_structured_binding_decl(const Node& n) {
    if (n.children.size() < 3) {
        return placeholder(n, "structured-binding: missing parts");
    }
    const Node& type_spec = *n.children[0];
    const Node& bracket = *n.children[1];
    const Node& init_ast = *n.children[2];
    if (bracket.kind != NodeKind::BracketGroup) {
        return placeholder(n, "structured-binding: bracket missing");
    }

    // Lower the initializer. For `auto&` / `const auto&` the
    // synthesized `__sb` binds as a reference; for plain `auto`
    // it copies. We detect the reference form by walking the
    // type spec for a ReferenceType wrapper.
    IrNodePtr init_ir = lower_expr(init_ast);
    if (!init_ir) {
        return placeholder(n, "structured-binding: init didn't lower");
    }
    bool wants_ref = type_spec_has_reference(type_spec);
    TypePtr src_type = init_ir->type;
    if (!src_type) {
        return placeholder(n, "structured-binding: init has no type");
    }
    // Resolve the source's class (for aggregate decomposition)
    // or its element type (for array decomposition).
    Class* src_class = nullptr;
    TypePtr array_elem = nullptr;
    std::uint32_t array_size = 0;
    if (src_type->kind == TypeKind::Struct) {
        src_class = src_type->class_def;
    } else if (src_type->kind == TypeKind::Array) {
        array_elem = src_type->array.elem;
        array_size = src_type->array.size;
        // Arrays aren't value-copyable in cpplet's runtime model
        // (`to_rvalue` decays them to pointers). Force the
        // hidden `__sb` to bind by reference so its storage
        // stays array-shaped and Subscript indexes through it
        // directly. The user-level `auto` vs `auto&` distinction
        // is invisible here — bindings still alias the source.
        wants_ref = true;
    } else {
        return placeholder(n, "structured-binding: source isn't a "
                               "class aggregate or built-in array");
    }

    auto wrap_block = make_node(IrKind::Block, n);

    // Build the hidden `__sb` local.
    std::string sb_name = "__sb_";
    sb_name.append(std::to_string(temp_counter_++));
    auto sb_var = std::make_unique<Variable>();
    sb_var->name = st_.intern(sb_name);
    sb_var->type = wants_ref
                        ? module_->types.reference_to(src_type)
                        : src_type;
    sb_var->start_loc = n.start_loc;
    sb_var->ast_back = &n;
    Variable* sb_ptr = sb_var.get();
    current_fn_->locals.push_back(std::move(sb_var));
    // Stack-class temps get their dtor run at scope exit — same
    // path the regular `lower_var_decl` walks for class locals.
    if (!wants_ref
        && sb_ptr->type
        && sb_ptr->type->kind == TypeKind::Struct
        && sb_ptr->type->class_def
        && !block_locals_.empty()) {
        block_locals_.back().push_back(sb_ptr);
    }

    // `VarDecl(__sb) = bind/copy of init`.
    auto sb_decl = make_node(IrKind::VarDecl, n);
    sb_decl->var_ref = sb_ptr;
    sb_decl->children.push_back(wants_ref
        ? bind_ref(std::move(init_ir), sb_ptr->type, n)
        : to_rvalue(std::move(init_ir)));
    wrap_block->children.push_back(std::move(sb_decl));

    // For class sources, locate the own-field slots in the
    // class's complete layout — bindings address each in order.
    // `field_origin` is meant to be parallel to `fields` but a
    // partially-materialised template instance can have a
    // shorter `field_origin` vector; bound the iteration to the
    // shorter of the two so the indexed access stays safe.
    std::vector<std::size_t> own_slots;
    if (src_class) {
        const std::size_t n_pair =
            std::min(src_class->fields.size(),
                      src_class->field_origin.size());
        for (std::size_t k = 0; k < n_pair; ++k) {
            if (src_class->field_origin[k] == src_class) {
                own_slots.push_back(k);
            }
        }
    }

    // Iterate binding names and emit a reference-typed local per
    // position. Each binding's Declaration carries the field's
    // type via `synthesized_type` (set by scope-builder).
    std::size_t bind_idx = 0;
    for (const auto& c : bracket.children) {
        if (!c || c->kind != NodeKind::NameRef) continue;
        // Find the binding's Declaration in scope so we can
        // register the IR Variable in `var_map_` keyed by it.
        Declaration* decl = nullptr;
        if (current_scope_) {
            const auto* hit = current_scope_->find_direct(c->text);
            if (hit) {
                for (Declaration* d : *hit) {
                    if (d->ast_node == &n) { decl = d; break; }
                }
            }
        }
        // Element type comes from the source: own-field type for
        // class, element type for array.
        TypePtr elem_type = nullptr;
        if (src_class) {
            if (bind_idx < own_slots.size()) {
                elem_type = src_class->fields[own_slots[bind_idx]].type;
            }
        } else if (array_elem) {
            if (bind_idx < array_size) elem_type = array_elem;
        }
        if (!elem_type) {
            ++bind_idx;
            continue;
        }
        TypePtr ref_type = module_->types.reference_to(elem_type);

        auto bvar = std::make_unique<Variable>();
        bvar->name = c->text;
        bvar->type = ref_type;
        bvar->start_loc = c->start_loc;
        bvar->ast_back = &n;
        Variable* bvar_ptr = bvar.get();
        current_fn_->locals.push_back(std::move(bvar));
        if (decl) var_map_[decl] = bvar_ptr;

        // Build `AddrOf(<element-lvalue>)` for the binding's
        // initialiser. Class: FieldAccess on __sb's deref; array:
        // Subscript. The IR-level type on the VarRef matches the
        // shape the interpreter will see after `place_of` auto-
        // derefs a reference — Subscript / FieldAccess branch on
        // this static type to pick the right access path.
        auto sb_ref = make_node(IrKind::VarRef, n);
        sb_ref->var_ref = sb_ptr;
        TypePtr ref_static_type = sb_ptr->type;
        if (ref_static_type
            && ref_static_type->kind == TypeKind::Reference
            && ref_static_type->pointee) {
            ref_static_type = ref_static_type->pointee;
        }
        sb_ref->type = ref_static_type;

        IrNodePtr element;
        if (src_class) {
            auto fa = make_node(IrKind::FieldAccess, n);
            fa->class_ref = src_class;
            fa->field_index = static_cast<std::uint32_t>(
                own_slots[bind_idx]);
            fa->type = elem_type;
            fa->children.push_back(std::move(sb_ref));
            element = std::move(fa);
        } else {
            auto sub = make_node(IrKind::Subscript, n);
            sub->type = elem_type;
            sub->children.push_back(std::move(sb_ref));
            auto idx = make_node(IrKind::IntConst, n);
            idx->type = module_->types.int_t(32, true);
            idx->int_value = static_cast<std::int64_t>(bind_idx);
            sub->children.push_back(std::move(idx));
            element = std::move(sub);
        }
        auto addr = make_node(IrKind::UnaryOp, n);
        addr->un_op = UnOp::AddrOf;
        addr->type = ref_type;
        addr->children.push_back(std::move(element));

        auto bdecl = make_node(IrKind::VarDecl, n);
        bdecl->var_ref = bvar_ptr;
        bdecl->children.push_back(std::move(addr));
        wrap_block->children.push_back(std::move(bdecl));

        ++bind_idx;
    }
    return wrap_block;
}

// C2 / P2900 P12 — best-effort source-text reconstruction for a
// contract predicate AST. Used as the `comment` field of the
// `contract_violation` object; renders the common Expr shapes
// (literal / NameRef / member access / binary / unary / call /
// paren) and falls back to a placeholder for anything else.
std::string Lowerer::render_contract_predicate(const Node& n) {
    auto bin = [&](std::string_view op) {
        std::string out;
        if (n.children.size() >= 2 && n.children[0] && n.children[1]) {
            out = render_contract_predicate(*n.children[0]);
            out += ' ';
            out.append(op.data(), op.size());
            out += ' ';
            out += render_contract_predicate(*n.children[1]);
        }
        return out;
    };
    switch (n.kind) {
        case NodeKind::IntegerLit:
            return std::to_string(n.int_value);
        case NodeKind::BoolLit:
            return (n.keyword_id == KeywordId::True) ? "true" : "false";
        case NodeKind::CharLit:
        case NodeKind::FloatLit:
        case NodeKind::StringLit:
        case NodeKind::NullPtrLit:
        case NodeKind::NameRef:
            return std::string(n.text);
        case NodeKind::QualifiedName: {
            std::string out;
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                if (!n.children[i]) continue;
                if (i) out += "::";
                out += render_contract_predicate(*n.children[i]);
            }
            return out;
        }
        case NodeKind::ParenExpr:
            if (!n.children.empty() && n.children[0]) {
                return "(" + render_contract_predicate(*n.children[0]) + ")";
            }
            return "()";
        case NodeKind::UnaryOp: {
            std::string op;
            switch (n.punct_id) {
                case PunctuatorId::Minus:       op = "-"; break;
                case PunctuatorId::Plus:        op = "+"; break;
                case PunctuatorId::LogicalNot:  op = "!"; break;
                case PunctuatorId::Tilde:       op = "~"; break;
                case PunctuatorId::Amp:         op = "&"; break;
                case PunctuatorId::Star:        op = "*"; break;
                case PunctuatorId::PlusPlus:    op = "++"; break;
                case PunctuatorId::MinusMinus:  op = "--"; break;
                default: op = "?"; break;
            }
            if (!n.children.empty() && n.children[0]) {
                return op + render_contract_predicate(*n.children[0]);
            }
            return op;
        }
        case NodeKind::BinaryOp:
            switch (n.punct_id) {
                case PunctuatorId::Plus:        return bin("+");
                case PunctuatorId::Minus:       return bin("-");
                case PunctuatorId::Star:        return bin("*");
                case PunctuatorId::Slash:       return bin("/");
                case PunctuatorId::Percent:     return bin("%");
                case PunctuatorId::Equal:        return bin("==");
                case PunctuatorId::NotEqual:     return bin("!=");
                case PunctuatorId::Less:         return bin("<");
                case PunctuatorId::LessEqual:    return bin("<=");
                case PunctuatorId::Greater:      return bin(">");
                case PunctuatorId::GreaterEqual: return bin(">=");
                case PunctuatorId::LogicalAnd:   return bin("&&");
                case PunctuatorId::LogicalOr:    return bin("||");
                case PunctuatorId::Amp:          return bin("&");
                case PunctuatorId::Pipe:         return bin("|");
                case PunctuatorId::Caret:        return bin("^");
                case PunctuatorId::LeftShift:    return bin("<<");
                case PunctuatorId::RightShift:   return bin(">>");
                default:                        return bin("?");
            }
        case NodeKind::MemberAccess: {
            if (n.children.size() < 2 || !n.children[0] || !n.children[1]) {
                return "<member>";
            }
            std::string out = render_contract_predicate(*n.children[0]);
            out += (n.punct_id == PunctuatorId::Arrow) ? "->" : ".";
            out += render_contract_predicate(*n.children[1]);
            return out;
        }
        case NodeKind::CallExpr: {
            std::string out;
            if (!n.children.empty() && n.children[0]) {
                out = render_contract_predicate(*n.children[0]);
            }
            out += "(";
            if (n.children.size() >= 2 && n.children[1]) {
                const Node& al = *n.children[1];
                bool first = true;
                for (const auto& c : al.children) {
                    if (!c) continue;
                    if (!first) out += ", ";
                    out += render_contract_predicate(*c);
                    first = false;
                }
            }
            out += ")";
            return out;
        }
        case NodeKind::SubscriptExpr: {
            if (n.children.size() < 2 || !n.children[0] || !n.children[1]) {
                return "<subscript>";
            }
            return render_contract_predicate(*n.children[0])
                + "["
                + render_contract_predicate(*n.children[1])
                + "]";
        }
        default:
            return "<predicate>";
    }
}

}  // namespace detail
}  // namespace ir
