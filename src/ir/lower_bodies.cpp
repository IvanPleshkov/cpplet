#include "ir/lower_internal.h"

#include "ir/callable_select.h"
#include "ir/object_init.h"

#include <algorithm>

// Body-lowering driver and the per-body setup utilities.
//
//   lower_bodies               — the post-collection sweep that
//                                walks `pending_bodies_` and lowers
//                                each function/ctor/dtor body. Runs
//                                `bind_callsites_in_body` first to
//                                pre-populate the side table.
//   build_ctor_mem_init_prologue — for a CtorDef, fold its
//                                mem-init-list into a Block of
//                                Assigns spliced before the body.
//   seed_param_var_map         — index a Function's params into
//                                `var_map_` so the body's
//                                NameRefs resolve to the right
//                                IR Variable.
//   substitute_constexpr_locals — pre-fold uses of constexpr
//                                locals inside `static_assert`
//                                conditions, so the eval doesn't
//                                need a runtime scope.
//   substitute_constexpr_locals_impl — recursive worker for the
//                                above.

namespace ir {
namespace detail {

// #680 — does this default-member-initializer expression read the
// object under construction? True for `this` and for any name that
// resolved to a NON-STATIC data member of a class — the two ways an
// initializer can depend on a sibling member's value, and so the
// two shapes whose evaluation has to happen at the member's own
// position in the constructor's init sequence.
bool reads_class_member(const Node& n) {
    if (n.kind == NodeKind::ThisExpr) return true;
    if (const Declaration* d = n.resolved_decl;
        d && d->kind == DeclKind::Variable
        && !d->is_static_member && !d->is_constexpr
        && d->owning_scope
        && d->owning_scope->kind == ScopeKind::Class) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && reads_class_member(*c)) return true;
    }
    return false;
}

// The program is wrong and is not lowered; some functions of it are to run all the same, those that decide a constraint
// (constraint_values.h). Nothing here looks at another body, so nothing depends on what is wrong in it.
void Lowerer::lower_reached_bodies(const Node& root, const std::vector<const Node*>& functions) {
    std::vector<BodyJob> waiting = std::move(pending_bodies_);
    pending_bodies_.clear();
    for (bool more = true; more;) {
        ReachWalker reach(*module_);
        for (const auto& f : module_->functions) {
            if (!f) continue;
            if (std::find(functions.begin(), functions.end(), f->ast_back) != functions.end()) reach.root(f.get());
            if (is_coroutine_resume_name(f->name)) reach.attach_to_frame(f.get());
        }
        reach.run();
        const std::size_t lowered = pending_bodies_.size();
        const auto rest = std::stable_partition(waiting.begin(), waiting.end(), [&](const BodyJob& j) { return !reach.reached(j.fn); });
        pending_bodies_.insert(pending_bodies_.end(), rest, waiting.end());
        waiting.erase(rest, waiting.end());
        const auto initialized = [&] {
            std::size_t n = 0;
            for (const auto& g : module_->globals)
                if (g && g->init) ++n;
            for (const auto& c : module_->classes)
                for (std::size_t i = 0; c && i < c->field_init_ir.size(); ++i)
                    if (c->field_init_ir[i]) ++n;
            return n;
        };
        const std::size_t before = initialized();
        reached_only_ = &reach;
        lowered_globals_ = 0;
        lower_global_initializers();
        lower_member_initializers();
        lower_bodies();
        while (complete_pending_special_members()) lower_bodies();
        while (lower_extending_initializers()) lower_bodies();
        reached_only_ = nullptr;
        more = pending_bodies_.size() != lowered || initialized() != before;
    }
    append_member_destruction_to_dtors();
    insert_vptr_stores();
    wrap_ctors_for_subobject_unwind();
    end_temporaries_at_constructor_exit();
    precompute_class_layouts(module_->target, module_->classes);
    build_abi_vtables();
    make_base_adjustments_explicit(*module_, [this](IrNodePtr& e, TypePtr want) { select_from_overload_set(e, want); });
    stamp_on_use_origin();
    pass_c_varargs(*module_);
    stamp_run_time_functions(root);
    stamp_module_facts(*module_);
}

void Lowerer::lower_bodies() {
    // Index-based iteration so on-demand member-template
    // instantiations triggered during body lowering (CB-72 —
    // ctor-template fallback in `build_class_ctor_call_block`)
    // can push new jobs onto the queue without invalidating
    // the iterator.
    //
    // #1092 — RESUMABLE, and called a second time after the global /
    // member initializer passes. Those run after this one (an init may
    // call a function, so every body has to exist first), yet they too
    // reach `try_instantiate_ctor_template`: a namespace-scope
    // `V g = 5;` whose match is a ctor TEMPLATE mints a fresh
    // `Function` and queues its body job here — with nothing left to
    // drain the queue, the ctor stayed body-less and every caller's
    // `!ctor->body` gate silently dropped it. Resuming from the
    // high-water mark lowers exactly the new jobs and re-lowers none.
    for (std::size_t job_idx = bodies_lowered_upto_;
         job_idx < pending_bodies_.size();
         ++job_idx) {
        // Copy by value — `pending_bodies_` may grow during this
        // loop (e.g. CB-72's on-demand ctor-template
        // instantiation), invalidating a reference.
        const BodyJob job = pending_bodies_[job_idx];
        current_fn_ = job.fn;
        current_class_ = job.owning;
        // The first synthetic param is `this` when owning_class is set
        // AND the method is non-static. Static member functions skip
        // the implicit-`this` synthesis in `collect_one_function`, so
        // their first param is the first SOURCE param — not a `this`
        // pointer. Without the `!is_static` guard, an unqualified
        // call to a sibling static method inside a static method
        // (e.g. `compare`'s `lt(s1[i], s2[i])` in
        // `char_traits<char>`) treats the source param as `this`
        // and prepends it as an extra arg.
        this_var_ = (job.owning
                      && !job.fn->is_static
                      && !job.fn->params.empty())
                        ? job.fn->params.front().get()
                        : nullptr;
        var_map_.clear();

        const Node& fn_ast = *job.fn_ast;
        const Node* body_ast = nullptr;
        const Node* mem_init_list = nullptr;
        const Node* ctor_try_ast = nullptr;
        if (fn_ast.kind == NodeKind::FuncDef
            && fn_ast.children.size() >= 4) {
            body_ast = fn_ast.children[3].get();
        } else if (fn_ast.kind == NodeKind::DtorDef
                   && fn_ast.children.size() >= 2) {
            // `DtorDef` is `(NameRef, Block)` — no return-type or
            // ParamList children. Body sits at index 1.
            body_ast = fn_ast.children[1].get();
        } else if (fn_ast.kind == NodeKind::OutOfLineDtorDef
                   && fn_ast.children.size() >= 3) {
            // `S::~S() { … }` — `(Qualifier, NameRef, Block)`. The
            // job was queued by `collect_out_of_line_destructor`
            // against the class's already-built dtor Function. #429.
            body_ast = fn_ast.children[2].get();
        } else if (fn_ast.kind == NodeKind::CtorDef) {
            // `CtorDef` shape: `(NameRef, ParamList,
            // [MemInitList?, Block])`. Pick the Block child and
            // capture the optional `MemInitList` sibling so the
            // body lowering can prepend per-mem-init assigns
            // (`: x(p*2), y(q+1)` → `this->x = p*2; this->y =
            // q+1;`) before the user-written ctor body runs.
            // A ctor FUNCTION-TRY-BLOCK (`W(int v) try : m(v) {}
            // catch (...) {}`) parses as
            // `CtorDef(NameRef, ParamList, TryStmt(MemInitList?,
            // Block, CatchClause+))` — there is no Block child at
            // all, so the loop below found no body and the ctor was
            // reported as declaration-only ("function 'W' has no
            // body"). Take the TryStmt as the body and read the
            // mem-init-list off it: per [except.ctor]/1 the
            // mem-inits execute INSIDE the try, so its handlers see
            // a throw from a member/base initializer. #568 stage D.
            for (const auto& c : fn_ast.children) {
                if (!c) continue;
                if (c->kind == NodeKind::MemInitList) {
                    mem_init_list = c.get();
                } else if (c->kind == NodeKind::Block) {
                    body_ast = c.get();
                } else if (c->kind == NodeKind::TryStmt) {
                    body_ast = c.get();
                    ctor_try_ast = c.get();
                    for (const auto& tc : c->children) {
                        if (tc && tc->kind == NodeKind::MemInitList) {
                            mem_init_list = tc.get();
                        }
                    }
                }
            }
        }
        if (!body_ast) continue;  // decl-only

        // C2 / P2900 — copy ContractClause children off the source
        // FuncDef onto the IR Function so lower_return / body-entry
        // emission can find them. Pointers borrow from the AST.
        job.fn->contract_clauses.clear();
        for (const auto& c : fn_ast.children) {
            if (c && c->kind == NodeKind::ContractClause) {
                job.fn->contract_clauses.push_back(c.get());
            }
        }

        seed_param_var_map(*job.fn, fn_ast);
        current_scope_ = st_.scope_for(&fn_ast);
        block_locals_.clear();
        temp_counter_ = 0;
        // Per-function lowering state: a body job is never nested
        // inside another (the queue is a flat loop), so both the
        // break-target stack and the switch label counter reset here.
        break_ctx_.clear();
        continue_ctx_.clear();
        switch_counter_ = 0;
        // Two-pass refactor (slice 1): walk the body once to
        // pre-resolve overloadable BinaryOps into
        // `callsite_target_`, then walk it again via `lower_stmt`
        // to emit IR. Lets `lower_binary_op` consult the side-
        // table instead of redoing the resolved-decl /
        // receiver-class fallback chain at every BinaryOp.
        bind_callsites_in_body(*body_ast);
        nrvo_permitted_ = nrvo_scan(*body_ast);   // #2420
        suspend_group_ = {};
        suspend_ends_.clear();
        suspend_labels_ = 0;
        IrNodePtr body = lower_stmt(*body_ast);
        nrvo_permitted_ = false;
        if (body) finish_suspensions(*body);
        // Ctor prologue runs even without a mem-init-list — a
        // ctor whose source spells just `B() { ... }` still needs
        // implicit base default-ctor calls AND (#466) implicit
        // member default-ctor calls inserted before the user body.
        // `build_ctor_mem_init_prologue` walks bases and fields
        // itself; an empty mem-init-list just means "no explicit
        // MemInits" and the function returns the implicit-call
        // block (possibly empty — merged as a no-op).
        if (ctor_try_ast && body && body->kind == IrKind::Try
            && !body->children.empty() && body->children[0]
            && body->children[0]->kind == IrKind::Block
            && job.owning && job.fn->owning_class) {
            // Ctor function-try-block. `lower_try` skips the
            // MemInitList child, so the mem-inits arrive here as a
            // prologue that must be spliced to the front of the TRY
            // BODY, not ahead of the try: [except.ctor]/1 puts the
            // initializers inside the handler's reach.
            Node synth_empty_mil;
            if (!mem_init_list) {
                synth_empty_mil.kind = NodeKind::MemInitList;
                synth_empty_mil.start_loc = fn_ast.start_loc;
                synth_empty_mil.end_loc = fn_ast.end_loc;
            }
            IrNodePtr prologue = build_ctor_mem_init_prologue(
                mem_init_list ? *mem_init_list : synth_empty_mil,
                *job.fn);
            IrNode& try_body = *body->children[0];
            if (prologue) {
                std::vector<IrNodePtr> merged;
                merged.reserve(prologue->children.size()
                                 + try_body.children.size());
                for (auto& c : prologue->children) {
                    merged.push_back(std::move(c));
                }
                for (auto& c : try_body.children) {
                    merged.push_back(std::move(c));
                }
                try_body.children = std::move(merged);
            }
            // [except.handle]/15: flowing off the end of a handler
            // of a CONSTRUCTOR's function-try-block rethrows the
            // current exception — unlike an ordinary function, where
            // it just returns. Model it structurally, as an operand-
            // less IrKind::Throw appended to each handler body, so
            // the rule lives in the IR and not in the interpreter.
            // An earlier `return`/`throw` in the handler makes it
            // unreachable, which is exactly the standard's shape.
            for (std::size_t ci = 1; ci < body->children.size(); ++ci) {
                IrNode* handler = body->children[ci].get();
                if (!handler || handler->kind != IrKind::Catch) continue;
                if (handler->children.empty() || !handler->children[0]
                    || handler->children[0]->kind != IrKind::Block) continue;
                auto rethrow = make_node(IrKind::Throw, *ctor_try_ast);
                // After the handler's block, so that its locals are destroyed
                // before the exception is in flight again (as in the
                // destructor twin, append_member_destruction_to_dtors).
                auto outer = make_node(IrKind::Block, *ctor_try_ast);
                outer->children.push_back(std::move(handler->children[0]));
                outer->children.push_back(std::move(rethrow));
                handler->children[0] = std::move(outer);
            }
            // Everything downstream (contract clauses, the
            // interpreter's activation frame) expects a Block body.
            auto wrap = make_node(IrKind::Block, *ctor_try_ast);
            wrap->children.push_back(std::move(body));
            body = std::move(wrap);
        } else if (fn_ast.kind == NodeKind::CtorDef && body
            && body->kind == IrKind::Block
            && job.owning && job.fn->owning_class
            && !mem_init_list) {
            // Synthesize an empty MemInitList anchored at the
            // ctor's source location for the prologue's source-
            // mapping needs.
            Node synth_empty_mil;
            synth_empty_mil.kind = NodeKind::MemInitList;
            synth_empty_mil.start_loc = fn_ast.start_loc;
            synth_empty_mil.end_loc = fn_ast.end_loc;
            IrNodePtr prologue =
                build_ctor_mem_init_prologue(synth_empty_mil, *job.fn);
            if (prologue) {
                std::vector<IrNodePtr> merged;
                merged.reserve(prologue->children.size()
                                 + body->children.size());
                for (auto& c : prologue->children) {
                    merged.push_back(std::move(c));
                }
                for (auto& c : body->children) {
                    merged.push_back(std::move(c));
                }
                body->children = std::move(merged);
            }
        } else if (mem_init_list && body
            && body->kind == IrKind::Block
            && job.owning) {
            IrNodePtr prologue =
                build_ctor_mem_init_prologue(*mem_init_list, *job.fn);
            if (prologue) {
                // Splice the prologue's children to the front of
                // the body Block so the mem-init assigns run
                // before the ctor body. Both are Blocks; we
                // merge to avoid an extra scope-frame.
                std::vector<IrNodePtr> merged;
                merged.reserve(prologue->children.size()
                                 + body->children.size());
                for (auto& c : prologue->children) {
                    merged.push_back(std::move(c));
                }
                for (auto& c : body->children) {
                    merged.push_back(std::move(c));
                }
                body->children = std::move(merged);
            }
        }
        // C2 / P2900 — prepend `pre` contract checks at the body's
        // entry. Each `pre(cond)` clause becomes a ContractCheck IR
        // node ahead of any user statement. Postcondition checks
        // (`post`) live at every return site and are emitted by
        // `lower_return`; for void-returning functions we also append
        // them at the end of the body so fall-through exits get
        // checked. Explicit `return;` paths are wrapped by
        // `lower_return` so they don't double-check.
        if (body && body->kind == IrKind::Block
            && !job.fn->contract_clauses.empty()) {
            std::vector<IrNodePtr> pre_checks;
            std::vector<IrNodePtr> tail_post_checks;
            const bool is_void = !job.fn->return_type
                || job.fn->return_type->kind == TypeKind::Void;
            for (const Node* cl : job.fn->contract_clauses) {
                if (!cl || cl->children.empty()) continue;
                const Node& cond = *cl->children.back();
                if (cl->text == "pre") {
                    auto check = make_node(IrKind::ContractCheck, *cl);
                    check->int_value = 0;  // pre
                    check->text = st_.intern(render_contract_predicate(cond));
                    check->children.push_back(to_rvalue(lower_expr(cond)));
                    pre_checks.push_back(std::move(check));
                } else if (cl->text == "post" && is_void) {
                    auto check = make_node(IrKind::ContractCheck, *cl);
                    check->int_value = 1;  // post
                    check->text = st_.intern(render_contract_predicate(cond));
                    check->children.push_back(to_rvalue(lower_expr(cond)));
                    tail_post_checks.push_back(std::move(check));
                }
            }
            if (!pre_checks.empty() || !tail_post_checks.empty()) {
                std::vector<IrNodePtr> merged;
                merged.reserve(pre_checks.size() + body->children.size()
                                + tail_post_checks.size());
                for (auto& c : pre_checks) merged.push_back(std::move(c));
                for (auto& c : body->children) merged.push_back(std::move(c));
                for (auto& c : tail_post_checks) merged.push_back(std::move(c));
                body->children = std::move(merged);
            }
        }
        // #1283 C2 (b) — the `Param` declaration route, refused at the
        // FUNCTION rather than at each of `pass_arg`'s 29 call sites:
        // the caller's argument slot only knows the param's TYPE, and
        // since C2 a reference parameter whose pointee did not lower
        // has no type at all — so `pass_arg` reads "not a reference"
        // and hands the callee a bitwise IMAGE of an object the caller
        // still owns (the #977 double free, silent). The declaration
        // itself still knows: the `ReferenceType` node is right there
        // on the `ParamDecl`. A body whose parameter cannot be bound
        // cannot run correctly, so it opens with the refusal and traps
        // with #980's backtrace at the first call instead. One is
        // enough to be loud; a dependent parameter type in an
        // uninstantiated primary is exempt inside the helper.
        // c8 (#1735) — a PARAMETER or the RETURN type written as
        // `[ns::]X<args>::m` (under any declarator) where the class
        // template `X` has no definition anywhere: the signature names a
        // member of a specialisation that can never be complete
        // ([temp.inst]/1-2). The same predicate and the same deferred
        // report as a local's (`lower_var_decl`): at the function's own
        // body, so an instance nobody calls stays silent ([temp.inst]/3).
        if (fn_ast.kind == NodeKind::FuncDef) {
            auto report_undefined = [&](const Node& type_node) {
                const std::string* tid = undefined_template_member_head(type_node);
                if (!tid) return;
                report_lowering_error(diag_loc(type_node),
                                      "implicit instantiation of undefined template '"
                                          + *tid + "'");
            };
            if (!job.fn->return_type && !fn_ast.children.empty() && fn_ast.children[0]) {
                report_undefined(*fn_ast.children[0]);
            }
            for (const auto& pv : job.fn->params) {
                if (!pv || pv->type || !pv->ast_back) continue;
                if (pv->ast_back->kind != NodeKind::ParamDecl
                    || pv->ast_back->children.empty() || !pv->ast_back->children[0]) {
                    continue;
                }
                report_undefined(*pv->ast_back->children[0]);
            }
        }
        if (body && body->kind == IrKind::Block) {
            for (const auto& pv : job.fn->params) {
                if (!pv || pv->type || !pv->ast_back) continue;
                if (pv->ast_back->kind != NodeKind::ParamDecl
                    || pv->ast_back->children.empty()) continue;
                IrNodePtr refusal = refuse_unlowered_reference_type(
                    *this, pv->ast_back->children[0].get(), pv->type,
                    *pv->ast_back);
                if (!refusal) continue;
                body->children.insert(body->children.begin(),
                                      std::move(refusal));
                break;
            }
        }
        job.fn->body = std::move(body);
    }
    bodies_lowered_upto_ = pending_bodies_.size();
}

// Does the storage build of an object of `c` whose constructor runs apply a
// default member initializer in member `i` (`object_init::member_default`, asked
// before the initializers are lowered)?
static bool storage_applies_initializer(const Class* c, std::size_t i, NsdmiMode mode = NsdmiMode::CtorOwned) {
    if (i < c->field_init_ast.size() && c->field_init_ast[i])
        return mode == NsdmiMode::Eager || !c->nsdmi_ctor_owned;
    TypePtr leaf = c->fields[i].type;
    while (leaf && leaf->kind == TypeKind::Array) leaf = leaf->array.elem;
    if (!leaf || leaf->kind != TypeKind::Struct || !leaf->class_def) return false;
    const Class* k = leaf->class_def;
    const bool own = i < c->field_origin.size() && c->field_origin[i] == c;
    if (k->needs_initializer) mode = NsdmiMode::CtorOwned;
    else if (own && (!member_ctor_owns_nsdmi(k)
                     || (leaf != c->fields[i].type && !c->array_field_owned_by_ctor(i))))
        mode = NsdmiMode::Eager;
    for (std::size_t j = 0; j < k->fields.size(); ++j)
        if (storage_applies_initializer(k, j, mode)) return true;
    return false;
}

// Build a Block holding one `Assign(FieldAccess(*this, idx), expr)`
// ExprStmt per `MemInit(field_name, ArgList(expr))` in the
// ctor's mem-init-list. Base-class MemInits become an IR Call
// targeting the picked base ctor with `&this->base_subobject` as
// the implicit `this`; bases without an explicit MemInit get an
// implicit default-ctor call appended at the top of the prologue
// so a derived ctor body sees the base subobject already
// initialised. Field MemInits keep the existing per-arg
// scalar-assign / class-ctor-dispatch lowering.
IrNodePtr Lowerer::build_ctor_mem_init_prologue(const Node& mem_init_list,
                                         const Function& fn) {
    Class* cls = fn.owning_class;
    if (!cls) return nullptr;
    Variable* this_param = fn.params.empty()
                              ? nullptr : fn.params.front().get();
    if (!this_param) return nullptr;
    auto block = make_node(IrKind::Block, mem_init_list);

    // [except.ctor]/3 (#764) — stamp the LAST statement a subobject's
    // init emits with that subobject's `cls->fields` slot, so
    // `wrap_ctors_for_subobject_unwind` knows exactly where the
    // subobject becomes constructed. Scope-guard rather than a
    // trailing call because both init loops below leave their body
    // through several `continue`s; an iteration that emitted nothing
    // stamps nothing.
    struct SlotStamp {
        IrNode* blk;
        std::size_t before;
        int slot;
        ~SlotStamp() {
            if (blk->children.size() > before && blk->children.back())
                blk->children.back()->ctor_inits_slot = slot;
        }
    };

    // ---- Base-init pass --------------------------------------
    // For each direct base of `cls`, find a matching MemInit by
    // name. If found, dispatch through `pick_constructor`. If not
    // found AND the base has a user-defined default ctor with a
    // body, call it implicitly. Bases whose default ctor is
    // declared-only / defaulted are left at their default-init
    // payload (matches the no-op for class-typed fields without
    // a matching ctor — see CB-126 logic below).
    auto find_base_slot = [&](Class* base) -> std::size_t {
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] == base) {
                return i;
            }
        }
        return SIZE_MAX;
    };
    auto build_base_addr = [&](Class* base, std::size_t base_slot,
                                const Node& src) -> IrNodePtr {
        auto this_ref = make_node(IrKind::VarRef, src);
        this_ref->var_ref = this_param;
        this_ref->type = this_param->type;
        auto deref = make_node(IrKind::UnaryOp, src);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(cls);
        deref->children.push_back(std::move(this_ref));
        auto fa = make_node(IrKind::FieldAccess, src);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(base_slot);
        fa->type = module_->types.struct_of(base);
        fa->children.push_back(std::move(deref));
        auto addr = make_node(IrKind::UnaryOp, src);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(fa->type);
        addr->children.push_back(std::move(fa));
        return addr;
    };
    // A constructor whose body lowering is still queued in
    // `pending_bodies_` reads as `body == nullptr` right here, yet it
    // IS a real call target once this phase catches up. Recursive
    // class templates hit that ordering routinely: `s<H, T...>` is
    // collected before the `s<T...>` it holds as a member/base, so
    // testing `->body` alone silently DROPS the subobject's mem-init
    // and leaves it zero-filled (#211). Declared-only / body-less
    // `= default` ctors are filtered out before this by the
    // CtorDecl/is_defaulted guards, so a CtorDef here always grows a
    // body later. That question has ONE answer in this compiler:
    // `callable_select::ctor_has_runtime_body` ([P6]
    // RequireRuntimeBody). The hand-rolled copy that used to sit here
    // was output-identical to it on every reachable input (#1052 D5);
    // it differed only on "deleted AND already has a body", which the
    // parser makes unreachable — `= delete` yields a `CtorDecl`, so no
    // `pending_bodies_` job is queued and no `fill_*` synthesis
    // applies (those require `is_defaulted`, the sibling branch of the
    // same `if`).
    auto emit_base_ctor_call = [&](Class* base, Function* base_ctor,
                                    std::vector<IrNodePtr>&& arg_irs,
                                    const std::vector<const Node*>& arg_asts,
                                    const Node& src,
                                    bool needs_conversion,
                                    bool list_argument = false) -> IrNodePtr {
        // #1111 (the fifth route of #1106) — a DECLARED-ONLY base ctor
        // (`B(int, int);` defined in another TU, or never): declining
        // it below DROPPED `: B(1, 2)` and the base subobject ran
        // zero-filled. The prologue carries the same hard Placeholder
        // the member routes emit; a body-less `= default` and a deleted
        // ctor keep their paths (predicate in callable_select).
        // A DELETED base ctor reached by `: B(1)` (#1113) is the same
        // drop, with its own text.
        if (callable_select::ctor_is_declared_only(base_ctor)
            || callable_select::ctor_is_deleted(base_ctor)) {
            auto stmt = make_node(IrKind::ExprStmt, src);
            stmt->children.push_back(hard_placeholder(
                src, callable_select::ctor_is_deleted(base_ctor)
                         ? callable_select::deleted_ctor_reason(
                               base, base_ctor)
                         : callable_select::declared_only_ctor_reason(
                               base, base_ctor)));
            return stmt;
        }
        if (!callable_select::ctor_has_runtime_body(base_ctor)) {
            return nullptr;
        }
        std::size_t base_slot = find_base_slot(base);
        if (base_slot == SIZE_MAX) return nullptr;
        auto call = make_node(IrKind::Call, src);
        call->callee = base_ctor;
        call->type = module_->types.void_t();
        // Base ctors invoked from this prologue construct a base
        // SUBOBJECT (not a complete object); set the flag so the
        // callee's own prologue skips its virtual-base init phase
        // — virtual bases are initialised exactly once by the
        // most-derived class per [class.base.init]/13.
        call->ctor_subobject_call = true;
        call->children.push_back(build_base_addr(base, base_slot, src));
        build_deferred_brace_args(arg_irs, arg_asts, *base_ctor);
        for (std::size_t i = 0; i < arg_irs.size(); ++i) {
            TypePtr pt = nullptr;
            const std::size_t pidx = i + 1;
            if (pidx < base_ctor->params.size()) {
                const Variable* pv = base_ctor->params[pidx].get();
                if (pv) pt = pv->type;
            }
            // d08 — the pick came from `select_init_ctor`'s one-UDC
            // retry (#544): run the parameter class's converting
            // constructor first, as the member route does.
            const Node& asrc = i < arg_asts.size() && arg_asts[i] ? *arg_asts[i] : src;
            if (needs_conversion) {      // a class argument, too
                convert_arg_for_udc_ctor(arg_irs[i], pt, asrc, &asrc, base_ctor, pidx);
            }
            // D3 (lower_byval.cpp) — one funnel; the `bind_ref` /
            // `to_rvalue` fork is inside `pass_arg`, which also builds
            // a by-value class parameter's D2 temp. NOTE: this
            // prologue runs with `block_locals_` empty (#1001), so
            // that temp is not destroyed yet — a leak, not a
            // use-after-free.
            call->children.push_back(
                list_argument ? pass_list_object(std::move(arg_irs[i]), *base_ctor, asrc)
                              : pass_arg(std::move(arg_irs[i]), pt, asrc));
        }
        // #2300 T7d-2a — the base constructor's trailing default
        // arguments (`B(int u = 7)` reached by an omitted or empty
        // mem-initializer), as at every other constructor call.
        append_ctor_default_args(*call, *base_ctor, arg_irs.size());
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(call));
        return stmt;
    };
    // `: V{a, b}` asks the list constructors of `V` first ([over.match.list]/1);
    // the list is the one argument of the one that takes it. So it is in
    // `: V({a, b})`, better there than any conversion to another parameter
    // ([over.ics.rank]/3.1).
    auto pick_list_ctor = [&](Class* target, const Node* mem_init, std::vector<IrNodePtr>& arg_irs,
                              std::vector<const Node*>& arg_asts) -> Function* {
        const Node* list = mem_init && mem_init->children.size() >= 2
            ? mem_init->children[1].get() : nullptr;
        if (list && list->kind == NodeKind::ArgList && list->children.size() == 1)
            list = list->children[0].get();
        if (!list || list->kind != NodeKind::InitList) return nullptr;
        Class* il_cls = nullptr;
        Function* const ctor = select_il_ctor(target, *list, /*arg_types=*/nullptr, il_cls);
        IrNodePtr arg = ctor ? build_il_call_arg_block(*list, module_->types.struct_of(il_cls)) : nullptr;
        if (!arg) return nullptr;
        arg_irs.push_back(std::move(arg));
        arg_asts.push_back(list);
        return ctor;
    };
    // #2593 — the base twin of the member route's refusal: the pick TIED
    // ([over.match.best]/2), and constructing nothing would leave the
    // base unwritten in silence.
    auto ambiguous_base_init = [&](Class* base, const Node& src) {
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(hard_placeholder(
            src, "mem-initializer: call to constructor of "
                     + std::string(base->name) + " is ambiguous"));
        return stmt;
    };

    // #2454 — `: B(o)` where B has no constructor to call: B's
    // copy / move constructor is TRIVIAL ([class.copy.ctor]/11; a
    // dynamic class always has a real one, T7d-2a), so the base subobject
    // is initialised with the image of `o`'s B subobject. Without this
    // `emit_base_ctor_call` found nothing to call and the mem-initializer
    // was DROPPED — the base kept its default value. Answers false (and
    // leaves the arguments alone) for any other shape.
    auto emit_trivial_base_copy = [&](IrNode& into, Class* base,
                                      Function* base_ctor,
                                      std::vector<IrNodePtr>& arg_irs,
                                      const std::vector<TypePtr>& arg_types,
                                      const std::vector<const Node*>& arg_asts,
                                      const Node& src) -> bool {
        if (arg_irs.size() != 1 || !arg_irs[0]) return false;
        if (callable_select::ctor_has_runtime_body(base_ctor)
            || callable_select::ctor_is_declared_only(base_ctor)
            || callable_select::ctor_is_deleted(base_ctor))
            return false;
        TypePtr at = arg_types.empty() ? nullptr : arg_types[0];
        while (at && at->kind == TypeKind::Reference) at = at->pointee;
        if (!at || at->kind != TypeKind::Struct || !at->class_def) return false;
        const auto derives = [&](const auto& self, const Class* c) -> bool {
            if (!c) return false;
            if (c == base) return true;
            for (const Class* b : c->bases)
                if (self(self, b)) return true;
            return false;
        };
        const std::size_t bs = find_base_slot(base);
        if (bs == SIZE_MAX) return false;
        TypePtr bt = module_->types.struct_of(base);
        const Node& asrc = arg_asts.empty() || !arg_asts[0] ? src : *arg_asts[0];
        IrNodePtr rd;
        if (derives(derives, at->class_def)) {
            // The argument's B subobject, through the base conversion.
            IrNodePtr ref = bind_ref(std::move(arg_irs[0]),
                                     module_->types.reference_to(bt, RefKind::LValue),
                                     asrc, RefBind::Initialise,
                                     /*a class base, never a bit-field*/ nullptr);
            if (!ref) return false;
            auto deref_src = make_node(IrKind::UnaryOp, src);
            deref_src->un_op = UnOp::Deref;
            deref_src->type = bt;
            deref_src->children.push_back(std::move(ref));
            rd = make_node(IrKind::LValueToRValue, src);
            rd->type = bt;
            rd->children.push_back(std::move(deref_src));
        } else {
            // An unrelated class reaching B through its conversion
            // function (`operator B()`): direct-initialisation
            // ([class.base.init]/7) of the base from that prvalue, whose
            // copy is the same trivial one. Anything else is left to
            // the routes below, argument intact. #2730 — through the
            // ONE direct-init conversion leg (#1052), so a
            // reference-returning (`operator const B&()`) and an
            // inherited conversion function reach the base too; this
            // site's own Struct-only check declined the former and
            // left the base uninitialised.
            if (!convert_via_source_conversion_fn(arg_irs[0], bt, asrc,
                                                  ConvInit::Direct)) {
                return false;
            }
            rd = to_rvalue(std::move(arg_irs[0]));
            if (!rd) return false;
        }
        auto deref = make_node(IrKind::UnaryOp, src);
        deref->un_op = UnOp::Deref;
        deref->type = bt;
        deref->children.push_back(build_base_addr(base, bs, src));
        auto assign = make_node(IrKind::Assign, src);
        assign->type = bt;
        assign->children.push_back(std::move(deref));
        assign->children.push_back(std::move(rd));
        // A CONSTRUCTING store (`trivial_bitwise` 0), not an assignment:
        // the base is initialised by the image, so a reference member is
        // bound, never written through (review r1 4a).
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(assign));
        into.children.push_back(std::move(stmt));
        return true;
    };

    // `: P{a, b}` and, where no constructor takes the arguments, `: P(a, b)`
    // for an aggregate base ([class.base.init]/7, [dcl.init.general]/16.6.2.2):
    // the elements are initialised one by one.
    auto aggregate_base_init = [&](IrNode& into, Class* base, std::size_t slot,
                                   const Node& list, const Node& src) -> bool {
        if (list.children.empty() || !base->is_aggregate() || slot == SIZE_MAX) return false;
        auto addr = build_base_addr(base, slot, src);
        auto blv = make_node(IrKind::UnaryOp, src);
        blv->un_op = UnOp::Deref;
        blv->type = module_->types.struct_of(base);
        blv->children.push_back(std::move(addr));
        if (list.kind == NodeKind::InitList && !list_is_aggregate_elements(base, list)
            && emit_member_ctor_call(into, base, *blv, list))
            return true;
        // #3173 — a base subobject's storage takes the derived object's mode
        // unchanged (`CtorOwned` while a constructor runs), so a
        // constructor-owned base's initialisers are the list's to apply.
        emit_zero_fill(into, clone_lvalue_ir(*blv, src), src, 1);   // omitted members
        const std::size_t agg_first = into.children.size();
        const bool outer_unbuilt = std::exchange(base_elements_unbuilt_, true);
        const bool stored = emit_class_aggregate_assigns(into, base, *blv, list, nullptr, false,
                                                         NsdmiMode::CtorOwned);
        base_elements_unbuilt_ = outer_unbuilt;
        if (!stored) {
            // (No constructor takes over what the elements could not.)
            auto stmt = make_node(IrKind::ExprStmt, src);
            stmt->children.push_back(hard_placeholder(
                src, "mem-initializer: the list does not fit the elements of base '"
                         + std::string(base->name) + "'"));
            into.children.push_back(std::move(stmt));
            return true;
        }
        // C03 r2 — [except.ctor]/3: `D(int x) : P{T(1), T(x)}` whose `T(x)`
        // throws destroys the base's `a` (the member form's ladder, over the
        // base's lvalue).
        ladder_aggregate_init(into, agg_first, nullptr, src, /*element_marks=*/false,
                              blv.get());
        return true;
    };
    // D3 — `arg_asts` carries each argument's own AST node, the only
    // place `pass_arg` can read its value category from.
    auto collect_meminit_args = [&](const Class* target, const Node* mem_init,
                                     std::vector<IrNodePtr>& arg_irs,
                                     std::vector<TypePtr>& arg_types,
                                     std::vector<const Node*>& arg_asts)
                                    -> bool {
        if (!mem_init || mem_init->children.size() < 2) return true;
        const Node& args_n = initializer_of(target, *mem_init->children[1]);
        // #872 — a brace mem-init arrives as an InitList; its children
        // are the elements, read exactly like an ArgList's.
        if (args_n.kind != NodeKind::ArgList
            && args_n.kind != NodeKind::InitList) return true;
        for (const auto& ac : args_n.children) {
            if (!ac) continue;
            if (is_deferred_brace_arg(*ac)) {   // `: B{{}}`
                arg_types.push_back(nullptr);
                arg_asts.push_back(ac.get());
                arg_irs.push_back(nullptr);
                continue;
            }
            IrNodePtr ir = lower_expr(*ac);
            if (!ir) return false;
            // d08 — the argument-type convention every `select_init_ctor`
            // caller hands the picker (`ctor_pick_arg_type`: a bare
            // Struct is an lvalue, `Struct&&` an rvalue — a prvalue
            // included), the field route's own reading below.
            arg_types.push_back(
                ctor_pick_arg_type(*ac, ir->type, member_proof_of(ir.get(), *ac)));
            arg_asts.push_back(ac.get());
            arg_irs.push_back(std::move(ir));
        }
        return true;
    };
    // d08 — a BASE or DELEGATING mem-initializer runs the ONE selector
    // every other construction route runs (`select_init_ctor`, #1873:
    // the concrete pick, the forwarding and better-template legs, the
    // constructor-TEMPLATE rescue, the one-UDC retry and the no-viable
    // diagnosis). These routes ran the concrete `pick_constructor`
    // alone, so a base or delegation target reachable only through a
    // constructor template (`struct E : B { E() : B(40) {} };` with
    // `template<class X> B(X)`) or through a converting constructor of
    // its parameter's class picked NOTHING and the mem-initializer was
    // DROPPED — the subobject ran unwritten, where the member twin
    // `: b(40)` constructed it. Direct-initialisation ([class.base.init]
    // /7), so `explicit` constructors are candidates. The DEFAULT
    // initialisation of a base no mem-initializer names ([class.base.init]
    // /9) asks the default-constructor question the member route asks
    // (`default_ctor_or_template`: a `template<class... A> B(A...)` is a
    // default constructor too); a mem-initializer whose argument holder
    // the collector does not read keeps the concrete pick.
    auto select_meminit_ctor = [&](Class* target, const Node* mem_init,
                                   const std::vector<TypePtr>& arg_types,
                                   const std::vector<IrNodePtr>& arg_irs,
                                   const Node& src) -> InitCtorPick {
        const Node* holder = mem_init && mem_init->children.size() >= 2
            ? &initializer_of(target, *mem_init->children[1]) : nullptr;
        if (!holder || (holder->kind != NodeKind::ArgList
                        && holder->kind != NodeKind::InitList)) {
            InitCtorPick p;
            p.ctor = !mem_init && arg_types.empty()
                ? default_ctor_or_template(target, src)
                : pick_constructor(target, arg_types);
            return p;
        }
        return select_init_ctor(target, arg_types, arg_irs, *holder, src,
                                ConvInit::Direct,
                                /*forwarding_tiebreak=*/true,
                                // Base/delegating mem-initializers have
                                // their own semantic access check; the
                                // complete-object rule rejects valid
                                // protected base construction (#2940).
                                /*check_access=*/false);
    };
    // A name designates one of `cls`'s own (non-inherited) fields.
    // `cls->fields` is the FLATTENED table, so the `field_origin`
    // filter is what makes "own" mean own — the same filter the
    // field phase below uses.
    auto names_own_field = [&](std::string_view nm) {
        if (nm.empty()) return false;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] != cls) continue;
            if (cls->fields[i].name == nm) return true;
        }
        return false;
    };
    // Run `f` over every base subobject of `cls` exactly once (a
    // virtual base is listed under BOTH `bases` and
    // `virtual_subobjects`); stop at the first `true`.
    auto any_base = [&](auto&& f) {
        for (Class* b : cls->bases) {
            if (b && f(b)) return true;
        }
        for (Class* vb : cls->virtual_subobjects) {
            if (vb && f(vb)) return true;
        }
        return false;
    };
    // #1037 — the AUTHORITATIVE answer to "does this mem-init name a
    // base of `cls`?": resolve the name node the way every other type
    // site does and compare the resulting `ir::Class` by IDENTITY.
    // The string paths below are fallbacks for the shapes with no
    // resolver pin (instantiated bodies, injected class names); they
    // must not be the primary test, because `Class::name` carries the
    // #657/#989 owner prefix since A6 while a mem-initializer spells
    // the base the way the SOURCE wrote it (`B(7)`, never `ns::B(7)`)
    // — comparing those two dropped the whole base-init `Call`.
    auto direct_base_by_decl = [&](const Node& name_n) -> Class* {
        const Declaration* d = resolve_class_decl(name_n);
        if (!d || !d->ast_node) return nullptr;
        auto it = class_ast_to_ir_.find(NodeKey{d->ast_node});
        if (it == class_ast_to_ir_.end() || !it->second) return nullptr;
        Class* found = it->second;
        return any_base([&](Class* b) { return b == found; }) ? found
                                                              : nullptr;
    };
    // A name spells one of `cls`'s base subobjects. `nm` may be the
    // base `Class`'s OWN (qualified) name — every caller that got it
    // from a `class_def` — or the bare name the source wrote, so the
    // leaf is compared too (#1037). The leaf leg demands uniqueness:
    // two bases whose leaves collide (`ns::B` and `W::B`) is exactly
    // the ambiguity this step exists to stop resolving by luck.
    auto names_direct_base = [&](std::string_view nm) {
        if (nm.empty()) return false;
        if (any_base([&](Class* b) { return b->name == nm; })) return true;
        int hits = 0;
        any_base([&](Class* b) {
            if (b->leaf == nm) ++hits;
            return false;
        });
        return hits == 1;
    };
    // The base subobject `nm` names, under the same rule.
    auto direct_base_by_name = [&](std::string_view nm) -> Class* {
        if (nm.empty()) return nullptr;
        Class* exact = nullptr;
        any_base([&](Class* b) {
            if (b->name == nm) { exact = b; return true; }
            return false;
        });
        if (exact) return exact;
        Class* hit = nullptr;
        int hits = 0;
        any_base([&](Class* b) {
            if (b->leaf == nm) { ++hits; hit = b; }
            return false;
        });
        return hits == 1 ? hit : nullptr;
    };
    // The one base subobject that is an instance of a class template with the
    // name `nm`. The instance `Class` is named with its arguments and, since
    // #1347, the namespace or class of the primary (`ns::TB2<int>`), so the
    // template-name COMPONENT is compared. Two bases with one such name from two
    // namespaces stay unmatched rather than resolved by luck.
    auto direct_base_by_template_leaf = [&](std::string_view nm) -> Class* {
        if (nm.empty() || nm.find('<') != std::string_view::npos) return nullptr;
        auto template_leaf = [](std::string_view s) {
            const std::size_t lt = s.find('<');
            if (lt == std::string_view::npos) return std::string_view{};
            std::string_view head = s.substr(0, lt);
            const std::size_t cc = head.rfind("::");
            return cc == std::string_view::npos ? head : head.substr(cc + 2);
        };
        Class* hit = nullptr;
        bool several = false;
        any_base([&](Class* b) {
            if (b != hit && template_leaf(b->name) == nm) {
                several = hit != nullptr;
                hit = b;
            }
            return several;
        });
        return several ? nullptr : hit;
    };
    // #547 — a mem-initializer whose target is a class-template
    // specialization base is spelled as a TemplateId (`A<int>(a)`,
    // the only legal spelling), while an instantiated base `Class`
    // is named `A<int>`. Spell the mem-init's target the same way so
    // the two meet: NameRef -> its text, TemplateId -> the canonical
    // `Name<args>` string, falling back to the bare template name
    // when the arguments don't spell. `buf` backs the returned view.
    auto meminit_target_name = [&](const Node& mi, std::string& buf)
            -> std::string_view {
        if (mi.children.empty() || !mi.children[0]) return {};
        const Node& name_n = *mi.children[0];
        if (name_n.kind == NodeKind::NameRef) {
            // #547, second spelling — a base can also be named
            // through a type alias: `using AI = A<int>; struct D :
            // AI { D(int a) : AI(a) {} };` is a plain NameRef whose
            // text (`AI`) is not how the base `Class` is named
            // (`A<int>`), so the match below missed and the base
            // ctor call was dropped exactly like the TemplateId
            // case (a non-template base behind a typedef too).
            // Peel the alias the way `resolve_one_base` peels it on
            // the BaseSpec side (#428): `lower_type` chases the
            // alias chain and the resulting IR `Class` supplies its
            // OWN spelling — no third spelling is invented here.
            // [class.base.init]/2 looks a member up first, so an
            // own field (or an already-matching base) keeps its
            // text even when a same-named alias is in scope, and
            // the peel is accepted only when it actually lands on
            // a base of `cls`.
            if (names_own_field(name_n.text)) return name_n.text;
            // #1037 — identify the base and hand back ITS name: the
            // caller compares against `b->name`, which is qualified.
            // Identity first (the AST is already resolved), then the
            // leaf-unique name match for unpinned shapes.
            if (Class* b = direct_base_by_decl(name_n)) return b->name;
            if (Class* b = direct_base_by_name(name_n.text)) return b->name;
            const Declaration* d = resolve_class_decl(name_n);
            if (d && d->ast_node
                && (d->ast_node->kind == NodeKind::UsingAliasDecl
                    || d->ast_node->kind == NodeKind::TypedefDecl)) {
                TypePtr bt = lower_type(name_n);
                if (bt && bt->kind == TypeKind::Struct && bt->class_def
                    && names_direct_base(bt->class_def->name)) {
                    return bt->class_def->name;
                }
            }
            // #1112 — the INJECTED-CLASS-NAME of a class-template base
            // ([temp.local]/1): inside `struct F : TB<int>`, `TB(5, 6)`
            // names the base `TB<int>`.
            if (Class* b = direct_base_by_template_leaf(name_n.text)) return b->name;
            return name_n.text;
        }
        // #1112 — a QUALIFIED base name (`ns::B(3, 4)`, `ns::TB<int>(…)`):
        // the IR `Class` carries the unqualified spelling, so resolve
        // the qualified name to its class and use that class's own
        // name when it is a base subobject; otherwise fall back to the
        // last component's text (a NameRef or a TemplateId).
        if (name_n.kind == NodeKind::QualifiedName
            && !name_n.children.empty() && name_n.children.back()) {
            // In `A<int>::A(12)` (#1114) the last component is the injected-class-name
            // of the class before it, which is the base.
            const auto& parts = name_n.children;
            const Node* before = parts.size() > 1 ? parts[parts.size() - 2].get() : nullptr;
            const bool injected = before && before->kind == NodeKind::TemplateId
                && parts.back()->kind == NodeKind::NameRef && !before->children.empty() && before->children[0]
                && canonical::template_id_head_leaf(*before->children[0]).text == parts.back()->text;
            TypePtr bt = lower_type(injected && parts.size() == 2 ? *before : name_n);
            if (bt && bt->kind == TypeKind::Struct && bt->class_def
                && names_direct_base(bt->class_def->name)) {
                return bt->class_def->name;
            }
            const Node& last = *parts.back();
            if (last.kind == NodeKind::NameRef) {
                if (Class* b = direct_base_by_template_leaf(last.text)) return b->name;
                return last.text;
            }
            if (last.kind == NodeKind::TemplateId) {
                buf.clear();
                if (canonicalize_template_id(last, buf)) return buf;
            }
            return {};
        }
        if (name_n.kind != NodeKind::TemplateId) return {};
        buf.clear();
        const bool spelled = canonicalize_template_id(name_n, buf);
        if (Class* b = spelled ? direct_base_by_name(buf) : nullptr) return b->name;
        // `Outer::In<int>(2)` (#1114): the class says how it is named.
        if (TypePtr bt = lower_type(name_n); bt && bt->kind == TypeKind::Struct && bt->class_def
            && names_direct_base(bt->class_def->name)) return bt->class_def->name;
        if (spelled) return buf;
        if (!name_n.children.empty() && name_n.children[0]
            && name_n.children[0]->kind == NodeKind::NameRef) {
            return name_n.children[0]->text;
        }
        return {};
    };
    auto head_of = [](std::string_view s) -> std::string_view {
        const std::size_t lt = s.find('<');
        return lt == std::string_view::npos ? s : s.substr(0, lt);
    };
    auto find_meminit_for = [&](std::string_view nm) -> const Node* {
        std::string buf;
        for (const auto& c : mem_init_list.children) {
            if (!c || c->kind != NodeKind::MemInit) continue;
            if (c->children.size() < 2) continue;
            if (meminit_target_name(*c, buf) == nm) return c.get();
        }
        // A TemplateId target whose arguments spell differently from
        // the instance's name (an alias argument, an unfolded NTTP)
        // still names the base by its template name. Accept the head
        // match only when it is unambiguous on BOTH sides — exactly
        // one such mem-init and exactly one such base subobject —
        // so two specializations of the same template can never
        // swap their arguments. Field names never carry a `<`, so
        // this path is base-only by construction.
        const std::string_view want = head_of(nm);
        if (want.size() == nm.size()) return nullptr;
        const Node* cand = nullptr;
        for (const auto& c : mem_init_list.children) {
            if (!c || c->kind != NodeKind::MemInit) continue;
            if (c->children.size() < 2) continue;
            if (!c->children[0]
                || c->children[0]->kind != NodeKind::TemplateId) continue;
            if (head_of(meminit_target_name(*c, buf)) != want) continue;
            if (cand) return nullptr;
            cand = c.get();
        }
        if (!cand) return nullptr;
        int base_hits = 0;
        for (std::size_t bi = 0; bi < cls->bases.size(); ++bi) {
            if (bi < cls->base_is_virtual.size()
                && cls->base_is_virtual[bi]) continue;   // counted below
            if (cls->bases[bi] && head_of(cls->bases[bi]->name) == want) {
                ++base_hits;
            }
        }
        for (Class* vb : cls->virtual_subobjects) {
            if (vb && head_of(vb->name) == want) ++base_hits;
        }
        return base_hits == 1 ? cand : nullptr;
    };
    auto pick_base_ctor = [&](Class* base, const Node* mem_init,
                              const std::vector<TypePtr>& arg_types,
                              const std::vector<IrNodePtr>& arg_irs,
                              const Node& src, InitCtorPick& pick)
            -> Function* {
        pick = select_meminit_ctor(base, mem_init, arg_types, arg_irs, src);
        Function* fc = pick.ctor;
        // #1111 — a DECLARED-ONLY pick goes through: `emit_base_ctor_call`
        // turns it into the loud Placeholder, where nulling it out here
        // dropped the base's mem-initializer.
        if (callable_select::ctor_is_declared_only(fc)
            || callable_select::ctor_is_deleted(fc)) {
            return fc;
        }
        if (fc && fc->ast_back) {
            const Node& cb = *fc->ast_back;
            // #466: filled `= default` / synthesized ctors carry a
            // body and are callable; only body-less declared-only /
            // defaulted ctors stay off-limits.
            if ((cb.kind == NodeKind::CtorDecl || cb.is_defaulted)
                && !fc->body && !fc->has_pending_definition) {
                return nullptr;
            }
        }
        return fc;
    };

    // ---- Phase 0: delegating constructor --------------------
    // `Foo(...) : Foo(args) {}` — the mem-init names the ctor's
    // OWN class rather than a base or a member. Per
    // [class.base.init]/6 the target ctor initialises the complete
    // object (bases, virtual bases and every member), so the
    // delegating ctor's prologue is that single call and nothing
    // else — the base/field phases below must not also run.
    // A member can't be spelled with its class's name
    // ([class.mem]/17), so once same-named bases are ruled out the
    // match is unambiguous. Class-template instances carry the
    // `Name<args>` spelling in `cls->name` while the mem-init
    // spells the injected class name, so accept that prefix too.
    // #1037 — the mem-init spells the INJECTED class name, which is
    // always bare, while `cls->name` now carries the #657/#989 owner
    // prefix (`ns::W::Ctx`). Compare against the leaf.
    auto names_own_class = [&](std::string_view nm) {
        if (nm.empty()) return false;
        const std::string_view own = cls->leaf;
        if (nm == own) return true;
        return own.size() > nm.size()
            && own.compare(0, nm.size(), nm) == 0
            && own[nm.size()] == '<';
    };
    // #1864 — the class named through a MEMBER ALIAS of itself (`using
    // Self = D; D(int a) : Self(a, 77) {}`, a `typedef D Self;`, a
    // template's `using Self = D<T>;` / `using Self = D;`) is the same
    // delegation ([class.base.init]/6 asks what the mem-initializer-id
    // DENOTES, and [dcl.typedef]/2 makes the alias denote `D`). The
    // text match above never sees it, so the initializer fell through
    // to the base/field phases, matched neither and was DROPPED in
    // silence. Identify by declaration, the way `meminit_target_name`
    // peels an alias to a BASE: an alias Declaration, lowered as a type
    // (`lower_type` chases the alias chain), must land on `cls` itself
    // — an alias to a base or to an unrelated class lands elsewhere and
    // is left to those phases. [class.base.init]/2 looks a member up
    // first, so an own field of that name keeps the field meaning.
    auto alias_names_own_class = [&](const Node& name_n) {
        if (name_n.kind != NodeKind::NameRef || name_n.text.empty()) {
            return false;
        }
        if (names_own_field(name_n.text)) return false;
        const Declaration* d = resolve_class_decl(name_n);
        if (!d || !d->ast_node
            || (d->ast_node->kind != NodeKind::UsingAliasDecl
                && d->ast_node->kind != NodeKind::TypedefDecl)) {
            return false;
        }
        TypePtr t = lower_type(name_n);
        return t && t->kind == TypeKind::Struct && t->class_def == cls;
    };
    auto pinned_to_own_class = [&](const Node& name_n) {
        const Declaration* d = resolve_class_decl(name_n);
        if (!d || !d->ast_node) return false;
        auto it = class_ast_to_ir_.find(NodeKey{d->ast_node});
        return it != class_ast_to_ir_.end() && it->second == cls;
    };
    const Node* delegating_mi = nullptr;
    for (const auto& c : mem_init_list.children) {
        if (!c || c->kind != NodeKind::MemInit) continue;
        if (c->children.size() < 2 || !c->children[0]) continue;
        const Node& name_n = *c->children[0];
        if (alias_names_own_class(name_n)) {
            delegating_mi = c.get();
            break;
        }
        // #3203 — a QUALIFIED mem-initializer-id (`c::Outer::G()`,
        // `n::Box<T>()`) is a class-or-decltype found by qualified
        // lookup ([class.base.init]/2, [basic.lookup.qual]): no
        // injected-class-name of a base can hide it, so it delegates
        // exactly when it denotes `cls` itself ([class.base.init]/6),
        // even beside a base of the same leaf (`struct G : a::G`). The
        // leaf-text match below never saw this kind, and the
        // initializer fell to the base phase, matched no base and was
        // DROPPED. A qualified name of a base lands on that base and
        // is left to the base phase.
        if (name_n.kind == NodeKind::QualifiedName) {
            bool own = pinned_to_own_class(name_n);
            if (!own) {
                TypePtr t = lower_type(name_n);
                own = t && t->kind == TypeKind::Struct
                    && t->class_def == cls;
            }
            if (!own) continue;
            delegating_mi = c.get();
            break;
        }
        // #1727 — in a class-template instance the injected-class-name
        // arrives as the instance's TemplateId (`Box<int>`): the
        // primary's `Box` is pinned to the class since a constructor
        // is no longer found by that name, and substitute spells a
        // pinned injected-class-name as the specialization. The
        // written `Box<T>(…)` is the same delegation. Spelled like a
        // base mem-init (#547) and compared against the instance's
        // own leaf exactly; a same-named BASE specialization
        // (`B<N - 1>(…)`) is ruled out below.
        std::string tid_buf;
        std::string_view spelled;
        if (name_n.kind == NodeKind::NameRef) {
            if (!names_own_class(name_n.text)) continue;
            spelled = name_n.text;
        } else if (name_n.kind == NodeKind::TemplateId) {
            spelled = meminit_target_name(*c, tid_buf);
            if (spelled.empty() || spelled != cls->leaf) continue;
        } else {
            continue;
        }
        // #1037 — a base whose name shadows the injected class name
        // ([class.base.init]/2). Same rule as the matcher above:
        // identity when the AST pinned it, leaf-unique name otherwise;
        // NEVER the qualified `Class::name` against the source text.
        // #2268 item 2 — but a NameRef the AST pinned to `cls` ITSELF is
        // the injected-class-name, which the class scope finds before any
        // base's ([class.base.init]/2): `struct G : a::G { G(int t) : G()
        // … }` delegates, though the base's leaf is `G` too.
        const bool shadowed_by_base =
            direct_base_by_decl(name_n) != nullptr
            || (!(name_n.kind == NodeKind::NameRef
                  && pinned_to_own_class(name_n))
                && direct_base_by_name(spelled) != nullptr);
        if (shadowed_by_base) continue;
        delegating_mi = c.get();
        break;
    }
    if (delegating_mi) {
        SpanFrame item(*this, *block, *delegating_mi);   // #1001
        std::vector<IrNodePtr> arg_irs;
        std::vector<TypePtr>   arg_types;
        std::vector<const Node*> arg_asts;
        Function* const list_target = pick_list_ctor(cls, delegating_mi, arg_irs, arg_asts);
        if (list_target || collect_meminit_args(cls, delegating_mi, arg_irs, arg_types, arg_asts)) {
            InitCtorPick dpick;
            if (list_target) dpick.ctor = list_target;
            else dpick = select_meminit_ctor(cls, delegating_mi, arg_types, arg_irs, *delegating_mi);
            Function* target = dpick.ctor;
            // #2730 — the delegating twin of #1488's direct-init leg:
            // `X(const S& s, int) : X(s) {}` with `s` of an UNRELATED
            // class and no constructor of `X` accepting it initialises
            // the object from the result of `s`'s `operator X()`
            // ([class.base.init]/6 → [over.match.ctor]; the prvalue is
            // elided into the object, as the declaration leg does for
            // `X x(s);`). `pick_constructor` alone found nothing and
            // the delegation was DROPPED below — the object ran
            // unwritten ("read of uninitialised memory"). The store is
            // the field mem-initializer's same-class one (the ownership
            // funnel, then a constructing `Assign` into `*this`), and
            // it is the whole construction boundary like a delegated
            // call. A class with a delegating constructor has a
            // declared constructor, so `direct_init_reaches_conversion_fn`
            // holds for braces too.
            //
            // #2930 — and the same store when the one argument is
            // already a `cls` (or of a class derived from it): the
            // delegation then targets `cls`'s copy / move constructor,
            // which has no `Function` when it is the implicit trivial
            // one, so `pick_constructor` returns null instead of a
            // converting `cls(const B&)` to a farther base.
            TypePtr deleg_at = arg_types.size() == 1 ? arg_types[0] : nullptr;
            if (deleg_at && deleg_at->kind == TypeKind::Reference) {
                deleg_at = deleg_at->pointee;
            }
            const bool deleg_copy = deleg_at
                && deleg_at->kind == TypeKind::Struct && deleg_at->class_def
                && (deleg_at->class_def == cls
                    || callable_select::class_is_base_of(
                           cls, deleg_at->class_def));
            // #2268 — and when the pick IS that copy / move constructor,
            // explicitly defaulted and left without a body because it is
            // trivial (`D(const D&) = default;`, `D(D&&) = default;`): the
            // body-less target was nulled below and the delegation DROPPED,
            // the object ran unwritten. A trivial copy is the same store.
            const bool trivial_defaulted_self = target
                && target->is_constructor && target->owning_class == cls
                && callable_select::is_explicitly_defaulted(target)
                && !target->body && !target->has_pending_definition
                && !callable_select::ctor_is_deleted(target)
                && target->params.size() == 2 && target->params[1]
                && target->params[1]->type
                && target->params[1]->type->kind == TypeKind::Reference
                && target->params[1]->type->pointee
                && target->params[1]->type->pointee->kind == TypeKind::Struct
                && target->params[1]->type->pointee->class_def == cls;
            if ((!target || (trivial_defaulted_self && deleg_copy))
                && arg_irs.size() == 1 && arg_irs[0]
                && arg_asts.size() == 1 && arg_asts[0]
                && (deleg_copy
                    || (direct_init_reaches_conversion_fn(cls, *delegating_mi)
                        && convert_via_source_conversion_fn(
                               arg_irs[0], module_->types.struct_of(cls),
                               *delegating_mi, ConvInit::Direct,
                               arg_asts[0])))) {
                TypePtr self_t = module_->types.struct_of(cls);
                const Node& source = source_of_argument(
                    *arg_asts[0], delegating_mi->children.size() > 1 && delegating_mi->children[1]
                                      ? *delegating_mi->children[1] : *arg_asts[0]);
                IrNodePtr rhs =
                    own_into(std::move(arg_irs[0]), self_t, source,
                             ConsumerKind::AssignRhs,
                             SlotPolicy::ConsumerOwns)
                        .as_value(*this, source);
                auto this_ref = make_node(IrKind::VarRef, *delegating_mi);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                auto deref = make_node(IrKind::UnaryOp, *delegating_mi);
                deref->un_op = UnOp::Deref;
                deref->type = self_t;
                deref->children.push_back(std::move(this_ref));
                auto assign = make_node(IrKind::Assign, *delegating_mi);
                assign->type = self_t;
                assign->children.push_back(std::move(deref));
                assign->children.push_back(std::move(rhs));
                auto stmt = make_node(IrKind::ExprStmt, *delegating_mi);
                stmt->children.push_back(std::move(assign));
                stmt->ctor_inits_slot = kCtorInitsAllSlots;
                block->children.push_back(std::move(stmt));
                return block;
            }
            // Self-delegation is UB and would loop forever; a
            // declared-only / defaulted target has no body for the
            // runtime to enter.
            if (target == &fn) target = nullptr;
            if (target) report_ambiguous_inherited_ctor_pick(*delegating_mi, *target,
                                                             arg_irs.size());
            if (!target && dpick.ambiguous) {
                auto stmt = make_node(IrKind::ExprStmt, *delegating_mi);
                stmt->children.push_back(hard_placeholder(
                    *delegating_mi, "delegating mem-initializer: call to "
                                    "constructor of " + std::string(cls->name)
                                    + " is ambiguous"));
                stmt->ctor_inits_slot = kCtorInitsAllSlots;
                block->children.push_back(std::move(stmt));
                return block;
            }
            // #1113 (route 1) — a DECLARED-ONLY delegation target
            // (`D(int x);` defined in another TU, or never): nulling it
            // out below DROPPED the delegation and the object ran
            // zero-filled in silence. The prologue is the same hard
            // Placeholder every other declared-only route emits; a
            // body-less `= default` target keeps the fallback.
            // …and a DELETED target (`D(int) = delete; D() : D(1) {}`,
            // clang rejects) took the same silent drop: the C8 report
            // covers argument conversions, never a mem-initializer.
            if (callable_select::ctor_is_declared_only(target)
                || callable_select::ctor_is_deleted(target)) {
                auto stmt = make_node(IrKind::ExprStmt, *delegating_mi);
                stmt->children.push_back(hard_placeholder(
                    *delegating_mi,
                    callable_select::ctor_is_deleted(target)
                        ? callable_select::deleted_ctor_reason(cls, target)
                        : callable_select::declared_only_ctor_reason(
                              cls, target)));
                stmt->ctor_inits_slot = kCtorInitsAllSlots;
                block->children.push_back(std::move(stmt));
                return block;
            }
            // #2300 T7c — `: D()` delegating to a default constructor that
            // is not user-provided VALUE-initialises the object ([class.
            // base.init]/7 → [dcl.init]/9): `ZeroFill` first, as for a
            // value-initialised base.
            if (arg_irs.empty() && target
                && (target->implicitly_declared
                    || callable_select::is_explicitly_defaulted(target))) {
                auto this_ref = make_node(IrKind::VarRef, *delegating_mi);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                auto deref = make_node(IrKind::UnaryOp, *delegating_mi);
                deref->un_op = UnOp::Deref;
                deref->type = module_->types.struct_of(cls);
                deref->children.push_back(std::move(this_ref));
                emit_zero_fill(*block, std::move(deref), *delegating_mi, 2);
            }
            if (target && target->ast_back) {
                const Node& tb = *target->ast_back;
                // #466: a filled `= default` / synthesized target
                // carries a body — callable despite not being a
                // CtorDef.
                if ((tb.kind != NodeKind::CtorDef || tb.is_defaulted)
                    && !target->body
                    && !target->has_pending_definition) {
                    target = nullptr;
                }
            } else if (target && !target->body) {
                target = nullptr;
            }
            if (target) {
                auto call = make_node(IrKind::Call, *delegating_mi);
                call->callee = target;
                call->type = module_->types.void_t();
                // The delegating ctor's own `this` IS the object — pass it
                // through unchanged (no base-subobject offsetting). It is
                // a base subobject exactly when the delegating constructor
                // was entered for one: the target inherits that
                // (`ctor_delegating_call`, #2268 item 3).
                call->ctor_delegating_call = true;
                auto this_ref = make_node(IrKind::VarRef, *delegating_mi);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                call->children.push_back(std::move(this_ref));
                build_deferred_brace_args(arg_irs, arg_asts, *target);
                for (std::size_t i = 0; i < arg_irs.size(); ++i) {
                    TypePtr pt = nullptr;
                    const std::size_t pidx = i + 1;
                    if (pidx < target->params.size()) {
                        const Variable* pv = target->params[pidx].get();
                        if (pv) pt = pv->type;
                    }
                    // d08 — the one-UDC retry's pick (#544): convert
                    // first, as the member route does.
                    const Node& asrc = i < arg_asts.size() && arg_asts[i]
                        ? *arg_asts[i] : *delegating_mi;
                    if (dpick.needs_conversion) {      // a class argument, too
                        convert_arg_for_udc_ctor(arg_irs[i], pt, asrc, &asrc, target, pidx);
                    }
                    // D3 (lower_byval.cpp) — one funnel, replacing the
                    // `bind_ref` / `to_rvalue` fork; a by-value class
                    // parameter of the delegated-to ctor now gets its
                    // D2 temp (undestroyed here — #1001).
                    call->children.push_back(
                        list_target ? pass_list_object(std::move(arg_irs[i]), *target, asrc)
                                    : pass_arg(std::move(arg_irs[i]), pt, asrc));
                }
                // `D() : D(0.0) {}` with `D(double a, double b = 1.0)`: the
                // delegation uses the default argument like any other call.
                append_ctor_default_args(*call, *target, arg_irs.size());
                auto stmt = make_node(IrKind::ExprStmt, *delegating_mi);
                stmt->children.push_back(std::move(call));
                // The delegated-to ctor builds the complete object
                // ([class.base.init]/6), so this one statement is the
                // construction boundary for every subobject (#764).
                stmt->ctor_inits_slot = kCtorInitsAllSlots;
                block->children.push_back(std::move(stmt));
            }
        }
        return block;
    }

    // ---- Phase 1: virtual-base init (most-derived only) -----
    // Per [class.base.init]/13, virtual bases are initialised by
    // the MOST-DERIVED class's constructor. Intermediate ctors,
    // when invoked as base subobjects (ctor_subobject_call=true
    // on the IR Call), skip this entire block via the runtime
    // `__most_derived` guard. We emit the block as an IfStmt;
    // the tree-interp's IfStmt evaluator reads the bool and runs
    // (or skips) the inner Block.
    if (!cls->virtual_subobjects.empty() && fn.most_derived_local) {
        // One stamp for the whole guarded block, keyed on the FIRST
        // virtual base's slot (#764). The individual calls live one
        // Block deeper than the statement list the ladder scans, so
        // the boundary they share is "after the guard block" — the
        // conservative direction: a throw from inside it destroys no
        // virtual base at all, never one that was never built.
        SlotStamp vb_stamp{block.get(), block->children.size(), -1};
        for (std::size_t vi = 0; vi < cls->fields.size(); ++vi) {
            if (vi < cls->field_origin.size()
                && cls->field_origin[vi] == cls->virtual_subobjects.front()) {
                vb_stamp.slot = static_cast<int>(vi);
                break;
            }
        }
        auto vb_block = make_node(IrKind::Block, mem_init_list);
        for (Class* vb : cls->virtual_subobjects) {
            if (!vb) continue;
            SpanFrame item(*this, *vb_block, mem_init_list);   // #1001
            // #2483 — each virtual base's last statement carries its slot,
            // so the ladder can unwind the virtual bases already built
            // when a later one's constructor throws (`ladder_vbase_block`).
            // The block's own stamp above stays the boundary of all of them.
            SlotStamp vb_item_stamp{vb_block.get(), vb_block->children.size(),
                                    -1};
            for (std::size_t vi = 0; vi < cls->fields.size(); ++vi) {
                if (vi < cls->field_origin.size() && cls->field_origin[vi] == vb) {
                    vb_item_stamp.slot = static_cast<int>(vi);
                    break;
                }
            }
            const Node* mi = find_meminit_for(vb->name);
            std::vector<IrNodePtr> arg_irs;
            std::vector<TypePtr>   arg_types;
            std::vector<const Node*> arg_asts;
            const Node* src = mi ? mi : &mem_init_list;
            if (Function* const lc = pick_list_ctor(vb, mi, arg_irs, arg_asts)) {
                if (auto stmt = emit_base_ctor_call(vb, lc, std::move(arg_irs), arg_asts, *src,
                                                    /*needs_conversion=*/false, /*list_argument=*/true))
                    vb_block->children.push_back(std::move(stmt));
                continue;
            }
            if (!collect_meminit_args(vb, mi, arg_irs, arg_types, arg_asts)) {
                continue;
            }
            const Node* const written = mi && mi->children.size() >= 2
                ? &initializer_of(vb, *mi->children[1]) : nullptr;
            if (written && written->kind == NodeKind::InitList
                && aggregate_base_init(*vb_block, vb, find_base_slot(vb), *written, *src))
                continue;
            InitCtorPick vb_pick;
            Function* fc = pick_base_ctor(vb, mi, arg_types, arg_irs, *src,
                                          vb_pick);
            if (!fc && vb_pick.ambiguous) {
                vb_block->children.push_back(ambiguous_base_init(vb, *src));
                continue;
            }
            // The base's copy, implicit and trivial, is a constructor too:
            // it goes before the elements.
            if (emit_trivial_base_copy(*vb_block, vb, fc, arg_irs, arg_types,
                                       arg_asts, *src))
                continue;
            if (!fc && written && written->kind == NodeKind::ArgList
                && aggregate_base_init(*vb_block, vb, find_base_slot(vb), *written, *src))
                continue;
            if (fc) report_ambiguous_inherited_ctor_pick(*src, *fc, arg_irs.size());
            // #2300 T7d-3 — `: V()` VALUE-initialises the virtual base as
            // Phase 2 does a non-virtual one ([dcl.init]/9): with no
            // user-provided default constructor, zero-initialisation of its
            // (base-subobject, non-virtual) part first. It was dropped —
            // the cell model's zero cells hid it.
            if (mi && arg_irs.empty()
                && (!fc || fc->implicitly_declared
                    || callable_select::is_explicitly_defaulted(fc))
                && !callable_select::ctor_is_deleted(fc)) {
                const std::size_t bs = find_base_slot(vb);
                if (bs != SIZE_MAX) {
                    auto addr = build_base_addr(vb, bs, *src);
                    auto deref = make_node(IrKind::UnaryOp, *src);
                    deref->un_op = UnOp::Deref;
                    deref->type = module_->types.struct_of(vb);
                    deref->children.push_back(std::move(addr));
                    emit_zero_fill(*vb_block, std::move(deref), *src, 1);
                }
            }
            if (auto stmt = emit_base_ctor_call(
                    vb, fc, std::move(arg_irs), arg_asts, *src,
                    vb_pick.needs_conversion)) {
                vb_block->children.push_back(std::move(stmt));
            }
        }
        if (!vb_block->children.empty()) {
            stamp_complete_vbase_slots(*vb_block, cls);
            // `if (__most_derived) { vb_block }`.
            auto cond = make_node(IrKind::VarRef, mem_init_list);
            cond->var_ref = fn.most_derived_local;
            cond->type = fn.most_derived_local->type;
            auto if_stmt = make_node(IrKind::If, mem_init_list);
            if_stmt->children.push_back(std::move(cond));
            if_stmt->children.push_back(std::move(vb_block));
            block->children.push_back(std::move(if_stmt));
        }
    }

    // ---- Phase 2: non-virtual direct base init --------------
    // Iterate `cls->bases` in BaseSpec order per [class.base.
    // init]/11. Virtual bases are skipped here — they are part
    // of `virtual_subobjects` and were handled in Phase 1 above.
    // Each base ctor invocation is tagged
    // `ctor_subobject_call = true` inside `emit_base_ctor_call`.
    for (std::size_t bi = 0; bi < cls->bases.size(); ++bi) {
        Class* base = cls->bases[bi];
        if (!base) continue;
        SpanFrame item(*this, *block, mem_init_list);   // #1001
        // Skip virtual bases — Phase 1 handles them.
        if (bi < cls->base_is_virtual.size()
            && cls->base_is_virtual[bi]) continue;
        const std::size_t base_stamp_slot = find_base_slot(base);
        SlotStamp stamp{block.get(), block->children.size(),
                        base_stamp_slot == SIZE_MAX
                            ? -1 : static_cast<int>(base_stamp_slot)};
        const Node* mem_init = find_meminit_for(base->name);
        std::vector<IrNodePtr> arg_irs;
        std::vector<TypePtr>   arg_types;
        std::vector<const Node*> arg_asts;
        const Node* src_for_call = mem_init ? mem_init : &mem_init_list;
        // #2300 T7d-2a review r1 (4a) — `: B{x, y}` on an AGGREGATE base
        // is list-initialisation of the base subobject ([class.base.init]
        // /7, [dcl.init.list]/3): the member route's two legs — a
        // constructor the list selects (a copy from one same-class
        // element), else the positional aggregate stores. It was DROPPED
        // (no constructor to call), and a reference member stayed unbound.
        const Node* const written = mem_init && mem_init->children.size() >= 2
            ? &initializer_of(base, *mem_init->children[1]) : nullptr;
        if (written && written->kind == NodeKind::InitList
            && aggregate_base_init(*block, base, base_stamp_slot, *written, *src_for_call))
            continue;
        if (Function* const lc = pick_list_ctor(base, mem_init, arg_irs, arg_asts)) {
            if (auto stmt = emit_base_ctor_call(base, lc, std::move(arg_irs), arg_asts, *src_for_call,
                                                /*needs_conversion=*/false, /*list_argument=*/true))
                block->children.push_back(std::move(stmt));
            continue;
        }
        if (!collect_meminit_args(base, mem_init, arg_irs, arg_types, arg_asts)) {
            continue;
        }
        InitCtorPick base_pick;
        Function* base_ctor = pick_base_ctor(base, mem_init, arg_types,
                                             arg_irs, *src_for_call,
                                             base_pick);
        if (!base_ctor && base_pick.ambiguous) {
            block->children.push_back(
                ambiguous_base_init(base, *src_for_call));
            continue;
        }
        if (emit_trivial_base_copy(*block, base, base_ctor, arg_irs, arg_types,
                                   arg_asts, *src_for_call))
            continue;
        if (!base_ctor && written && written->kind == NodeKind::ArgList
            && aggregate_base_init(*block, base, base_stamp_slot, *written, *src_for_call))
            continue;
        if (base_ctor) report_ambiguous_inherited_ctor_pick(*src_for_call, *base_ctor,
                                                            arg_irs.size());
        // #2283 — `: B(y)` with no viable constructor of a non-aggregate
        // base is ill-formed; the call below would silently drop it.
        if (!base_ctor && written && written->kind != NodeKind::InitList) {
            report_no_viable_ctor(base, arg_irs, arg_asts, *mem_init);
        }
        // #2300 T7c — `: B()` / `: B{}` VALUE-initialises the base
        // ([dcl.init]/9): with no user-provided default constructor that
        // is zero-initialisation first, then the (implicit / defaulted)
        // constructor — the cell model's zero cells hid that nothing
        // wrote the zero. `ZeroFill` zeroes what nothing initialised (the
        // default member initialisers the storage build applied are
        // kept: none runs twice).
        if (mem_init && arg_irs.empty()
            && (!base_ctor || base_ctor->implicitly_declared
                || callable_select::is_explicitly_defaulted(base_ctor))
            && !callable_select::ctor_is_deleted(base_ctor)) {
            const std::size_t bs = find_base_slot(base);
            if (bs != SIZE_MAX) {
                auto addr = build_base_addr(base, bs, *src_for_call);
                auto deref = make_node(IrKind::UnaryOp, *src_for_call);
                deref->un_op = UnOp::Deref;
                deref->type = module_->types.struct_of(base);
                deref->children.push_back(std::move(addr));
                emit_zero_fill(*block, std::move(deref), *src_for_call, 1);
            }
        }
        if (auto stmt = emit_base_ctor_call(
                base, base_ctor, std::move(arg_irs), arg_asts,
                *src_for_call, base_pick.needs_conversion)) {
            block->children.push_back(std::move(stmt));
        }
    }

    // ---- Phase 3: member init, in DECLARATION order ----------
    // [class.base.init]/13.4 — non-static data members are
    // initialised in the order they were DECLARED in the class,
    // regardless of the order of the mem-initializers (#679).
    // Phase 3 therefore walks `cls->fields`, not the mem-init
    // list, and each field takes one of two routes:
    //   - an explicit MemInit names it → the ctor-dispatch /
    //     bitwise-assign lowering further below;
    //   - no MemInit and no default member initializer → the
    //     implicit default-ctor call (#466, `emit_implicit_field
    //     _default`), which used to be a separate pass ahead of
    //     ALL explicit inits and so could run a later member's
    //     default ctor before an earlier member's mem-init.

    // #466 — own class-typed fields with NO explicit MemInit and
    // NO default member initializer get their default ctor called,
    // per [class.base.init]/9.3. Before this, `P() {}` left a
    // `std::string` member at zero payload while `P() : s() {}`
    // constructed it. Fields whose class has no callable default
    // ctor keep the zero-fill payload (status quo).
    // #1012 — the array-member twin of `emit_implicit_field_default`:
    // an omitted `T arr[N]` member default-initialises EVERY element
    // ([dcl.init]/7.1 through [class.base.init]/9), so the prologue
    // emits one `T::T(&this->arr[k])` per element. Without it a
    // user-written ctor left the elements unconstructed while the
    // interpreter's `build_struct_fields_m` suppressed their default
    // member initialisers (its `CtorOwned` mode now trusts this
    // prologue to apply them), i.e. a zeroed array member.
    auto emit_implicit_array_field_default = [&](std::size_t fi,
                                                 TypePtr ft) -> bool {
        std::vector<std::uint32_t> dims;
        TypePtr elem = ft;
        while (elem && elem->kind == TypeKind::Array) {
            dims.push_back(elem->array.size);
            elem = elem->array.elem;
        }
        if (!elem || elem->kind != TypeKind::Struct || !elem->class_def) {
            return false;
        }
        // #1012 round 2 — ask the STAMP, which is exactly what the
        // interpreter's #787 carve-out reads. It is already computed
        // here (`mark_array_fields_ctor_owned` runs before body
        // lowering) and it folds in both the shared predicate and any
        // sticky veto an earlier emitter raised, so the two sides
        // cannot disagree. A private copy of the unroll bound here is
        // exactly how round 1 left a 5000-element member initialised
        // by nobody.
        if (!cls || !cls->array_field_owned_by_ctor(fi)) return false;
        Function* fd = default_ctor_or_template(elem->class_def, mem_init_list);
        if (!callable_select::ctor_has_runtime_body(fd)) return false;
        std::size_t total = 1;
        for (std::uint32_t d : dims) {
            total *= static_cast<std::size_t>(d);
        }
        TypePtr idx_t = module_->types.int_t(::target::IntKind::Int);
        TypePtr elem_ptr = module_->types.pointer_to(elem);
        const auto array = [&]() -> IrNodePtr {
            auto this_ref = make_node(IrKind::VarRef, mem_init_list);
            this_ref->var_ref = this_param;
            this_ref->type = this_param->type;
            auto deref = make_node(IrKind::UnaryOp, mem_init_list);
            deref->un_op = UnOp::Deref;
            deref->type = module_->types.struct_of(cls);
            deref->children.push_back(std::move(this_ref));
            IrNodePtr fa = make_node(IrKind::FieldAccess, mem_init_list);
            fa->class_ref = cls;
            fa->field_index = static_cast<std::uint32_t>(fi);
            fa->type = ft;
            fa->children.push_back(std::move(deref));
            return fa;
        };
        const auto construct = [&](IrNodePtr element) {
            auto addr = make_node(IrKind::UnaryOp, mem_init_list);
            addr->un_op = UnOp::AddrOf;
            addr->type = elem_ptr;
            addr->children.push_back(std::move(element));
            auto call = make_node(IrKind::Call, mem_init_list);
            call->callee = fd;
            call->type = module_->types.void_t();
            call->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, mem_init_list);
            stmt->children.push_back(std::move(call));
            return with_ctor_default_args(std::move(stmt), mem_init_list);   // #2300 T7d-2a
        };
        if (total > kArrayMemberUnrollLimit) {   // #1161
            block->children.push_back(build_elements_in_loop(
                *current_fn_, array, ft,
                [&](Variable* n) { return construct(element_at(array, n, mem_init_list)); }, mem_init_list));
            return true;
        }
        for (std::size_t f = 0; f < total; ++f) {
            IrNodePtr cur = array();
            std::size_t rest = f;
            std::vector<std::size_t> ix(dims.size());
            for (std::size_t d = dims.size(); d > 0; --d) {
                ix[d - 1] = rest % dims[d - 1];
                rest /= dims[d - 1];
            }
            for (std::size_t d = 0; d < dims.size(); ++d) {
                TypePtr cur_t = cur->type;
                TypePtr next_t = (cur_t && cur_t->kind == TypeKind::Array)
                                     ? cur_t->array.elem : nullptr;
                auto subs = make_node(IrKind::Subscript, mem_init_list);
                subs->type = next_t;
                subs->children.push_back(std::move(cur));
                auto k = make_node(IrKind::IntConst, mem_init_list);
                k->int_value = static_cast<std::int64_t>(ix[d]);
                k->type = idx_t;
                subs->children.push_back(std::move(k));
                cur = std::move(subs);
            }
            block->children.push_back(construct(std::move(cur)));
        }
        return true;
    };

    auto emit_implicit_field_default = [&](std::size_t fi) {
        TypePtr ft = cls->fields[fi].type;
        if (ft && ft->kind == TypeKind::Array) {
            if (fi < cls->field_init_ast.size()
                && cls->field_init_ast[fi]) return;
            emit_implicit_array_field_default(fi, ft);
            return;
        }
        if (!ft || ft->kind != TypeKind::Struct || !ft->class_def) {
            return;
        }
        if (fi < cls->field_init_ast.size()
            && cls->field_init_ast[fi]) return;
        // #3173 — the member's own lvalue, for the case no constructor
        // of its class runs here.
        auto member_lv = [&]() {
            auto tr = make_node(IrKind::VarRef, mem_init_list);
            tr->var_ref = this_param;
            tr->type = this_param->type;
            auto dr = make_node(IrKind::UnaryOp, mem_init_list);
            dr->un_op = UnOp::Deref;
            dr->type = module_->types.struct_of(cls);
            dr->children.push_back(std::move(tr));
            auto f = make_node(IrKind::FieldAccess, mem_init_list);
            f->class_ref = cls;
            f->field_index = static_cast<std::uint32_t>(fi);
            f->type = ft;
            f->children.push_back(std::move(dr));
            return f;
        };
        Function* fd = default_ctor_or_template(ft->class_def, mem_init_list);
        // Callable now (synthesized / filled `= default` body) or
        // later (user CtorDef whose body is still pending in this
        // phase).
        if (!fd || !callable_select::ctor_has_runtime_body(fd)) {
            apply_member_nsdmi_without_ctor(*block, cls, fi, *member_lv(),
                                            mem_init_list);
            return;
        }
        auto this_ref = make_node(IrKind::VarRef, mem_init_list);
        this_ref->var_ref = this_param;
        this_ref->type = this_param->type;
        auto deref = make_node(IrKind::UnaryOp, mem_init_list);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(cls);
        deref->children.push_back(std::move(this_ref));
        auto fa = make_node(IrKind::FieldAccess, mem_init_list);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(fi);
        fa->type = ft;
        fa->children.push_back(std::move(deref));
        auto addr = make_node(IrKind::UnaryOp, mem_init_list);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(ft);
        addr->children.push_back(std::move(fa));
        auto call = make_node(IrKind::Call, mem_init_list);
        call->callee = fd;
        call->type = module_->types.void_t();
        call->children.push_back(std::move(addr));
        append_ctor_default_args(*call, *fd, 0);   // #2300 T7d-2a
        auto stmt = make_node(IrKind::ExprStmt, mem_init_list);
        stmt->children.push_back(std::move(call));
        block->children.push_back(std::move(stmt));
    };

    // #680 — a default member initializer that names a SIBLING member
    // (`struct S { int a = 3; int b = a * 2; };`) has to be evaluated
    // HERE, at this field's position in declaration order, whenever a
    // constructor runs: the `Class::field_init_ir` copy a backend
    // evaluates at default-construction time only ever sees the
    // class's own defaults, so `S(int x) : a(x) {}` would leave `b`
    // reading the default `a`. Emitted ONLY for the sibling-reading
    // shape — every other initializer already lands correctly through
    // the default-value path, and re-running it here would duplicate
    // its side effects. Class-typed members stay out too: assigning
    // over one is not the same as constructing it, and that shape
    // needs the mem-init ctor dispatch below, not an Assign.
    auto emit_sibling_reading_member_init = [&](std::size_t fi) -> bool {
        if (fi >= cls->field_init_ast.size()) return false;
        const Node* init = cls->field_init_ast[fi];
        if (!init) return false;
        TypePtr ft = cls->fields[fi].type;
        if (!ft || ft->kind == TypeKind::Struct
            || ft->kind == TypeKind::Array) return false;
        if (!reads_class_member(*init)) return false;
        // docs/design/on-use-units.md — the ctor USES the NSDMI it
        // re-evaluates in its prologue; the code is the NSDMI's unit.
        UnitScope nsdmi_unit(*this, UnitKey::nsdmi(cls, static_cast<int>(fi)),
                             /*edge=*/true);
        IrNodePtr rhs = to_rvalue(lower_expr(*init));
        if (!rhs || rhs->kind == IrKind::Placeholder) return false;
        auto this_ref = make_node(IrKind::VarRef, *init);
        this_ref->var_ref = this_param;
        this_ref->type = this_param->type;
        auto deref = make_node(IrKind::UnaryOp, *init);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(cls);
        deref->children.push_back(std::move(this_ref));
        auto fa = make_node(IrKind::FieldAccess, *init);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(fi);
        fa->type = ft;
        fa->children.push_back(std::move(deref));
        auto assign = make_node(IrKind::Assign, *init);
        assign->type = ft;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(rhs));
        auto stmt = make_node(IrKind::ExprStmt, *init);
        stmt->children.push_back(std::move(assign));
        block->children.push_back(std::move(stmt));
        return true;
    };

    // #1054 — "the tail of this array member CANNOT be value-
    // initialised, because its element type's default constructor is
    // deleted". One-sided by construction: it answers true only for a
    // user-written `= delete` on the picked default ctor, so an
    // element class whose default ctor merely failed to materialise
    // keeps the pre-existing silence rather than turning into a
    // spurious rejection.
    auto array_member_tail_needs_deleted_default =
        [&](TypePtr arr_type) -> bool {
        TypePtr elem = arr_type;
        while (elem && elem->kind == TypeKind::Array) elem = elem->array.elem;
        if (!elem || elem->kind != TypeKind::Struct || !elem->class_def) {
            return false;
        }
        Function* fd = pick_constructor(elem->class_def,
                                        std::vector<TypePtr>{});
        return fd && fd->ast_back && fd->ast_back->is_deleted;
    };

    // [class.base.init]/9 — a VARIANT member (one sharing union storage:
    // a member of an anonymous union, or of the union itself) that no
    // mem-initializer designates is not initialised at all (/9.2), and
    // its default member initializer is used only while no other member
    // of the same union is designated (/9.1): `union { D u; int i; };
    // U() : i(0) {}` runs no `D()`.
    auto designated_member = [&](std::size_t k) {
        const Node* m = find_meminit_for(cls->fields[k].name);
        std::string nb_buf;
        return m && m->children[0]
            && m->children[0]->kind == NodeKind::NameRef
            && !names_direct_base(meminit_target_name(*m, nb_buf));
    };
    auto variant_member_uninitialised = [&](std::size_t fi) {
        if (fi >= cls->field_union_rep.size() || cls->field_union_rep[fi] < 0) {
            return false;
        }
        if (fi >= cls->field_init_ast.size() || !cls->field_init_ast[fi]) {
            return true;
        }
        for (std::size_t k = 0; k < cls->fields.size(); ++k) {
            if (k == fi || k >= cls->field_union_rep.size()
                || cls->field_union_rep[k] != cls->field_union_rep[fi]
                || (k < cls->field_origin.size() && cls->field_origin[k] != cls)) {
                continue;
            }
            if (designated_member(k)) return true;
        }
        return false;
    };
    for (std::size_t fi = 0; fi < cls->fields.size(); ++fi) {
        if (fi < cls->field_origin.size()
            && cls->field_origin[fi] != cls) continue;
        SpanFrame item(*this, *block, mem_init_list);   // #1001
        SlotStamp stamp{block.get(), block->children.size(),
                        static_cast<int>(fi)};
        // The mem-initializer naming this field, if any. Only a
        // plain NameRef can name a member; a target that spells a
        // direct base was already consumed by Phase 1/2 (asked
        // through `meminit_target_name` so an alias-spelled base
        // — `: AI(a)` for `using AI = A<int>` — is recognised here
        // too, since the raw text would otherwise read as an
        // unknown field name).
        const Node* mi = find_meminit_for(cls->fields[fi].name);
        if (mi) {
            std::string nb_buf;
            if (!mi->children[0]
                || mi->children[0]->kind != NodeKind::NameRef
                || names_direct_base(meminit_target_name(*mi, nb_buf))) {
                mi = nullptr;
            }
        }
        if (!mi && variant_member_uninitialised(fi)) continue;
        if (!mi) {
            // #787 — [class.base.init]/9: the default member
            // initializer is used exactly when the mem-initializer
            // list omits this member, and /13.4 puts it HERE — after
            // the base subobjects, at the member's declaration-order
            // position. `Class::nsdmi_ctor_owned` is the contract
            // with the backend's storage build: set, it stops
            // evaluating `field_init_ir` eagerly (which ran the
            // initializer before the base ctors, and a second time
            // when a mem-initializer also named the member).
            if (cls->nsdmi_ctor_owned
                && fi < cls->field_init_ast.size()
                && cls->field_init_ast[fi]) {
                auto ni = make_node(IrKind::NsdmiInit, mem_init_list);
                ni->class_ref = cls;
                ni->field_index = static_cast<std::uint32_t>(fi);
                ni->var_ref = this_param;
                block->children.push_back(std::move(ni));
                continue;
            }
            if (!emit_sibling_reading_member_init(fi)) {
                emit_implicit_field_default(fi);
            }
            continue;
        }
        const Node* c = mi;   // source node for the emitted IR below
        const std::uint32_t field_idx = static_cast<std::uint32_t>(fi);
        TypePtr field_type = cls->fields[fi].type;
        // (`: w({a, b})` is `: w{a, b}`.)
        const Node& args_n = initializer_of(field_type && field_type->kind == TypeKind::Struct
                                                ? field_type->class_def : nullptr, *mi->children[1]);
        if (args_n.kind != NodeKind::ArgList
            && args_n.kind != NodeKind::InitList) continue;
        // CB-126: when the field is class-typed and the mem-init
        // names a ctor argument list, route through the field's
        // ctor instead of bit-copying with a plain Assign.
        //   - `: v()` (empty args) — call the field class's
        //     default ctor.
        //   - `: v(o.v)` (single arg of the same class) — call
        //     the field class's copy/move ctor.
        //   - `: v(a, b)` (multi-arg) — call the matching
        //     user-declared ctor.
        // Without this, `C() : v() {}` produced an empty body
        // (the empty-args branch skipped entirely) and
        // `C(const C& o) : v(o.v) {}` produced a bitwise field
        // assign (sharing the source's ref-counted ptr without
        // bumping the count). Both leave class-template fields
        // with default-initialised payload.
        Class* field_cls = (field_type
                              && field_type->kind == TypeKind::Struct)
                                ? field_type->class_def : nullptr;
        // #2300 T7c — `: m()` / `: m{}` on a CLASS member (or an array of
        // class elements) is VALUE-initialisation ([dcl.init.general]/9):
        // with no user-provided default constructor the member is zero-
        // initialised first, then default-initialised. `ZeroFill` is that
        // zero step (the default member initialisers the storage build
        // already applied keep their values; none runs twice); the routes
        // below then run the default constructor, if any. A user-provided
        // default constructor value-initialises by itself: no zero.
        // The storage build applied the member's own default member
        // initialisers unless the enclosing class's initializer for the
        // member replaces the whole member (#787 `None`).
        //
        // #3173 — and unless the member's own class is constructor-owned
        // with a default constructor that has a body: the storage build
        // then leaves its initialisers to that constructor
        // (`member_nsdmi_mode`), which a brace list decomposing the
        // member never calls — `struct M { int a; T c = T(7); };` with
        // `P() : m{2} {}` left `m.c` unbuilt. The decomposition applies
        // them itself then (`member_storage`).
        const bool member_own_nsdmi =
            field_idx < cls->field_init_ast.size() && cls->field_init_ast[field_idx];
        const NsdmiMode member_storage = member_storage_mode(cls, field_idx, NsdmiMode::CtorOwned);
        const bool member_nsdmi_applied =
            !member_own_nsdmi
            && !(field_cls && own_initializer_left_out(field_cls, member_storage));
        // The list of an aggregate member is lowered like a default initializer
        // `= {…}`, one value built in place, where no storage build applied a
        // default initializer anywhere in the member.
        TypePtr member_leaf = field_type;
        while (member_leaf && member_leaf->kind == TypeKind::Array) member_leaf = member_leaf->array.elem;
        if (args_n.kind == NodeKind::InitList && !storage_applies_initializer(cls, fi) && member_leaf
            && member_leaf->kind == TypeKind::Struct && member_leaf->class_def
            && member_leaf->class_def->is_aggregate()
            && !lone_element_is_object_of(args_n, field_type)   // `v{A{}}` copies or elides
            // `m{}` runs the default constructor on the member itself (below), as `m()` does.
            && !(args_n.children.empty() && field_cls && empty_list_runs_ctor(field_cls))) {
            FullExprFrame tried(*this, FrameKind::Speculative);
            IrNodePtr value = default_member_initializer_value(cls, fi, args_n);
            if (value && value->kind != IrKind::Placeholder) {
                tried.commit();
                // What a member of it binds lives until the constructor exits
                // ([class.temporary]/6); g++ and clang++ end it earlier for
                // the elements of an array that have no clause of their own.
                std::vector<Variable*> bound;
                for (Variable* v : extend_aggregate_init_reference_temps(*value)) {
                    if (field_type->kind == TypeKind::Array && omitted_element_temps_.count(v))
                        v->lives_with_declaration = false;
                    else
                        bound.push_back(v);
                }
                auto self = make_node(IrKind::VarRef, *c);
                self->var_ref = this_param;
                self->type = this_param->type;
                auto object = make_node(IrKind::UnaryOp, *c);
                object->un_op = UnOp::Deref;
                object->type = module_->types.struct_of(cls);
                object->children.push_back(std::move(self));
                auto member = make_node(IrKind::FieldAccess, *c);
                member->class_ref = cls;
                member->field_index = field_idx;
                member->type = field_type;
                member->children.push_back(std::move(object));
                auto store = make_node(IrKind::Assign, *c);
                store->type = field_type;
                store->children.push_back(std::move(member));
                store->children.push_back(std::move(value));
                auto stmt = make_node(IrKind::ExprStmt, *c);
                stmt->children.push_back(std::move(store));
                std::vector<Variable*> kept;
                for (auto it = block_locals_.back().rbegin(); it != block_locals_.back().rend(); ++it)
                    if (std::find(bound.begin(), bound.end(), *it) != bound.end()) kept.push_back(*it);
                IrNode* roots[1] = {stmt.get()};
                std::vector<IrNodePtr> ends = emit_frame_temp_dtors(kept, roots, roots + 1, *c);
                if (!ends.empty()) constructor_exits_[current_fn_].push_back({stmt.get(), std::move(ends)});
                block->children.push_back(std::move(stmt));
                continue;
            }
            tried.drop();
        }
        if (args_n.children.empty()) {
            TypePtr leaf = field_type;
            while (leaf && leaf->kind == TypeKind::Array) leaf = leaf->array.elem;
            Class* leaf_cls = (leaf && leaf->kind == TypeKind::Struct)
                                  ? leaf->class_def : nullptr;
            bool user_dctor = false;
            if (leaf_cls) {
                if (Function* dc = default_ctor_or_template(leaf_cls, *c))
                    user_dctor = !dc->implicitly_declared
                                 && !callable_select::is_explicitly_defaulted(dc)
                                 && !(dc->ast_back && dc->ast_back == leaf_cls->ast_back);
            }
            if (leaf_cls && !user_dctor) {
                auto this_ref = make_node(IrKind::VarRef, *c);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                auto deref = make_node(IrKind::UnaryOp, *c);
                deref->un_op = UnOp::Deref;
                deref->type = module_->types.struct_of(cls);
                deref->children.push_back(std::move(this_ref));
                auto fa = make_node(IrKind::FieldAccess, *c);
                fa->class_ref = cls;
                fa->field_index = field_idx;
                fa->type = field_type;
                fa->children.push_back(std::move(deref));
                // #3173 — `: m()` / `: m{}` of a class with no default
                // constructor to run (cpplet's own std/optional value-
                // initialises its `storage_` so): the zero step, then the
                // initialisers the storage build skipped.
                IrNodePtr lv = (leaf == field_type)
                                   ? clone_lvalue_ir(*fa, *c) : nullptr;
                emit_zero_fill(*block, std::move(fa), *c);
                if (lv) apply_member_nsdmi_without_ctor(*block, cls, field_idx,
                                                        *lv, *c);
            }
        }
        // #1054 — an ARRAY member named by a mem-initializer
        // (`struct H { E a[2]; H() : a{E(1), E(2)} {} };`). An array
        // type is not a Struct, so `field_cls` is null and every arm
        // below was skipped down to the scalar tail, which takes
        // `args_n.children[0]` ALONE and bitwise-Assigns that single
        // value over the WHOLE array field: `h.a` became one `E`
        // struct value, the second element was dropped, and the very
        // first `h.a[0].v` read trapped "FieldAccess parent is not a
        // struct value". Route it through the SAME element machinery
        // the array-VARIABLE brace-init uses (`emit_array_assigns`,
        // #597/#705/#924/#1046): each covered element is constructed
        // IN PLACE in its own slot — a `T(...)` element through
        // `emit_member_ctor_call`, everything else through
        // `own_converted_aggregate_element`, so a converting element
        // converts and a same-class lvalue is copy-CONSTRUCTED
        // instead of stored as a bitwise image. The elements the
        // brace list does not reach value-initialise once
        // ([dcl.init.aggr]/5) via `emit_array_default_ctors`. The
        // element's default ctor is therefore never invoked for the
        // COVERED prefix — which is what makes a deleted one
        // (`E() = delete`) work here at all.
        // `: a()` value-initialises every element ([dcl.init.general]/9), as
        // the elements a list leaves out are; the zero step for a class element
        // is above. `: a(1, 2)` gives an element each ([dcl.init.general]/16.5),
        // and a string literal, with or without braces, all of them.
        const Node* const literal = !field_type || args_n.children.size() != 1 ? nullptr
            : string_lit_for_array_init(*args_n.children[0], field_type);
        // One argument is the first element too, `: a(1)`, unless it is an array.
        const auto gives_element = [&](const Node& arg) {
            if (arg.kind == NodeKind::InitList) return true;
            FullExprFrame probe(*this, FrameKind::Speculative);
            const IrNodePtr value = lower_expr(arg);
            TypePtr t = value ? value->type : nullptr;
            while (t && t->kind == TypeKind::Reference) t = t->pointee;
            return t && t->kind != TypeKind::Array;
        };
        if (field_type && field_type->kind == TypeKind::Array
            && (args_n.kind == NodeKind::InitList || literal || args_n.children.size() != 1
                || (args_n.children[0] && gives_element(*args_n.children[0])))) {
            auto build_field_lvalue = [&]() -> IrNodePtr {
                auto this_ref = make_node(IrKind::VarRef, *c);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                auto deref = make_node(IrKind::UnaryOp, *c);
                deref->un_op = UnOp::Deref;
                deref->type = module_->types.struct_of(cls);
                deref->children.push_back(std::move(this_ref));
                auto fa = make_node(IrKind::FieldAccess, *c);
                fa->class_ref = cls;
                fa->field_index = field_idx;
                fa->type = field_type;
                fa->children.push_back(std::move(deref));
                return fa;
            };
            const std::size_t arr_len = field_type->array.size;
            // #2300 T7c — a SCALAR element the list does not reach is
            // zero ([dcl.init.aggr]/5): the member is zeroed first (an
            // array `Construct` of no elements). The cell model's zero
            // cells used to answer it; a class element's tail is
            // `emit_array_default_ctors`' below.
            {
                TypePtr leaf = field_type;
                while (leaf && leaf->kind == TypeKind::Array) leaf = leaf->array.elem;
                if (leaf && leaf->kind != TypeKind::Struct) {
                    auto zero = make_node(IrKind::Construct, *c);
                    zero->type = field_type;
                    auto asg = make_node(IrKind::Assign, *c);
                    asg->type = field_type;
                    asg->children.push_back(build_field_lvalue());
                    asg->children.push_back(std::move(zero));
                    auto st = make_node(IrKind::ExprStmt, *c);
                    st->children.push_back(std::move(asg));
                    block->children.push_back(std::move(st));
                } else if (leaf && !args_n.children.empty() && leaf->class_def && leaf->class_def->is_aggregate()) {
                    // … and so is a scalar that the list of an element
                    // leaves out.
                    emit_zero_fill(*block, build_field_lvalue(), *c);
                }
                // So is one in an element that is an aggregate, as in the list of one
                // object (`emit_value_init_store` below).
                else if (leaf && leaf->class_def && leaf->class_def->is_aggregate()
                         && args_n.kind == NodeKind::InitList && !args_n.children.empty())
                    emit_zero_fill(*block, build_field_lvalue(), *c);
            }
            const std::size_t elems_first = block->children.size();
            // #3173 — the member array's storage skips its elements'
            // initialisers when the class's constructors own its
            // array members, or the member's own initializer is
            // replaced wholesale (`None`).
            const NsdmiMode outer_storage = std::exchange(array_storage_, member_storage);
            // `: m{1, 2, 3, 4}` for an `int m[2][2]` leaves out the braces of
            // its elements ([dcl.init.aggr]/16).
            std::size_t covered = 0;
            if (literal) {
                emit_string_lit_array_init(*block, *literal, *build_field_lvalue(),
                                           field_type, *c);
                covered = arr_len;
            } else if (args_n.kind == NodeKind::ArgList) {
                for (; covered < arr_len && covered < args_n.children.size(); ++covered) {
                    auto elem = make_node(IrKind::Subscript, *c);
                    elem->type = field_type->array.elem;
                    elem->children.push_back(build_field_lvalue());
                    auto at = make_node(IrKind::IntConst, *c);
                    at->int_value = static_cast<std::int64_t>(covered);
                    at->type = module_->types.int_t(::target::IntKind::Int);
                    elem->children.push_back(std::move(at));
                    emit_array_assigns(*block, *args_n.children[covered], std::move(elem),
                                       field_type->array.elem, *c);
                }
            } else if (!args_n.children.empty()) {
                normalize_brace_elision(args_n, field_type);
                std::size_t pos = 0;
                covered = emit_array_elements(*block, args_n, pos, *build_field_lvalue(),
                                              field_type, *c);
            }
            const bool tail_built = covered >= arr_len
                || emit_array_default_ctors(*block, *build_field_lvalue(), field_type, covered, *c);
            array_storage_ = outer_storage;
            if (covered < arr_len) {
                if (!tail_built && array_member_tail_needs_deleted_default(field_type)) {
                    // The tail WOULD have to value-initialise an
                    // element whose default constructor is deleted /
                    // absent — ill-formed ([dcl.init.aggr]/5 through
                    // [class.base.init]), not something to trap on at
                    // run time. One-sided: it fires only when the
                    // element class provably has no usable default
                    // ctor, so a class the picker simply could not
                    // resolve keeps today's silence.
                    std::string msg =
                        "no default constructor to value-initialise the "
                        "remaining element";
                    if (arr_len - covered > 1) msg += "s";
                    msg += " of array member '";
                    msg.append(cls->fields[fi].name.data(),
                               cls->fields[fi].name.size());
                    msg += "'";
                    report_lowering_error(diag_loc(*c), std::move(msg));
                }
            }
            // C03 r2 — [except.ctor]/3: an element built member by member
            // (`: ps{{T(1), T(2)}, {T(3), T(x)}}`) is laddered inside
            // and ends in one completion statement, so the constructor's
            // element ladder (#3171) destroys exactly the complete
            // elements — when a later element throws, or a later member.
            {
                TypePtr leaf = field_type;
                while (leaf && leaf->kind == TypeKind::Array)
                    leaf = leaf->array.elem;
                if (leaf && leaf->kind == TypeKind::Struct && leaf->class_def
                    && class_needs_destruction(leaf->class_def)) {
                    auto root = build_field_lvalue();
                    ladder_aggregate_init(*block, elems_first, nullptr, *c,
                                          /*element_marks=*/true, root.get());
                }
            }
            continue;
        }
        // #872 — `: h{1, 2, 3}` on a class-typed member is LIST-
        // initialisation: route it through the same brace-init
        // member path the aggregate lowering uses
        // (`emit_member_ctor_call` → initializer_list ctor first,
        // then ordinary ctors, then aggregate). Before, the braces
        // were flattened to an argument list and a class with only an
        // initializer_list ctor and an (int, int) ctor got NO
        // constructor call for three elements.
        // `: h({})` of a class without a default constructor is the same call.
        const Node* const sole = args_n.kind == NodeKind::ArgList && args_n.children.size() == 1
            ? args_n.children[0].get() : nullptr;
        Class* il_cls = nullptr;
        const bool empty_list_arg = field_cls && sole && sole->kind == NodeKind::InitList
            && sole->children.empty()
            && select_il_ctor(field_cls, *sole, /*arg_types=*/nullptr, il_cls);
        // (`: m{{1, 2}}` of an aggregate lists its elements: no constructor
        // takes the inner list as an object.) `: m()` of an aggregate is `: m{}`
        // where the storage build left its initializers out.
        if (field_cls && (args_n.kind == NodeKind::InitList || empty_list_arg
                          || (args_n.children.empty() && field_cls->is_aggregate()
                              && member_storage == NsdmiMode::None))) {
            auto this_ref = make_node(IrKind::VarRef, *c);
            this_ref->var_ref = this_param;
            this_ref->type = this_param->type;
            auto deref = make_node(IrKind::UnaryOp, *c);
            deref->un_op = UnOp::Deref;
            deref->type = module_->types.struct_of(cls);
            deref->children.push_back(std::move(this_ref));
            auto fa = make_node(IrKind::FieldAccess, *c);
            fa->class_ref = cls;
            fa->field_index = field_idx;
            fa->type = field_type;
            fa->children.push_back(std::move(deref));
            if (!list_is_aggregate_elements(field_cls, args_n)
                && emit_member_ctor_call(*block, field_cls, *fa, empty_list_arg ? *sole : args_n,
                                         /*check_access=*/true, false, member_storage)) {
                continue;
            }
            // An AGGREGATE member (`Agg ag{1, 2}` with no ctor): the
            // positional decomposition the aggregate lowering uses.
            // #2300 T7c — on value-initialised storage: an element the
            // list does not reach is value-initialised ([dcl.init.aggr]/
            // 5), which the cell model's zero cells used to answer.
            if (!class_needs_ctor_call(field_cls, args_n.children.size())) {
                // (`: m{}` was zero-filled above.)
                if (!args_n.children.empty())
                    emit_value_init_store(*block, field_cls, *fa, *c);
                const std::size_t agg_first = block->children.size();
                if (emit_class_aggregate_assigns(*block, field_cls, *fa,
                                                 args_n, nullptr,
                                                 member_nsdmi_applied,
                                                 member_storage)) {
                    // C03 r2 — [except.ctor]/3: `: p{T(1), T(x)}` whose
                    // `T(x)` throws destroys `p.a` (the declaration's
                    // ladder, over the member's lvalue).
                    ladder_aggregate_init(*block, agg_first, nullptr, *c,
                                          /*element_marks=*/false, fa.get());
                    continue;
                }
            }
        }
        if (field_cls) {
            std::vector<IrNodePtr> arg_irs;
            std::vector<TypePtr>   arg_types;
            // D3 — the per-argument AST for `pass_arg`.
            std::vector<const Node*> arg_asts;
            bool args_ok = true;
            for (const auto& ac : args_n.children) {
                if (!ac) continue;
                if (is_deferred_brace_arg(*ac)) {   // `: s{{}}`
                    arg_types.push_back(nullptr);
                    arg_asts.push_back(ac.get());
                    arg_irs.push_back(nullptr);
                    continue;
                }
                IrNodePtr ir = lower_expr(*ac);
                if (!ir) { args_ok = false; break; }
                arg_types.push_back(
                    ctor_pick_arg_type(*ac, ir->type,
                                       member_proof_of(ir.get(), *ac)));
                arg_asts.push_back(ac.get());
                arg_irs.push_back(std::move(ir));
            }
            // #1731 — a braced argument is told to the pick and built
            // against the chosen parameter below.
            //
            // #1873 — the ONE selector every other construction route
            // runs (`select_init_ctor`: concrete non-UDC pick → the
            // ctor-template leg, own and inherited → the #544
            // `allow_udc` retry). The shared forwarding tiebreak also
            // applies to direct member initialization.
            // This route had its own copy of the first and third steps
            // only, so a member initialised from a captureless closure
            // (`: x(lam)`) never reached the retry that scores the
            // closure → function-pointer conversion when the class's
            // ctor template was not viable (non-deducible / SFINAE'd).
            // Direct-initialisation ([dcl.init.general]/16.6.2): the
            // `explicit` constructors are candidates.
            const std::size_t methods_before = field_cls->methods.size();
            InitCtorPick mem_pick;
            if (args_ok) {
                mem_pick = select_init_ctor(field_cls, arg_types, arg_irs,
                                            args_n, *c, ConvInit::Direct,
                                            /*forwarding_tiebreak=*/true);
            }
            Function* fctor = mem_pick.ctor;
            // Templated-ctor fallback — when no concrete ctor matches,
            // try the picker against the field class's ctor templates.
            // Required for the canonical
            // `: t_(__make_stop_aware(f, st, args...))` shape in
            // `jthread`'s variadic ctor, where the field is
            // `std::thread` and the arg is a per-instance closure
            // class. `std::thread`'s variadic ctor template needs to
            // be instantiated against that closure type so the
            // mem-init dispatches a real ctor call instead of falling
            // through to bitwise-assign.
            // Track whether this fctor came from the on-demand
            // template-instantiation fallback. Such an instance was
            // just collected here; its body lowering is queued for
            // later in `pending_bodies_` and isn't yet populated. The
            // standard `if (fctor && fctor->body)` guard below would
            // drop the call, so for newly-instantiated ctors we
            // bypass the body check and let body-lowering catch up.
            // CB-191 follow-on — used by `jthread`'s mem-init for
            // `t_(closure)` where `field_cls = std::thread` needs a
            // ctor instance keyed against the closure type produced
            // here.
            bool fctor_is_freshly_instantiated = false;
            for (std::size_t mi = methods_before;
                 fctor && mi < field_cls->methods.size(); ++mi) {
                if (field_cls->methods[mi] == fctor) {
                    fctor_is_freshly_instantiated = true;
                    break;
                }
            }
            // Skip BODY-LESS defaulted / declared-only ctors — the
            // runtime's "function has no body" guard would fail the
            // call, and the previous mem-init lowering (bitwise
            // field Assign for the 1-arg case; nothing for the
            // 0-arg case) is the right shape for those. #466: a
            // `= default` ctor filled with a memberwise body by
            // `synthesize_implicit_constructors` is a real call
            // target now.
            // #1106 (route 3 of #1095's hole) — a DECLARED-ONLY ctor
            // (`P(int, int);` defined in another TU, or never) is the
            // one case that must NOT fall back: nulling it out here
            // dropped `: t(x, 0)` from the prologue entirely and the
            // member ran zero-filled. The prologue carries the loud
            // Placeholder every other route emits (predicate in
            // callable_select); a body-less `= default` keeps the
            // bitwise fallback below.
            if (callable_select::ctor_is_declared_only(fctor)) {
                auto stmt = make_node(IrKind::ExprStmt, *c);
                stmt->children.push_back(hard_placeholder(
                    *c, callable_select::declared_only_ctor_reason(
                            field_cls, fctor)));
                block->children.push_back(std::move(stmt));
                continue;
            }
            if (fctor && fctor->ast_back) {
                const Node& cb = *fctor->ast_back;
                if ((cb.kind == NodeKind::CtorDecl || cb.is_defaulted)
                    && !fctor->body && !fctor->has_pending_definition) {
                    fctor = nullptr;
                }
            }
            // Build `&this->field` as the implicit `this` arg
            // for the ctor call.
            auto build_field_addr = [&]() -> IrNodePtr {
                auto this_ref = make_node(IrKind::VarRef, *c);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                auto deref = make_node(IrKind::UnaryOp, *c);
                deref->un_op = UnOp::Deref;
                deref->type = module_->types.struct_of(cls);
                deref->children.push_back(std::move(this_ref));
                auto fa = make_node(IrKind::FieldAccess, *c);
                fa->class_ref = cls;
                fa->field_index = field_idx;
                fa->type = field_type;
                fa->children.push_back(std::move(deref));
                auto addr = make_node(IrKind::UnaryOp, *c);
                addr->un_op = UnOp::AddrOf;
                addr->type = module_->types.pointer_to(field_type);
                addr->children.push_back(std::move(fa));
                return addr;
            };
            // #1165 / #2300 T7d-2a review r1 — `: t(make())`: a same-class
            // PRVALUE initialises the member directly ([dcl.init]/17.6.1;
            // a member is not a potentially-overlapping subobject unless
            // `[[no_unique_address]]`), so no copy / move constructor
            // runs. The constructing store below hands the prvalue to the
            // member, and the executor lends the member to its producer.
            if (same_class_prvalue(arg_irs, field_cls)
                && !(fi < cls->fields.size() && cls->fields[fi].no_unique_address)) {
                fctor = nullptr;
                fctor_is_freshly_instantiated = false;
            }
            if (callable_select::ctor_has_runtime_body(fctor)
                || fctor_is_freshly_instantiated) {
                auto call = make_node(IrKind::Call, *c);
                call->callee = fctor;
                call->type = module_->types.void_t();
                call->children.push_back(build_field_addr());
                build_deferred_brace_args(arg_irs, arg_asts, *fctor);
                for (std::size_t i = 0; i < arg_irs.size(); ++i) {
                    TypePtr pt = nullptr;
                    const std::size_t pidx = i + 1;
                    if (pidx < fctor->params.size()) {
                        const Variable* pv = fctor->params[pidx].get();
                        if (pv) pt = pv->type;
                    }
                    // #544 — the pick came from the `allow_udc` retry:
                    // run the parameter class's converting ctor first,
                    // as every other route does.
                    if (mem_pick.needs_conversion) {      // #1920: class args too
                        convert_arg_for_udc_ctor(arg_irs[i], pt, *c,
                                                 i < arg_asts.size()
                                                     ? arg_asts[i] : nullptr,
                                                 fctor, pidx);
                    }
                    // D3 (lower_byval.cpp) — one funnel replacing the
                    // `bind_ref` / `to_rvalue` fork; the member ctor's
                    // by-value class parameter gets its D2 temp
                    // (undestroyed in this prologue — #1001).
                    call->children.push_back(
                        pass_arg(std::move(arg_irs[i]), pt,
                                 i < arg_asts.size() && arg_asts[i]
                                     ? *arg_asts[i] : *c));
                }
                // Trailing default arguments. `pick_constructor`
                // accepts a ctor with more params than supplied args
                // when the extra ones carry defaults, so a hand-built
                // Call must fill them in — every other ctor-call site
                // already does. `: msg(w)` for a `std::string` member
                // left the `const Allocator& a = Allocator()` slot
                // empty and the ctor body read an uninitialised
                // reference; a plain `int n = 5` default bound 0
                // instead. #568 stage B (same class of bug as #267).
                append_ctor_default_args(*call, *fctor, arg_irs.size());
                auto stmt = make_node(IrKind::ExprStmt, *c);
                stmt->children.push_back(std::move(call));
                block->children.push_back(std::move(stmt));
                continue;
            }
            // #2593 — the pick TIED: two or more viable constructors that
            // no rule orders ([over.match.best]/2: the call is ambiguous).
            // The fallbacks below construct nothing (or copy bits), so
            // the member stayed unconstructed SILENTLY; say so instead,
            // like the declared-only refusal above.
            if (!mem_pick.ctor && mem_pick.ambiguous) {
                auto stmt = make_node(IrKind::ExprStmt, *c);
                stmt->children.push_back(hard_placeholder(
                    *c, "mem-initializer: call to constructor of "
                            + std::string(field_cls->name)
                            + " is ambiguous"));
                block->children.push_back(std::move(stmt));
                continue;
            }
            // No matching ctor (aggregate / trivially-copyable /
            // class-template instance whose copy ctor isn't
            // materialised). Fall back to a bitwise field
            // Assign when exactly one arg of the same class type
            // is present — the tagged-value Assign replaces the
            // field's payload wholesale (mirrors CB-137's
            // placement-new implicit-copy fallback). Empty-args
            // (default-init) just defaults to the existing
            // field's zero-fill payload, so skip the emit.
            if (arg_irs.size() == 1) {
                TypePtr at = arg_types[0];
                if (at && at->kind == TypeKind::Reference) at = at->pointee;
                // #2930 — or of a class DERIVED from it: `: d(e)` with `e`
                // an `E : D` is D's copy / move constructor binding its
                // `const D&` / `D&&` to e's D subobject ([dcl.init.ref]
                // /5.1), and when that constructor is the implicit one
                // there is no `Function` to pick (`pick_constructor_by_
                // types` returns null rather than a converting `D(const
                // B&)` to a farther base). The funnel below slices.
                const bool same_class = at && at->kind == TypeKind::Struct
                    && at->class_def
                    && (at->class_def == field_cls
                        || callable_select::class_is_base_of(
                               field_cls, at->class_def));
                // #1978 — the mem-initializer twin of #1488's declaration
                // leg (`build_class_ctor_call_block`): `: m(e)` with `e`
                // of an UNRELATED class and no constructor of `M`
                // accepting it is `M`'s copy/move constructor bound
                // through `e`'s own `operator M()` ([class.base.init]/7
                // → [dcl.init.general]/16.6.2.1, the prvalue elided into
                // the member). Without it the P0960 aggregate fallback
                // below wrote `e` POSITIONALLY into `m`'s first field
                // and ran: `struct Opt { int v; }` initialised from
                // `SOpt::operator Opt()` held the `SOpt` in `v`, silently
                // (std::optional's `optional(U&&)`, `: storage_(
                // static_cast<U&&>(v))`). The converted prvalue takes
                // the same-class store below — it IS an `M` now.
                const bool converted = !same_class && at
                    && at->kind == TypeKind::Struct && at->class_def
                    && arg_asts.size() == 1 && arg_asts[0]
                    && direct_init_reaches_conversion_fn(field_cls, args_n)
                    && convert_via_source_conversion_fn(
                           arg_irs[0], module_->types.struct_of(field_cls),
                           *c, ConvInit::Direct, arg_asts[0]);
                if (same_class || converted) {
                    // #1050 B6 — the `Assign` below replaces the
                    // field's payload wholesale, so the value stored
                    // must be an object this lowering owns, never an
                    // address of a live one: `static_cast<F&&>(o.f)`
                    // lowers to a Reference-typed `AddrOf` and the old
                    // `to_rvalue` tail passed it straight through, so
                    // the field slot took the ADDRESS of `o.f` (16
                    // such sites in src/semantics/lookup.cpp alone —
                    // `CPPLET_DBG_OWNERSHIP`'s "a glvalue at a value
                    // slot" row). The funnel peels the forwarded
                    // reference and declines for the bitwise-copy
                    // classes that reach this fallback.
                    //
                    // #1128 — B6 kept today's bitwise image on a
                    // REFUSAL here, the one funnel entry that did,
                    // because the shape that refused was reachable:
                    // `std::pair<K, std::unique_ptr<V>> p(k, move(u))`
                    // ran pair's COPY-init ctor (std/utility:167) and
                    // its `: second(y)` over a non-copyable member
                    // landed here. That was a wrong CALL, not a
                    // missing image — `select_init_ctor` now prefers
                    // the forwarding `pair(U1&&, U2&&)` — so the
                    // refusal no longer stands between a working
                    // program and the funnel, and this entry is on the
                    // same contract as every other: the value stored
                    // is one this lowering owns, or the loud form.
                    //
                    // #1129 — `src` is the INITIALIZER EXPRESSION, not
                    // the `MemInit` node. It is the AST the funnel
                    // reads the source's VALUE CATEGORY off
                    // (`copy_or_move_into_slot`'s last probe row hands
                    // it to `ctor_pick_arg_type`, whose
                    // `is_lvalue_expr_shape` decides between a bare
                    // `Struct` = lvalue probe and the `Struct&&` = xvalue
                    // one — the convention `ctor_param_score` scores),
                    // and a `MemInit` is not an expression shape at all,
                    // so EVERY mem-initializer reaching this entry
                    // probed as an RVALUE. For a member whose copy
                    // constructor is DELETED that scored the move
                    // constructor above it ([over.ics.rank]: 110 vs 90)
                    // and the "copy" released its source:
                    // `pair<K, unique_ptr<V>>::pair(const pair& p)
                    // : second(p.second)` — a const LVALUE, which
                    // [dcl.init.ref]/5 lets bind only to
                    // `const unique_ptr&` — stole `p.second` instead of
                    // reporting the deleted copy (four instantiated
                    // sites in cpplet's own cps_interp.cpp). With the
                    // expression in hand the probe is the lvalue one,
                    // the deleted copy constructor is what overload
                    // resolution crowns, and the funnel answers with the
                    // loud Placeholder [over.match.ctor] requires. The
                    // `*c` fallback is defensive only: this branch runs
                    // under `arg_irs.size() == 1`, and `arg_asts` is
                    // filled in the same loop iteration as `arg_irs`.
                    const Node& init_src = arg_asts.size() == 1 && arg_asts[0]
                        ? source_of_argument(*arg_asts[0], c->children.size() > 1 && c->children[1] ? *c->children[1] : *c)
                        : *c;
                    IrNodePtr rhs =
                        own_into(std::move(arg_irs[0]), field_type, init_src,
                                 ConsumerKind::AssignRhs,
                                 SlotPolicy::ConsumerOwns)
                            .as_value(*this, init_src);
                    auto this_ref = make_node(IrKind::VarRef, *c);
                    this_ref->var_ref = this_param;
                    this_ref->type = this_param->type;
                    auto deref = make_node(IrKind::UnaryOp, *c);
                    deref->un_op = UnOp::Deref;
                    deref->type = module_->types.struct_of(cls);
                    deref->children.push_back(std::move(this_ref));
                    auto fa = make_node(IrKind::FieldAccess, *c);
                    fa->class_ref = cls;
                    fa->field_index = field_idx;
                    fa->type = field_type;
                    fa->children.push_back(std::move(deref));
                    auto assign = make_node(IrKind::Assign, *c);
                    assign->type = field_type;
                    assign->children.push_back(std::move(fa));
                    assign->children.push_back(std::move(rhs));
                    auto stmt = make_node(IrKind::ExprStmt, *c);
                    stmt->children.push_back(std::move(assign));
                    block->children.push_back(std::move(stmt));
                    continue;
                }
            }
            // C++20 [dcl.init.general]/16.6.2.2 (P0960): a parenthesised
            // mem-initializer of an AGGREGATE member that no constructor
            // takes (`: obj(1, 2)` for `struct Agg { int a, b; }`) means
            // what `: obj{1, 2}` means — the block-scope and `new` routes'
            // `paren_aggregate`. It was dropped here and the member stayed
            // zero-filled (#2185 review: `make_shared<Agg>(1, 2)`, whose
            // block ctor is `: obj(static_cast<A&&>(a)...)`).
            if (!arg_irs.empty() && field_cls->is_aggregate()) {
                auto this_ref = make_node(IrKind::VarRef, *c);
                this_ref->var_ref = this_param;
                this_ref->type = this_param->type;
                auto deref = make_node(IrKind::UnaryOp, *c);
                deref->un_op = UnOp::Deref;
                deref->type = module_->types.struct_of(cls);
                deref->children.push_back(std::move(this_ref));
                auto fa = make_node(IrKind::FieldAccess, *c);
                fa->class_ref = cls;
                fa->field_index = field_idx;
                fa->type = field_type;
                fa->children.push_back(std::move(deref));
                // #2300 T7c — value-initialised first, as above.
                emit_value_init_store(*block, field_cls, *fa, *c);
                const std::size_t agg_first = block->children.size();
                if (emit_class_aggregate_assigns(*block, field_cls, *fa,
                                                 args_n, nullptr,
                                                 member_nsdmi_applied,
                                                 member_storage)) {
                    // C03 r2 — [except.ctor]/3, as for `: p{…}` above.
                    ladder_aggregate_init(*block, agg_first, nullptr, *c,
                                          /*element_marks=*/false, fa.get());
                    continue;
                }
            }
            continue;
        }
        // Scalar / pointer / reference field — keep the existing single-
        // arg bitwise-assign lowering. Multi-arg mem-init to a scalar
        // field is ill-formed and falls through silently. Reference
        // fields need the init's ADDRESS (the slot stores `Value*` at
        // the referent), not its rvalued value — route through
        // `bind_ref` like reference parameters do.
        // #2300 T7c — `m()` / `m{}` (or an empty pack expansion,
        // `obj(static_cast<A&&>(a)...)` with no `a`) VALUE-initialises a
        // scalar member: zero ([dcl.init]/9). The cell model's zero cell
        // answered it before; skipping the member left it uninitialised.
        const bool value_init_scalar =
            args_n.children.empty() && field_type
            && field_type->kind != TypeKind::Reference;
        if (!value_init_scalar
            && (args_n.children.empty() || !args_n.children[0])) continue;
        const Node& init_expr = value_init_scalar ? args_n : *args_n.children[0];
        IrNodePtr rhs;
        if (value_init_scalar) {
            rhs = zero_init_const(field_type, args_n);
        } else if (field_type && field_type->kind == TypeKind::Reference) {
            // #2889 — a parenthesised mem-initializer `r(e)` is DIRECT-
            // initialisation ([class.base.init]/7), where an `explicit`
            // conversion function is a candidate ([over.match.ref]/1.1);
            // a braced `r{e}` is list-initialisation, whose /3.11 prvalue
            // is COPY-list-initialised (bind_ref's `init_ctx`).
            IrNodePtr bound = lower_expr(init_expr);
            if (bound) report_invalid_base_conversion(init_expr, bound->type, field_type);
            rhs = bind_ref(std::move(bound), field_type, init_expr,
                           RefBind::Initialise, spelled_field_type(cls, field_idx),
                           args_n.kind == NodeKind::ArgList ? ConvInit::Direct
                                                            : ConvInit::Copy);
            // #2543 — [class.base.init]/8: "A temporary expression bound
            // to a reference member in a mem-initializer is ill-formed."
            // The binding made one exactly when `bind_ref` materialised
            // the initializer (`AddrOf(Materialize …)`: a prvalue, a
            // converted value — an enumeration or another arithmetic
            // type, a conversion function's prvalue — or a class
            // prvalue), in either arm of a conditional. A glvalue of the
            // referenced type, a reference parameter and `*this` bind
            // without one. Filed under the constructor's unit, so an
            // instance constructor nobody uses is not reported.
            if (rhs && binds_materialised_temporary(*rhs)) {
                std::string msg = "reference member '";
                msg.append(cls->fields[field_idx].name.data(),
                           cls->fields[field_idx].name.size());
                msg += "' binds to a temporary object whose lifetime would "
                       "be shorter than the lifetime of the constructed "
                       "object ([class.base.init]/8)";
                report_lowering_error(diag_loc(init_expr), std::move(msg));
            }
        } else {
            // #2160 — a CLASS initialiser of a scalar member (`W(const
            // S& s) : v(s)` with `S::operator long()`) is converted
            // through its conversion function, by the one emitter every
            // other scalar copy / direct initialisation uses. A
            // mem-initializer is DIRECT-initialisation ([class.base.init]
            // /7 → [dcl.init]/16), so an `explicit` one is a candidate.
            // Before, the class object was stored into the scalar slot.
            rhs = to_rvalue(apply_user_conversion(lower_expr(init_expr),
                                                  field_type, init_expr,
                                                  ConvInit::Direct));
            if (rhs) report_invalid_base_conversion(init_expr, rhs->type, field_type);
        }
        if (!rhs) continue;
        // `*this` lvalue → field access.
        auto this_ref = make_node(IrKind::VarRef, *c);
        this_ref->var_ref = this_param;
        this_ref->type = this_param->type;
        auto deref = make_node(IrKind::UnaryOp, *c);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(cls);
        deref->children.push_back(std::move(this_ref));
        auto fa = make_node(IrKind::FieldAccess, *c);
        fa->class_ref = cls;
        fa->field_index = field_idx;
        fa->type = field_type;
        fa->children.push_back(std::move(deref));
        auto assign = make_node(IrKind::Assign, *c);
        assign->type = field_type;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(rhs));
        auto stmt = make_node(IrKind::ExprStmt, *c);
        stmt->children.push_back(std::move(assign));
        block->children.push_back(std::move(stmt));
    }
    return block;
}

void Lowerer::seed_param_var_map(Function& fn, const Node& fn_ast) {
    // Dtors carry no ParamList in the AST — only `this` (synthesised
    // in IR), no user params to seed. Skip cleanly.
    if (fn_ast.kind == NodeKind::DtorDef
        || fn_ast.kind == NodeKind::OutOfLineDtorDef) return;
    // CtorDef shape: `(NameRef, ParamList, …)` — ParamList at
    // children[1]. FuncDef: `(ReturnType, NameRef, ParamList, …)`
    // — ParamList at children[2].
    std::size_t pl_idx =
        (fn_ast.kind == NodeKind::CtorDef
          || fn_ast.kind == NodeKind::CtorDecl) ? 1 : 2;
    if (pl_idx >= fn_ast.children.size()) return;
    const Node& params_n = *fn_ast.children[pl_idx];
    // Skip synth `this` (param 0 for non-static methods).
    const std::size_t fn_param_offset =
        (fn.owning_class && !fn.is_static) ? 1 : 0;
    std::size_t i = 0;
    for (const auto& pd_ptr : params_n.children) {
        if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl) continue;
        if (pd_ptr->children.size() < 2) { ++i; continue; }
        Variable* var = (fn_param_offset + i < fn.params.size())
                            ? fn.params[fn_param_offset + i].get()
                            : nullptr;
        if (!var) { ++i; continue; }
        Scope* fn_scope = st_.scope_for(&fn_ast);
        if (fn_scope) {
            const auto* decls = fn_scope->find_direct(
                pd_ptr->children[1]->text);
            if (decls) {
                for (Declaration* d : *decls) {
                    if (d->ast_node == pd_ptr.get()) {
                        var_map_[d] = var;
                        break;
                    }
                }
            }
        }
        ++i;
    }
}

// Walk `cond` and replace each `NameRef` whose `resolved_decl`
// is a `DeclKind::Variable` with `is_constexpr` set by a deep
// copy of the initializer expression. Used to pre-fold local
// constexpr references inside in-body `static_assert`
// conditions — compile-time evaluation runs outside the
// function's flow, so a `VarRef` to a runtime local would read
// an uninitialised slot. The substitution is shallow on the
// initializer side: if the initializer itself references
// further constexpr locals, we recurse after the replacement.
void Lowerer::substitute_constexpr_locals(Node& cond) {
    // The keys parked below point into `cond`, which every caller
    // owns only for the duration of its own `lower_expr`. Drop the
    // previous condition's entries before recording this one's so no
    // freed node address can be matched by a later lookup (#495).
    il_subst_decl_.clear();
    std::unordered_set<const Declaration*> in_progress;
    substitute_constexpr_locals_impl(cond, in_progress);
}

GlobalVar* Lowerer::const_local_array(const Declaration& d,
                                      std::unordered_set<const Declaration*>& in_progress) {
    if (const auto it = const_local_arrays_.find(&d); it != const_local_arrays_.end())
        return it->second;
    const auto local = var_map_.find(&d);
    const Node* const vd = d.ast_node;
    if (local == var_map_.end() || !local->second || !vd || vd->kind != NodeKind::VarDecl
        || vd->children.size() < 3 || !vd->children[2]
        || vd->children[2]->kind != NodeKind::InitList) return nullptr;
    const TypePtr type = local->second->type;
    if (!type || type->kind != TypeKind::Array || !type->array.elem || !type->array.size
        || (!d.is_constexpr && !(vd->children[0]
                                 && value_category::is_const_qualified_type(vd->children[0].get()))))
        return nullptr;
    const NodePtr list = deep_copy(*vd->children[2]);
    in_progress.insert(&d);
    substitute_constexpr_locals_impl(*list, in_progress);
    in_progress.erase(&d);
    std::size_t pos = 0;
    IrNodePtr value = build_array_value(*list, pos, type, *list);
    const std::function<bool(const IrNode&)> lowered = [&](const IrNode& e) {
        return e.kind != IrKind::Placeholder
            && std::all_of(e.children.begin(), e.children.end(),
                           [&](const IrNodePtr& c) { return !c || lowered(*c); });
    };
    GlobalVar*& object = const_local_arrays_[&d];
    if (!value || !lowered(*value)) return object = nullptr;
    auto gv = std::make_unique<GlobalVar>();
    gv->name = st_.intern("__const_array_" + std::to_string(module_->globals.size()));
    gv->type = type;
    gv->start_loc = vd->start_loc;
    gv->init = std::move(value);
    gv->definition_on_use = static_definition_on_use(d.owning_scope);
    object = gv.get();
    module_->globals.push_back(std::move(gv));
    return object;
}

// Contract in lower_internal.h.
NodePtr Lowerer::value_of_declared_type(const Node& type, const Node& init, NodePtr value) {
    const TypePtr declared = lower_type(type);
    if (!declared || !value) return value;
    const bool arithmetic = (declared->kind == TypeKind::Bool || declared->kind == TypeKind::Int
                             || declared->kind == TypeKind::Float) && !declared->enum_of;
    if (!arithmetic && declared->kind != TypeKind::Struct) return value;
    if (arithmetic && init.kind == NodeKind::BoolLit && declared->kind == TypeKind::Bool) return value;
    // A floating literal may have more precision than its type (i386) until it is converted.
    if (arithmetic && declared->kind != TypeKind::Float && literal_type(init) == declared) return value;
    if (declared->kind == TypeKind::Struct) {
        const NodePtr written = infer_type(init, st_, current_scope_);
        const Node* of = written.get();
        while (of && (of->kind == NodeKind::ReferenceType || of->kind == NodeKind::QualifiedType)
               && !of->children.empty()) of = of->children[0].get();
        const TypePtr given = of ? lower_type(*of) : TypePtr{};
        const bool differs = given
            && (given->kind == TypeKind::Struct ? given->class_def && given->class_def != declared->class_def
                                                : given->kind == TypeKind::Bool || given->kind == TypeKind::Int
                                                      || given->kind == TypeKind::Float || given->kind == TypeKind::Pointer);
        if (!differs) return value;
    }
    auto converted = std::make_unique<Node>();
    converted->start_loc = init.start_loc;
    converted->end_loc = init.end_loc;
    const Node& bare = type.kind == NodeKind::QualifiedType && !type.children.empty() && type.children[0]
        ? *type.children[0] : type;
    converted->children.push_back(deep_copy(bare));
    if (arithmetic) {
        converted->kind = NodeKind::CastExpr;
        converted->children.push_back(std::move(value));
        return converted;
    }
    converted->kind = NodeKind::CallExpr;
    auto args = std::make_unique<Node>();
    args->kind = NodeKind::ArgList;
    args->start_loc = init.start_loc;
    args->end_loc = init.end_loc;
    args->children.push_back(std::move(value));
    converted->children.push_back(std::move(args));
    return converted;
}

// Visited-set guard prevents runaway recursion when a constexpr
// local's initializer references another (already-being-expanded)
// constexpr local — e.g. `constexpr auto begin = sv.begin();
// static_assert(*begin == 'a');` where the chain through `sv`'s
// init repeatedly re-enters through the same Declaration*.
void Lowerer::substitute_constexpr_locals_impl(
    Node& cond,
    std::unordered_set<const Declaration*>& in_progress) {
    // `[k]` of a constant copies its value; the frame of the function around it is not here.
    if (cond.kind == NodeKind::Capture && cond.children.size() == 1 && !cond.is_pack && cond.children[0]
        && cond.children[0]->kind == NodeKind::NameRef && cond.children[0]->resolved_decl) {
        NodePtr value = deep_copy(*cond.children[0]);
        if (const Declaration* const v = entity_behind_capture(st_, *value->resolved_decl, value->tu_order))
            value->resolved_decl = v;
        substitute_constexpr_locals_impl(*value, in_progress);
        if (value->kind != NodeKind::NameRef) cond.children.push_back(std::move(value));
        return;
    }
    // `decltype(v)` is the type that `v` was declared with, `const` included ([dcl.type.decltype]/1.3), not that of its value.
    if (cond.kind == NodeKind::DecltypeExpr) return;
    for (auto& c : cond.children) {
        if (!c) continue;
        // `&v`: the address of a variable with storage of its own, not of
        // its value.
        if (cond.kind == NodeKind::UnaryOp && cond.punct_id == PunctuatorId::Amp
            && c->kind == NodeKind::NameRef && global_var_map_.count(c->resolved_decl)) {
            continue;
        }
        // `n::f`: a part of the name, no expression of its own.
        if (cond.kind == NodeKind::QualifiedName && c->kind == NodeKind::NameRef) continue;
        substitute_constexpr_locals_impl(*c, in_progress);
    }
    if (cond.kind != NodeKind::NameRef) return;
    const Declaration* d = cond.resolved_decl;
    if (!d) return;
    // Call through a callable object — `constexpr auto f = [](int x)
    // { return x * 2; }; static_assert(f(21) == 42);`. The resolver
    // pins the callee NameRef to the closure's `operator()`, not to
    // the variable that holds the closure, so the Variable test below
    // would skip it and the eval would hit an unbound `f`. Recover the
    // variable by looking the spelled name back up in the enclosing
    // scope; substituting its initializer turns the call into
    // `CallExpr(LambdaExpr, args)`, which lowers through the
    // prvalue-callable path (#275).
    if (d->kind == DeclKind::Function && d->name == "operator()"
        && cond.text != "operator()" && current_scope_) {
        LookupRequest req;
        req.path.push_back(cond.text);
        req.from_scope = current_scope_;
        LookupResult res = lookup_declared_before(st_, req, cond.tu_order);   // #2612
        const Declaration* obj = nullptr;
        for (const Declaration* c : res.candidates) {
            if (c->kind == DeclKind::Variable) { obj = c; break; }
        }
        if (!obj) return;
        d = obj;
    }
    if (d->kind != DeclKind::Variable) return;
    if (!d->ast_node) return;
    if (in_progress.count(d)) return;
    if (const_local_array(*d, in_progress)) return;   // named as the object it is
    // The Declaration's `ast_node` points at the inner VarDecl
    // (the DeclModifierList wrapper is unwrapped by
    // scope_builder before the registration_target is set).
    // VarDecl shape: [Type, NameRef, init?]. We need the init.
    const Node* vd = d->ast_node;
    const Node* init = nullptr;
    if (vd->kind == NodeKind::VarDecl && vd->children.size() >= 3
        && vd->children[2]) {
        init = vd->children[2].get();
    }
    // `constexpr P id;` is made by its default constructor, as `P{}` is.
    Node implied;
    if (!init && d->is_constexpr && vd->kind == NodeKind::VarDecl && !vd->children.empty() && vd->children[0]) {
        const TypePtr type = lower_type(*vd->children[0]);
        if (type && type->kind == TypeKind::Struct) {
            implied.kind = NodeKind::InitList;
            implied.start_loc = cond.start_loc;
            implied.end_loc = cond.end_loc;
            init = &implied;
        }
    }
    if (!init) return;
    // Accept `constexpr` variables outright. For non-`constexpr`
    // locals, also accept `const T x = …` when the type carries a
    // `const` qualifier — the standard makes a const-qualified
    // integral or class-typed variable initialised with a constant
    // expression itself a constant expression, and we rely on the
    // recursive substitution to fold whatever sub-expressions the
    // init refers to. Without this, in-body `const X x{…};
    // static_assert(x == …);` patterns trip the interpreter's
    // "uninitialised variable" guard.
    // A capture-less lambda is a third accepted shape: the closure
    // object has no state, closure types have no assignment operator,
    // and the call operator is implicitly `constexpr`, so `auto f =
    // [](int x){ return x * 2; }; static_assert(f(21) == 42);` is a
    // constant expression even though `f` is not spelled `constexpr`
    // (#275). So is one that copies `constexpr` variables: its body reads
    // their values ([expr.const]/5.9). Any other capture reads
    // enclosing locals and stays out.
    bool reads_constants_only = false;
    if (init->kind == NodeKind::LambdaExpr && !init->children.empty()
        && init->children[0]
        && init->children[0]->kind == NodeKind::CaptureList) {
        const auto& captures = init->children[0]->children;
        reads_constants_only = std::all_of(captures.begin(), captures.end(), [&](const NodePtr& c) {
            const Declaration* const named = c && c->children.size() == 1 && !c->is_pack && c->children[0]
                ? c->children[0]->resolved_decl : nullptr;
            const Declaration* const v = named ? entity_behind_capture(st_, *named, c->tu_order) : nullptr;
            return v && v->kind == DeclKind::Variable && v->is_constexpr;
        });
    }
    if (!d->is_constexpr && !reads_constants_only) {
        const Node* ty = vd->children.empty() ? nullptr
                                              : vd->children[0].get();
        bool type_is_const = false;
        if (ty && ty->kind == NodeKind::QualifiedType
            && ty->keyword_id == KeywordId::Const) {
            type_is_const = true;
        }
        if (!type_is_const) return;
    }
    NodePtr replacement;
    // Set when the fold splices a bare `InitList` that stands for an
    // `initializer_list<E>` local, i.e. the one shape whose members
    // (`begin`/`end`) need storage the folded list doesn't have
    // (#495). Recorded against the spliced node below.
    bool folded_il_local = false;
    // Brace-init shape (`Type name{args}`) — the init slot is a
    // raw `InitList`, which isn't a stand-alone expression. Wrap
    // it back into a `CallExpr(Type, InitList)` so downstream
    // lowering routes through the class-construct path. Single-
    // element copy-init (`Type p{Type{…}}` after auto-deduction)
    // is a special case: the element itself is the value, so
    // unwrap and forward it as the replacement.
    const auto is_literal = [](NodeKind k) {
        return k == NodeKind::IntegerLit || k == NodeKind::FloatLit || k == NodeKind::CharLit
            || k == NodeKind::StringLit || k == NodeKind::BoolLit || k == NodeKind::NullPtrLit;
    };
    if (init->kind == NodeKind::InitList) {
        // Single-element direct-list-init: `T x{Y}`. In C++17 this
        // is copy-init when Y's type matches T (or converts to it),
        // and aggregate-init filling T's first field when it
        // doesn't. We can't ask the type system here, so use a
        // syntactic heuristic — a literal in the element slot is
        // almost always aggregate init (`Wrap w{5}` filling `.a`),
        // while a non-literal expression is almost always copy
        // init (`auto md{July/15}`, `auto p{Pair{3,4}}`,
        // `auto q = f()`). For literals, keep the aggregate
        // wrapping; for any other shape, forward the element
        // directly. The aggregate-vs-copy distinction matters
        // because the wrapper changes the `.member` lookup target.
        const Node* single_copy = nullptr;
        if (init->children.size() == 1 && init->children[0]
            && !is_literal(init->children[0]->kind)
            // A braced element has no type of its own, so it is never the
            // value: `V v{{1, 2, 3}}` initialises v's first member (or a
            // constructor's parameter) with it.
            && init->children[0]->kind != NodeKind::InitList) {
            single_copy = init->children[0].get();
        }
        // Array-typed variable (`constexpr int arr[] = {…}`) and
        // `std::initializer_list<T>` constexpr locals — the
        // InitList itself is the value. We forward the InitList
        // unchanged so the subscript / member-call shortcuts in
        // `lower_subscript_expr` and `lower_call_expr` can read
        // elements / `.size()` directly. Wrapping into
        // `CallExpr(Type, InitList)` would just bury the shape
        // further from those shortcuts.
        const Node& var_ty = *vd->children[0];
        const bool var_is_array = (var_ty.kind == NodeKind::ArrayType);
        const bool var_is_init_list =
            var_ty.kind == NodeKind::TemplateId
            && !var_ty.children.empty()
            && var_ty.children[0]
            && var_ty.children[0]->kind == NodeKind::NameRef
            && var_ty.children[0]->text == "initializer_list";
        if (single_copy) {
            replacement = value_of_declared_type(*vd->children[0], *single_copy, deep_copy(*single_copy));
        } else if (var_is_array || var_is_init_list) {
            replacement = deep_copy(*init);
            folded_il_local = var_is_init_list;
        } else {
            replacement = std::make_unique<Node>();
            replacement->kind = NodeKind::CallExpr;
            replacement->start_loc = init->start_loc;
            replacement->end_loc = init->end_loc;
            replacement->children.push_back(deep_copy(*vd->children[0]));
            replacement->children.push_back(deep_copy(*init));
        }
    } else if ((init->kind == NodeKind::ParenGroup
                || init->kind == NodeKind::ParenExpr)
               && !vd->children.empty() && vd->children[0]
               && !init->children.empty() && init->children[0]
               && [&] {
                      TypePtr vt = lower_type(*vd->children[0]);
                      return vt && vt->kind == TypeKind::Struct;
                  }()) {
        // #2998 — direct-initialisation with parentheses of a CLASS
        // object (`constexpr S k(7);`, `constexpr P p(3, 4);`) — the
        // parenthesised list is the constructor's arguments, not the
        // value, so the fold is the functional-notation construction
        // `S(7)` ([expr.type.conv]/2: the same direct-initialisation).
        // Spliced as it stood, `k.v` read a member of the int `7`.
        replacement = std::make_unique<Node>();
        replacement->kind = NodeKind::CallExpr;
        replacement->start_loc = init->start_loc;
        replacement->end_loc = init->end_loc;
        replacement->children.push_back(deep_copy(*vd->children[0]));
        if (init->kind == NodeKind::ParenGroup
            && init->children[0]->kind == NodeKind::ArgList) {
            replacement->children.push_back(deep_copy(*init->children[0]));
        } else {
            auto args = std::make_unique<Node>();
            args->kind = NodeKind::ArgList;
            args->start_loc = init->start_loc;
            args->end_loc = init->end_loc;
            for (const auto& ch : init->children)
                if (ch) args->children.push_back(deep_copy(*ch));
            replacement->children.push_back(std::move(args));
        }
    } else if (is_literal(init->kind) && !vd->children.empty() && vd->children[0]
               && [&] {
                      const TypePtr type = lower_type(*vd->children[0]);
                      return type && type->kind == TypeKind::Struct;
                  }()) {
        // `constexpr FixedString s = "ab";`: the object that a constructor makes from the literal.
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::ArgList;
        args->start_loc = init->start_loc;
        args->end_loc = init->end_loc;
        args->children.push_back(deep_copy(*init));
        replacement = std::make_unique<Node>();
        replacement->kind = NodeKind::CallExpr;
        replacement->start_loc = init->start_loc;
        replacement->end_loc = init->end_loc;
        replacement->children.push_back(deep_copy(*vd->children[0]));
        replacement->children.push_back(std::move(args));
    } else {
        replacement = vd->children.empty() || !vd->children[0]
            ? deep_copy(*init) : value_of_declared_type(*vd->children[0], *init, deep_copy(*init));
    }
    in_progress.insert(d);
    substitute_constexpr_locals_impl(*replacement, in_progress);
    in_progress.erase(d);
    // Swap-in: replace `cond`'s fields with `replacement`'s.
    // We can't reseat the unique_ptr from inside the callee
    // (the parent owns it), so move-assign the contents.
    cond = std::move(*replacement);
    if (folded_il_local) il_subst_decl_[&cond] = d;
}

}  // namespace detail
}  // namespace ir
