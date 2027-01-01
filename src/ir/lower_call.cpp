#include "semantics/aggregate.h"
#include "semantics/validate_member_access.h"
#include "ir/lower_internal.h"
#include <algorithm>
#include "ir/allocation.h"
#include "ir/callable_select.h"
#include "semantics/fold_constants.h"  // #1500 — explicit(false)

// Call-site lowering.
//
//   lower_call_expr   — the main CallExpr dispatcher. Handles free
//                       calls (NameRef / QualifiedName / TemplateId
//                       callee — uses the binding-pass side table
//                       when populated), indirect calls through
//                       function-pointer variables, callable-object
//                       dispatch via implicit operator(), ctor calls
//                       via class-type callee, member calls via
//                       MemberAccess callee, and the few intrinsics
//                       (functional cast / value-init / pseudo-dtor).
//
//   lower_call_args   — shared arg-list lowering that handles
//                       ref/rvalue-ref binding, pack-expansion of a
//                       `...` arg, and default-arg fill-in.
//
//   lower_new_expr    — `new T(args...)` / `new T[n]` → IR Construct
//                       or Call.
//
//   lower_delete_expr — `delete p` / `delete[] p` → IR Call dtor.

namespace ir {

namespace detail {

namespace {

// A Reference-typed IR expression feeding a BY-VALUE slot needs an
// explicit `Deref` only when it is a genuine rvalue — the
// `static_cast<Args&&>(arg)` pack-forward shape, which lowers to an
// `AddrOf` whose payload is a raw `Value*`. When the reference is (or
// wraps) an lvalue — a bare `const T& a` parameter or local used as an
// argument — the interpreter's `LValueToRValue` already reads THROUGH
// the reference cell to the referent, so adding a `Deref` makes it
// dereference the referent's *value*; for an `int` referent that
// payload is not a pointer and the run traps "null pointer deref"
// (#127). `to_rvalue` may already have wrapped the lvalue, so look
// past any `LValueToRValue` layers before deciding.
bool reference_rvalue_needs_deref(const IrNode& n) {
    const IrNode* core = &n;
    while (core->kind == IrKind::LValueToRValue
           && !core->children.empty() && core->children[0]) {
        core = core->children[0].get();
    }
    return !is_lvalue_kind(core->kind);
}

}  // namespace

// #1706 — does evaluating the Reference-typed rvalue `n` already
// yield the REFERENT's value? Exactly when it is `to_rvalue`'s own
// wrap: an `LValueToRValue` over a node `to_rvalue_wraps` accepts (a
// variable / field / subscript / `*p`, or a call returning `T&`),
// whose place the interpreter auto-derefs. Anything else carrying a
// Reference type (the `AddrOf` of `static_cast<T&&>(e)`, CB-92) is a
// raw `Value*` and needs a `Deref`. Stricter than
// `reference_rvalue_needs_deref` on purpose: that one does not count
// `*p` and a reference-returning call as lvalues, so for a cast of
// `v[i]` / `get()` it asks for a Deref of the value the wrap already
// read (a "null pointer deref" trap).
bool reads_through_reference(const IrNode& n) {
    const IrNode* core = &n;
    bool wrapped = false;
    while (core->kind == IrKind::LValueToRValue
           && !core->children.empty() && core->children[0]) {
        core = core->children[0].get();
        wrapped = true;
    }
    return wrapped && to_rvalue_wraps(*core);
}

// #1706 — the Reference-typed rvalues whose payload IS the bound
// `Value*`: the `AddrOf` `bind_ref` builds for `static_cast<T&&>(e)`
// (CB-92), a reference-returning call `to_rvalue` did not wrap, and a
// reference-typed conditional. Every other unwrapped node carrying a
// Reference type is a VALUE whose type was over-propagated from a
// reference operand (`static_cast<uint32_t>(tu_i + 1)` over a `[&]`
// capture types its `BinaryOp Add` as the capture's `size_t&`) — a
// `Deref` of it traps.
bool carries_bound_address(const IrNode& n) {
    if (n.kind == IrKind::UnaryOp) return n.un_op == UnOp::AddrOf;
    return n.kind == IrKind::Call || n.kind == IrKind::VirtualCall
           || n.kind == IrKind::Ternary;
}

// #2300 T7c review r2 — see lower_internal.h. The value form of a
// Reference-typed scalar / pointer expression, the one rule
// `read_scalar_referent` and base_adjust's funnel share.
IrNodePtr referent_value(IrNodePtr inner) {
    if (!inner || !inner->type || inner->type->kind != TypeKind::Reference
        || !inner->type->pointee)
        return inner;
    TypePtr referent = inner->type->pointee;
    if (reads_through_reference(*inner)) {
        inner->type = referent;
        return inner;
    }
    const IrNode* core = inner.get();
    while (core->kind == IrKind::LValueToRValue
           && !core->children.empty() && core->children[0]) {
        core = core->children[0].get();
    }
    if (carries_bound_address(*core)) {
        auto deref = std::make_unique<IrNode>();
        deref->kind = IrKind::UnaryOp;
        deref->un_op = UnOp::Deref;
        deref->type = referent;
        deref->start_loc = inner->start_loc;
        deref->tu_index = inner->tu_index;
        deref->ast_back = inner->ast_back;
        auto lvr = std::make_unique<IrNode>();
        lvr->kind = IrKind::LValueToRValue;
        lvr->type = referent;
        lvr->start_loc = inner->start_loc;
        lvr->tu_index = inner->tu_index;
        lvr->ast_back = inner->ast_back;
        deref->children.push_back(std::move(inner));
        lvr->children.push_back(std::move(deref));
        return lvr;
    }
    // A value carrying an over-propagated Reference label: relabel.
    inner->type = referent;
    return inner;
}

// #1895 — see lower_internal.h.
IrNodePtr pointer_operand_value(IrNodePtr e) {
    if (!e || !e->type || e->type->kind != TypeKind::Reference
        || !e->type->pointee || e->type->pointee->kind != TypeKind::Pointer)
        return e;
    if (reads_through_reference(*e)) return e;   // already the pointer's value
    const IrNode* core = e.get();
    while (core->kind == IrKind::LValueToRValue
           && !core->children.empty() && core->children[0])
        core = core->children[0].get();
    if (!carries_bound_address(*core)) return e;
    return referent_value(std::move(e));
}

namespace {

// True when evaluating `n` cannot have an observable effect, so the
// node can simply be dropped instead of being evaluated for its side
// effects. Deliberately conservative: anything not on this short list
// (calls, assignments, inc/dec, ternaries, …) is assumed impure.
bool is_pure_lvalue_ref(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
            return true;
        case IrKind::FieldAccess:
        case IrKind::LValueToRValue:
        case IrKind::Convert:
            return !n.children.empty() && n.children[0]
                   && is_pure_lvalue_ref(*n.children[0]);
        case IrKind::UnaryOp:
            return (n.un_op == UnOp::Deref || n.un_op == UnOp::AddrOf)
                   && !n.children.empty() && n.children[0]
                   && is_pure_lvalue_ref(*n.children[0]);
        default:
            return false;
    }
}

// `h` of `F::h` and of the instance `F::h<int>` of a member template.
std::string member_function_name(const Function& f) {
    if (f.ast_back && f.ast_back->children.size() >= 2 && f.ast_back->children[1]
        && f.ast_back->children[1]->kind == NodeKind::NameRef && f.name.find("::") == std::string_view::npos
        && f.name.find('<') == std::string_view::npos) return std::string(f.name);
    std::string_view name = f.name;
    if (const std::size_t op = name.find("operator"); op != std::string_view::npos
        && (op == 0 || name[op - 1] == ':')) return std::string(name.substr(op));
    name = name.substr(0, name.find('<'));
    const std::size_t last = name.rfind("::");
    return std::string(last == std::string_view::npos ? name : name.substr(last + 2));
}

// Does `callee`, `h`, `F::h`, `h<int>` or `operator()`, name the member function
// `f` itself, and not an object whose class has it?
bool names_member_function(const Node& callee, const Function& f) {
    const Node* n = &callee;
    while (n && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId) && !n->children.empty())
        n = n->kind == NodeKind::QualifiedName ? n->children.back().get() : n->children.front().get();
    return n && (n->kind == NodeKind::OperatorName
                 || (n->kind == NodeKind::NameRef && !n->text.empty() && n->text == member_function_name(f)));
}

}  // namespace

// A STATIC member reached through an object expression takes NO
// receiver (`collect_one_function` synthesises no implicit `this`
// param for statics), but the object expression is still evaluated —
// [expr.call]/[expr.ref] keep its side effects. `call` is the
// finished receiver-less `Call(m, args...)`; hand over the lowered
// receiver and get back either `call` itself (a plain lvalue read has
// nothing to evaluate) or an ExprBlock that evaluates the receiver
// first and yields the call's value. Shared by the three shapes that
// can name a static member off an object: `s.f(a)`, C++23's `static
// operator()` (#692) and its `static operator[]`.
IrNodePtr Lowerer::sequence_static_receiver(const Node& n, IrNodePtr call,
                                            IrNodePtr recv) {
    if (!call || !recv || is_pure_lvalue_ref(*recv)) return call;
    // Materialise a prvalue receiver first — the temp is what gives
    // `make()[i]`'s object a lifetime, and a destructor at scope exit.
    recv = materialize_if_class_prvalue(std::move(recv), n);
    return sequence_discarded(std::move(recv), std::move(call), n);
}

// [expr.new]/9 and [expr.delete]/9 — lookup of the allocation /
// deallocation function for `new T` / `delete p` starts in T's class
// scope, and only reaches the global one when the class (and its
// bases) declare none. The walk itself lives in `ir::find_class_alloc_fn`
// because the interpreter needs the same lookup for the DYNAMIC type
// ([class.free]/4, #709). #689.
Function* Lowerer::find_class_alloc_fn(Class* cls,
                                        std::string_view want) const {
    return ir::find_class_alloc_fn(cls, want);
}

// #2618 — [expr.new]/28: the deallocation function matching a class's
// (non-placement) `operator new` is the one the normal deallocation lookup
// of a delete-expression of the class finds ([expr.delete]/9-10): the
// class's usual `operator delete` (unsized preferred, /10.4), else the
// global one: the program's replacement the sized form for the complete
// type resolves to (/10.5 and the defaults' forwarding, `select_dealloc`),
// else the unsized `operator delete(void*)` the executor serves.
const Function* Lowerer::new_init_dealloc_fn(const Class* cls, bool* sized,
                                              bool extended_align, bool* aligned) const {
    *sized = false;
    if (aligned) *aligned = false;
    if (const Function* f = ir::find_usual_class_dealloc_fn(cls, "operator delete", sized,
                                                            extended_align, aligned))
        return f;
    *sized = false;
    if (aligned) *aligned = false;
    // #2419 — the program's replacement, also one defined below this use
    // (its body not lowered yet).
    bool rsized = false;
    if (const Function* f = ir::find_replaced_global_alloc_fns(*module_).select_dealloc(
            false, extended_align, true, &rsized)) {
        *sized = rsized;
        if (aligned) *aligned = extended_align;
        return f;
    }
    const Function* found = nullptr;
    for (const Function* f : module_->functions_named(nullptr, "operator delete")) {
        if (f->params.size() != 1
            || !f->params[0] || !f->params[0]->type
            || f->params[0]->type->kind != TypeKind::Pointer)
            continue;
        if (f->body) return f;   // a replacement
        if (!found) found = f;
    }
    return found;
}

// Can `f` be called with `extra` arguments after the size, its other
// parameters having default arguments ([over.match.viable]/2)?
static bool alloc_takes(const Module& module, const Function& f, std::size_t extra) {
    if (f.params.size() < extra + 1) return false;
    for (std::size_t k = extra + 1; k < f.params.size(); ++k)
        if (!callable_select::default_arg_for_param(module, f, k)) return false;
    return true;
}

// The member templates named `want` of a class body.
static std::vector<const Node*> alloc_templates_of(const Class& cls, std::string_view want) {
    std::vector<const Node*> out;
    if (!cls.ast_back) return out;
    for (const auto& c : cls.ast_back->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& m : c->children) {
            const Node* t = m ? semantics::peel_member(m.get()) : nullptr;
            const Node* w = t && t->kind == NodeKind::TemplateDecl
                ? template_wrapped_decl(*t) : nullptr;
            if (!w || (w->kind != NodeKind::FuncDef && w->kind != NodeKind::FuncDecl)
                || w->children.size() < 2
                || !ast_helpers::names_allocation_function(w->children[1].get())) continue;
            const Node& name = *w->children[1];
            const bool array = want.size() > 2 && want.substr(want.size() - 2) == "[]";
            const bool is_array = name.punct_id == PunctuatorId::LeftBracket;
            const bool is_new = name.keyword_id == KeywordId::New;
            if (array == is_array && is_new == (want.substr(0, 12) == "operator new"))
                out.push_back(t);
        }
    }
    return out;
}

// Does the class, or the base its lookup goes on to, declare one?
static bool class_has_alloc_template(const Class* cls, std::string_view want) {
    cls = ir::allocation_scope(cls);
    if (!cls) return false;
    if (!alloc_templates_of(*cls, want).empty()) return true;
    for (const Function* m : cls->methods)
        if (m && m->name == want && m->owning_class == cls) return false;
    for (const Class* b : cls->bases)
        if (class_has_alloc_template(b, want)) return true;
    return false;
}

// Re-route a heap `New` node through the class's own `operator new`.
// The built-in allocator stays in place for every class that declares
// none (`find_class_alloc_fn` returns null and `out` comes back
// untouched); when one IS declared, the storage must come from it,
// so the allocation collapses to the placement form:
//
//    New(mode 0/3)  ->  New(mode 4, place = (T*)S::operator new(sizeof(T)))
//    New(mode 5)    ->  ExprBlock(tmp = New(mode 4, place, no ctor),
//                                 *tmp = <copied value>, tmp)
//
// The array form (`new T[n]`, which needs `operator new[]`) and the
// placement form itself (`::new (p) T`, which allocates nothing) never
// reach here. #689.
IrNodePtr Lowerer::apply_class_operator_new(IrNodePtr out, const Node& n,
                                            const Function* forced,
                                            std::vector<PlacementArg> extra_args,
                                            const Function* forced_dealloc,
                                            std::vector<PlacementArg> dealloc_extra) {
    if (!out || out->kind != IrKind::New) return out;
    if (!forced && placement_new_pending_ == &n) return out;   // #2471
    const std::int64_t mode = out->int_value;
    TypePtr ptr_t = out->type;
    if (!ptr_t || ptr_t->kind != TypeKind::Pointer) return out;
    TypePtr pointee = ptr_t->pointee;
    if (!pointee) return out;
    const bool is_class = pointee->kind == TypeKind::Struct && pointee->class_def;
    // #2419 — a scalar (non-class, non-array) `new T` / `new T(init)`:
    // mode 0 without children, mode 2 with the initializer.
    const bool is_scalar = !is_class && pointee->kind != TypeKind::Array
        && pointee->kind != TypeKind::Void && pointee->kind != TypeKind::Function
        && ((mode == 0 && out->children.empty()) || (mode == 2 && out->children.size() == 1));
    if (is_class ? (mode != 0 && mode != 3 && mode != 5) : !is_scalar) return out;
    // #2978 — [expr.new]/19: the usual one, and for a type with
    // new-extended alignment ([basic.align]/3) the `(std::size_t,
    // std::align_val_t)` form when the class declares it, given the type's
    // alignment. A class declaring no usual one keeps the first it declares.
    const std::int64_t type_align = type_byte_align(module_->target, pointee);
    const bool extended_align =
        static_cast<std::uint64_t>(type_align) > module_->target.info.default_new_align;
    bool opnew_aligned = false;
    Function* opnew = const_cast<Function*>(forced);
    std::vector<const Function*> class_decls;
    const bool global = is_global_form(n);
    if (forced) {
        // #2471 — selected by the new-placement's argument (no alignment
        // argument: the forms with one are not considered here).
    } else if (is_class && !global) {
        opnew = const_cast<Function*>(ir::find_usual_class_alloc_fn(
            pointee->class_def, "operator new", extended_align, &opnew_aligned));
        ir::class_alloc_overloads(pointee->class_def, "operator new", class_decls);
        for (const Function* f : class_decls)   // `operator new(size_t, int = 0)`
            if (!opnew && alloc_takes(*module_, *f, 0)) opnew = const_cast<Function*>(f);
        if (!opnew && class_has_alloc_template(pointee->class_def, "operator new")) {
            std::vector<AllocCandidate> fs;   // `template<class... A> operator new(size_t, A&&...)`
            class_alloc_candidates(pointee->class_def, "operator new", {}, n, fs);
            for (const AllocCandidate& c : fs)
                if (!opnew && c.tmpl && alloc_takes(*module_, *c.fn, 0))
                    opnew = const_cast<Function*>(c.fn);
        }
        if (!opnew) opnew = find_class_alloc_fn(pointee->class_def, "operator new");
    }
    // #2419 — [expr.new]/12: when the class scope declares no `operator new`
    // (or T is no class) the name is looked up in the global scope, where a
    // program's REPLACEMENT is the allocation function ([replacement.
    // functions]); one the program does not replace is the executor's own
    // allocation, which the unrewritten New performs.
    if (!opnew && !forced && class_decls.empty()) {
        opnew = const_cast<Function*>(
            ir::find_replaced_global_alloc_fns(*module_).select_alloc(false, extended_align));
        opnew_aligned = opnew && extended_align;
    }
    if (!opnew) return out;

    // `S::operator new(sizeof(S))`, then reinterpret the returned
    // `void*` as `S*` so the placement path can construct through it.
    auto call = make_node(IrKind::Call, n);
    call->callee = opnew;
    call->type = opnew->return_type;
    auto sz = make_node(IrKind::IntConst, n);
    sz->int_value = sizeof_of_type(pointee);
    sz->type = (!opnew->params.empty() && opnew->params[0]
                 && opnew->params[0]->type)
                   ? opnew->params[0]->type
                   : size_t_ir_type();
    call->children.push_back(std::move(sz));
    auto align_arg = [&](const Function& fn, std::size_t i) {
        auto al = make_node(IrKind::IntConst, n);
        al->int_value = type_align;
        al->type = fn.params.size() > i && fn.params[i] && fn.params[i]->type
                       ? fn.params[i]->type : size_t_ir_type();
        return al;
    };
    if (opnew_aligned) call->children.push_back(align_arg(*opnew, 1));
    for (std::size_t i = 0; forced && i < extra_args.size(); ++i)
        call->children.push_back(pass_arg(std::move(extra_args[i].value),
                                          opnew->params[i + 1]->type, *extra_args[i].ast,
                                          InitCategory::AsWritten, opnew, i + 1));
    if (!forced && !opnew_aligned && alloc_takes(*module_, *opnew, 0))
        for (std::size_t k = 1; k < opnew->params.size(); ++k) {
            PlacementArg a = lower_alloc_default_arg(*opnew, k);
            if (!a.value) return placeholder(n, "a default argument of `operator new` didn't lower");
            call->children.push_back(pass_arg(std::move(a.value), opnew->params[k]->type, *a.ast,
                                              InitCategory::AsWritten, opnew, k));
        }
    auto place = make_node(IrKind::Convert, n);
    place->type = ptr_t;
    place->children.push_back(std::move(call));

    // #2512 — [expr.new]/20: an allocation function with a NON-THROWING
    // exception specification reports failure by returning null
    // ([basic.stc.dynamic.allocation]/2), and then the new-expression
    // yields null: the initialization is not done (nor are the
    // initializer's expressions evaluated — they belong to it) and no
    // deallocation function is called. The pointer is read once, from a
    // temporary, and the object is built only through a non-null one:
    //
    //    ExprBlock(tmp = (T*)S::operator new(sizeof(T)),
    //              tmp != nullptr ? <the rewrite below, through tmp>
    //                             : (T*)nullptr)
    //
    // A throwing allocation function may not return null; its null still
    // traps at the placement ("null place pointer").
    //
    // #2618 — [expr.new]/26: if the initialization (the new-initializer's
    // expressions included, [expr.new]/19 sequences the allocation before
    // them) exits by an exception, the matching deallocation function is
    // called with the storage. For a non-placement allocation function
    // that is the one a delete-expression of T selects ([expr.new]/28,
    // [expr.delete]/9-10, `new_init_dealloc_fn`): the class's usual
    // `operator delete` — given `sizeof(T)` when it is the sized one, the
    // size the allocation function was asked for — else the global one.
    // Spelled with the existing EH nodes around the initialization, the
    // #651 static-guard shape:
    //
    //    ExprBlock(Try(Block(<the initialization below, through tmp>),
    //                  Catch(...) { dealloc((void*)tmp[, sizeof(T)]); throw; }),
    //              tmp)
    //
    // (also below the null check of a `noexcept` allocation function).
    bool dealloc_sized = false, dealloc_aligned = false;
    // #2471 — the matching deallocation function of a placement allocation
    // function is the placement one with the same extra parameters
    // ([expr.new]/28-29), chosen by the caller (none: none is called),
    // and given the placement argument again.
    const Function* dealloc = forced ? forced_dealloc
        : new_init_dealloc_fn(is_class && !global ? pointee->class_def : nullptr, &dealloc_sized,
                              extended_align, &dealloc_aligned);
    // #2419 — a scalar's initializer is a store through the pointer, which
    // needs it twice.
    const bool scalar_init = is_scalar && (mode == 2 || out->bool_value);
    Variable* checked = nullptr;
    IrNodePtr checked_mat;
    if (opnew->is_noexcept || dealloc || scalar_init) {
        checked_mat = make_materialize(std::move(place), ptr_t, n);
        if (checked_mat && checked_mat->kind == IrKind::Materialize
            && checked_mat->var_ref) {
            checked = checked_mat->var_ref;
        } else {
            // No slot: unchecked and unguarded, as before.
            place = std::move(checked_mat);
            // #2419 — a scalar with an initializer needs the slot: keep the
            // executor's allocation.
            if (scalar_init) return out;
        }
    }
    auto checked_ref = [&]() {
        auto vr = make_node(IrKind::VarRef, n);
        vr->var_ref = checked;
        vr->type = ptr_t;
        return to_rvalue(std::move(vr));
    };
    if (checked) place = checked_ref();
    auto guarded = [&](IrNodePtr built) -> IrNodePtr {
        if (!checked || !dealloc) return built;
        auto call = make_node(IrKind::Call, n);
        call->callee = const_cast<Function*>(dealloc);
        call->type = dealloc->return_type;
        auto vp = make_node(IrKind::Convert, n);
        vp->type = dealloc->params[0] && dealloc->params[0]->type
                       ? dealloc->params[0]->type
                       : module_->types.pointer_to(module_->types.void_t());
        vp->children.push_back(checked_ref());
        call->children.push_back(std::move(vp));
        for (std::size_t i = 0; forced && i < dealloc_extra.size(); ++i) {
            IrNodePtr a = pass_arg(std::move(dealloc_extra[i].value), dealloc->params[i + 1]->type,
                                   *dealloc_extra[i].ast, dealloc_extra[i].cat, dealloc, i + 1);
            if (!a || a->kind == IrKind::Placeholder) return built;   // cannot be passed twice
            call->children.push_back(std::move(a));
        }
        if (dealloc_sized) {
            auto dsz = make_node(IrKind::IntConst, n);
            dsz->int_value = sizeof_of_type(pointee);
            dsz->type = dealloc->params[1] && dealloc->params[1]->type
                            ? dealloc->params[1]->type
                            : size_t_ir_type();
            call->children.push_back(std::move(dsz));
        }
        if (dealloc_aligned)
            call->children.push_back(align_arg(*dealloc, call->children.size()));
        auto body = make_node(IrKind::Block, n);
        auto init_stmt = make_node(IrKind::ExprStmt, n);
        init_stmt->children.push_back(std::move(built));
        body->children.push_back(std::move(init_stmt));
        auto call_stmt = make_node(IrKind::ExprStmt, n);
        call_stmt->children.push_back(std::move(call));
        auto handler_body = make_node(IrKind::Block, n);
        handler_body->children.push_back(std::move(call_stmt));
        handler_body->children.push_back(make_node(IrKind::Throw, n));   // rethrow
        auto handler = make_node(IrKind::Catch, n);   // catch (...)
        handler->children.push_back(std::move(handler_body));
        auto guard = make_node(IrKind::Try, n);
        guard->children.push_back(std::move(body));
        guard->children.push_back(std::move(handler));
        auto eb = make_node(IrKind::ExprBlock, n);
        eb->type = ptr_t;
        eb->children.push_back(std::move(guard));
        eb->children.push_back(checked_ref());
        return eb;
    };
    auto finish = [&](IrNodePtr built) -> IrNodePtr {
        if (!checked) return built;
        built = guarded(std::move(built));
        if (!opnew->is_noexcept) {
            auto mat_stmt = make_node(IrKind::ExprStmt, n);
            mat_stmt->children.push_back(std::move(checked_mat));
            auto eb = make_node(IrKind::ExprBlock, n);
            eb->type = ptr_t;
            eb->children.push_back(std::move(mat_stmt));
            eb->children.push_back(std::move(built));
            return eb;
        }
        auto ne = make_node(IrKind::BinaryOp, n);
        ne->bin_op = BinOp::Ne;
        ne->type = module_->types.bool_t();
        ne->children.push_back(checked_ref());
        auto null_cmp = make_node(IrKind::NullPtrConst, n);
        null_cmp->type = ptr_t;
        ne->children.push_back(std::move(null_cmp));
        auto null_result = make_node(IrKind::NullPtrConst, n);
        null_result->type = ptr_t;
        auto sel = make_node(IrKind::Ternary, n);
        sel->type = ptr_t;
        sel->children.push_back(std::move(ne));
        sel->children.push_back(std::move(built));
        sel->children.push_back(std::move(null_result));
        auto mat_stmt = make_node(IrKind::ExprStmt, n);
        mat_stmt->children.push_back(std::move(checked_mat));
        auto eb = make_node(IrKind::ExprBlock, n);
        eb->type = ptr_t;
        eb->children.push_back(std::move(mat_stmt));
        eb->children.push_back(std::move(sel));
        return eb;
    };

    if (is_scalar) {
        // #2419 — the scalar object: default-initialised (`new T`: its
        // bytes indeterminate, nothing to do), else its initial value
        // stored through the pointer, as the scalar placement form does.
        if (!scalar_init) return finish(std::move(place));
        IrNodePtr value = mode == 2 ? std::move(out->children[0])
                                    : zero_init_const(pointee, n);
        if (!value) return placeholder(n, "new-expression: scalar value-initialization");
        auto deref = make_node(IrKind::UnaryOp, n);
        deref->un_op = UnOp::Deref;
        deref->type = pointee;
        deref->children.push_back(std::move(place));
        auto assign = make_node(IrKind::Assign, n);
        assign->type = pointee;
        assign->children.push_back(std::move(deref));
        assign->children.push_back(std::move(value));
        auto asg_stmt = make_node(IrKind::ExprStmt, n);
        asg_stmt->children.push_back(std::move(assign));
        auto eb = make_node(IrKind::ExprBlock, n);
        eb->type = ptr_t;
        eb->children.push_back(std::move(asg_stmt));
        eb->children.push_back(checked_ref());
        return finish(std::move(eb));
    }
    if (mode != 5) {
        // Modes 0 and 3 already carry exactly the ctor args (none for
        // 0) as their children, which is what mode 4 expects after the
        // placement pointer — so prepending it is the whole rewrite.
        out->int_value = 4;
        out->class_ref = pointee->class_def;
        out->children.insert(out->children.begin(), std::move(place));
        return finish(std::move(out));
    }
    // Mode 5 is "allocate a slot and copy this value into it". Split
    // it: a childless mode-4 New makes the raw storage an object of the
    // class and yields the pointer, then the copy is a plain assign
    // through it.
    IrNodePtr value = std::move(out->children[0]);
    auto morph = make_node(IrKind::New, n);
    morph->type = ptr_t;
    morph->class_ref = pointee->class_def;
    morph->callee = nullptr;
    morph->int_value = 4;
    morph->new_array_init_count = 1;   // the store below builds the object
    morph->children.push_back(std::move(place));
    IrNodePtr mat = make_materialize(std::move(morph), ptr_t, n);
    Variable* tmp = (mat && mat->kind == IrKind::Materialize)
                        ? mat->var_ref : nullptr;
    // No enclosing function to hold the temp — the allocation would
    // have to run twice, so keep the built-in one instead.
    if (!tmp) {
        out->children[0] = std::move(value);
        return out;
    }
    auto tmp_ref = [&]() {
        auto vr = make_node(IrKind::VarRef, n);
        vr->var_ref = tmp;
        vr->type = ptr_t;
        return to_rvalue(std::move(vr));
    };
    auto deref = make_node(IrKind::UnaryOp, n);
    deref->un_op = UnOp::Deref;
    deref->type = pointee;
    deref->children.push_back(tmp_ref());
    auto assign = make_node(IrKind::Assign, n);
    assign->type = pointee;
    assign->children.push_back(std::move(deref));
    assign->children.push_back(std::move(value));
    auto mat_stmt = make_node(IrKind::ExprStmt, n);
    mat_stmt->children.push_back(std::move(mat));
    auto asg_stmt = make_node(IrKind::ExprStmt, n);
    asg_stmt->children.push_back(std::move(assign));
    auto eb = make_node(IrKind::ExprBlock, n);
    eb->type = ptr_t;
    eb->children.push_back(std::move(mat_stmt));
    eb->children.push_back(std::move(asg_stmt));
    eb->children.push_back(tmp_ref());
    return finish(std::move(eb));
}

IrNodePtr Lowerer::zero_init_const(const TypePtr& t, const Node& site) {
    if (!t) return nullptr;
    IrNodePtr zero;
    if (t->member_of) {
        // #2300 T7c-2a — a pointer to member's zero is its null value
        // ([dcl.init.general]/6.1), whatever its bytes are.
        zero = make_node(IrKind::NullPtrConst, site);
    } else if (t->kind == TypeKind::Int) {
        zero = make_node(IrKind::IntConst, site);
        zero->int_value = 0;
    } else if (t->kind == TypeKind::Bool) {
        zero = make_node(IrKind::BoolConst, site);
        zero->bool_value = false;
    } else if (t->kind == TypeKind::Float) {
        zero = make_node(IrKind::FloatConst, site);
        zero->float_value = 0.0;
    } else if (t->kind == TypeKind::Pointer) {
        zero = make_node(IrKind::IntConst, site);
        zero->int_value = 0;
    }
    if (zero) zero->type = t;
    return zero;
}

namespace {
// #983 — true when NO declared constructor of `cls` can accept
// `n_args` arguments even with its trailing defaults filled
// (`callable_select::ctor_trailing_defaults`). This is the only
// "no matching constructor" verdict the new-expression lowering is
// allowed to be loud about; a type-level miss stays on the old
// silent path because the picker is one-sided.
bool ctor_miss_is_certain(const Class* cls, std::size_t n_args) {
    if (!cls) return false;
    bool any_ctor = false;
    for (const Function* m : cls->methods) {
        if (!m || !m->is_constructor) continue;
        any_ctor = true;
        if (callable_select::ctor_accepts_arity(*m, n_args)) return false;
    }
    return any_ctor;
}

// How well parameter `i` (after the size) of the allocation function `f`
// takes `v`; -1 when it does not. `ctor_param_score` gives every pair of
// pointers one score, and here `operator new(std::size_t, void*)` stands
// beside `operator new(std::size_t, Arena*)`: identity, then the
// conversions of [conv.ptr] / [conv.qual], and nothing else.
int placement_arg_score(const target::TargetInfo& ti, const Function& f, std::size_t i,
                        const IrNode& v) {
    const auto peel = [](TypePtr t) {
        return t && t->kind == TypeKind::Reference ? t->pointee : t;
    };
    const Variable* param = i + 1 < f.params.size() ? f.params[i + 1].get() : nullptr;
    const TypePtr to = param ? peel(param->type) : nullptr;
    const TypePtr from = peel(v.type);
    if (to && from && to->kind == TypeKind::Pointer && from->kind == TypeKind::Pointer
        && to->pointee && from->pointee) {
        if (to == from) return 65;
        if (v.kind == IrKind::NullPtrConst) return 59;
        if (to->pointee->kind == TypeKind::Void
            && from->pointee->kind != TypeKind::Function)
            return 58;
        if (to->pointee->kind == TypeKind::Struct && from->pointee->kind == TypeKind::Struct
            && callable_select::class_is_base_of(to->pointee->class_def,
                                                 from->pointee->class_def))
            return 59;
        return -1;
    }
    return callable_select::ctor_param_score(ti, f, i, v.type, /*allow_udc=*/false,
                                             v.kind == IrKind::NullPtrConst);
}
}  // namespace

IrNodePtr Lowerer::lower_new_with_class_placement_arg(const Node& n) {
    const Node& arg_n = *n.children[0];
    TypePtr at = ast_named_expr_type(arg_n);
    // `std::nothrow`: a qualified name carries its declaration itself.
    if (!at && arg_n.kind == NodeKind::QualifiedName && arg_n.resolved_decl
        && arg_n.resolved_decl->kind == DeclKind::Variable && arg_n.resolved_decl->ast_node
        && !arg_n.resolved_decl->ast_node->children.empty()
        && arg_n.resolved_decl->ast_node->children[0])
        at = lower_type(*arg_n.resolved_decl->ast_node->children[0]);
    while (at && at->kind == TypeKind::Reference) at = at->pointee;
    if (!at || at->kind != TypeKind::Struct || !at->class_def) return nullptr;
    const Class* arg_cls = at->class_def;
    const Node& type_n = *n.children[1];
    const bool array = type_n.kind == NodeKind::ArrayType;
    TypePtr elem = nullptr;
    if (array) {
        if (type_n.children.empty() || !type_n.children[0]) return nullptr;
        elem = lower_type(*type_n.children[0]);
    } else {
        elem = lower_type(type_n);
    }
    while (elem && elem->kind == TypeKind::Array) elem = elem->array.elem;
    if (!elem) return nullptr;
    const std::string_view want = array ? "operator new[]" : "operator new";
    if (elem->kind == TypeKind::Struct && elem->class_def && !is_global_form(n)
        && class_has_alloc_template(elem->class_def, want))
        return nullptr;   // deduced from the arguments (`lower_new_with_placement_args`)
    // `operator new(std::size_t, P)` whose `P` takes the argument's class:
    // the class itself (by value or by reference) or a base of it.
    const auto accepts = [&](const Function* f) {
        if (!f || f->params.size() != 2 || !f->params[1] || !f->params[1]->type) return false;
        TypePtr p = f->params[1]->type;
        while (p && p->kind == TypeKind::Reference) p = p->pointee;
        return p && p->kind == TypeKind::Struct && p->class_def
            && (p->class_def == arg_cls
                || callable_select::class_is_base_of(p->class_def, arg_cls));
    };
    const auto defined = [](const Function* f) {
        return f->body || f->has_pending_definition
            || (f->ast_back && f->ast_back->kind == NodeKind::FuncDef);
    };
    // [expr.new]/12: the class scope of T first; a class declaring the
    // name hides the global ones.
    std::vector<const Function*> class_decls;
    if (elem->kind == TypeKind::Struct && elem->class_def && !is_global_form(n))
        ir::class_alloc_overloads(elem->class_def, want, class_decls);
    const Function* af = nullptr;
    for (const Function* f : class_decls)
        if (defined(f) && accepts(f)) { af = f; break; }
    if (class_decls.empty()) {
        for (const Function* f : module_->functions_named(nullptr, want)) {
            if (!accepts(f)) continue;
            if (defined(f)) { af = f; break; }   // the program's replacement
            if (!af) af = f;
        }
    }
    if (!af) return nullptr;
    // `operator new(std::size_t, P&, int = 0)` may be the better one.
    for (const Function* f : class_decls)
        if (f->params.size() > 2 && alloc_takes(*module_, *f, 1)) return nullptr;
    // The new-expression without its new-placement: the same allocated
    // type and initializer. The AST is restored before anything else runs.
    Node& mn = const_cast<Node&>(n);
    NodePtr held = std::move(mn.children[0]);
    mn.children.erase(mn.children.begin());
    const bool held_pack = mn.is_pack;
    const auto held_iv = mn.int_value;
    mn.is_pack = false;
    mn.int_value = 0;
    // A defined `af` allocates (below), so the plain lowering must not
    // pick an allocation function of its own; the executor-served one is
    // the plain new-expression, whose own selection (a replaced global
    // `operator new(std::size_t)`, which the default nothrow form calls,
    // [new.delete.single]/7) stands.
    const Node* held_pending = placement_new_pending_;
    if (defined(af)) placement_new_pending_ = &n;
    IrNodePtr out = lower_new_expr(mn);
    placement_new_pending_ = held_pending;
    mn.is_pack = held_pack;
    mn.int_value = held_iv;
    mn.children.insert(mn.children.begin(), std::move(held));
    if (!out) return out;
    IrNodePtr arg_ir = lower_expr(arg_n);
    if (!arg_ir) return placeholder(n, "new-placement argument didn't lower");
    if (!defined(af)) {
        // The implicit / <new>-declared allocation function the executor
        // serves: its allocation never fails, so `operator new(std::size_t,
        // const std::nothrow_t&)` allocates as `operator new(std::size_t)`
        // does — the new-expression without the placement, after the
        // argument's evaluation ([expr.new]/19: before the allocation).
        return sequence_discarded(std::move(arg_ir), std::move(out), n);
    }
    if (array) {
        // The array form through a program's / class's function: not
        // implemented (the executor would allocate elsewhere). An ordinary
        // Placeholder: it traps where it runs, as the address reading did.
        return placeholder(n, "unsupported: an array new-expression whose new-placement "
                              "selects a user-defined `operator new[]` (#2471)");
    }
    // [expr.new]/28-29: when the initialization exits by an exception, the
    // placement deallocation function whose parameters after the first are
    // the allocation function's (`operator delete(void*, P)`), looked up
    // as the allocation function was, is called with the storage and the
    // same argument; without one, none is called. A name is read again for
    // it, any other argument is kept (`keep_placement_arg`).
    const Node* bare = &arg_n;
    while (bare->kind == NodeKind::ParenExpr && bare->children.size() == 1
           && bare->children[0])
        bare = bare->children[0].get();
    const Function* pdel = nullptr;
    {
        const auto matches = [&](const Function* f) {
            return f && f->params.size() == 2 && f->params[1] && f->params[1]->type
                && af->params[1] && f->params[1]->type == af->params[1]->type;
        };
        std::vector<const Function*> del_decls;
        if (elem->kind == TypeKind::Struct && elem->class_def && !is_global_form(n))
            ir::class_alloc_overloads(elem->class_def, "operator delete", del_decls);
        for (const Function* f : del_decls)
            if (matches(f)) { pdel = f; break; }
        if (del_decls.empty()) {
            for (const Function* f : module_->functions_named(nullptr, "operator delete")) {
                if (!matches(f))
                    continue;
                if (defined(f)) { pdel = f; break; }   // the program's replacement
                if (!pdel) pdel = f;
            }
        }
    }
    PlacementArg del_arg;
    if (pdel) {
        if (bare->kind == NodeKind::NameRef || bare->kind == NodeKind::QualifiedName)
            del_arg = PlacementArg{lower_expr(arg_n), &arg_n};
        else
            del_arg = keep_placement_arg(arg_ir, *af->params[1], arg_n);
    }
    if (!del_arg.value) pdel = nullptr;
    std::vector<PlacementArg> args, del_args;
    args.push_back({std::move(arg_ir), &arg_n});
    if (pdel) del_args.push_back(std::move(del_arg));
    return apply_class_operator_new(std::move(out), n, af, std::move(args),
                                    pdel, std::move(del_args));
}

// [expr.new]/12, /20 — the allocation (deallocation) functions named `want`
// that the scope of `cls` declares, in the first class that declares any: the
// ordinary ones, and the specialisation of each member template that the
// arguments after the size (the pointer) deduce.
void Lowerer::class_alloc_candidates(Class* cls, std::string_view want,
                                     const std::vector<const Node*>& args, const Node& n,
                                     std::vector<AllocCandidate>& out) {
    cls = const_cast<Class*>(ir::allocation_scope(cls));
    if (!cls) return;
    for (const Function* m : cls->methods)
        if (m && m->name == want && m->owning_class == cls && !m->is_template_instance)
            out.push_back({m});
    const std::vector<const Node*> templates = alloc_templates_of(*cls, want);
    if (!templates.empty()) {
        Node call;
        call.kind = NodeKind::ArgList;
        call.start_loc = n.start_loc;
        call.end_loc = n.end_loc;
        const auto node = [&](NodeKind kind) {
            auto r = std::make_unique<Node>();
            r->kind = kind;
            r->start_loc = n.start_loc;
            r->end_loc = n.end_loc;
            return r;
        };
        NodePtr first = node(NodeKind::IntegerLit);   // the size, or `(void*)0`
        if (want.substr(0, 12) != "operator new") {
            NodePtr vd = node(NodeKind::BuiltinType);
            vd->keyword_id = KeywordId::Void;
            NodePtr ptr = node(NodeKind::PointerType);
            ptr->children.push_back(std::move(vd));
            NodePtr cast = node(NodeKind::CastExpr);
            cast->children.push_back(std::move(ptr));
            cast->children.push_back(std::move(first));
            first = std::move(cast);
        }
        call.children.push_back(std::move(first));
        for (const Node* a : args) call.children.push_back(deep_copy(*a));
        const Scope* scope = current_scope_ ? current_scope_ : &st_.root();
        const Scope* own = st_.scope_for(cls->ast_back);
        for (const Node* t : templates) {
            mark_dependent_names(st_, const_cast<Node&>(*t));
            SubstitutionMap mapping;
            SubstitutionPackMap packs;
            std::vector<NodePtr> owned;
            if (!deduce_template_args(*t, call, st_, scope, mapping, packs, owned)) continue;
            if (const Node* c = template_head_constraint(*t))
                if (!evaluate_constraint(*c, mapping, packs, st_, scope).satisfied) continue;
            if (used_template_default_prunes(*t, mapping, packs, st_, scope)
                || function_template_signature_prunes(*t, mapping, packs, st_, scope)) continue;
            if (Function* f = instantiate_member_template_late(
                    *t, mapping, packs, cls, own ? own->owning_decl : nullptr, n))
                out.push_back({f, t});
        }
        return;
    }
    for (Class* b : cls->bases) {
        if (!out.empty()) return;
        class_alloc_candidates(b, want, args, n, out);
    }
}

// The default argument of parameter `k` (the size is parameter 0) of the
// allocation function `f`, evaluated where the new-expression is
// ([dcl.fct.default]/9); null when there is none or it does not lower.
Lowerer::PlacementArg Lowerer::lower_alloc_default_arg(const Function& f, std::size_t k) {
    const Node* init = callable_select::default_arg_for_param(*module_, f, k);
    if (!init) return {};
    const TypePtr type = f.params[k] ? f.params[k]->type : nullptr;
    UnitScope unit(*this, UnitKey::default_arg(&f, static_cast<int>(k)), /*edge=*/true);
    AccessContextScope access(*this, f.ast_back ? st_.scope_for(f.ast_back) : nullptr);
    IrNodePtr value = init->kind == NodeKind::InitList
        ? build_brace_list_for_param(*init, type) : nullptr;
    if (!value) value = lower_expr(*init);
    if (!value) return {};
    maybe_convert_arg_via_ctor(value, type, *init, /*bind_reference=*/true,
                               /*allow_class_arg=*/true, ConvInit::Copy, nullptr,
                               InitCategory::AsWritten, &f, k);
    return {std::move(value), init};
}

// A new-placement argument computed once: `value` keeps it — a value or an
// object in a temporary, a glvalue by its address — and the result names it
// again for the deallocation function ([expr.new]/28). Null for an argument it
// cannot keep.
Lowerer::PlacementArg Lowerer::keep_placement_arg(IrNodePtr& value, const Variable& param, const Node& arg) {
    const auto scalar = [](const TypePtr& t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                     || t->kind == TypeKind::Float || t->kind == TypeKind::Pointer);
    };
    if (!value || !param.type) return {};
    TypePtr t = value->type;
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    const bool object = t && t->kind == TypeKind::Struct && t->class_def;
    if (!scalar(t) && !object) return {};
    const auto read = [&](Variable* v, TypePtr vt) {
        auto r = make_node(IrKind::VarRef, arg);
        r->var_ref = v;
        r->type = vt;
        return r;
    };
    const bool by_value = scalar(param.type);
    const bool address = value->kind == IrKind::UnaryOp && value->un_op == UnOp::AddrOf
        && value->type->kind == TypeKind::Reference;   // `static_cast<T&&>(e)`
    if (!by_value && (address || to_rvalue_wraps(*value) || is_glvalue_ternary(*value)
                      || value->type->kind == TypeKind::Reference)) {
        const TypePtr ptr = module_->types.pointer_to(t);
        IrNodePtr addr = std::move(value);
        if (address) {
            addr->type = ptr;
        } else {
            auto of = make_node(IrKind::UnaryOp, arg);
            of->un_op = UnOp::AddrOf;
            of->type = ptr;
            of->children.push_back(std::move(addr));
            addr = std::move(of);
        }
        addr = make_materialize(std::move(addr), ptr, arg);
        if (!addr || addr->kind != IrKind::Materialize || !addr->var_ref) return {};
        const auto object_at = [&](IrNodePtr p) {
            auto d = make_node(IrKind::UnaryOp, arg);
            d->un_op = UnOp::Deref;
            d->type = t;
            d->children.push_back(std::move(p));
            return d;
        };
        IrNodePtr kept = object_at(to_rvalue(read(addr->var_ref, ptr)));
        value = object_at(to_rvalue(std::move(addr)));
        return {std::move(kept), &arg};
    }
    if (by_value && object) return {};
    IrNodePtr made = object ? materialize_if_class_prvalue(std::move(value), arg)
                            : make_materialize(to_rvalue(std::move(value)), t, arg);
    // The temporary's own name: the last step of a construction, or the slot.
    const IrNode* slot = made.get();
    while (slot && slot->kind == IrKind::ExprBlock && !slot->children.empty())
        slot = slot->children.back().get();
    value = std::move(made);
    if (!slot || (slot->kind != IrKind::Materialize && slot->kind != IrKind::VarRef
                  && slot->kind != IrKind::Construct) || !slot->var_ref) return {};
    auto kept = read(slot->var_ref, t);
    if (by_value) return {to_rvalue(std::move(kept)), &arg};
    return {std::move(kept), &arg,
            param.type->kind == TypeKind::Struct ? InitCategory::Rvalue : InitCategory::AsWritten};
}

// [expr.new]/19 — a new-placement whose arguments select an allocation
// function of the program: `new (&arena) T`, `new (p, tag) T`. Null when
// the storage form `operator new(std::size_t, void*)` is the one, whose
// address the caller builds at; `placed_arg_` then holds the argument if
// it had to be lowered to tell.
IrNodePtr Lowerer::lower_new_with_placement_args(const Node& n) {
    std::vector<const Node*> args;
    if (n.children[0]->kind == NodeKind::CommaExpr) {
        for (const auto& c : n.children[0]->children) if (c) args.push_back(c.get());
    } else {
        args.push_back(n.children[0].get());
    }
    const Node& type_n = *n.children[1];
    // `S[n]` has no type of its own: its bound is a run-time value.
    const Node* elem_n = &type_n;
    while (elem_n->kind == NodeKind::ArrayType && !elem_n->children.empty() && elem_n->children[0])
        elem_n = elem_n->children[0].get();
    TypePtr elem = lower_type(*elem_n);
    const bool array = elem_n != &type_n || (elem && elem->kind == TypeKind::Array);
    while (elem && elem->kind == TypeKind::Array) elem = elem->array.elem;
    if (!elem) return nullptr;
    const std::string_view want = array ? "operator new[]" : "operator new";
    const auto is_storage_form = [](const Function& f) {
        return !f.owning_class && f.params.size() == 2 && f.params[1] && f.params[1]->type
            && f.params[1]->type->kind == TypeKind::Pointer && f.params[1]->type->pointee
            && f.params[1]->type->pointee->kind == TypeKind::Void;
    };
    std::vector<AllocCandidate> named, candidates;
    if (elem->kind == TypeKind::Struct && elem->class_def && !is_global_form(n))
        class_alloc_candidates(elem->class_def, want, args, n, named);
    if (named.empty()) {
        for (const Function* f : module_->functions_named(nullptr, want)) named.push_back({f});
    }
    bool program_owned = false;
    for (const AllocCandidate& c : named) {
        const Function* f = c.fn;
        if (!f || !alloc_takes(*module_, *f, args.size())) continue;
        const bool defined = f->body || f->has_pending_definition
            || (f->ast_back && f->ast_back->kind == NodeKind::FuncDef);
        if (!defined && !is_storage_form(*f)) continue;
        candidates.push_back(c);
        program_owned |= defined && !is_storage_form(*f);
    }
    // The new-expression without its new-placement, as above.
    const auto without_placement = [&] {
        Node& mn = const_cast<Node&>(n);
        NodePtr held = std::move(mn.children[0]);
        mn.children.erase(mn.children.begin());
        mn.is_pack = false;
        mn.int_value = 0;
        IrNodePtr out = lower_new_expr(mn);
        mn.is_pack = true;
        mn.int_value = 4;
        mn.children.insert(mn.children.begin(), std::move(held));
        return out;
    };
    // [dcl.fct.def.coroutine]/9: when no allocation function takes the
    // parameters of the coroutine, its frame's is given the size only.
    const bool may_drop_args = elem->kind == TypeKind::Struct
                               && ir::allocation_scope(elem->class_def) != elem->class_def;
    if (!program_owned) {
        if (may_drop_args) return without_placement();
        if (args.size() == 1) return nullptr;
        return placeholder(n, "no usable `operator new` takes the arguments of this "
                              "new-placement");
    }
    std::vector<PlacementArg> lowered;
    for (const Node* a : args) {
        lowered.push_back({lower_expr(*a), a});
        if (!lowered.back().value) return placeholder(n, "new-placement argument didn't lower");
    }
    // The implicit `(std::size_t, void*)` form is a candidate whether or
    // not <new> declares it here.
    std::vector<const AllocCandidate*> fits;   // those that fit best
    int best_score = 0;
    for (const AllocCandidate& c : candidates) {
        int total = 0;
        for (std::size_t i = 0; i < lowered.size() && total >= 0; ++i) {
            const int score = placement_arg_score(module_->target.info, *c.fn, i,
                                                  *lowered[i].value);
            total = score < 0 ? -1 : total + score;
        }
        if (total < best_score) continue;
        if (total > best_score) fits.clear();
        best_score = total;
        fits.push_back(&c);
    }
    // Of those a function that is no template specialisation is the better
    // one, then the more specialised template ([over.match.best.general]/2.5-2.6).
    const auto better = [&](const AllocCandidate& a, const AllocCandidate& b) {
        if (!a.tmpl || !b.tmpl) return !a.tmpl && b.tmpl;
        return is_more_specialized(*a.tmpl, *b.tmpl, module_->target.info,
                                   args.size() + 1);
    };
    const Function* best = nullptr;
    for (const AllocCandidate* c : fits) {
        const bool wins = std::all_of(fits.begin(), fits.end(), [&](const AllocCandidate* o) {
            return o == c || better(*c, *o);
        });
        if (wins) best = c->fn;
    }
    if (fits.empty() && may_drop_args) return without_placement();
    if (args.size() == 1 && (fits.empty() || (best && is_storage_form(*best)))) {
        placed_arg_ = std::move(lowered[0].value);
        return nullptr;
    }
    if (!best)
        return placeholder(n, "no single `operator new` fits the arguments of this "
                              "new-placement");
    if (array)
        return placeholder(n, "unsupported: an array new-expression whose new-placement "
                              "selects a user-defined `operator new[]` (#2471)");
    for (std::size_t k = args.size() + 1; k < best->params.size(); ++k) {
        lowered.push_back(lower_alloc_default_arg(*best, k));
        if (!lowered.back().value)
            return placeholder(n, "a default argument of `operator new` didn't lower");
        args.push_back(lowered.back().ast);
    }
    const Node* held_pending = std::exchange(placement_new_pending_, &n);
    IrNodePtr out = without_placement();
    placement_new_pending_ = held_pending;
    if (!out) return out;
    // [expr.new]/28-29 — the placement deallocation function with the same
    // extra parameters, given the same arguments: names, addresses of names
    // and literals are read again, another scalar is kept in a temporary.
    const Function* pdel = nullptr;
    const auto repeatable = [](const Node* a) {
        while (a->kind == NodeKind::ParenExpr && a->children.size() == 1 && a->children[0])
            a = a->children[0].get();
        if (a->kind == NodeKind::UnaryOp && a->punct_id == PunctuatorId::Amp
            && !a->resolved_decl && a->children.size() == 1 && a->children[0])
            a = a->children[0].get();
        switch (a->kind) {
            case NodeKind::NameRef: case NodeKind::QualifiedName:
            case NodeKind::IntegerLit: case NodeKind::BoolLit: case NodeKind::CharLit:
            case NodeKind::StringLit: case NodeKind::NullPtrLit:
                return true;
            default:
                return false;
        }
    };
    {
        std::vector<AllocCandidate> dels;
        if (elem->kind == TypeKind::Struct && elem->class_def && !is_global_form(n))
            class_alloc_candidates(elem->class_def, "operator delete", args, n, dels);
        if (dels.empty()) {
            for (const Function* f : module_->functions_named(nullptr, "operator delete"))
                dels.push_back({f});
        }
        for (const AllocCandidate& c : dels) {
            const Function* f = c.fn;
            if (!f || f->params.size() != best->params.size()) continue;
            bool same = true;
            for (std::size_t i = 1; i < f->params.size(); ++i)
                same = same && f->params[i] && best->params[i]
                    && f->params[i]->type == best->params[i]->type;
            if (same) { pdel = f; break; }
        }
    }
    std::vector<PlacementArg> del_args;
    for (std::size_t i = 0; pdel && i < args.size(); ++i) {
        if (repeatable(args[i])) {
            del_args.push_back({lower_expr(*args[i]), args[i]});
        } else {
            del_args.push_back(keep_placement_arg(lowered[i].value, *best->params[i + 1], *args[i]));
        }
        if (!del_args.back().value) { pdel = nullptr; del_args.clear(); }
    }
    return apply_class_operator_new(std::move(out), n, best, std::move(lowered),
                                    pdel, std::move(del_args));
}

// Is the default constructor `ctor` of `cls` user-provided? A value-initialized object of
// any other class is zero before the constructor runs ([dcl.init.general]/9).
static bool user_provides(const Function& ctor, const Class& cls) {
    return !ctor.implicitly_declared && !callable_select::is_explicitly_defaulted(&ctor)
        && !(ctor.ast_back && ctor.ast_back == cls.ast_back);
}

IrNodePtr Lowerer::lower_new_expr(const Node& n) {
    if (n.children.empty()) return placeholder(n, "new missing type");
    // `new const int`, `new N` and `new N()` for a class without a default constructor.
    const std::size_t type_at = n.is_pack && n.int_value == 4 ? 1 : 0;
    const Node* const init = n.children.size() == type_at + 2 ? n.children[type_at + 1].get() : nullptr;
    const bool value = init && init->kind == NodeKind::ArgList && init->children.empty();
    const Node* element = n.children.size() > type_at ? n.children[type_at].get() : nullptr;
    while (element && element->kind == NodeKind::ArrayType && !element->children.empty())   // `new T[n]`
        element = element->children[0].get();
    if ((value || n.children.size() == type_at + 1) && element) {
        const bool array = element != n.children[type_at].get();
        const TypePtr made = lower_type(*element);
        if (!value) report_invalid_default_init(n, *element, made, current_fn_, true);
        // An array, and a constructor that is deleted or private, are judged where the constructor is called.
        const Class* const cls = !array && made && made->kind == TypeKind::Struct ? made->class_def : nullptr;
        if (cls && std::none_of(cls->methods.begin(), cls->methods.end(), [](const Function* m) {
                return m && m->is_constructor && !m->implicitly_declared && callable_select::ctor_accepts_arity(*m, 0); }))
            report_invalid_default_init(n, *element, made, current_fn_, false);
    }
    // The array form's allocation is chosen by the executors, by type.
    if (is_global_form(n) && !n.is_pack && n.children[0]
        && n.children[0]->kind == NodeKind::ArrayType) {
        const TypePtr t = lower_type(*n.children[0]);
        if (ir::AllocationRules::class_declares(t, "operator new[]")
            || ir::AllocationRules::class_declares(t, "operator delete[]"))
            return placeholder(n, "unsupported: `::new` of an array whose class declares its "
                                  "own `operator new[]` or `operator delete[]`");
    }
    // #2471 — [expr.new]/16-19: a new-placement is the extra arguments of
    // the allocation function call; one whose argument is a class object
    // (`std::nothrow`) selects `operator new(std::size_t, const
    // std::nothrow_t&)`, not the placement form's address.
    if (n.is_pack && n.int_value == 4 && n.children.size() >= 2 && n.children[0]
        && n.children[1]) {
        placed_arg_ = nullptr;
        if (n.children[0]->kind != NodeKind::CommaExpr) {
            if (IrNodePtr r = lower_new_with_class_placement_arg(n)) return r;
        }
        if (IrNodePtr r = lower_new_with_placement_args(n)) return r;
    }
    // Placement-new: `::new ((void*)p) T(args)` — parser flagged
    // the NewExpr with `is_pack` + `int_value == 4` and prepended
    // the placement-pointer expression as the first child. The
    // user provided the storage; we skip allocation and run the
    // ctor (or scalar assign) at that pointer. CB-128.
    const bool placement = n.is_pack && n.int_value == 4
        && n.children.size() >= 2;
    if (placement && n.children[1]->kind != NodeKind::ArrayType) {
        const Node& place_n = *n.children[0];
        const Node& place_type = *n.children[1];
        const Node* place_init = n.children.size() >= 3
                                    ? n.children[2].get()
                                    : nullptr;
        // Lower the placement pointer as an rvalue. The caller's
        // expression has type `void*` (or `T*` after cast); we
        // just need the address bits.
        // #1150 — a placement argument is an ordinary call argument to
        // `operator new(size_t, void*)`, so a class with `operator
        // void*()` is legal there and reaches the pointer parameter
        // through that conversion function; without it the class was
        // read bitwise. The B8 park is lifted: `decay` now refuses only
        // a by-address class with NO pointer conversion, which is
        // ill-formed C++.
        IrNodePtr place_ir =
            decay(contextual_convert(placed_arg_ ? std::move(placed_arg_) : lower_expr(place_n),
                                     BuiltinOperand::Pointer,
                                     "placement-new address", place_n),
                  "placement-new address", place_n);
        if (!place_ir) return placeholder(n, "placement-new: place didn't lower");
        TypePtr pointee = lower_type(place_type);
        if (!pointee) return placeholder(n, "placement-new: type didn't lower");
        // Reinterpret-style cast of the placement pointer to T*.
        // The interpreter handles void*↔T* as a value-preserving
        // op already; here we just stamp the target type so
        // downstream Deref / FieldAccess sees the right pointee.
        TypePtr ptr_t = module_->types.pointer_to(pointee);
        if (place_ir->type
            && place_ir->type->kind == TypeKind::Pointer
            && place_ir->type != ptr_t) {
            auto cv = make_node(IrKind::Convert, place_n);
            cv->type = ptr_t;
            cv->children.push_back(std::move(place_ir));
            place_ir = std::move(cv);
        }
        // The placement-pointer expression must be evaluated exactly
        // once (#439). Several sub-shapes below need the pointer
        // twice — once as the store target, once as the value of the
        // new-expression — and used to get the second one by
        // re-lowering `place_n`, so `::new (p++) T(v)` bumped `p`
        // twice. Park the lowered pointer in a temp instead;
        // `place_again()` hands out reads of that temp rather than
        // re-running the user's expression.
        Variable* place_tmp = nullptr;
        {
            IrNodePtr mat = make_materialize(std::move(place_ir), ptr_t, place_n);
            if (mat && mat->kind == IrKind::Materialize) place_tmp = mat->var_ref;
            place_ir = std::move(mat);
        }
        auto place_again = [&]() -> IrNodePtr {
            if (place_tmp) {
                auto vr = make_node(IrKind::VarRef, place_n);
                vr->var_ref = place_tmp;
                vr->type = ptr_t;
                return vr;
            }
            // No enclosing function to hold the temp — fall back to
            // re-lowering (double evaluation, but the alternative is
            // no lowering at all).
            IrNodePtr again = to_rvalue(lower_expr(place_n));
            if (again && again->type
                && again->type->kind == TypeKind::Pointer
                && again->type != ptr_t) {
                auto cv = make_node(IrKind::Convert, place_n);
                cv->type = ptr_t;
                cv->children.push_back(std::move(again));
                again = std::move(cv);
            }
            return again;
        };
        // Class with ctor: emit `New(int_value=4, callee=ctor,
        // children=[place_ptr, args...])`. eval_new sees the
        // placement marker and skips heap allocation — it reinits
        // the pointed-to slot to a default struct Value, then runs
        // the ctor with `this` aimed at that slot. The slot's
        // payload was previously a `char` (the user's storage cell);
        // morphing it to a struct ValueList lets ctor-body
        // FieldAccess find the fields. Other cells in the buffer
        // (e.g. `buf[1..15]` for a `char[16]`) keep their byte
        // payload and just go unused — acceptable for the tagged-
        // value model.
        if (pointee->kind == TypeKind::Struct
            && pointee->class_def) {
            Class* cls = pointee->class_def;
            const Node* args_holder = place_init ? &initializer_of(cls, *place_init) : nullptr;
            // (`T({…})` stays an argument `{…}` where that makes no `T`.)
            if (args_holder && args_holder->kind == NodeKind::ParenExpr && args_holder->children.size() == 1
                && args_holder->children[0] && args_holder->children[0]->kind != NodeKind::InitList) {
                args_holder = args_holder->children[0].get();
            }
            // CB-136: `T()` / `T{}` lowers the init as an empty
            // ParenGroup / Block / ArgList. Spot the empty-init
            // shapes so we route to the no-ctor default-init path
            // below (`pick_constructor` would otherwise reject a
            // 0-arg call against a class without an explicit
            // default ctor — implicit defaults aren't materialised
            // as Function decls).
            // The paren-less form `::new (p) T` carries no init node
            // at all. That is default-initialization, which for a
            // class type still runs the default ctor, so it takes
            // the same route — without this the whole branch used to
            // be skipped and the expression lowered to the bare
            // placement pointer, leaving the storage as raw bytes
            // ("FieldAccess parent is not a struct value" on the
            // first member read). CB-136.
            // #118: a NON-empty brace list (`::new (p) T{1, 2}`) is a
            // real initialiser, not the value-init shape — it used to
            // be swallowed here, so every braced placement-new
            // default-constructed the slot and dropped its arguments.
            const bool empty_init = !args_holder
                || args_holder->kind == NodeKind::ParenGroup
                || (args_holder->kind == NodeKind::Block
                     && args_holder->children.empty())
                || (args_holder->kind == NodeKind::InitList
                     && args_holder->children.empty())
                || (args_holder->kind == NodeKind::ArgList
                     && args_holder->children.empty())
                || (args_holder->kind == NodeKind::ParenExpr
                     && args_holder->children.empty());
            // `*p = init` as the construction of the object at `p`, not an
            // assignment (#1050: the census exempts the funnel's declined
            // bitwise store only for a trivially copy-constructible class,
            // ir.h `trivial_bitwise`); yields `p`.
            auto placement_store = [&](IrNodePtr init_rv) -> IrNodePtr {
                auto deref = make_node(IrKind::UnaryOp, n);
                deref->un_op = UnOp::Deref;
                deref->type = pointee;
                deref->children.push_back(std::move(place_ir));
                auto assign = make_node(IrKind::Assign, n);
                assign->type = pointee;
                assign->children.push_back(std::move(deref));
                assign->children.push_back(std::move(init_rv));
                assign->trivial_bitwise = 3;
                auto wrap = make_node(IrKind::ExprStmt, n);
                wrap->children.push_back(std::move(assign));
                auto eb = make_node(IrKind::ExprBlock, n);
                eb->type = ptr_t;
                eb->children.push_back(std::move(wrap));
                eb->children.push_back(place_again());
                return eb;
            };
            if (args_holder && list_is_aggregate_elements(cls, *args_holder)) {
                if (auto init_rv = own_new_init(
                        build_class_init_prvalue(n, *args_holder, pointee,
                                                 /*allow_il_ctor=*/false),
                        pointee, n))
                    return placement_store(std::move(init_rv));
            }
            std::vector<IrNodePtr> arg_irs;
            std::vector<TypePtr>   arg_types;
            // D3 — each argument's own AST node, for `pass_arg`'s
            // value-category read.
            std::vector<const Node*> arg_asts;
            bool ok = true;
            if (!empty_init && args_holder
                && (args_holder->kind == NodeKind::ArgList
                     || args_holder->kind == NodeKind::ParenExpr
                     || args_holder->kind == NodeKind::InitList)) {
                for (const auto& c : args_holder->children) {
                    if (!c) continue;
                    if (is_deferred_brace_arg(*c)) {   // as the heap twin below
                        arg_types.push_back(nullptr);
                        arg_asts.push_back(c.get());
                        arg_irs.push_back(nullptr);
                        continue;
                    }
                    IrNodePtr ir = lower_expr(*c);
                    if (!ir) { ok = false; break; }
                    // #983 — the value-category / array-decay
                    // adjusted probe every other ctor-pick site feeds
                    // (`build_class_ctor_call_block`, the ctor
                    // `Construct` site): a raw `ir->type` reads a
                    // named `T&&` as an xvalue and an array argument
                    // as `Array`, which the via-conversion pick
                    // rejects outright.
                    arg_types.push_back(
                    ctor_pick_arg_type(*c, ir->type,
                                       member_proof_of(ir.get(), *c)));
                    arg_asts.push_back(c.get());
                    arg_irs.push_back(std::move(ir));
                }
            } else if (!empty_init && args_holder) {
                IrNodePtr ir = lower_expr(*args_holder);
                if (!ir) ok = false;
                else {
                    arg_types.push_back(
                        ctor_pick_arg_type(*args_holder, ir->type,
                                           member_proof_of(ir.get(), *args_holder)));
                    arg_asts.push_back(args_holder);
                    arg_irs.push_back(std::move(ir));
                }
            }
            Function* ctor = ok
                ? pick_constructor(cls, arg_types, arg_asts, arg_irs)
                : nullptr;
            if (ok && args_holder)
                ctor = list_ctor_of_the_argument(cls, ctor, arg_asts,
                                                 args_holder->kind == NodeKind::InitList);
            // #1265 — the placement form is a THIRD copy of the
            // ctor-pick chain, and it was missing the same leg the
            // temporary route was: `::new ((void*)p) T(static_cast<
            // Args&&>(args)...)` in `allocator_traits::construct`
            // crowned `pair(const T1&, const T2&)` over the forwarding
            // `pair(U1&&, U2&&)`, so `vector<pair<int,
            // unique_ptr<N>>>::emplace_back` trapped inside pair's own
            // ctor with "no callable copy constructor". Only the
            // [over.ics.rank]/3.2.3 leg is shared here, NOT the whole
            // of `select_init_ctor`: this route's own fallbacks
            // (implicit copy, aggregate brace, #493's ctor-template,
            // #544) run below in an order their comments pin, and
            // reordering them is a separate change.
            if (ok && ctor && args_holder) {
                ctor = prefer_forwarding_ctor_template(
                    cls, ctor, arg_types, &arg_asts, *args_holder, n,
                    /*allow_explicit=*/true);
            }
            // #2179 — and the same-class leg `select_init_ctor` runs
            // (`::new (p) C(a)` beside `template<class T> C(T&&)`).
            if (ok && ctor && args_holder && arg_irs.size() == 1 && arg_irs[0]
                && (args_holder->kind == NodeKind::ArgList
                    || args_holder->kind == NodeKind::InitList)) {
                ctor = prefer_same_class_ctor_template(
                    cls, ctor, *args_holder, arg_irs[0].get(), n,
                    /*allow_explicit=*/true);
            }
            // wave-d10 — and its #1944 leg: a better-matching constructor
            // TEMPLATE beats the crowned concrete one ([over.match.best]
            // /2.1 before /2.4) — `::new (p) C(ch)` beside `template<class
            // T> C(T)` and `C(int)`.
            if (ok && ctor && args_holder
                && (args_holder->kind == NodeKind::ArgList
                    || args_holder->kind == NodeKind::InitList)) {
                ctor = prefer_better_ctor_template_for_args(
                    cls, ctor, arg_types, arg_asts, arg_irs, *args_holder, n);
            }
            // #1106 (route 2) / #1102 — a DECLARED-ONLY ctor (defined in
            // another TU, or never) picked for `::new (p) T(args)`: the
            // mode-4 call would reach `start_new_ctor` with a body-less
            // callee, which yields the pointer to a zero-filled slot in
            // silence. The site says loudly what it cannot do, like the
            // var-decl (#1095) and global (#1106) routes; a body-less
            // `= default` (#1101) and a deleted ctor keep their paths.
            if (ok && callable_select::ctor_is_declared_only(ctor)) {
                return hard_placeholder(
                    n, callable_select::declared_only_ctor_reason(cls, ctor));
            }
            // #859 — [over.match.list]/1 also governs the placement
            // spelling `::new (p) T{a, b, …}`, and it outranks the
            // per-element `pick_constructor` result above, so the
            // probe goes ahead of every fallback below. Emitting a
            // real mode-4 construction with the IL object as the
            // bound argument is what makes this safe: the aggregate
            // route those fallbacks take copies a prvalue's VALUE
            // into `*p`, which for an IL-ctor temp would leave the
            // placement slot aliasing a buffer the temp's own dtor
            // frees at the end of the full expression (#853).
            if (ok && args_holder) {
                Class* il_cls = nullptr;
                if (Function* il_ctor = select_il_ctor(cls, *args_holder,
                                                       &arg_types, il_cls)) {
                    auto nn = make_node(IrKind::New, n);
                    nn->type = ptr_t;
                    nn->class_ref = cls;
                    // The placement pointer must still be evaluated
                    // exactly once and BEFORE the brace elements
                    // ([expr.new]/(4.3)), so its `Materialize` runs
                    // as the block's first statement and the `New`
                    // reads the temp back (#439's `place_again`).
                    nn->children.push_back(place_again());
                    if (auto eb = build_il_new_block(n, nn, *args_holder,
                                                     il_ctor, il_cls,
                                                     /*mode=*/4)) {
                        auto pre = make_node(IrKind::ExprStmt, place_n);
                        pre->children.push_back(std::move(place_ir));
                        eb->children.insert(eb->children.begin(),
                                            std::move(pre));
                        return eb;
                    }
                    // Declined to build — `nn` is dropped whole and
                    // `place_ir` was never moved from (the `New` took
                    // a `place_again()` read, not the `Materialize`),
                    // so every fallback below still sees the original.
                }
            }
            // #2097 — guaranteed elision ([dcl.init]/17.6.1): a
            // same-class prvalue initializer `::new (p) T(T(args))` IS
            // the object at `p` — its constructor runs with `this` = the
            // storage and no copy / move constructor runs at all (a
            // deleted one included). So it is `::new (p) T(args)`: the
            // mode-4 construction below, with the prvalue's own
            // constructor and arguments, in the storage's own cells
            // (`KNewPlace`). Building it in a temp and copying it in left
            // a pointer its constructor published (`gp = &k`) naming the
            // dead temp, and ran a user move constructor the standard
            // forbids. The temp is never built, so its registration goes
            // (every frame, as the funnel's elision does). A brace list
            // keeps its own [dcl.init.list] routes.
            if (ok && arg_irs.size() == 1 && args_holder
                && args_holder->kind != NodeKind::InitList) {
                IrNode* pv = arg_irs[0].get();
                while (pv && pv->kind == IrKind::LValueToRValue
                       && pv->children.size() == 1 && pv->children[0])
                    pv = pv->children[0].get();
                if (pv && pv->kind == IrKind::Construct && pv->callee
                    && pv->class_ref == cls && pv->var_ref
                    && pv->var_ref->is_temp && !pv->var_ref->is_static
                    && !pv->var_ref->is_thread_local) {
                    for (auto& frame : block_locals_) {
                        frame.erase(std::remove(frame.begin(), frame.end(),
                                                pv->var_ref),
                                    frame.end());
                    }
                    auto out = make_node(IrKind::New, n);
                    out->type = ptr_t;
                    out->class_ref = cls;
                    out->callee = pv->callee;
                    out->int_value = 4;  // placement-class marker
                    out->children.push_back(std::move(place_ir));
                    for (auto& a : pv->children)
                        out->children.push_back(std::move(a));
                    return out;
                }
            }
            // CB-136 / CB-137 implicit-default + implicit-copy
            // fallback: `struct X { int v; };` has no user-declared
            // ctors, so `pick_constructor` returns null for both
            // `::new (p) X()` (0-arg default) and `::new (p) X(other)`
            // (single-arg copy). Same for class-template instances
            // like `Wrap<int>` whose synthesised ctors aren't
            // materialised as Function decls. Handle these:
            // - 0-arg → emit `New(int_value=4, callee=nullptr,
            //   children=[place])` so eval_new just reinits the
            //   slot to a default struct Value, no ctor call.
            // - 1-arg of the same struct type → emit
            //   `ExprBlock(Assign(*place, arg), place_ptr)`; the
            //   Assign replaces the slot payload wholesale with the
            //   arg's struct ValueList (implicit copy semantics).
            if (ok && !ctor && empty_init) {
                ctor = default_ctor_or_template(cls, n);   // #2118
            }
            if (ok && !ctor && empty_init) {
                auto out = make_node(IrKind::New, n);
                out->type = ptr_t;
                out->class_ref = cls;
                out->callee = nullptr;
                out->int_value = 4;  // placement-class marker
                // #2300 T7c — `new (p) X()` / `new (p) X{}` VALUE-
                // initialises ([dcl.init]/9: no user-provided default
                // constructor, so zero first); the paren-less `new (p) X`
                // default-initialises (indeterminate members). The
                // executor's byte form reads the difference.
                out->bool_value = args_holder != nullptr;
                out->children.push_back(std::move(place_ir));
                return out;
            }
            // A picked `= default` copy/move ctor that has NO body is
            // the memberwise synthesis declining to write one because
            // no subobject needs a ctor call (`build_body` returns
            // null for a trivially-copyable class — `string_view`,
            // `chrono::duration`, any `{ptr, len}` struct). Every
            // declared-object route already reads that as "bitwise
            // copy"; a mode-4/3 `New` with that callee instead ran
            // `start_new_ctor` on an empty body and yielded a slot
            // nothing was copied into — `vector<string_view>::
            // push_back` (its `construct(p, static_cast<T&&>(tmp))`)
            // stored empty views (#1101). Same-class single argument
            // + such a ctor takes the implicit-copy route below.
            const bool ctor_is_bitwise_default =
                ctor && callable_select::is_explicitly_defaulted(ctor)
                && !callable_select::ctor_has_runtime_body(ctor);
            // #2300 T7d-2a — a same-class PRVALUE initializer `::new (p)
            // T(make())` is the object at `p` ([dcl.init]/17.6.1): NO copy
            // or move constructor runs — an implicit one this lowering
            // synthesized (every dynamic class has them) as little as a
            // user-written one. The implicit-copy route's funnel elides
            // the prvalue into the storage (the executor lends the
            // storage to its producer).
            const bool elide_prvalue = ctor && same_class_prvalue(arg_irs, cls);
            if (ok && (!ctor || ctor_is_bitwise_default || elide_prvalue)
                && arg_irs.size() == 1) {
                TypePtr arg_t = arg_types[0];
                if (arg_t && arg_t->kind == TypeKind::Reference) {
                    arg_t = arg_t->pointee;
                }
                // #2930 — or a class DERIVED from it (`new D(e)`, `E : D`):
                // D's implicit or defaulted copy / move binds e's D
                // subobject; the funnel slices.
                if (arg_t && arg_t->kind == TypeKind::Struct
                    && arg_t->class_def
                    && (arg_t->class_def == cls
                        || ((!ctor || ctor_is_bitwise_default)
                            && callable_select::class_is_base_of(cls, arg_t->class_def)))) {
                    // #602: peel a Reference-typed RVALUE arg
                    // through Deref before the copy — see the
                    // heap-new implicit-copy twin below.
                    if (arg_irs[0]->type
                        && arg_irs[0]->type->kind
                                == TypeKind::Reference
                        && !is_lvalue_kind(arg_irs[0]->kind)) {
                        auto dr = make_node(IrKind::UnaryOp, n);
                        dr->un_op = UnOp::Deref;
                        dr->type = arg_irs[0]->type->pointee;
                        dr->children.push_back(
                            std::move(arg_irs[0]));
                        arg_irs[0] = std::move(dr);
                    }
                    // #1050 B6 / #1147 — ON the funnel since the
                    // closure blocker fell. The site's reason to exist
                    // is a class for which this lowering synthesized no
                    // CALLABLE copy/move constructor; `own_new_init`
                    // answers that the same way every other value slot
                    // does — a class whose copy CANNOT run gets the
                    // loud Placeholder clang also rejects (`new W(w)`
                    // with `W`'s copy implicitly deleted used to store
                    // a bitwise image of the live object), and a class
                    // with a callable copy/move gets a real
                    // constructor. A dtor-only / trivially copyable
                    // class still DECLINES to the bitwise store that IS
                    // its implicit copy: `NewInit`'s
                    // `materialize_bitwise = false` row says a `New`
                    // init copies the bits itself, so the IR for those
                    // is byte-identical. What unblocked the move is
                    // #1147 — the closure special members
                    // [expr.prim.lambda.closure]/13 grants are settled
                    // at the one synthesis, for the INSTANTIATED
                    // closure (`__lambda_0_0`) as much as the primary.
                    auto init_rv = own_new_init(
                        std::move(arg_irs[0]), pointee,
                        !arg_asts.empty() && arg_asts[0] ? source_of_argument(*arg_asts[0], *args_holder) : n);
                    return placement_store(std::move(init_rv));
                }
            }
            // #118 — aggregate brace-init: `::new (p) T{1, 2}` where
            // `T` has no matching ctor. Build the aggregate prvalue
            // with the shared class-init builder and assign it into
            // the slot, same shape as the implicit-copy branch above.
            if (ok && !ctor && args_holder
                && args_holder->kind == NodeKind::InitList) {
                // `allow_il_ctor=false` (#853): the value is COPIED
                // into `*p` below, so an initializer_list-ctor temp
                // would leave the placement slot aliasing storage the
                // temp's dtor frees at the end of the full expression.
                // #1050 B6 — same funnel as the implicit-copy twin
                // above; `build_class_init_prvalue` hands back a
                // prvalue, which the funnel elides rather than copies.
                if (auto init_rv = own_new_init(
                        build_class_init_prvalue(n, *args_holder, pointee,
                                                 /*allow_il_ctor=*/false),
                        pointee, n)) {
                    return placement_store(std::move(init_rv));
                }
            }
            // An ellipsis ranks below a template and every conversion ([over.ics.rank]/2.1): they are asked.
            if (callable_select::ctor_ellipsis_takes_one_of(ctor, arg_types.size())) ctor = nullptr;
            // #493 — constructor-TEMPLATE fallback. `pick_constructor`
            // only ranks ctors already materialised as Functions, so a
            // class whose only viable ctor is a member template
            // (`template<class... A> T(A...)` — std::thread, and every
            // user type reached through `emplace_back`) matched nothing
            // and the whole placement-new lowered to a Placeholder.
            // The non-placement `new T(args)` path (line ~548) and the
            // var-decl path already fall back to on-demand ctor-template
            // instantiation; do the same here. Runs AFTER the
            // implicit-copy / aggregate-brace fallbacks so their
            // established shapes keep priority.
            if (ok && !ctor && !empty_init && args_holder && cls->ast_back
                && (args_holder->kind == NodeKind::ArgList
                     || args_holder->kind == NodeKind::InitList)) {
                ctor = try_instantiate_ctor_template(cls, *args_holder, n);
            }
            // #544 / #983 — last resort, the same one
            // `build_class_ctor_call_block` and the ctor-`Construct`
            // site run: a ctor whose class-typed parameter the
            // argument only reaches through that class's own
            // converting ctor (`::new (p) Phase(std::move(v),
            // "name")` — `string_view` param, `const char[N]`
            // argument). Runs after every direct / deduced pick so
            // those always win; the arg loop below performs the
            // conversion.
            bool needs_conversion = false;
            if (ok && !ctor && !empty_init && !arg_irs.empty()) {
                ctor = pick_constructor_via_conversion(cls, arg_types,
                                                       &arg_asts);
                needs_conversion = ctor != nullptr;
            }
            // #3124 r2 — a deduced ctor-template instance's
            // non-deduced class parameter (`select_init_ctor`'s tail);
            // r3 — ranked against the non-template the conversion pick
            // above crowns, which never ran because it had one.
            if (!needs_conversion
                && ctor_args_need_udc(ctor, arg_types, &arg_asts)) {
                needs_conversion = true;
                Function* concrete = pick_constructor_via_conversion(
                    cls, arg_types, &arg_asts);
                if (concrete && concrete != ctor
                    && !concrete->is_template_instance) {
                    ctor = rank_udc_template_against_concrete(
                        ctor, concrete, arg_types, nullptr);
                }
            }
            // #1488's direct-init leg, which `T(e)` / `T t(e)` already
            // take: when no constructor accepts the one operand, the
            // operand's own conversion function makes the object
            // ([dcl.init]/17.6.2 through the copy/move constructor's
            // reference parameter) — `::new (p) D(x)` with `X::operator
            // D()`, as variant's converting constructor builds
            // `variant<B, D>(X{})`. The converted prvalue IS the object
            // at `p` (the funnel elides it, as the implicit-copy route
            // above does for a same-class prvalue).
            // So it does where it is better than the constructor.
            if (ok && ctor && conversion_makes_the_object(cls, arg_types, arg_asts)) ctor = nullptr;
            if (ok && !ctor && arg_irs.size() == 1 && args_holder
                && direct_init_reaches_conversion_fn(cls, *args_holder)
                && convert_via_source_conversion_fn(
                       arg_irs[0], pointee, n, ConvInit::Direct,
                       arg_asts.size() == 1 ? arg_asts[0] : nullptr)) {
                auto init_rv = own_new_init(
                    std::move(arg_irs[0]), pointee,
                    !arg_asts.empty() && arg_asts[0] ? source_of_argument(*arg_asts[0], *args_holder) : n);
                return placement_store(std::move(init_rv));
            }
            // #3230 — the PARENTHESISED form of an aggregate, C++20
            // [dcl.init.general]/16.6.2.2 (P0960), as the heap twin's
            // `paren_aggregate` (#1831): `::new (p) Agg(40, 2)` with no
            // constructor chosen means what `::new (p) Agg{40, 2}` means
            // — the shape of `std::construct_at` and every `emplace`.
            // Runs after every constructor pick and the conversion-
            // function leg, and only for the class's own aggregate
            // verdict: a class with constructors none of which fit is
            // a miss, not an aggregate.
            if (ok && !ctor && !empty_init && args_holder
                && args_holder->kind != NodeKind::InitList
                && !arg_irs.empty() && cls->is_aggregate()) {
                if (auto init_rv = own_new_init(
                        build_class_init_prvalue(n, *args_holder, pointee,
                                                 /*allow_il_ctor=*/false),
                        pointee, n)) {
                    return placement_store(std::move(init_rv));
                }
            }
            if (ok && ctor) {
                // #2940 — the selected constructor's access.
                report_inaccessible_ctor_pick(n, *ctor, cls);
                report_ambiguous_inherited_ctor_pick(n, *ctor, arg_irs.size());
                if (callable_select::is_deleted_function(ctor)) {   // #1337 landing (see the heap twin)
                    report_deleted_ctor_pick(n, *ctor);
                    if (!lowering_error_defers()) {
                        return placeholder(n, std::string("placement-new constructor of ")
                                                  + std::string(cls->name)
                                                  + ": call to a deleted constructor");
                    }
                }
                // #3149 — a braced argument is built against the picked
                // parameter, as in the heap twin below: `::new (p)
                // A({6})` over `A(initializer_list<int>)` passes a list
                // of one 6, never the bare element.
                build_deferred_brace_args(arg_irs, arg_asts, *ctor);
                for (const auto& a : arg_irs)
                    if (!a) return placeholder(n, "placement-new: braced argument of " + std::string(cls->name)
                                                      + " not built for its parameter");
                auto out = make_node(IrKind::New, n);
                out->type = ptr_t;
                out->class_ref = cls;
                out->callee = ctor;
                out->int_value = 4;  // placement-class marker
                out->bool_value = empty_init && args_holder && !user_provides(*ctor, *cls);
                out->children.push_back(std::move(place_ir));
                for (std::size_t i = 0; i < arg_irs.size(); ++i) {
                    TypePtr pt = nullptr;
                    const std::size_t pidx = i + 1;  // skip `this`
                    if (pidx < ctor->params.size()) {
                        const Variable* p = ctor->params[pidx].get();
                        if (p) pt = p->type;
                    }
                    if (!pt || pt->kind != TypeKind::Reference) {
                        // #127 — same lvalue exemption the implicit-
                        // copy fallback above already carries (#602):
                        // only a Reference-typed *rvalue* needs
                        // peeling. See `reference_rvalue_needs_deref`.
                        // KEPT as a preamble: `pass_arg` peels only the
                        // `AddrOf` forwarding shape, not a call that
                        // returned `T&`.
                        if (arg_irs[i]->type
                            && arg_irs[i]->type->kind
                                    == TypeKind::Reference
                            && reference_rvalue_needs_deref(
                                   *arg_irs[i])) {
                            auto deref = make_node(IrKind::UnaryOp, n);
                            deref->un_op = UnOp::Deref;
                            deref->type = arg_irs[i]->type->pointee;
                            deref->children.push_back(
                                std::move(arg_irs[i]));
                            arg_irs[i] = std::move(deref);
                        }
                    }
                    // D3 (lower_byval.cpp) — one funnel: the
                    // `bind_ref` / `to_rvalue` fork is gone and a
                    // by-value class ctor parameter gets its D2
                    // caller-owned temp passed by address.
                    const Node& asrc =
                        i < arg_asts.size() && arg_asts[i]
                            ? *arg_asts[i] : n;
                    // #544 / #983 — run the parameter class's
                    // converting ctor into a temp when that is how
                    // this candidate was crowned; the converted
                    // prvalue still goes through the funnel.
                    // #1920 — a CLASS argument too (the scorer crowns
                    // a ctor through the parameter class's converting
                    // ctor for one).
                    if (needs_conversion) {
                        convert_arg_for_udc_ctor(arg_irs[i], pt, asrc, &asrc, ctor, pidx);
                    }
                    out->children.push_back(
                        pass_arg(std::move(arg_irs[i]), pt, asrc, InitCategory::AsWritten, ctor, pidx));
                }
                // #859 residual — the ctor's TRAILING defaulted
                // params were never materialised here, so
                // `::new (p) std::string("abc")` left
                // `basic_string(const CharT*, const Allocator& =
                // Allocator())`'s second slot unbound ("use of
                // uninitialised reference" on the first read).
                // Same fill the IL-ctor builders run.
                append_ctor_default_args(*out, *ctor, arg_irs.size());
                return out;
            }
            return placeholder(n, "placement-new: no matching ctor");
        }
        // Scalar / pointer pointee: lower init as rvalue, emit
        // Assign(Deref(place), init). The result is the placement
        // pointer with the value-stamped type. If no init, just
        // return the cast pointer — leaves the storage
        // indeterminate, matching `::new (p) int` semantics.
        if (place_init) {
            // CB-136: zero-arg `int()` / `int{}` lowers as an
            // empty ParenGroup / Block / ArgList. The C++ value-
            // init rule zero-inits the slot for scalars and
            // pointers, so synthesise an `Assign(*place, 0)` and
            // return the placement pointer. Builds the same
            // shape as the non-empty scalar branch below — just
            // with a synthesised zero rvalue instead of a
            // lowered init expression.
            const bool empty_init =
                (place_init->kind == NodeKind::ParenGroup)
                || (place_init->kind == NodeKind::Block
                     && place_init->children.empty())
                || (place_init->kind == NodeKind::InitList
                     && place_init->children.empty())
                || (place_init->kind == NodeKind::ArgList
                     && place_init->children.empty())
                || (place_init->kind == NodeKind::ParenExpr
                     && place_init->children.empty());
            if (empty_init) {
                IrNodePtr zero = zero_init_const(pointee, n);
                if (!zero) return place_ir;
                auto deref = make_node(IrKind::UnaryOp, n);
                deref->un_op = UnOp::Deref;
                deref->type = pointee;
                deref->children.push_back(std::move(place_ir));
                auto assign = make_node(IrKind::Assign, n);
                assign->type = pointee;
                assign->children.push_back(std::move(deref));
                assign->children.push_back(std::move(zero));
                // #2300 T7a — a placement CONSTRUCTION of a scalar: the
                // executor's placement store, which reuses the storage
                // (ending a class object that lived there).
                assign->trivial_bitwise = 3;
                IrNodePtr place_ret = place_again();
                auto wrap = make_node(IrKind::ExprStmt, n);
                wrap->children.push_back(std::move(assign));
                auto eb = make_node(IrKind::ExprBlock, n);
                eb->type = ptr_t;
                eb->children.push_back(std::move(wrap));
                eb->children.push_back(std::move(place_ret));
                return eb;
            }
            const Node* init_expr = place_init;
            if (place_init->kind == NodeKind::ParenExpr
                && !place_init->children.empty()
                && place_init->children[0]) {
                init_expr = place_init->children[0].get();
            } else if ((place_init->kind == NodeKind::ArgList
                         || place_init->kind == NodeKind::InitList)
                       && !place_init->children.empty()
                       && place_init->children[0]) {
                // #118 — `::new (p) int{9}`: the brace form reaches
                // here as a single-element InitList.
                init_expr = place_init->children[0].get();
            }
            // `::new (p) int(c)` direct-initialises the scalar as `new
            // int(c)` does below (#1914 / #2160, [expr.new]/22 →
            // [dcl.init]/16): a CLASS initialiser runs its conversion
            // function — the raw object used to be stored into the
            // slot (variant's converting constructor, which builds its
            // alternative this way, held a `C` in its `int` slot).
            IrNodePtr init_lv = lower_expr(*init_expr);
            if (is_scalar_kind(pointee)) {
                init_lv = apply_user_conversion(std::move(init_lv), pointee,
                                                *init_expr, ConvInit::Direct, nullptr, element);
            }
            IrNodePtr init_ir = to_rvalue(std::move(init_lv));
            if (!init_ir) return placeholder(n, "placement-new: init didn't lower");
            // `*place = init`
            auto deref = make_node(IrKind::UnaryOp, n);
            deref->un_op = UnOp::Deref;
            deref->type = pointee;
            deref->children.push_back(std::move(place_ir));
            auto assign = make_node(IrKind::Assign, n);
            assign->type = pointee;
            assign->children.push_back(std::move(deref));
            assign->children.push_back(std::move(init_ir));
            // #2300 T7a — a placement construction (see above).
            assign->trivial_bitwise = 3;
            // The value of the placement-new expression is the
            // pointer to the constructed object. The assign's
            // value is the assigned scalar, not the pointer; wrap
            // in a sequence: do the assign, then yield a second
            // read of the placement pointer (from the temp, so the
            // user's expression still runs only once — #439).
            IrNodePtr place_ret = place_again();
            // Sequence the side-effect (the assign) and yield
            // the pointer as the expression value. `ExprBlock`'s
            // contract is `(stmts..., final_expr)` returning the
            // final_expr — perfect for "do A, then yield B."
            auto wrap_assign = make_node(IrKind::ExprStmt, n);
            wrap_assign->children.push_back(std::move(assign));
            auto eb = make_node(IrKind::ExprBlock, n);
            eb->type = ptr_t;
            eb->children.push_back(std::move(wrap_assign));
            eb->children.push_back(std::move(place_ret));
            return eb;
        }
        return place_ir;
    }
    const std::size_t type_index = placement ? 1 : 0;
    const Node& type_n = *n.children[type_index];
    // Array form `new T[N]` — type_n is `ArrayType(T, N)`. The
    // result type is `Pointer(T)` (decayed), and N rides along as
    // a child expression so the count can in principle be
    // computed at runtime. V1 only sees literal counts because
    // `lower_type` already required that for the type form.
    if (type_n.kind == NodeKind::ArrayType) {
        // `new T[]{a, b}` where the front end did not write the bound (`complete_array_bounds`).
        TypePtr counted = nullptr;
        if (type_n.children.size() < 2) {
            const Node* const in = ast_helpers::child_at(n, type_index + 1);
            if (type_n.children.size() == 1 && in && (in->kind == NodeKind::InitList || in->kind == NodeKind::Block)) {
                ::Node list;
                list.kind = NodeKind::InitList;
                for (const auto& c : in->children)
                    if (c && c->kind != NodeKind::TokenPunct) list.children.push_back(deep_copy(*c));
                counted = deduced_array_type(type_n, &list);
            }
            if (!counted) return placeholder(n, "array new missing element type or count");
        }
        TypePtr elem = lower_type(*type_n.children[0]);
        if (!elem) return placeholder(n, "array new: elem didn't lower");
        // #1150 — `new T[n]` converts `n` to `size_t` ([expr.new]/8),
        // which a CLASS count reaches only through its conversion
        // function. The B8 park is lifted: converted first, `decay`
        // second, so only a count class with no integral conversion is
        // refused.
        auto count = counted ? make_node(IrKind::IntConst, n) :
            decay(contextual_convert(lower_expr(*type_n.children[1]),
                                     BuiltinOperand::Integral,
                                     "array-new count",
                                     *type_n.children[1]),
                  "array-new count", *type_n.children[1]);
        if (!count) return placeholder(n, "array new: count didn't lower");
        if (counted) {
            count->int_value = counted->array.size;
            count->type = size_t_ir_type();
        }
        auto out = make_node(IrKind::New, n);
        out->type = module_->types.pointer_to(elem);
        if (elem->kind == TypeKind::Struct && elem->class_def) {
            out->class_ref = elem->class_def;
            // #426 — array-of-class: stash the default ctor so the
            // interpreter runs it once per element after allocating
            // the block (KNewArrayCtor). Null when the class has no
            // user default ctor — plain default-init then.
            out->callee = default_ctor_or_template(elem->class_def, n);
        } else if (elem->kind == TypeKind::Array) {
            // `new T[n][2]`: the elements are arrays, whose elements are
            // default-initialised in turn ([dcl.init.general]/7.2).
            TypePtr inner = elem;
            while (inner && inner->kind == TypeKind::Array) inner = inner->array.elem;
            if (inner && inner->kind == TypeKind::Struct && inner->class_def)
                out->callee = default_ctor_or_template(inner->class_def, n);
        }
        const IrNode* count_ir = count.get();
        // #2300 T7d-2b review r1 B2 — every element a new-initializer
        // does not cover is default-initialised (no initializer) or
        // value-initialised / copy-initialised from `{}` ([expr.new]/24,
        // [dcl.init.aggr]/5); for a class without a usable default
        // constructor that is ill-formed ([dcl.init]/7, [class.default.ctor]
        // /2). One-sided: only a provable lack (`class_lacks_default_ctor`),
        // never a placement form, and a braced list that covers a constant
        // count in full is fine. Reported only if the body is used.
        if (!placement && elem->kind == TypeKind::Struct && elem->class_def
            && callable_select::class_lacks_default_ctor(elem->class_def)
            && !(current_fn_ && current_fn_->ast_back
                 && tree_has_dependent_name_ref(*current_fn_->ast_back))) {
            const Node* in = (n.children.size() > type_index + 1)
                                 ? n.children[type_index + 1].get() : nullptr;
            std::size_t listed = 0;
            if (in && (in->kind == NodeKind::InitList || in->kind == NodeKind::Block))
                for (const auto& c : in->children)
                    if (c && c->kind != NodeKind::TokenPunct) ++listed;
            const bool covered = count_ir && count_ir->kind == IrKind::IntConst
                                 && count_ir->int_value >= 0
                                 && listed >= static_cast<std::size_t>(count_ir->int_value);
            // From `{}` an `initializer_list` constructor builds it.
            Class* list_cls = nullptr;
            const bool braced = in && (in->kind == NodeKind::InitList || in->kind == NodeKind::Block);
            if (!covered && !(braced && pick_il_constructor(elem->class_def, list_cls))) {
                Module::UntypedSite s;
                const DiagnosticLocation loc = diag_loc(n);
                s.line = loc.line;
                s.column = loc.column;
                s.tu_index = loc.tu_index;
                s.fn = current_fn_;
                const std::string nm(elem->class_def->name);
                s.text = "an array new-expression of '" + nm + "' "
                         + (in ? "value-initializes" : "default-initializes")
                         + " elements its initializer does not cover, but '" + nm
                         + "' has no default constructor ([expr.new]/24, "
                           "[class.default.ctor])";
                module_->deferred_error_sites.push_back(std::move(s));
            }
        }
        out->children.push_back(std::move(count));
        if (placement) {
            const Node& place = *n.children[0];
            auto address = decay(contextual_convert(placed_arg_ ? std::move(placed_arg_) : lower_expr(place),
                BuiltinOperand::Pointer, "placement-new address", place),
                "placement-new address", place);
            if (!address) return placeholder(n, "placement-new: place didn't lower");
            out->int_value = 6;
            out->children.push_back(std::move(address));
        }
        // #687 — a braced initializer on array-new: `new int[3]{7,8,9}`
        // / `new S[2]{{4},{5}}`. There is no interpreter mode for
        // "allocate AND fill", so build the fill explicitly: park the
        // block pointer in a temp, store each initializer through
        // `tmp[i]`, and yield the temp. Elements past the end of the
        // list keep what the allocation gave them — value-initialised:
        // zero for a scalar (the executor reads `bool_value`, stamped
        // below), the default ctor above for a class.
        const Node* init_n = (n.children.size() > type_index + 1)
                                 ? n.children[type_index + 1].get()
                                 : nullptr;
        // #2300 T7a — a new-initializer is present (`()` or a braced
        // list): every element it does not cover is VALUE-initialised
        // ([expr.new]/24, [dcl.init.aggr]/5); without one the elements are
        // default-initialised, i.e. indeterminate for a scalar. The
        // executor's byte heap reads the flag (`IrNode::bool_value` on a
        // New: "value-initialise").
        if (init_n || callable_select::stores_nullptr_t(elem, type_n.children[0].get()))
            out->bool_value = true;
        if (!init_n || (init_n->kind != NodeKind::InitList
                         && init_n->kind != NodeKind::Block)) {
            add_new_array_element_ctor(*out, n);
            return out;
        }
        // #2383 — a brace-elided list reads as the braced one it means
        // (`new S[2]{1, 2, 3, 4}`); a count not known here bounds nothing.
        normalize_brace_elision(
            *init_n, module_->types.array_of(
                         elem, count_ir && count_ir->kind == IrKind::IntConst
                                       && count_ir->int_value > 0
                                   ? static_cast<std::uint32_t>(count_ir->int_value)
                                   : 0u));
        std::vector<const Node*> elems;
        for (const auto& c : init_n->children) {
            // The brace list may still be a raw `Block` carrying the
            // separating commas as TokenPunct siblings.
            if (c && c->kind != NodeKind::TokenPunct) elems.push_back(c.get());
        }
        // #3103 — the nested-array fill below walks the clauses itself
        // (a brace-elided `{1, 2, 3}` spans several elements).
        const std::vector<const Node*> all_clauses = elems;
        // Never write past a statically-known bound (`new int[1]{1,2}`
        // is ill-formed; we just drop the excess rather than trap).
        if (count_ir && count_ir->kind == IrKind::IntConst
            && count_ir->int_value >= 0
            && elems.size() > static_cast<std::size_t>(count_ir->int_value)) {
            elems.resize(static_cast<std::size_t>(count_ir->int_value));
        }
        if (elems.empty()) {
            add_new_array_element_ctor(*out, n, /*braced=*/true);
            return out;
        }
        // #1047 — the elements below are COPY-INITIALISED from the
        // brace list ([expr.new]/24), so the per-element default ctor
        // the `New` carries for #426 must not also run on them: it
        // constructed an object nothing ever destroyed (the store
        // below overwrites it), which for an owning class leaks the
        // default ctor's resource on every covered element. Only the
        // TAIL (`new T[3]{x}`) is value-initialised.
        out->new_array_init_count =
            static_cast<std::uint32_t>(elems.size());
        if (count_ir && count_ir->kind == IrKind::IntConst && count_ir->int_value >= 0
            && elems.size() == static_cast<std::size_t>(count_ir->int_value)) {
            // No tail: the default arguments are not used.
            if (out->callee && out->callee->params.size() > 1) out->callee = nullptr;
        } else {
            add_new_array_element_ctor(*out, n, /*braced=*/true);
        }
        TypePtr ptr_t = out->type;
        IrNodePtr mat = make_materialize(std::move(out), ptr_t, n);
        Variable* tmp = (mat && mat->kind == IrKind::Materialize)
                            ? mat->var_ref : nullptr;
        // No enclosing function to hold the temp — leave the bare
        // allocation rather than lowering the initializer twice.
        if (!tmp) return mat;
        auto tmp_ref = [&]() {
            auto vr = make_node(IrKind::VarRef, n);
            vr->var_ref = tmp;
            vr->type = ptr_t;
            return to_rvalue(std::move(vr));
        };
        auto eb = make_node(IrKind::ExprBlock, n);
        eb->type = ptr_t;
        eb->new_array_init_block = true;   // #2300 T7c-2c review r3 (S1)
        eb->var_ref = tmp;
        auto mat_stmt = make_node(IrKind::ExprStmt, n);
        mat_stmt->children.push_back(std::move(mat));
        eb->children.push_back(std::move(mat_stmt));
        // #3103 — an element that is itself an array of scalars
        // (`new int[n][2]{{40, 0}, {2, 0}}`) is initialised from its own
        // brace list, element by element ([dcl.init.aggr]/4):
        // `lower_expr` has no target type for a list and answered
        // `Placeholder "multi-element brace-init"`. Each leaf is stored
        // through `tmp[e][j]…`; the leaves the lists do not cover keep
        // the value-initialisation the `New` already gives them. Class
        // leaves keep the path below.
        TypePtr leaf = elem;
        while (leaf && leaf->kind == TypeKind::Array) leaf = leaf->array.elem;
        const bool nested_scalar_array = elem->kind == TypeKind::Array
            && leaf && leaf->kind != TypeKind::Struct;
        auto element_lvalue = [&](const std::vector<std::size_t>& path,
                                  const Node& at) {
            IrNodePtr cur = tmp_ref();
            TypePtr t = elem;
            for (std::size_t d = 0; d < path.size(); ++d) {
                auto sub = make_node(IrKind::Subscript, at);
                sub->type = t;
                sub->children.push_back(std::move(cur));
                auto idx = make_node(IrKind::IntConst, at);
                idx->int_value = static_cast<std::int64_t>(path[d]);
                idx->type = module_->types.int_t(::target::IntKind::Int);
                sub->children.push_back(std::move(idx));
                cur = std::move(sub);
                if (d + 1 < path.size()) t = t->array.elem;
            }
            return cur;
        };
        auto is_list = [](const Node* c) {
            return c && (c->kind == NodeKind::InitList
                         || c->kind == NodeKind::Block);
        };
        auto clauses_of = [](const Node& l) {
            std::vector<const Node*> v;
            for (const auto& c : l.children) {
                if (c && c->kind != NodeKind::TokenPunct) v.push_back(c.get());
            }
            return v;
        };
        // [dcl.init.string] — a character-array element initialised by
        // a string literal, bare or as the only clause of its braces
        // (`new char[2][4]{"abc", {"de"}}`): the literal's code units
        // and the zero fill, through the shared #1205 emitter. Stored
        // as a leaf instead, the literal's POINTER landed in a `char`.
        auto string_clause = [&](const Node* c, TypePtr arr) -> const Node* {
            if (!c) return nullptr;
            if (c->kind == NodeKind::Block) {
                const std::vector<const Node*> one = clauses_of(*c);
                if (one.size() != 1) return nullptr;
                c = one[0];
            }
            return string_lit_for_array_init(*c, arr);
        };
        auto emit_string = [&](const std::vector<std::size_t>& path,
                               TypePtr arr, const Node& lit,
                               const Node& at) {
            IrNodePtr lv = element_lvalue(path, at);
            emit_string_lit_array_init(*eb, lit, *lv, arr, at);
        };
        // A string literal that reaches a scalar leaf is no element
        // value we can store ([dcl.init.string] only initialises a
        // whole array): stay loud rather than store its pointer.
        auto is_string_clause = [&](const Node* c) {
            if (c && (c->kind == NodeKind::InitList
                      || c->kind == NodeKind::Block)) {
                const std::vector<const Node*> one = clauses_of(*c);
                c = one.size() == 1 ? one[0] : nullptr;
            }
            return c && c->kind == NodeKind::StringLit;
        };
        // Fill the array of type `t` at `path` from `items[pos…]`: a
        // braced clause initialises one element array; a bare one is
        // the first of a brace-elided run that fills it leaf by leaf
        // ([dcl.init.aggr]/16).
        auto fill_array = [&](auto& self, std::vector<std::size_t>& path,
                              TypePtr t, const std::vector<const Node*>& items,
                              std::size_t& pos) -> bool {
            for (std::size_t j = 0;
                 j < t->array.size && pos < items.size(); ++j) {
                const Node* c = items[pos];
                TypePtr et = t->array.elem;
                path.push_back(j);
                if (et->kind == TypeKind::Array) {
                    if (const Node* lit = string_clause(c, et)) {
                        emit_string(path, et, *lit, *c);
                        ++pos;
                    } else if (is_list(c)) {
                        const std::vector<const Node*> sub = clauses_of(*c);
                        std::size_t sp = 0;
                        if (!self(self, path, et, sub, sp)) return false;
                        ++pos;
                    } else if (!self(self, path, et, items, pos)) {
                        return false;
                    }
                } else {
                    if (et->kind != TypeKind::Pointer && is_string_clause(c)) {
                        return false;
                    }
                    IrNodePtr v = own_converted_aggregate_element(
                        lower_expr(*c), et, *c, element);
                    if (!v) return false;
                    auto asg = make_node(IrKind::Assign, *c);
                    asg->type = et;
                    asg->children.push_back(element_lvalue(path, *c));
                    asg->children.push_back(std::move(v));
                    auto st = make_node(IrKind::ExprStmt, *c);
                    st->children.push_back(std::move(asg));
                    eb->children.push_back(std::move(st));
                    ++pos;
                }
                path.pop_back();
            }
            return true;
        };
        if (nested_scalar_array) {
            const bool bounded = count_ir && count_ir->kind == IrKind::IntConst
                                 && count_ir->int_value >= 0;
            const std::size_t bound = bounded
                ? static_cast<std::size_t>(count_ir->int_value)
                : all_clauses.size();
            std::size_t pos = 0;
            for (std::size_t e = 0; e < bound && pos < all_clauses.size(); ++e) {
                std::vector<std::size_t> path{e};
                const Node* c = all_clauses[pos];
                bool ok = true;
                if (const Node* lit = string_clause(c, elem)) {
                    emit_string(path, elem, *lit, *c);
                    ++pos;
                } else if (is_list(c)) {
                    const std::vector<const Node*> sub = clauses_of(*c);
                    std::size_t sp = 0;
                    ok = fill_array(fill_array, path, elem, sub, sp);
                    ++pos;
                } else {
                    ok = fill_array(fill_array, path, elem, all_clauses, pos);
                }
                if (!ok) {
                    return placeholder(n, "array new: initializer didn't lower");
                }
            }
        }
        // `new char[4]{"abc"}`: the literal is the array ([dcl.init.string]).
        const bool of_text = elem->kind == TypeKind::Int && elems.size() == 1 && elems[0]->kind == NodeKind::StringLit;
        if (of_text) {
            const TypePtr whole = count_ir->kind == IrKind::IntConst && count_ir->int_value > 0
                ? module_->types.array_of(elem, static_cast<std::uint32_t>(count_ir->int_value)) : nullptr;
            const Node* const lit = whole ? string_lit_for_array_init(*elems[0], whole) : nullptr;
            if (!lit) return placeholder(n, "array new: a string literal for a number of elements that is not known");
            emit_string_lit_array_init(*eb, *lit, *tmp_ref(), whole, *elems[0]);
        }
        for (std::size_t e = 0; !nested_scalar_array && !of_text && e < elems.size(); ++e) {
            IrNodePtr val;
            if (elem->kind == TypeKind::Struct && elem->class_def
                && (elems[e]->kind == NodeKind::InitList
                     || elems[e]->kind == NodeKind::Block)) {
                val = build_class_init_prvalue(*elems[e], *elems[e], elem);
            } else {
                val = lower_expr(*elems[e]);
            }
            // #1047 — this used to be a bare `to_rvalue`, i.e. the
            // element landed in the `Subscript` `Assign` below entirely
            // outside the ownership funnel. For a class element that
            // means a BITWISE IMAGE: `new T[2]{a, b}` ran no copy
            // constructor, so the heap slot and the still-live `a`
            // owned the same resource and `delete[]` freed it under
            // `a` (a use-after-free the POISON build traps on). Route
            // it through `own_converted_aggregate_element` (#1042), the
            // same entry the array-VARIABLE twin uses since #1046: a
            // same-class lvalue is copy-constructed, an xvalue is
            // move-constructed, a converting element becomes a `T`
            // prvalue FIRST and then goes through the funnel, and a
            // prvalue (`new T[2]{T(1), 2}`, `new S[2]{{4},{5}}`) keeps
            // its own result object with its full-expression
            // registration REVOKED — the heap element is the one owner
            // and `delete[]` is what ends its life. `reg=false` is the
            // right policy here for exactly that reason. Non-class
            // element types are a pass-through, so `new int[3]{7,8,9}`
            // is unchanged.
            val = own_converted_aggregate_element(std::move(val), elem,
                                                  *elems[e], element);
            if (!val) return placeholder(n, "array new: initializer didn't lower");
            auto sub = make_node(IrKind::Subscript, *elems[e]);
            sub->type = elem;
            sub->children.push_back(tmp_ref());
            auto idx = make_node(IrKind::IntConst, *elems[e]);
            idx->int_value = static_cast<std::int64_t>(e);
            idx->type = module_->types.int_t(::target::IntKind::Int);
            sub->children.push_back(std::move(idx));
            auto asg = make_node(IrKind::Assign, *elems[e]);
            asg->type = elem;
            asg->children.push_back(std::move(sub));
            asg->children.push_back(std::move(val));
            auto st = make_node(IrKind::ExprStmt, *elems[e]);
            st->children.push_back(std::move(asg));
            eb->children.push_back(std::move(st));
        }
        eb->children.push_back(tmp_ref());
        return eb;
    }
    TypePtr pointee = lower_type(type_n);
    if (!pointee) return placeholder(n, "new: type didn't lower");
    auto out = make_node(IrKind::New, n);
    out->type = module_->types.pointer_to(pointee);
    if (pointee->kind == TypeKind::Struct) {
        out->class_ref = pointee->class_def;
    }
    // `new std::nullptr_t`: reads as a null pointer (#2515).
    if (n.children.size() < 2 && callable_select::stores_nullptr_t(pointee, &type_n)) {
        out->int_value = 2;  // scalar-with-init marker
        out->children.push_back(zero_init_const(pointee, n));
        return apply_class_operator_new(std::move(out), n);
    }
    // CB-68 precursor — `new int(42)` carries the init expression
    // in the second NewExpr child (`(IntegerLit 42)` wrapped in
    // a ParenExpr / ArgList). Lower it as a scalar init and
    // stash on the New IR node as the FIRST child; eval_new sees
    // `int_value == 2` and uses children[0] as the init rvalue
    // (rather than count).
    if (n.children.size() >= 2 && n.children[1]
        && pointee->kind != TypeKind::Struct) {
        const Node& init_n = *n.children[1];
        const Node* init_expr = &init_n;
        if (init_n.kind == NodeKind::ParenExpr
            && !init_n.children.empty()
            && init_n.children[0]) {
            init_expr = init_n.children[0].get();
        } else if ((init_n.kind == NodeKind::ArgList
                     || init_n.kind == NodeKind::InitList)
                   && !init_n.children.empty()
                   && init_n.children[0]) {
            // #118 — `new int{9}` carries the init in an InitList,
            // same slot as the `new int(9)` ArgList form.
            init_expr = init_n.children[0].get();
        }
        // `new T{}` / `new T()` for a scalar is value-initialisation:
        // the slot is zeroed, not left indeterminate. Without this the
        // empty init fell through to `lower_expr` (which can't lower
        // an empty brace / paren group), leaving a Placeholder that
        // the interpreter refuses to run. The placement form already
        // had this (CB-136); the plain form did not.
        if (init_expr == &init_n && init_n.children.empty()
            && (init_n.kind == NodeKind::InitList
                 || init_n.kind == NodeKind::ArgList
                 || init_n.kind == NodeKind::ParenGroup
                 || init_n.kind == NodeKind::ParenExpr)) {
            if (auto zero = zero_init_const(pointee, n)) {
                out->int_value = 2;  // scalar-with-init marker
                out->children.push_back(std::move(zero));
                return apply_class_operator_new(std::move(out), n);   // #2419
            }
        }
        // #1914 / #2160 — `new long(s)` direct-initialises the scalar
        // heap object ([expr.new]/22 → [dcl.init]/16), so a CLASS
        // initialiser runs its conversion function through the one
        // emitter; the raw object used to be stored as the `long`.
        IrNodePtr init_lv = lower_expr(*init_expr);
        if (is_scalar_kind(pointee)) {
            init_lv = apply_user_conversion(std::move(init_lv), pointee,
                                            *init_expr, ConvInit::Direct, nullptr, element);
        }
        if (auto init_ir = to_rvalue(std::move(init_lv))) {
            // Perfect-forwarding-through-pack: the init was a
            // `static_cast<Args&&>(arg)` over a reference param,
            // which lowers to a Reference-typed AddrOf rvalue.
            // For a SCALAR pointee, the eval-new path needs the
            // underlying value, not a `Value*` payload. Deref so
            // to_rvalue's LValueToRValue wrap reads the scalar.
            // #127 — but only for a genuine Reference-typed rvalue;
            // `new int(a)` over a `const int& a` is an lvalue that
            // LValueToRValue already reads through.
            // #2409 — and so is a call returning `T&` that `to_rvalue`
            // wrapped (`new T(std::forward<U>(u))` with `U = D*&`): its
            // wrap already READ the referent, and the `Deref` that
            // `reference_rvalue_needs_deref` asked for dereferenced the
            // pointer VALUE (`D*` read as a `B*` slot's address: a
            // misaligned read; `int` read as an address: a null deref).
            // `referent_value` is the one reader that tells the two
            // apart ([conv.lval]); it also gives the value its referent
            // type, which the base adjustment of `B* <- D*` and the
            // arithmetic conversion below then see.
            init_ir = referent_value(std::move(init_ir));
            // #1834 #1862 — `new float(0.1)` / `new double(3)` / `new
            // bool(7)`: the heap object is initialised as the pointee
            // type, through the implicit arithmetic conversion's one
            // producer.
            init_ir = promote_integral_if_needed(pointee, std::move(init_ir),
                                                 *init_expr);
            out->int_value = 2;  // scalar-with-init marker
            out->children.push_back(std::move(init_ir));
        }
    }
    // CB-68 — `new T(args...)` for a class type with a user-
    // declared ctor: pick the matching ctor and stash both the
    // callee and the lowered, ref-bound args as children. The
    // tree-interp reads `int_value == 3` and runs the ctor on
    // the freshly-allocated slot. Without this branch class-typed
    // `new` lowered to a bare `(New)` and the ctor body never ran
    // (members stayed default-initialised, `make_unique`'s value
    // was lost).
    if (n.children.size() >= 2 && n.children[1]
        && pointee->kind == TypeKind::Struct
        && pointee->class_def) {
        Class* cls = pointee->class_def;
        const Node& args_n = initializer_of(cls, *n.children[1]);
        // Accept ArgList directly or a ParenExpr-wrapped single arg.
        // #118 — the brace form `new T{a, b}` arrives as an InitList
        // and takes the same route: try the ctor overloads first,
        // then the aggregate fallback below.
        const Node* args_holder = nullptr;
        if (args_n.kind == NodeKind::ArgList
            || args_n.kind == NodeKind::InitList) {
            args_holder = &args_n;
        } else if (args_n.kind == NodeKind::ParenExpr
                   && !args_n.children.empty()) {
            args_holder = &args_n;
        }
        // `new T{}` without a default constructor ([over.match.list]/1).
        if (args_holder && args_holder->children.empty()) {
            Class* il_cls = nullptr;
            if (Function* il_ctor = select_il_ctor(cls, *args_holder,
                                                   /*arg_types=*/nullptr, il_cls)) {
                if (auto eb = build_il_new_block(n, out, *args_holder, il_ctor,
                                                 il_cls, /*mode=*/3)) {
                    return eb;
                }
            }
        }
        // An aggregate's list is for its elements ([dcl.init.list]/3.4); an
        // empty one where an element needs code to be built.
        if (args_holder
            && (args_holder->children.empty()
                    ? args_n.kind == NodeKind::InitList && cls->is_aggregate()
                          && (empty_list_builds_elements(cls) || !class_needs_ctor_call(cls, 0))
                          && omitted_element_needs_init(pointee)
                    : list_is_aggregate_elements(cls, args_n))) {
            if (auto agg = own_new_init(
                    build_class_init_prvalue(n, args_n, pointee, /*allow_il_ctor=*/false),
                    pointee, n)) {
                out->int_value = 5;
                out->class_ref = cls;
                out->children.push_back(std::move(agg));
                return apply_class_operator_new(std::move(out), n);
            }
        }
        if (args_holder && !args_holder->children.empty()) {
            std::vector<IrNodePtr> arg_irs;
            std::vector<TypePtr>   arg_types;
            // D3 — the per-argument AST `pass_arg` reads the value
            // category from.
            std::vector<const Node*> arg_asts;
            bool ok = true;
            for (const auto& c : args_holder->children) {
                if (!c) continue;
                // #1831 — a braced argument that is not one element has
                // no value before the pick: `lower_expr` answers null for
                // `{}` (`new C(1, {})`), which dropped the whole route to a
                // bare `(New)`, and a throwaway Placeholder for `{a, b}`.
                // Deferred like the var-decl route's (`is_deferred_brace_
                // arg`) and built against the picked parameter by
                // `build_deferred_brace_args` below.
                if (is_deferred_brace_arg(*c)) {
                    arg_types.push_back(nullptr);
                    arg_asts.push_back(c.get());
                    arg_irs.push_back(nullptr);
                    continue;
                }
                IrNodePtr ir = lower_expr(*c);
                if (!ir) { ok = false; break; }
                // #983 — see the placement twin above.
                arg_types.push_back(
                    ctor_pick_arg_type(*c, ir->type,
                                       member_proof_of(ir.get(), *c)));
                arg_asts.push_back(c.get());
                arg_irs.push_back(std::move(ir));
            }
            // #1731 — [over.ics.list]/10 for a braced argument (the
            // probe above lowered it to a Placeholder), and the list is
            // built against the picked ctor's parameter below.
            bool ctor_tied = false;   // #2593
            Function* ctor = ok
                ? pick_constructor(cls, arg_types, arg_asts, arg_irs,
                                   &ctor_tied)
                : nullptr;
            if (ok) {
                ctor = list_ctor_of_the_argument(cls, ctor, arg_asts,
                                                 args_holder->kind == NodeKind::InitList);
                if (ctor) ctor_tied = false;
            }
            // #1265 — see the placement twin above; the heap form
            // (`new T(a, B(7))`) had the same missing leg.
            if (ok && ctor) {
                ctor = prefer_forwarding_ctor_template(
                    cls, ctor, arg_types, &arg_asts, *args_holder, n,
                    /*allow_explicit=*/true);
            }
            // #2179 — see the placement twin above (`new C(a)`).
            if (ok && ctor && arg_irs.size() == 1 && arg_irs[0]) {
                ctor = prefer_same_class_ctor_template(
                    cls, ctor, *args_holder, arg_irs[0].get(), n,
                    /*allow_explicit=*/true);
            }
            // wave-d10 — see the placement twin above (`new C(ch)`).
            if (ok && ctor) {
                ctor = prefer_better_ctor_template_for_args(
                    cls, ctor, arg_types, arg_asts, arg_irs, *args_holder, n);
            }
            // #1106 (route 2) / #1102 — see the placement twin above.
            if (ok && callable_select::ctor_is_declared_only(ctor)) {
                return hard_placeholder(
                    n, callable_select::declared_only_ctor_reason(cls, ctor));
            }
            // An ellipsis ranks below a template and every conversion ([over.ics.rank]/2.1): they are asked.
            if (callable_select::ctor_ellipsis_takes_one_of(ctor, arg_types.size())) ctor = nullptr;
            if (!ctor && ok && cls->ast_back) {
                ctor = try_instantiate_ctor_template(
                    cls, *args_holder, n);
            }
            // #544 / #983 — last resort, mirroring
            // `build_class_ctor_call_block`: a ctor whose class-typed
            // parameter the argument only reaches through that
            // class's own converting ctor. This is the
            // `make_unique<RuleFixpointPhase>(rules, "main-fixpoint")`
            // shape (`string_view` param, `const char[N]` argument):
            // before this the pick failed and the whole expression
            // fell through to a BARE `(New)` — allocation without a
            // ctor, silently — which is what kept the parser rung
            // (#964) trapping after #977. Ranked below every direct
            // or deduced match by running only after both picks
            // above failed; the arg loop below performs the
            // conversion.
            bool needs_conversion = false;
            if (!ctor && ok) {
                ctor = pick_constructor_via_conversion(cls, arg_types,
                                                       &arg_asts);
                needs_conversion = ctor != nullptr;
            }
            // #3124 r2 — a deduced ctor-template instance's
            // non-deduced class parameter (`select_init_ctor`'s tail);
            // r3 — ranked against the non-template the conversion pick
            // above crowns, which never ran because it had one.
            if (!needs_conversion
                && ctor_args_need_udc(ctor, arg_types, &arg_asts)) {
                needs_conversion = true;
                Function* concrete = pick_constructor_via_conversion(
                    cls, arg_types, &arg_asts);
                if (concrete && concrete != ctor
                    && !concrete->is_template_instance) {
                    ctor = rank_udc_template_against_concrete(
                        ctor, concrete, arg_types, nullptr);
                }
            }
            // #859 — [over.match.list]/1 for the heap spelling
            // `new T{a, b, …}`. It outranks the per-element ctor
            // picked just above (that is what makes
            // `new std::vector<int>{1, 2, 3}` three elements rather
            // than `vector(size_type)` on the first one), and it has
            // to be a real mode-3 CONSTRUCTION: the #118 aggregate
            // fallback further down copies a prvalue's VALUE into
            // the freshly allocated slot (mode 5), so an IL-ctor
            // temp routed through it would hand the heap object a
            // buffer its own scope-exit dtor frees moments later
            // (#853). Before this, `new std::vector<int>{1, 2, 3}`
            // aggregate-initialised the vector's three private
            // members from the elements and produced an EMPTY vector.
            if (ok) {
                Class* il_cls = nullptr;
                if (Function* il_ctor = select_il_ctor(cls, *args_holder,
                                                       &arg_types, il_cls)) {
                    if (auto eb = build_il_new_block(n, out, *args_holder,
                                                     il_ctor, il_cls,
                                                     /*mode=*/3)) {
                        return eb;
                    }
                    // Declined to build — `out` is untouched and the
                    // fallbacks below still own it.
                }
            }
            // CB-190 — implicit-copy fallback: `new C(closure)`
            // where `C` is a closure class (no user-declared ctor)
            // and the single arg is of type `C`. Emit
            // `int_value=5` marker so eval_new heap-allocates a
            // slot and copies the arg in. Mirrors the placement-
            // new copy-fallback at line 139-148. Without this the
            // canonical `new decltype(closure)(closure)` shape used
            // by `std::thread`'s ctor lowers to a bare `(New)`
            // whose slot stays default-initialised — `this->f`
            // reads null and the worker indirect-call faults.
            // #1101 — see the placement twin: a body-less `= default`
            // copy/move ctor is a bitwise copy, not a mode-3 call.
            const bool ctor_is_bitwise_default =
                ctor && callable_select::is_explicitly_defaulted(ctor)
                && !callable_select::ctor_has_runtime_body(ctor);
            // #2300 T7d-2a review r1 — `new T(make())`: the same-class
            // prvalue IS the new object ([dcl.init]/17.6.1), no move
            // constructor runs (see the placement twin).
            const bool elide_prvalue = ctor && same_class_prvalue(arg_irs, cls);
            if ((!ctor || ctor_is_bitwise_default || elide_prvalue) && ok
                && arg_irs.size() == 1) {
                TypePtr arg_t = arg_types[0];
                if (arg_t && arg_t->kind == TypeKind::Reference) {
                    arg_t = arg_t->pointee;
                }
                // #2930 — or a class DERIVED from it (`new D(e)`, `E : D`):
                // D's implicit or defaulted copy / move binds e's D
                // subobject; the funnel slices.
                if (arg_t && arg_t->kind == TypeKind::Struct
                    && arg_t->class_def
                    && (arg_t->class_def == cls
                        || ((!ctor || ctor_is_bitwise_default)
                            && callable_select::class_is_base_of(cls, arg_t->class_def)))) {
                    // #602: a Reference-typed RVALUE arg (`new T(
                    // static_cast<T&&>(x))` — the cast lowers to
                    // AddrOf) is an ADDRESS that to_rvalue passes
                    // through untouched, so the pointer bits get
                    // copied into the slot and the first member
                    // read traps "parent is not a struct value".
                    // Peel through Deref. Lvalue shapes (a bare
                    // ref-param use) must NOT be peeled: their
                    // LValueToRValue already auto-derefs to the
                    // referent value in the interp.
                    if (arg_irs[0]->type
                        && arg_irs[0]->type->kind
                                == TypeKind::Reference
                        && !is_lvalue_kind(arg_irs[0]->kind)) {
                        auto deref = make_node(IrKind::UnaryOp, n);
                        deref->un_op = UnOp::Deref;
                        deref->type = arg_irs[0]->type->pointee;
                        deref->children.push_back(
                            std::move(arg_irs[0]));
                        arg_irs[0] = std::move(deref);
                    }
                    out->int_value = 5;   // class-implicit-copy
                                          // marker
                    out->class_ref = cls;
                    // #1050 B6 / #1147 — see the placement twin above:
                    // funnel-issued, never `to_rvalue`'s image.
                    out->children.push_back(own_new_init(
                        std::move(arg_irs[0]), pointee,
                        !arg_asts.empty() && arg_asts[0] ? source_of_argument(*arg_asts[0], *args_holder) : n));
                    return apply_class_operator_new(std::move(out), n);
                }
            }
            // #1488's direct-init leg (see the placement twin above):
            // `new D(x)` with `X::operator D()` and no constructor that
            // accepts `x` — ahead of P0960's parenthesised aggregate
            // reading below, which applies only when no constructor is
            // viable ([dcl.init]/17.6.2.2), and D's copy/move is, through
            // the conversion function.
            if (ok && ctor && conversion_makes_the_object(cls, arg_types, arg_asts)) ctor = nullptr;
            if (!ctor && ok && arg_irs.size() == 1
                && direct_init_reaches_conversion_fn(cls, *args_holder)
                && convert_via_source_conversion_fn(
                       arg_irs[0], pointee, n, ConvInit::Direct,
                       arg_asts.size() == 1 ? arg_asts[0] : nullptr)) {
                out->int_value = 5;   // class-implicit-copy marker
                out->class_ref = cls;
                out->children.push_back(own_new_init(
                    std::move(arg_irs[0]), pointee,
                    !arg_asts.empty() && arg_asts[0] ? source_of_argument(*arg_asts[0], *args_holder) : n));
                return apply_class_operator_new(std::move(out), n);
            }
            // #118 — aggregate brace-init `new T{1, 2}` with no
            // matching ctor. Build the aggregate prvalue and reuse
            // the implicit-copy marker: eval_new allocates the slot
            // and copies the built value in.
            // #1831 — and the PARENTHESISED form of an aggregate,
            // C++20 [dcl.init.general]/16.6.2.2 (P0960): `new A(1, {4,
            // 5})` with no constructor chosen means what `new A{1, {4,
            // 5}}` means, the block-scope route's `paren_aggregate`.
            // Gated on the class's own aggregate verdict — a class
            // with constructors none of which fit is a miss, not an
            // aggregate.
            const bool paren_aggregate =
                args_holder->kind != NodeKind::InitList
                && cls->is_aggregate();
            if (!ctor && ok
                && (args_n.kind == NodeKind::InitList || paren_aggregate)) {
                // `allow_il_ctor=false` (#853): `int_value = 5` copies
                // the built VALUE into the freshly allocated slot, so
                // an initializer_list-ctor temp would hand the heap
                // object a buffer its own dtor frees moments later.
                // #1050 B6 — see the placement twin above.
                if (auto agg = own_new_init(
                        build_class_init_prvalue(n, args_n, pointee,
                                                 /*allow_il_ctor=*/false),
                        pointee, n)) {
                    out->int_value = 5;   // class-implicit-copy marker
                    out->class_ref = cls;
                    out->children.push_back(std::move(agg));
                    return apply_class_operator_new(std::move(out), n);
                }
            }
            // #2283 / #2081 — every route above declined: a heap
            // `new X(y)` of a non-aggregate with no viable constructor is
            // ill-formed, not a bare allocation that constructs nothing.
            if (!ctor && ok && args_holder->kind != NodeKind::InitList) {
                report_no_viable_ctor(cls, arg_irs, arg_asts, n);
            }
            if (ctor) {
                // #2940 — the selected constructor's access.
                report_inaccessible_ctor_pick(n, *ctor, cls);
                report_ambiguous_inherited_ctor_pick(n, *ctor, arg_irs.size());
                // #1337 landing — a DELETED constructor is never called:
                // with the implicit copy/move constructors now RECORDED
                // as deleted (a body-less Function), this arm would hand
                // the interpreter an empty body and the cell stayed
                // untouched — `new W(w)` with `W`'s copy deleted through
                // a member read 0 SILENTLY where #1147 had made it loud.
                // Report through the ONE deleted-pick reporter and answer
                // with the placeholder the funnel's refusal spells.
                if (callable_select::is_deleted_function(ctor)) {
                    report_deleted_ctor_pick(n, *ctor);
                    // A DEFERRED report keeps today's IR (#1337's rule:
                    // the member may be one a conforming compiler never
                    // instantiates; if it IS called, the deferred error
                    // rejects the program before anything runs).
                    if (!lowering_error_defers()) {
                        return placeholder(n, std::string("new-expression constructor of ")
                                                  + std::string(cls->name)
                                                  + ": call to a deleted constructor");
                    }
                }
                out->int_value = 3;       // class-with-ctor marker
                out->callee = ctor;
                build_deferred_brace_args(arg_irs, arg_asts, *ctor);
                // #1831 — a deferred `{}` no builder could value-
                // initialise: say so rather than hand `pass_arg` a hole.
                for (const auto& a : arg_irs) {
                    if (!a) {
                        return placeholder(
                            n, "new: braced argument of "
                                   + std::string(cls->name)
                                   + " not built for its parameter");
                    }
                }
                for (std::size_t i = 0; i < arg_irs.size(); ++i) {
                    TypePtr pt = nullptr;
                    const std::size_t pidx = i + 1;  // skip `this`
                    if (pidx < ctor->params.size()) {
                        const Variable* p = ctor->params[pidx].get();
                        if (p) pt = p->type;
                    }
                    if (!pt || pt->kind != TypeKind::Reference) {
                        // Same scalar-pack-forwarding deref as
                        // above: a Reference-typed rvalue from
                        // `static_cast<Args&&>(arg)` must be
                        // peeled when the ctor's param is by-
                        // value, otherwise the ctor reads a
                        // `Value*` payload as an int. #127 — an
                        // lvalue reference arg must NOT be peeled;
                        // see `reference_rvalue_needs_deref`. KEPT
                        // as a preamble: `pass_arg` peels only the
                        // `AddrOf` forwarding shape.
                        if (arg_irs[i]->type
                            && arg_irs[i]->type->kind
                                    == TypeKind::Reference
                            && reference_rvalue_needs_deref(
                                   *arg_irs[i])) {
                            auto deref = make_node(IrKind::UnaryOp, n);
                            deref->un_op = UnOp::Deref;
                            deref->type = arg_irs[i]->type->pointee;
                            deref->children.push_back(
                                std::move(arg_irs[i]));
                            arg_irs[i] = std::move(deref);
                        }
                    }
                    // D3 (lower_byval.cpp) — one funnel; the
                    // `bind_ref` / `to_rvalue` fork is gone and a
                    // by-value class ctor parameter of a
                    // new-expression now gets the D2 caller-owned
                    // temp, passed by address.
                    const Node& asrc =
                        i < arg_asts.size() && arg_asts[i]
                            ? *arg_asts[i] : n;
                    // #544 / #983 / #1920 — see the placement twin above.
                    if (needs_conversion) {
                        convert_arg_for_udc_ctor(arg_irs[i], pt, asrc, &asrc, ctor, pidx);
                    }
                    out->children.push_back(
                        pass_arg(std::move(arg_irs[i]), pt, asrc, InitCategory::AsWritten, ctor, pidx));
                }
                // #859 residual, twin of the placement site above:
                // without the trailing default fill
                // `new std::string("abc")` /
                // `new std::string{"abc"}` (which lands here once
                // the IL ctor has been declined) left
                // `basic_string(const CharT*, const Allocator& =
                // Allocator())`'s allocator slot unbound and the run
                // died on "use of uninitialised reference".
                append_ctor_default_args(*out, *ctor, arg_irs.size());
            } else if (ok && ctor_miss_is_certain(cls, arg_irs.size())) {
                // #983 — every fallback declined, the class DOES
                // declare constructors and none of them can even take
                // this many arguments, so "no ctor" is a miss, not an
                // aggregate. A bare mode-0 `New` here allocates and
                // never constructs — the object's members stay
                // default-initialised and the caller finds out only
                // at the first use of one (the #964 parser rung
                // trapped four calls later). Say so instead. The gate
                // is by ARITY WINDOW only, deliberately: the
                // type-scored pick is one-sided (a `char*` /
                // `const char*` tie, a conversion-operator argument,
                // a class→class conversion all make it return null
                // for VALID programs — review of #983), and where it
                // is wrong the old silent bare New is still the
                // lesser failure than refusing to run.
                return placeholder(n, "new: no matching constructor for "
                                      + std::string(cls->name));
            } else if (ok && ctor_tied) {
                // #2593 — the concrete pick TIED (two or more viable
                // constructors no rule orders: an ambiguous call) and no
                // later leg found one. The bare mode-0 `New` below would
                // allocate and construct NOTHING, silently; refuse here
                // instead, like the placement form's no-ctor refusal.
                return placeholder(n, "new: call to constructor of "
                                      + std::string(cls->name)
                                      + " is ambiguous");
            }
        }
    }
    // #406 — `new T()` / bare `new T` with a user-declared default
    // ctor: the empty-args form fell through to a bare mode-0 New
    // and the ctor never ran (members stayed default-initialised).
    // Zero-arg mode 3 is handled by start_new_ctor's no-arg path.
    if (out->int_value == 0 && out->children.empty()
        && pointee->kind == TypeKind::Struct && pointee->class_def) {
        // #2300 T7c — `new T()` / `new T{}` is VALUE-initialisation
        // ([dcl.init]/9): a class with no user-provided default
        // constructor is zero-initialised first (then its default
        // constructor, if non-trivial, runs). `bool_value` on the New is
        // the executor's "zero first" (as on an array new).
        const Node* init = n.children.size() >= 2 && n.children[1]
            ? &initializer_of(pointee->class_def, *n.children[1]) : nullptr;
        const bool empty_init =
            init && init->children.empty()
            && (init->kind == NodeKind::InitList || init->kind == NodeKind::ArgList
                || init->kind == NodeKind::ParenGroup
                || init->kind == NodeKind::ParenExpr);
        if (Function* dctor = default_ctor_or_template(pointee->class_def, n)) {
            if (empty_init && !user_provides(*dctor, *pointee->class_def)) out->bool_value = true;
            report_inaccessible_ctor_pick(n, *dctor, pointee->class_def);   // #2940
            if (callable_select::is_deleted_function(dctor)) {   // #1337 landing (see above)
                report_deleted_ctor_pick(n, *dctor);
                if (!lowering_error_defers()) {
                    return placeholder(n, std::string("new-expression constructor of ")
                                              + std::string(pointee->class_def->name)
                                              + ": call to a deleted constructor");
                }
            }
            out->int_value = 3;   // class-with-ctor marker, zero args
            out->callee = dctor;
            // #2300 T7d-2a — a default constructor whose parameters all
            // have default arguments (`S(bool u = true)`): its arguments
            // are those defaults ([dcl.fct.default]/1), as at every other
            // constructor call site.
            append_ctor_default_args(*out, *dctor, 0);
        } else if (empty_init) {
            out->bool_value = true;
        }
    }
    return apply_class_operator_new(std::move(out), n);
}

IrNodePtr Lowerer::lower_delete_expr(const Node& n) {
    if (n.children.empty()) return placeholder(n, "delete missing operand");
    // #1150 — the operand of `delete` is contextually converted to a
    // pointer ([expr.delete]/1), which a CLASS operand reaches only
    // through its `operator T*()`; before this it arrived as a class
    // VALUE and the bitwise read merely HAPPENED to hold the right
    // bits. The B8 park is lifted: convert, then `decay`, so a
    // by-address class with no pointer conversion — ill-formed C++ —
    // is the only thing refused.
    auto ptr = contextual_convert(lower_expr(*n.children[0]),
                                  BuiltinOperand::Pointer,
                                  "delete operand", *n.children[0]);
    // A reference cast forwards the address of the pointer variable.
    // Delete consumes its pointer value, not that reference carrier.
    peel_forwarded_addrof(ptr);
    ptr = decay(std::move(ptr), "delete operand", *n.children[0]);
    auto out = make_node(IrKind::Delete, n);
    out->type = module_->types.void_t();
    // `int_value == 1` flags array form; the interp side reads
    // it to walk the per-element dtors and to consult the heap
    // pool's element-count side table.
    out->int_value = n.is_pack ? 1 : 0;
    out->bool_value = n.ends_spilled_local;
    // #689 — a class-scope `operator delete` owns the deallocation:
    // stash it as the callee so the interpreter runs the destructors
    // and then hands the storage to it instead of to the built-in
    // free path. Looked up on the STATIC pointee type; the array form
    // would need `operator delete[]` and is left alone.
    if (is_global_form(n)) {
        const TypePtr t = ptr && ptr->type && ptr->type->kind == TypeKind::Pointer
                              ? ptr->type->pointee : nullptr;
        if (n.is_pack && (ir::AllocationRules::class_declares(t, "operator new[]")
                          || ir::AllocationRules::class_declares(t, "operator delete[]")))
            return placeholder(n, "unsupported: `::delete[]` of an array whose class declares "
                                  "its own `operator new[]` or `operator delete[]`");
        if (!n.is_pack) out->field_index = 1;
    } else if (out->int_value == 0 && ptr && ptr->type
        && ptr->type->kind == TypeKind::Pointer
        && ptr->type->pointee
        && ptr->type->pointee->kind == TypeKind::Struct) {
        out->callee = find_class_alloc_fn(ptr->type->pointee->class_def,
                                          "operator delete");
    }
    out->children.push_back(std::move(ptr));
    return out;
}

// #1731 — the deferred braced-init-list arguments of a ctor call
// (`C(1, {2, 3})`, `C c(1, {2, 3})`): each null slot whose AST is an
// InitList is built against the PICKED constructor's parameter through
// `build_brace_list_for_param`, the one builder the written call route
// asks (#1290). A list the builder declines keeps the historical
// `lower_expr` answer (the Placeholder), so no shape loses ground.
void Lowerer::build_deferred_brace_args(
        std::vector<IrNodePtr>& arg_irs,
        const std::vector<const Node*>& arg_asts, const Function& ctor) {
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        // A slot is deferred when it is empty (the var-decl / prvalue
        // routes skip the list) or still holds `lower_expr`'s
        // Placeholder for it (the new-expression route probes first).
        // #2631 — a ONE-element list holds its element's value, which
        // is the argument unless the picked parameter is an aggregate
        // the list initialises ([over.ics.list]/7): then the list is
        // built against the parameter like any other.
        if (i >= arg_asts.size() || !arg_asts[i]
            || arg_asts[i]->kind != NodeKind::InitList) {
            continue;
        }
        if (!is_deferred_brace_arg(*arg_asts[i])) {
            const std::size_t k = i + 1;
            // #3034 — an `initializer_list<E>` parameter takes a
            // one-element list as an initializer_list of ONE E
            // ([over.ics.list]/4, [dcl.init.list]/5): `T b({{1, 2}})`
            // and `T b({5})` over `T(initializer_list<…>)`, never the
            // bare element.
            if (k < ctor.params.size() && ctor.params[k]
                && ctor.params[k]->type) {
                TypePtr pt = ctor.params[k]->type;
                if (pt->kind == TypeKind::Reference && pt->pointee)
                    pt = pt->pointee;
                if (callable_select::is_initializer_list_type(pt)
                    || pt->kind == TypeKind::Array) {
                    if (IrNodePtr built = build_brace_list_for_param(
                            *arg_asts[i], ctor.params[k]->type, ctor.params[k].get())) {
                        arg_irs[i] = std::move(built);
                    }
                    continue;
                }
            }
            // A class that has an initializer-list constructor for the list is
            // built by it ([over.match.list]/1): `P({3})` of `P(const V&)` with
            // `V(initializer_list<int>)` beside `V(int)`.
            if (k < ctor.params.size() && ctor.params[k] && ctor.params[k]->type) {
                TypePtr pt = ctor.params[k]->type;
                if (pt->kind == TypeKind::Reference && pt->pointee) pt = pt->pointee;
                Class* const cls = pt->kind == TypeKind::Struct ? pt->class_def : nullptr;
                Class* il_cls = nullptr;
                if (cls && !cls->is_aggregate() && !lone_element_is_object_of(*arg_asts[i], pt)
                    && select_il_ctor(cls, *arg_asts[i], /*arg_types=*/nullptr, il_cls)) {
                    if (IrNodePtr built = build_brace_list_for_param(*arg_asts[i], ctor.params[k]->type)) {
                        arg_irs[i] = std::move(built);
                        continue;
                    }
                }
            }
            if (!arg_irs[i] || arg_irs[i]->kind == IrKind::Placeholder
                || k >= ctor.params.size() || !ctor.params[k]
                || !callable_select::brace1_aggregate_initialises_param(
                       module_->target.info, *ctor.params[k],
                       arg_irs[i]->type, brace1_elem_kind(arg_asts[i]))) {
                continue;
            }
            if (IrNodePtr built = build_brace_list_for_param(
                    *arg_asts[i], ctor.params[k]->type)) {
                arg_irs[i] = std::move(built);
            }
            continue;
        }
        if (arg_irs[i] && arg_irs[i]->kind != IrKind::Placeholder) {
            continue;
        }
        const std::size_t pidx = i + 1;  // +1 for synth `this`
        TypePtr param_type = nullptr;
        if (pidx < ctor.params.size() && ctor.params[pidx]) {
            param_type = ctor.params[pidx]->type;
        }
        if (IrNodePtr built =
                build_brace_list_for_param(*arg_asts[i], param_type,
                                           param_type ? ctor.params[pidx].get() : nullptr)) {
            arg_irs[i] = std::move(built);
        } else if (!arg_irs[i]) {
            arg_irs[i] = lower_expr(*arg_asts[i]);
        }
    }
}

// The `T(args)` prvalue's constructor CALL, once `ctor` is crowned and
// will have a body: the class object is built in a full-expression
// temporary, each argument through `pass_arg`. Split out of
// `build_class_init_prvalue` so the cast arm of `lower_expr` (wave-d10:
// a cast to a base class from a derived RVALUE) emits the same call over
// an operand it has already lowered, instead of lowering it twice.
IrNodePtr Lowerer::emit_ctor_prvalue(const Node& n, TypePtr cls_type,
                                     Function* ctor,
                                     std::vector<IrNodePtr>& arg_irs,
                                     const std::vector<const Node*>& arg_asts,
                                     bool needs_conversion) {
    report_inaccessible_ctor_pick(n, *ctor, cls_type->class_def);   // #2940
    report_ambiguous_inherited_ctor_pick(n, *ctor, arg_irs.size());
    build_deferred_brace_args(arg_irs, arg_asts, *ctor);
    // #630 — this slot backs a materialised temporary
    // (`f(T(41))`), not a named local: `is_temp` is what
    // tells lower_stmt's VarDecl full-expression frame to
    // destroy it at the end of the declaration statement
    // instead of at block exit. Without it the dtor was
    // emitted on the enclosing Block, i.e. after the
    // function's `return` expression had already been
    // evaluated — every such temporary leaked.
    Variable* tmp = mint_temp(cls_type, n,
                              SlotPolicy::FullExpr);
    auto cn = make_node(IrKind::Construct, n);
    cn->class_ref = cls_type->class_def;
    cn->callee = ctor;
    cn->var_ref = tmp;
    cn->type = cls_type;
    for (std::size_t i = 0;
          i < arg_irs.size(); ++i) {
        TypePtr param_type = nullptr;
        const std::size_t pidx = i + 1;
        if (pidx < ctor->params.size()) {
            const Variable* pv =
                ctor->params[pidx].get();
            if (pv && pv->type) {
                param_type = pv->type;
            }
        }
        const Node& asrc =
            i < arg_asts.size() && arg_asts[i]
                ? *arg_asts[i] : n;
        // #544 — run the parameter class's
        // converting ctor into a temp when
        // that is how this candidate was
        // crowned. The converted temp is a
        // prvalue this lowering owns, so it
        // still goes through the funnel below. #1920 — a
        // CLASS argument too, deduced from its own AST.
        if (needs_conversion) {
            convert_arg_for_udc_ctor(arg_irs[i], param_type, n,
                                     &asrc, ctor, pidx);
        }
        // D3 (lower_byval.cpp) — the one funnel. The old
        // `if (ref_type) bind_ref else peel-AddrOf +
        // to_rvalue` tail lived here; `pass_arg` does all
        // three, and a by-value CLASS parameter now also
        // gets its D2 caller-owned temp instead of a raw
        // aliasing `Value` copy.
        cn->children.push_back(
            pass_arg(std::move(arg_irs[i]),
                     param_type, asrc, InitCategory::AsWritten, ctor, pidx));
    }
    // #544 — a prvalue `T(args)` is a hand-built ctor
    // invocation just like the VarDecl `T v(args)`
    // path, so it needs the same trailing-default
    // fill. `pick_constructor` happily matches a ctor
    // with MORE params than args when the extras carry
    // defaults; without this the ctor body read an
    // unwritten slot — `std::string("x")` as a
    // temporary trapped on `const Allocator& a =
    // Allocator()` with "use of uninitialised
    // reference" while `std::string s("x")` ran.
    append_ctor_default_args(*cn, *ctor, arg_irs.size());
    // The object is complete after the temporaries of its arguments: it is
    // destroyed before them ([class.temporary]).
    if (!block_locals_.empty()) {
        auto& frame = block_locals_.back();
        const auto at = std::find(frame.begin(), frame.end(), tmp);
        if (at != frame.end()) std::rotate(at, at + 1, frame.end());
    }
    return cn;
}

// `T{args}` / `T(args)` class-init prvalue builder. Shared by the
// functional-cast form in `lower_call_expr` (`f(P{2, 3})`) and by
// the call-argument site in `lower_args` (`f({2, 3})`, #112) —
// both need the same two construction paths:
//   (a) `T` has a user-declared ctor whose param types match the
//       args — emit a `Construct` with both `class_ref` and
//       `callee` (the ctor) set, plus a fresh `var_ref` for the
//       temp the ctor writes into.
//   (b) No matching ctor — fall back to the aggregate-init
//       `lower_class_construct` path.
// `n` is the site node used for source locations; `args` holds the
// argument nodes (an `InitList` or an `ArgList`); `cls_type` is the
// Struct type being built. Returns nullptr when neither path fires,
// leaving the caller to continue with its own fallbacks.
IrNodePtr Lowerer::build_class_init_prvalue(const Node& n,
                                     const Node& args,
                                     TypePtr cls_type,
                                     bool allow_il_ctor) {
    if (!cls_type || !cls_type->class_def) return nullptr;
    // `T({a, b})` is `T{a, b}`.
    if (const Node& list = initializer_of(cls_type->class_def, args); &list != &args)
        return build_class_init_prvalue(n, list, cls_type, allow_il_ctor);
    // `T({x})` of a `T`: the reference of the copy or move constructor binds `x`
    // ([dcl.init.list]/3.9), no other constructor is asked.
    if ((args.kind == NodeKind::ArgList || args.kind == NodeKind::ParenExpr) && args.children.size() == 1
        && args.children[0] && args.children[0]->kind == NodeKind::InitList
        && !cls_type->class_def->is_aggregate()) {
        IrNodePtr ir;
        if (list_init_whole_object(*args.children[0], cls_type->class_def, ir))
            return own_class_prvalue(std::move(ir), cls_type, args);
    }
    // [dcl.init.list]/3.7 — `std::initializer_list<E>{a, b}` is the list's
    // own object over its backing array, the one an argument builds.
    if (args.kind == NodeKind::InitList && !args.children.empty()
        && callable_select::is_initializer_list_type(cls_type)
        && !lone_element_is_object_of(args, cls_type)) {
        return build_il_call_arg_block(args, cls_type);
    }
    // Try ctor-call path first. Designated-init
    // (`T{.field = val}`) stays in aggregate-init
    // territory per [dcl.init.aggr]/3, so skip the
    // ctor probe for it.
    bool has_designated = false;
    for (const auto& c : args.children) {
        if (c && c->kind == NodeKind::DesignatedInit) {
            has_designated = true;
            break;
        }
    }
    if (!has_designated && !list_is_aggregate_elements(cls_type->class_def, args)
        && !(args.kind == NodeKind::InitList && args.children.empty()
             && empty_list_builds_elements(cls_type->class_def))) {
        std::vector<IrNodePtr> arg_irs;
        std::vector<TypePtr>   arg_types;
        // D3 — `pass_arg` reads each argument's VALUE CATEGORY off its
        // own AST node ([expr.call]/7: lvalue → copy, xvalue → move),
        // so the element nodes are kept alongside the lowered IR
        // instead of handing the whole `args` node to every slot.
        std::vector<const Node*> arg_asts;
        bool args_ok = true;
        for (const auto& c : args.children) {
            if (!c) continue;
            // #1731 — a braced-init-list of two or more elements has
            // no value of its own (`lower_expr` answers a Placeholder):
            // it list-initialises the parameter the ctor pick chooses,
            // so it is built below (`build_deferred_brace_args`), once
            // that parameter is known.
            // #1831 — and `{}` (`is_deferred_brace_arg`), whose null
            // `lower_expr` answer dropped the whole route.
            if (is_deferred_brace_arg(*c)) {
                arg_types.push_back(nullptr);
                arg_asts.push_back(c.get());
                arg_irs.push_back(nullptr);
                continue;
            }
            IrNodePtr ir = lower_expr(*c);
            if (!ir) { args_ok = false; break; }
            // #1381 — the SAME probe the var-decl route builds
            // (`build_class_ctor_call_block`, lower_class_init.cpp).
            // #1265 already made both routes ask ONE selector; the
            // argument TYPE each handed it was still spelled twice, and
            // this copy handed over `ir->type` raw. A prvalue class
            // argument lowers to a bare `Struct`, which is
            // `pick_constructor`'s spelling of an LVALUE (#592), so
            // `optional<T>(T(args…))` — std/optional's `make_optional`
            // — scored `optional(const T&)` above `optional(T&&)` and
            // crowned the COPY, i.e. the #1337 "no callable copy
            // constructor" Placeholder for a move-only `T`, while the
            // byte-identical `optional<T> o(T(args…))` picked the move.
            // `ctor_pick_arg_type` is the #526/#592/#1129 classifier
            // that answers it, const veto (#648) included.
            arg_types.push_back(ctor_pick_arg_type(*c, ir->type, member_proof_of(ir.get(), *c)));
            arg_asts.push_back(c.get());
            arg_irs.push_back(std::move(ir));
        }
        if (args_ok && allow_il_ctor) {
            // #853 — [over.match.list]/1: in the BRACE spelling
            // `T{a, b, …}` a constructor taking a single
            // `initializer_list<E>` outranks per-element matching.
            // The declaration form `T v{a, b}` (lower_stmt.cpp's
            // `lower_var_decl`) and the bare call-argument form
            // `f({a, b})` (`lower_call_args` below) both probed for
            // one; the TEMPORARY-expression form did NOT, so the list
            // fell straight through to `pick_constructor` — which
            // can't match an N-element list against a 1-param ctor —
            // and then to aggregate init, writing the elements RAW
            // into the class's own fields. `std::vector<int>{1,2,3}`
            // as an expression therefore produced an EMPTY vector
            // (its three private members happen to absorb the three
            // ints), and `b.push_back(std::vector<int>{1,2,3})`
            // pushed that empty vector. All four spellings now ask
            // `select_il_ctor` (#860), which owns the spelling gate,
            // the ctor shape match and the element-viability check.
            Class* il_cls = nullptr;
            Function* il_ctor = select_il_ctor(cls_type->class_def, args,
                                               &arg_types, il_cls);
            if (il_ctor) {
                // #1050 B8 — `ConsumerOwns` mints WITHOUT registering;
                // the `register_with_frame` below is deliberate (see
                // the comment there), so the policy states it.
                Variable* tmp = mint_temp(cls_type, n,
                                          SlotPolicy::ConsumerOwns);
                if (auto blk = build_il_ctor_call_block(
                        n, tmp, args, il_ctor, il_cls)) {
                    // Register for scope-exit destruction only once
                    // the builder has committed, so a failed build
                    // can't leave a never-constructed local behind
                    // for the dtor pass to walk.
                    register_with_frame(tmp);
                    // The var-decl-shaped Block becomes an ExprBlock
                    // whose trailing expression is the constructed
                    // temp's lvalue — the exact shape lower_stmt.cpp's
                    // `elide_prvalue_into` recognises, so
                    // `T t = T{…};` still elides the copy instead of
                    // running one ctor with two dtors. Same rewrite
                    // the call-argument site performs.
                    auto eb = make_node(IrKind::ExprBlock, n);
                    eb->type = cls_type;
                    for (auto& ch : blk->children) {
                        eb->children.push_back(std::move(ch));
                    }
                    auto vr = make_node(IrKind::VarRef, n);
                    vr->var_ref = tmp;
                    vr->type = cls_type;
                    eb->children.push_back(std::move(vr));
                    return eb;
                }
            }
        }
        // #2458 — `T(e)` / `T{e}` with `e` a PRVALUE of `T` itself IS
        // `e`: the cast's result object is initialised by the initializer
        // expression ([expr.type.conv]/2, [dcl.init.general]/16.6.1), so
        // no copy / move constructor runs and there is one object, not a
        // temporary moved into a second one (`B t = B(B(src))`,
        // `S(S(3)).v`). A braced list asked the initializer_list
        // constructor first, above.
        if (args_ok && same_class_prvalue(arg_irs, cls_type->class_def)) {
            return std::move(arg_irs[0]);
        }
        if (args_ok) {
            // #1265 — ONE constructor selector for a class prvalue,
            // whatever its destination (#1052's dup-predicate rule).
            // This route used to run its OWN three-leg pick chain —
            // bare `pick_constructor` (types only), then the CB-72 /
            // CB-197 member-template fallback `try_instantiate_ctor_
            // template` when nothing matched, then #544's converting
            // -ctor last resort — which is `select_init_ctor`'s chain
            // MINUS the leg it grew in #1128: [over.ics.rank]/3.2.3,
            // "an rvalue argument binds an rvalue reference better
            // than an lvalue reference", the rule that lifts a
            // forwarding constructor TEMPLATE over an already-crowned
            // concrete `const T&` one. So the pick differed BY
            // CONTEXT: `P q(1, B(7));` (the VarDecl route,
            // `build_class_ctor_call_block` -> `select_init_ctor`)
            // picked `P(U1&&, U2&&)`, while the SAME construction in
            // an ARGUMENT — `take(P(1, B(7)))`, i.e. this route —
            // picked `P(const int&, const B&)`, and with a move-only
            // second half (`take(std::pair<int, std::unique_ptr<int>>
            // (9, std::unique_ptr<int>(new int(9))))`) that ctor's
            // `: second(y)` became a Placeholder, "no callable copy
            // constructor". Asking the one selector also hands this
            // route the #1157 null-constant bit (it passed none) and
            // #1071's `explicit` filter; `ConvInit::Direct` is what
            // the old chain meant, since its `pick_constructor` left
            // `allow_explicit` at true and `T(args)` IS direct-
            // initialisation ([expr.type.conv]/2).
            InitCtorPick pick = select_init_ctor(
                cls_type->class_def, arg_types, arg_irs, args, n,
                ConvInit::Direct);
            Function* ctor = pick.ctor;
            // #544 — the winner came from the converting-ctor leg:
            // the argument reaches its class-typed parameter only
            // through that class's own ctor, and the argument loop
            // below runs the conversion for real.
            bool needs_conversion = pick.needs_conversion;
            // #1488 — no constructor of `T` accepts the operand, so
            // what [over.match.ctor] has left for `T(e)` / `T{e}` with
            // an operand of an UNRELATED class is `T`'s copy/move
            // constructor bound through the operand's own conversion
            // function `operator T()` (a user-defined conversion
            // sequence into its reference parameter, the copy elided —
            // so the object IS that operator's prvalue, which is also
            // how clang builds it). This builder had no such leg: the
            // operand fell to the aggregate route below, which refuses a
            // class with constructors ("no constructor claimed it") —
            // `std::string_view(top().path)` in cpplet's own
            // preprocessor.cpp. Direct-initialisation, so an `explicit`
            // conversion function is a candidate ([over.match.conv]/1).
            // Asked only where the selector found NOTHING, so a
            // constructor that accepts the operand keeps the call; and
            // never for braces on an aggregate, where `T{e}` initialises
            // the first member ([dcl.init.list]/3.4).
            //
            // Not gated on `current_fn_`: unlike the ctor arm below it
            // mints no FullExpr local (the operand is at most
            // materialised by `apply_user_conversion`, as it already is
            // for `V g = s;`), so a default member initializer and a
            // namespace-scope initializer take it too — without it the
            // `!current_fn_` route below reaches the same refusal.
            if (!ctor && !pick.blocked_explicit
                && arg_irs.size() == 1
                && direct_init_reaches_conversion_fn(cls_type->class_def,
                                                     args)
                && convert_via_source_conversion_fn(
                       arg_irs[0], cls_type, n, ConvInit::Direct,
                       args.children.size() == 1 ? args.children[0].get()
                                                 : nullptr)) {
                return std::move(arg_irs[0]);
            }
            // #1278 — the DELETED best match, ahead of the body gate
            // below: `= delete` makes a body-less `CtorDecl`, which
            // that gate swallows as "not callable", so this builder
            // declined SILENTLY and the caller's aggregate fallback
            // wrote the elements into the fields and RAN. Exactly the
            // hole #1271 closed one route over, in
            // `build_global_ctor_construct`. Overload resolution has
            // already crowned this constructor ([over.match.list]
            // phase 2), so the program is ill-formed and the site says
            // so through the one `report_deleted_ctor_pick` body.
            // Narrow on purpose: only where the alternative is #1271's
            // loud refusal anyway (`brace_list_is_ctor_selection`), so
            // no program that compiles today can start being rejected
            // — this only replaces an unreadable Placeholder trap with
            // clang's own wording.
            //
            // Kept after #1265 handed the pick above to
            // `select_init_ctor`: the SELECTOR does not own this
            // diagnosis — each route gates the ctor IT crowned
            // (`build_class_ctor_call_block` and #1271's
            // `build_global_ctor_construct` both call
            // `report_deleted_ctor_pick` on `select_init_ctor`'s
            // result), so dropping the gate here would put this route
            // back to declining silently.
            if (callable_select::is_deleted_function(ctor)   // #1337
                && brace_list_is_ctor_selection(cls_type->class_def,
                                                args)) {
                report_deleted_ctor_pick(n, *ctor);
                return nullptr;
            }
            // Only route through the ctor-call path
            // when the picked ctor will have an
            // executable body — a user CtorDef
            // (body may still be unlowered at this
            // point, so probe the AST shape) or,
            // #466, a synthesized / filled
            // `= default` ctor that already carries
            // one. Pure declarations and body-less
            // defaulted ctors (e.g. `allocator<T>()`
            // from <memory>) would hit a "no body"
            // trap in the interp.
            if (ctor && ctor->ast_back) {
                const Node& cb = *ctor->ast_back;
                if ((cb.kind != NodeKind::CtorDef
                     || cb.is_defaulted)
                    && !ctor->body
                    && !ctor->has_pending_definition) {
                    ctor = nullptr;
                }
            } else if (ctor && !ctor->body) {
                ctor = nullptr;
            }
            if (ctor && current_fn_) {
                return emit_ctor_prvalue(n, cls_type, ctor, arg_irs, arg_asts,
                                         needs_conversion);
            }
        }
    }
    // #1271 — the ctor arm above is gated on `current_fn_`, because the
    // temp it mints is a FullExpr-policy LOCAL. A default member
    // initializer and a namespace-scope initializer have no function,
    // so `struct H { V m = V(5); };` picked its ctor and then dropped
    // it on the floor, falling into the aggregate leg below — a
    // POSITIONAL field write on a class with user-declared ctors, which
    // happened to agree with `V(int) : tag(5)` and hid the hole until
    // half (b) made that leg loud. `build_global_ctor_construct` is the
    // same phase-2 selector (`select_init_ctor`) with the ModuleStatic
    // temp those two contexts need; it is what the sibling NSDMI and
    // global routes already call.
    if (!current_fn_ && !has_designated && cls_type->class_def
        && class_has_declared_ctor(cls_type->class_def)) {
        std::vector<const Node*> arg_nodes;
        for (const auto& c : args.children) {
            if (c) arg_nodes.push_back(c.get());
        }
        if (auto out = build_global_ctor_construct(n, cls_type, arg_nodes,
                                                   ConvInit::Direct)) {
            // Inside a default member initializer's frame the object is a
            // full-expression temporary like the ctor arm's above
            // (`int i = S(9).get();` destroys it, [class.temporary]/4);
            // a consumer that adopts it revokes the registration as it
            // does there, and the frame's closer leaves out the slot
            // that IS the initialized member (`S s = S(9);`).
            if (ginit_full_expr_ && out->var_ref) {
                out->var_ref->is_temp = true;
                register_with_frame(out->var_ref);
            }
            return out;
        }
    }
    if (auto built = lower_class_construct(
            args, cls_type->class_def, cls_type)) {
        // #2300 T7c review r1 — `T()` (an EMPTY parenthesised list; no
        // constructor ran above) is value-initialisation, which for a
        // class without a user-provided default constructor is
        // zero-initialisation, padding included ([dcl.init]/9 → /6).
        // `T{}` is aggregate initialisation and leaves padding alone.
        if (args.kind == NodeKind::ArgList && args.children.empty()
            && built->kind == IrKind::Construct && !built->callee
            && built->class_ref)
            built->bool_value = true;
        if (args.kind != NodeKind::InitList && !lone_element_is_object_of(args, cls_type))
            keep_paren_bound_temps_short(*built, nullptr);
        return built;
    }
    // #865, real-site half — `lower_class_construct` builds a bare
    // rvalue `Construct` whose children are the member VALUES, so it
    // has nowhere to put a STATEMENT. The moment one member is a class
    // that a brace element must reach through a real constructor CALL
    // (`class_needs_ctor_call` in `lower_aggregate_element`) it gives
    // up, and the whole `T{…}` became
    // `Placeholder "call target unresolved"`.
    //
    // The DECLARATION spelling of the identical initialisation has had
    // the answer all along: `build_class_brace_init_block` default-
    // initialises the object and then emits one statement per element,
    // routing a ctor-needing member through `emit_member_ctor_call`.
    // So `U u{1, {}, 3}` and `U u{1, {7}, 3}` ran while
    // `U u = U{1, {}, 3}` and `U u = U{1, {7}, 3}` trapped — one
    // initialisation, two answers, decided purely by spelling.
    //
    // Give the prvalue the same machinery over a materialised temp and
    // hand it back as the `ExprBlock`-yielding-its-own-temp shape this
    // function already returns for the initializer_list ctor route —
    // the shape `elide_prvalue_into` recognises, so `T t = T{…};` still
    // elides the copy, and the shape `bind_ref` binds in place rather
    // than copying (#853).
    //
    // This runs ONLY after `lower_class_construct` has declined, i.e.
    // strictly where the old code emitted a Placeholder and the program
    // could not run at all — it cannot change a shape that lowers
    // today. This is what makes the real reported site work:
    // `uw_ = Unwind{Unwind::Throw, e.value, {}, e.type};`, whose `{}`
    // targets a `std::string_view` member — a class with a
    // user-declared default constructor, so the value-init constant
    // added to `lower_aggregate_element` does not apply to it and only
    // a real ctor call is correct.
    if (current_fn_) {
        // #1050 B8 step 1 — the ONE site that holds an uncommitted
        // slot: `make_temp_slot` mints it nameless and undrawn, and
        // `commit_temp` below names, files and registers it. See the
        // paragraph that follows for why the order matters.
        auto var = make_temp_slot(cls_type, n);
        // NAME AND NUMBER THIS TEMP ONLY ON COMMIT, below. Hold the
        // owning `unique_ptr` across the builder call and commit
        // nothing until the builder has: `var.get()` is address-stable,
        // so the raw `Variable*` the builder embeds in the IR stays
        // valid whether or not we end up keeping it, and
        // `Variable::name` is never read during lowering (it is written
        // at the 17 temp-allocation sites and read only by
        // src/ir/dump.cpp:194,241 and one cps_interp diagnostic), so
        // naming afterwards is safe.
        //
        // Naming after the call is the ONE ordering that is both
        // leak-free and unique, and both halves were learned the hard
        // way:
        //
        //  * Committing the local BEFORE the call leaks. This route is
        //    reached at EVERY `lower_class_construct` refusal — the
        //    issue counts 706 such sites in the self-hosting corpus —
        //    and most of those are refusals `build_class_brace_init_
        //    block` declines too (over-long list, unknown designator,
        //    an element that does not lower). An early push left one
        //    dead frame slot behind on every one of them and the bumped
        //    counter renumbered every later temp in the same function.
        //    Runtime-inert (no `VarDecl` and no dtor is emitted for an
        //    unreferenced local, so there is nothing to double-free)
        //    but it moved the emitted IR of programs this patch does
        //    not otherwise touch: it was the sole cause of all 47 std
        //    `--dump-tree-ir` differences the first cut produced, each
        //    a lone `(Local __tmp_N (Struct …))`.
        //
        //  * RESERVING the number before the call and advancing it
        //    after — the obvious fix for the leak — collides instead.
        //    The builder lowers this list's ELEMENTS, and an element
        //    that is itself a `T{…}` prvalue takes this same fallback
        //    and allocates its own temp during the call; reading a
        //    counter that has not advanced hands the outer and the
        //    inner temp the SAME name. `B b = B{ A{1, {}}, {} };` gave
        //    two `(Local __tmp_2 …)` of different types in one function
        //    and four textually ambiguous `(VarRef __tmp_2)`. Harmless
        //    at runtime (the interpreter binds by `Variable*`, not by
        //    name) but it corrupts `--dump-tree-ir`, which is step 2 of
        //    the CLAUDE.md debugging protocol.
        //
        // Taking the number strictly on the success path is the only
        // order with neither problem, and it restores the invariant the
        // other 16 temp sites in src/ir hold: a `temp_counter_` value
        // is consumed by exactly one surviving `Variable`.
        Variable* tmp = var.get();
        if (auto blk = build_class_brace_init_block(n, tmp, args)) {
            // Register for scope-exit destruction only once the
            // builder has committed, so a failed build can't leave a
            // never-constructed local behind for the dtor pass to walk
            // — same order as the initializer_list route above, and
            // `FullExpr` is exactly that name+file+register sequence.
            if (args.kind != NodeKind::InitList) keep_paren_bound_temps_short(*blk, tmp);
            commit_temp(std::move(var), SlotPolicy::FullExpr);
            auto eb = make_node(IrKind::ExprBlock, n);
            eb->type = cls_type;
            for (auto& ch : blk->children) {
                eb->children.push_back(std::move(ch));
            }
            auto vr = make_node(IrKind::VarRef, n);
            vr->var_ref = tmp;
            vr->type = cls_type;
            eb->children.push_back(std::move(vr));
            return eb;
        }
    }
    return nullptr;
}

Function* Lowerer::repick_call_operator(Class* cls, const Node& n) {
    if (!cls) return nullptr;
    if (n.children.size() < 2 || !n.children[1]
        || n.children[1]->kind != NodeKind::ArgList) {
        return nullptr;
    }
    std::vector<Function*> hits =
        callable_select::repick_candidates(cls, std::string_view("operator()"));
    if (hits.size() < 2) return nullptr;
    const Node& args_ast = *n.children[1];
    std::vector<TypePtr> arg_types;
    std::vector<std::vector<TypePtr>> list_elem_types;
    SemanticBindingVeto veto;
    prelower_repick_args(args_ast, arg_types, list_elem_types, &veto);
    return callable_select::repick_method_by_score(
            module_->target.info, hits, args_ast, arg_types, /*has_implicit_this=*/true,
        &list_elem_types, &veto);
}

void Lowerer::prelower_repick_args(
    const Node& args_ast, std::vector<TypePtr>& arg_types,
    std::vector<std::vector<TypePtr>>& list_elem_types,
    SemanticBindingVeto* veto_out) {
    arg_types.clear();
    list_elem_types.clear();
    arg_types.reserve(args_ast.children.size());
    list_elem_types.resize(args_ast.children.size());
    std::vector<const Node*> veto_args;
    std::vector<IrNodePtr> veto_keep;
    if (veto_out) {
        veto_args.reserve(args_ast.children.size());
        veto_keep.reserve(args_ast.children.size());
    }
    for (std::size_t i = 0; i < args_ast.children.size(); ++i) {
        const Node* a = args_ast.children[i].get();
        if (!a) {
            arg_types.push_back(nullptr);
            if (veto_out) {
                veto_args.push_back(nullptr);
                veto_keep.push_back(nullptr);
            }
            continue;
        }
        IrNodePtr lowered = lower_expr(*a);
        arg_types.push_back(lowered ? lowered->type : nullptr);
        if (veto_out) {
            veto_args.push_back(a);
            veto_keep.push_back(std::move(lowered));
        }
        if (a->kind != NodeKind::InitList) continue;
        for (const auto& e : a->children) {
            TypePtr et = nullptr;
            if (e && e->kind != NodeKind::InitList) {
                IrNodePtr le = lower_expr(*e);
                et = le ? le->type : nullptr;
            }
            list_elem_types[i].push_back(et);
        }
    }
    if (veto_out) {
        std::vector<const IrNode*> irs;
        irs.reserve(veto_keep.size());
        for (const IrNodePtr& ir : veto_keep) irs.push_back(ir.get());
        *veto_out = binding_veto(veto_args, irs);
    }
}

// #1706 — [expr.type.conv]/2: `T(x)` with ONE operand is the cast
// expression `(T)x`, so for a builtin `T` it must yield a `T` VALUE.
// Two steps, in this order.
//
// (1) `read_scalar_referent`: a Reference-typed operand whose referent
//     is a scalar (bool / int / floating / pointer) is read down to
//     that value.
//     Which read that takes is `reads_through_reference`: an operand
//     `to_rvalue` wrapped (a reference local, a by-reference closure
//     field, `*p`, `a[i]`, `s.r`, a call returning `T&` such as
//     `v[i]` / `get()`) is already read THROUGH the
//     reference by `LValueToRValue`, so it only loses the Reference
//     label; a genuine reference-valued rvalue (`static_cast<T&&>(e)`
//     — an `AddrOf` whose payload is the bound `Value*`, CB-92;
//     `carries_bound_address`) gets the explicit `Deref`, and any
//     other Reference-labelled value (an over-typed `k + 1`) is only
//     relabelled. Before, only `LValueToRValue(VarRef)` was
//     exempt from the Deref, so a by-reference capture's referent int
//     was dereferenced ("null pointer deref"), and the exempt arm
//     returned the operand with its Reference type unconverted
//     (`bool(kr)` over `int& kr = 5` read 5).
//
// (2) The referent value is CONVERTED to `target`, never relabelled,
//     whenever the representation changes — the same decisions the
//     `(T)x` / `static_cast<T>(x)` arm of lower_expr.cpp makes:
//     int <-> floating, bool <-> int, int width / signedness, pointer
//     -> int, pointer -> bool ([conv.bool], a null test). A relabel kept the operand's payload, so `bool(300)`
//     stayed 300 and `char(300)` stayed 300 even for a plain `int`.
//     Anything else (same kind and width, pointer -> pointer, a class
//     operand no conversion function reached) keeps the old restamp.
IrNodePtr Lowerer::read_scalar_referent(IrNodePtr inner, const Node& n) {
    if (!inner || !inner->type
        || inner->type->kind != TypeKind::Reference) {
        return inner;
    }
    TypePtr referent = inner->type->pointee;
    if (!referent
        || (referent->kind != TypeKind::Bool
            && referent->kind != TypeKind::Int
            && referent->kind != TypeKind::Float
            && referent->kind != TypeKind::Pointer)) {
        return inner;
    }
    (void)n;
    return referent_value(std::move(inner));
}

// #698 / #2160 — see lower_internal.h. Moved out of the direct
// BuiltinType leg so the alias-routed leg (`using L = long; L(s)`)
// asks the SAME question; before, that leg restamped the class object
// as the scalar.
TypePtr Lowerer::functional_cast_conversion_dst(TypePtr operand_t,
                                                TypePtr target_type,
                                                const Node& n,
                                                const Node* fc_tid,
                                                const Node* operand_ast) {
    if (!operand_t || !is_scalar_kind(target_type)) return nullptr;
    TypePtr ct = operand_t;
    if (ct->kind == TypeKind::Reference && ct->pointee) ct = ct->pointee;
    if (ct->kind != TypeKind::Struct || !ct->class_def) return nullptr;
    // H5 r1 — [over.match.conv]/1 for a direct-initialisation
    // ([expr.type.conv]/2): the ONE pick the emitter asks
    // (`pick_class_scalar_conversion` — the class's and its bases'
    // functions, an `explicit` one only when it yields `target_type`
    // itself, a conversion template deduced for it, the operand's
    // constness and category from `operand_ast`). A viable OR an
    // ambiguous set answers `target_type`: `apply_user_conversion`
    // runs the conversion to it (and reports the ambiguity); none
    // leaves the old restamp behaviour alone.
    Class* src_cls = ct->class_def;
    const Node& opnd = operand_ast ? *operand_ast : n;
    const callable_select::ScalarConversionPick p =
        pick_class_scalar_conversion(
            src_cls, target_type, /*allow_explicit=*/true,
            operand_ast ? ast_receiver_is_const(*operand_ast) : false,
            operand_ast ? conversion_source_category(nullptr, opnd) : 0,
            fc_tid, n);
    return (p.fn || p.ambiguous) ? target_type : nullptr;
}

IrNodePtr Lowerer::finish_scalar_functional_cast(IrNodePtr inner,
                                                 TypePtr target,
                                                 const Node& n) {
    IrNodePtr out = convert_in_functional_cast(std::move(inner), target, n);
    if (out) out->from_cast = true;
    return out;
}

IrNodePtr Lowerer::convert_in_functional_cast(IrNodePtr inner, TypePtr target, const Node& n) {
    inner = read_scalar_referent(std::move(inner), n);
    if (inner->type && inner->type->kind == TypeKind::Reference) {
        // A non-scalar referent (a class operand no conversion
        // function reached): the pre-#1706 shape, unchanged —
        // CB-92's Deref for a reference-valued rvalue, the operand
        // itself otherwise.
        if (reads_through_reference(*inner)) return inner;
        auto deref = make_node(IrKind::UnaryOp, n);
        deref->un_op = UnOp::Deref;
        deref->type = inner->type->pointee;
        deref->children.push_back(std::move(inner));
        auto lvr = make_node(IrKind::LValueToRValue, n);
        lvr->type = target;
        lvr->children.push_back(std::move(deref));
        return lvr;
    }
    const TypePtr from = inner->type;
    const auto kind_is = [](TypePtr t, TypeKind k) {
        return t && t->kind == k;
    };
    const bool from_int = kind_is(from, TypeKind::Int);
    const bool from_bool = kind_is(from, TypeKind::Bool);
    const bool from_fp = kind_is(from, TypeKind::Float);
    const bool to_int = kind_is(target, TypeKind::Int);
    const bool to_bool = kind_is(target, TypeKind::Bool);
    const bool to_fp = kind_is(target, TypeKind::Float);
    const bool needs_convert =
        (to_fp && (from_int || from_bool))
        || ((to_int || to_bool) && from_fp)
        || (to_int && from_bool)
        || (to_bool && from_int)
        // `T(p)` is `(T)p` ([expr.type.conv]/2): relabelled, the operand
        // stayed a pointer in a larger expression, `Size(p) % 16`.
        || ((to_bool || to_int) && kind_is(from, TypeKind::Pointer))
        || (kind_is(target, TypeKind::Pointer) && from_int)
        // Any change of integer TYPE (#2300 T3 review B1): the
        // executor computes with the VALUE's type, which the relabel
        // below cannot reach — `unsigned(e)` of an `enum { a = 1 }`
        // (stored in `unsigned int`, promoting to `int`) has to carry
        // `unsigned int`, and `E1(u)` the enumeration's promotion.
        || (to_int && from_int && from != target)
        // #1834 — fp -> fp: `float(d)` rounds to single precision at
        // the backend's Convert (a relabel kept every bit of the
        // double). #2300 T5: of the SAME kind too — a cast removes any
        // extra range and precision an evaluation method above 0 left
        // in the value (C 6.3.1.8/2, [expr.pre]/6): `double(1.0 / 3)`
        // under i386's FLT_EVAL_METHOD 2 is a binary64 value.
        || (to_fp && from_fp);
    if (needs_convert) {
        auto cv = make_node(IrKind::Convert, n);
        cv->type = target;
        cv->children.push_back(std::move(inner));
        return cv;
    }
    inner->type = target;
    return inner;
}

// The one declaration the unqualified `name` finds; null when there is another one, or none.
// [temp.dep]/3: a member of a base that was DEPENDENT in the pattern (`B<T>`, now `B<int>`) is not
// what it names.
static const Declaration* named_in_definition(SymbolTable& st, Scope* from, const Node& name) {
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = from;
    req.tu = name.tu_index;
    req.definition_context = true;
    const LookupResult res = lookup_visible_at(st, req, name.tu_order);
    return res.candidates.size() == 1 ? res.candidates.front() : nullptr;
}

// The VARIABLE a qualified callee `A::B::v` names, walked through the
// symbol table by NAME (the QualifiedName's own `resolved_decl` is the
// functor's `operator()`, not the variable). Fills `recv_var` for a
// local and `recv_global` for a namespace-scope / static-member one;
// both stay null when the path does not end at a lowered variable.
// Shared by the pinned-target receiver synthesis and the functor
// dispatch of an unresolved target (#1888).
// #1888 round 2 (hoisted for #1940) — the receiver a bare-name
// call-through-object callee denotes: the declaration UNQUALIFIED
// LOOKUP finds ([basic.lookup.unqual]/1), mapped to its storage. A
// block-scope variable declared after the call is not visible yet
// ([basic.scope.pdecl]); `::fn` starts at the global namespace. A
// declaration this body holds no storage for (a member, a capture)
// gives no receiver — never a climb past it to a hidden outer one.
void Lowerer::find_unqualified_receiver(const Node& callee,
                                        Variable*& recv_var,
                                        GlobalVar*& recv_global) {
    Scope* from = current_scope_;
    for (int hop = 0; from && hop < 64; ++hop) {
        LookupRequest req;
        req.path = {callee.text};
        req.from_scope = from;
        req.kind = LookupKind::Ordinary;
        req.tu = callee.tu_index;
        // #1940 r2 — [temp.dep]/3: a member of a base that was DEPENDENT in the
        // pattern (`B<T>`, now `B<int>`) is not what an unqualified name names.
        req.definition_context = true;
        apply_global_qualifier(st_, callee, req);
        const LookupResult res =
            lookup_visible_at(st_, req, callee.tu_order);
        from = nullptr;
        for (const Declaration* d : res.candidates) {
            if (!d || d->kind != DeclKind::Variable) continue;
            const Scope* os = d->owning_scope;
            if (os && (os->kind == ScopeKind::Block
                       || os->kind == ScopeKind::Function)
                && d->ast_node && d->ast_node->tu_order
                && callee.tu_order
                && d->ast_node->tu_order > callee.tu_order) {
                from = os->parent;   // not declared yet
                break;
            }
            auto it = var_map_.find(d);
            if (it != var_map_.end()) {
                recv_var = it->second;
            } else {
                auto gv = global_var_map_.find(d);
                if (gv != global_var_map_.end()) {
                    recv_global = gv->second;
                }
            }
            break;
        }
    }
}

void Lowerer::find_qualified_receiver(const Node& callee,
                                      Variable*& recv_var,
                                      GlobalVar*& recv_global) {
    // The resolver keeps the object on the last name of `ns::func(args)`.
    if (!callee.children.empty() && callee.children.back()) {
        const Declaration* const d = callee.children.back()->resolved_decl;
        if (d && d->kind == DeclKind::Variable) {
            if (const auto it = var_map_.find(d); it != var_map_.end()) {
                recv_var = it->second;
                return;
            }
            if (const auto it = global_var_map_.find(d); it != global_var_map_.end()) {
                recv_global = it->second;
                return;
            }
        }
    }
    // Otherwise walk the QualifiedName path through the symbol
    // table to find the receiver Variable. CB-102.
    //
    // CB-202: a member of a class in namespace `outer`
    // can refer to `inner::func(...)` when `inner` is
    // visible from `outer` (inline child, parent
    // namespace, etc.). Anchoring the walk at the
    // global root only matches absolutely-qualified
    // paths and misses these. Anchor instead at the
    // first scope along the parent chain that contains
    // a direct match for the first NameRef.
    Scope* cur = nullptr;
    std::size_t first_component = 0;
    if (!callee.children.empty()
        && callee.children.front()
        && callee.children.front()->kind == NodeKind::NameRef) {
        std::string_view head =
            callee.children.front()->text;
        for (Scope* s = current_scope_; s != nullptr;
             s = s->parent) {
            if (s->find_direct(head)) {
                cur = s;
                break;
            }
        }
        if (!cur) {
            cur = const_cast<Scope*>(&st_.root());
        }
    } else if (callee.children.size() >= 2 && callee.children.front()
               && callee.children.front()->kind == NodeKind::TemplateId) {
        // #1888 — a class-template SPECIALIZATION head: `TS<int>::fn()`,
        // `ns::TS<int>::fn()` (the namespace path sits inside the
        // TemplateId). A TemplateId has no name to `find_direct`, and
        // the declaration a by-name walk would reach is the PRIMARY's
        // member, which owns no storage — each instance files its own
        // static data members (`collect_static_data_members`). Name the
        // instance the way every other TemplateId qualifier does
        // (`class_for_qualifier`, #581 / #926) and walk on from ITS
        // scope, whose `fn` is the instance's GlobalVar.
        if (Class* cls = class_for_qualifier(*callee.children.front())) {
            if (cls->ast_back) cur = st_.scope_for(cls->ast_back);
        }
        first_component = 1;
    }
    // #1850 — a component after a CLASS is a qualified class-member
    // lookup ([class.qual]/1, [class.member.lookup]): a member the class
    // does not declare itself is found in its bases, so `SD::sfn` with
    // `struct SD : S {}` names `S::sfn`. `find_direct` alone missed it
    // and the call ran `operator()` with no receiver at all.
    std::vector<Declaration*> inherited;
    auto member_hit = [&inherited](const Scope* s, std::string_view name)
            -> const std::vector<Declaration*>* {
        const std::vector<Declaration*>* hit = s->find_direct(name);
        if (hit && !hit->empty()) return hit;
        if (s->kind != ScopeKind::Class || !s->owning_decl) return hit;
        bool ambiguous = false;
        inherited.clear();
        collect_class_base_members(s->owning_decl, name, inherited, ambiguous);
        if (ambiguous || inherited.empty()) return hit;
        return &inherited;
    };
    for (std::size_t i = first_component; cur && i + 1 < callee.children.size(); ++i) {
        const Node* c = callee.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) {
            cur = nullptr;
            break;
        }
        const auto* hit = member_hit(cur, c->text);
        if (!hit) { cur = nullptr; break; }
        Scope* next = nullptr;
        for (const Declaration* cand : *hit) {
            if (cand && cand->introduced_scope) {
                next = cand->introduced_scope;
                break;
            }
        }
        if (!next) {
            // #1888 — a component that names a class through an ALIAS
            // (`using A = TS<int>; A::fn()`): the alias introduces no
            // scope, the class it denotes does. Lower the component as
            // a type in the scope the walk stands in — the bootstrap
            // `lower_qualified_name` uses for the same qualifier.
            Scope* saved_scope = current_scope_;
            current_scope_ = cur;
            TypePtr t = lower_type(*c);
            current_scope_ = saved_scope;
            if (t && t->kind == TypeKind::Struct && t->class_def
                && t->class_def->ast_back) {
                next = st_.scope_for(t->class_def->ast_back);
            }
        }
        if (!next) { cur = nullptr; break; }
        cur = next;
    }
    if (cur && !callee.children.empty()
        && callee.children.back()
        && callee.children.back()->kind == NodeKind::NameRef) {
        const auto* hit = member_hit(cur, callee.children.back()->text);
        if (hit) {
            for (Declaration* cand : *hit) {
                if (!cand) continue;
                if (cand->kind != DeclKind::Variable) continue;
                auto it = var_map_.find(cand);
                if (it != var_map_.end()) {
                    recv_var = it->second;
                    break;
                }
                auto git = global_var_map_.find(cand);
                if (git != global_var_map_.end()) {
                    recv_global = git->second;
                    break;
                }
            }
        }
    }
}

// Wave d08 (#1452) — declaration comment in lower_internal.h. Every
// class declares a copy and a move assignment operator, implicitly when
// the user does not ([class.copy.assign]/2, /4), so `B::operator=(o)`
// names one even for `struct B { int v; };` — but no resolver ever sees
// an implicit member, and a trivial pair has no ir::Function at all
// ([class.copy.assign]/12: a bitwise copy). The same ONE predicate the
// operator spelling `b = o` asks selects it here: Call → the synthesized
// memberwise operator, Trivial → the store into the `B` subobject, whose
// lvalue is the call's value ([class.copy.assign]/14 returns `*this`),
// Deleted → the refusal.
IrNodePtr Lowerer::lower_implicit_assign_by_name(const Node& n, IrNodePtr& obj,
                                                 Class* cls) {
    if (!obj || !obj->type || !cls || n.children.size() < 2
        || !n.children[1] || n.children[1]->kind != NodeKind::ArgList
        || n.children[1]->children.size() != 1
        || !n.children[1]->children[0]) {
        return nullptr;
    }
    auto struct_class = [](TypePtr t) -> Class* {
        while (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
        return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
    };
    auto is_cls_or_derived = [&](Class* c) {
        if (!c) return false;
        if (c == cls) return true;
        std::vector<std::size_t> path;
        bool ambiguous = false;
        return path_to_subobject(c, cls, path, ambiguous) && !ambiguous;
    };
    if (!is_cls_or_derived(struct_class(obj->type))) return nullptr;
    const Node& arg_ast = *n.children[1]->children[0];
    if (arg_ast.kind == NodeKind::InitList
        || arg_ast.kind == NodeKind::PackExpansion) {
        return nullptr;
    }
    IrNodePtr rhs = lower_expr(arg_ast);
    if (!rhs || !is_cls_or_derived(struct_class(rhs->type))) return nullptr;
    const AssignRhsCategory cat = assign_rhs_category(arg_ast);
    Function* op = nullptr;
    const AssignVerdict v = class_assign_op(cls, cat, &op);
    if (v == AssignVerdict::Call
        && (!op || op->params.size() != 2 || !op->params[1]
            || !op->params[1]->type)) {
        return nullptr;
    }
    if (v == AssignVerdict::Deleted) {
        return op ? refuse_deleted_assign(n, *op)
                  : refuse_deleted_assign(n, *cls,
                                          cat == AssignRhsCategory::Rvalue,
                                          /*always_placeholder=*/true);
    }
    const TypePtr cls_t = module_->types.struct_of(cls);
    IrNodePtr lhs = materialize_if_class_prvalue(std::move(obj), n);
    if (struct_class(lhs->type) != cls) slice_to_base_subobject(lhs, cls_t, n);
    if (v == AssignVerdict::Call) {
        auto addr = make_node(IrKind::UnaryOp, n);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(cls_t);
        addr->children.push_back(std::move(lhs));
        auto call = make_node(IrKind::Call, n);
        call->callee = op;
        call->type = op->return_type;
        call->children.push_back(std::move(addr));
        call->children.push_back(pass_arg(std::move(rhs), op->params[1]->type,
                                          arg_ast, InitCategory::AsWritten,
                                          op, 1));
        ++assign_leg_calls_;
        return call;
    }
    if (struct_class(rhs->type) != cls) slice_to_base_subobject(rhs, cls_t, arg_ast);
    auto out = make_node(IrKind::Assign, n);
    out->children.push_back(std::move(lhs));
    out->children.push_back(to_rvalue(std::move(rhs)));
    out->type = out->children[0]->type;
    own_assign_trivial(*out, cls, cat);
    return store_into_held_object(std::move(out), n);
}

IrNodePtr Lowerer::lower_call_expr(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "call-expr missing parts");
    if (n.children[0] && n.children[0]->volatile_receiver_unviable) {
        const char* message = "no viable member function for volatile object";
        if (deleted_call_reported_.insert(NodeKey{n.children[0].get()}).second)
            report_lowering_error(diag_loc(*n.children[0]), message);
        return placeholder(n, message);
    }
    if (n.children[0] && diagnose_dependent_base_name(*n.children[0], true))
        return placeholder(n, "unqualified dependent base call");
    // #2235 — the instance-body twin of the resolve walk's "too many
    // template arguments" verdict, reported only for a body that is
    // actually lowered (an unused eagerly-instantiated member is not).
    if (const Node* c = n.children[0].get()) {
        const Node* stamped = c;
        if (c->kind == NodeKind::MemberAccess && c->children.size() == 2) {
            stamped = c->children[1].get();
        }
        // Under an `if constexpr` both arms are lowered while the
        // condition is unfolded, and one of them is a DISCARDED statement
        // (`if constexpr (requires { f<T, T>(t); }) return f<T, T>(t);`):
        // silent there, as the L6 r2 class-comparison diagnostic is.
        if (stamped && stamped->excess_template_args_accepted
            && constexpr_if_depth_ == 0) {
            // Spelled like the resolve walk's verdict for the same call.
            std::string name;
            std::size_t given = 0;
            if (stamped->kind == NodeKind::TemplateId
                && stamped->children.size() >= 2 && stamped->children[0]
                && stamped->children[1]) {
                given = stamped->children[1]->children.size();
                const Node& head = *stamped->children[0];
                if (head.kind == NodeKind::NameRef) {
                    name = std::string(head.text);
                } else if (head.kind == NodeKind::QualifiedName) {
                    for (const auto& c : head.children) {
                        if (!c || c->text.empty()) continue;
                        if (!name.empty()) name += "::";
                        name += std::string(c->text);
                    }
                }
            }
            const std::string message = "no matching function for call to '"
                + name + "': too many template arguments ("
                + std::to_string(given) + " given, at most "
                + std::to_string(stamped->excess_template_args_accepted - 1)
                + " accepted)";
            if (deleted_call_reported_.insert(NodeKey{stamped}).second)
                report_lowering_error(diag_loc(*stamped), message);
            return placeholder(n, message);
        }
        // refbind S4 (#2273) — the instance-body twin of the resolve
        // walk's "no matching function" verdict: every candidate was
        // PROVEN non-viable (a forbidden reference binding, an argument
        // no conversion reaches, too many arguments, an object the
        // implicit object parameter cannot bind). Reported only for a
        // body that is actually lowered, and never re-picked by name
        // (`repick_method_by_score`, the ordinary-lookup pin). #2906
        // B2 — inside an `if constexpr` arm only when that arm is
        // proven taken (`cx_arm_proven_live`): an arm the condition
        // selects is instantiated, so its call is checked
        // ([stmt.if]/2), and "inside some `if constexpr`" is no proof
        // of being discarded.
        if (stamped && stamped->call_proven_unviable
            && cx_arm_proven_live()) {
            std::string name;
            const Node* spelled = stamped;
            if (spelled->kind == NodeKind::TemplateId
                && !spelled->children.empty() && spelled->children[0]) {
                spelled = spelled->children[0].get();
            }
            if (spelled->kind == NodeKind::NameRef) {
                name = std::string(spelled->text);
            } else if (spelled->kind == NodeKind::QualifiedName) {
                for (const auto& q : spelled->children) {
                    if (!q || q->text.empty()) continue;
                    if (!name.empty()) name += "::";
                    name += std::string(q->text);
                }
            }
            const std::string message = std::string("no matching ")
                + (c->kind == NodeKind::MemberAccess ? "member " : "")
                + "function for call to '" + name
                + "': no candidate can accept the arguments";
            if (deleted_call_reported_.insert(NodeKey{stamped}).second)
                report_body_error(*stamped, message,
                                  stamped->unviable_needs_use_proof);
            return placeholder(n, message);
        }
    }
    // #2260 — retain casts on callable expressions: erasing a cast to
    // dispatch as `name(args)` loses the receiver's cv/ref category.
    const Node& callee = *n.children[0];
    const Declaration* selected = n.resolved_decl ? n.resolved_decl : callee.resolved_decl;
    if (selected && constexpr_if_depth_ == 0 && !written_elsewhere()
        && selected_member_provably_inaccessible(st_, callee, *selected, current_scope_)) {
        report_lowering_error(diag_loc(callee), "call to inaccessible member '"
            + std::string(selected->name) + "'");
        return placeholder(n, "inaccessible member call");
    }


    // C-style cast parsed as a call: `(T)(arg)` and `(T)(a - b)` etc.
    // The parser can't tell `(NameRef)(args)` apart from a real call
    // through a parenthesised expression, so it produces
    // `CallExpr(ParenExpr(TypeName), ArgList(...))`. When the inner
    // resolves to a type Decl (TypeAlias / Type) the only legal
    // reading is a functional cast — re-dispatch by synthesising a
    // CastExpr-style lowering: peel the ParenExpr and recurse with
    // the bare type as callee. Restricting to type-resolved inners
    // keeps real `(callable)(args)` paths intact. CB-124.
    if (callee.kind == NodeKind::ParenExpr
        && callee.children.size() == 1
        && callee.children[0]
        && (callee.children[0]->kind == NodeKind::NameRef
             || callee.children[0]->kind == NodeKind::QualifiedName
             || callee.children[0]->kind == NodeKind::TemplateId
             || callee.children[0]->kind == NodeKind::BuiltinType)) {
        const Node& inner_callee = *callee.children[0];
        bool is_type = (inner_callee.kind == NodeKind::BuiltinType);
        if (!is_type) {
            const Declaration* d = inner_callee.resolved_decl;
            if (!d && inner_callee.kind == NodeKind::QualifiedName
                && !inner_callee.children.empty()
                && inner_callee.children.back()) {
                d = inner_callee.children.back()->resolved_decl;
            }
            if (d && (d->kind == DeclKind::Type
                       || d->kind == DeclKind::TypeAlias)) {
                is_type = true;
            }
        }
        if (is_type) {
            auto synth = std::make_unique<Node>();
            synth->kind = NodeKind::CallExpr;
            synth->start_loc = n.start_loc;
            synth->end_loc = n.end_loc;
            synth->children.push_back(deep_copy(inner_callee));
            synth->children.push_back(deep_copy(*n.children[1]));
            // #440 — the emitted IR keeps AST pointers into this
            // rewrite, so it must be arena-owned.
            return lower_call_expr(own_synth_node(std::move(synth)));
        }
    }

    // #611 — `(obj.*pf)(args)` / `(ptr->*pf)(args)`: a call through a
    // pointer to member FUNCTION: the indirect-call shape (`callee ==
    // nullptr`, children[0] = the member pointer expression) with the
    // receiver's address handed over as an explicit first argument —
    // `int_value = 1` tells the interpreter not to seed a `this` of its
    // own, and to add the member pointer's `this` adjustment to it (#2300
    // T7c-2a: the value is a `MemberPtr`, `{function, adjustment}`).
    {
        const Node* pm_callee = &callee;
        while (pm_callee->kind == NodeKind::ParenExpr
               && pm_callee->children.size() == 1
               && pm_callee->children[0]) {
            pm_callee = pm_callee->children[0].get();
        }
        // An overloaded `->*` yields what is called.
        if (pm_callee->kind == NodeKind::BinaryOp && !pm_callee->resolved_decl
            && pm_callee->children.size() >= 2
            && (pm_callee->punct_id == PunctuatorId::DotStar
                 || pm_callee->punct_id == PunctuatorId::ArrowStar)) {
            const Node* mpt = nullptr;
            NodePtr mpt_owner =
                member_pointer_type_of(*pm_callee->children[1], mpt);
            Class* cls = mpt ? class_for_qualifier(*mpt->children[1])
                             : nullptr;
            // #3015 — a pointer to member FUNCTION by its pointee's TYPE:
            // `typedef int Fn(int); Fn S::* pm` spells it through a name.
            TypePtr pointee_t =
                cls && mpt->children[0]->kind != NodeKind::FunctionType
                    ? lower_type(*mpt->children[0]) : TypePtr{};
            if (cls && (mpt->children[0]->kind == NodeKind::FunctionType
                        || (pointee_t && pointee_t->kind == TypeKind::Function))) {
                IrNodePtr fn_ir =
                    to_rvalue(lower_expr(*pm_callee->children[1]));
                // #828 — a member pointer reached through a
                // REFERENCE carries `Reference(Pointer(Function))`,
                // and the indirect-call shape below wants the
                // pointer itself. That is the spelling an invoker
                // uses for its callable: `template<class F> R h(F& f,
                // C& o) { return (o.*f)(); }` — the shape
                // `std::function`'s holder needs. Read through the
                // reference exactly as the ordinary
                // function-pointer leg further down does (#620);
                // without it the guard missed and the call lowered
                // to a Placeholder.
                if (fn_ir && fn_ir->type
                    && fn_ir->type->kind == TypeKind::Reference
                    && fn_ir->type->pointee
                    && fn_ir->type->pointee->kind == TypeKind::Pointer
                    && fn_ir->type->pointee->pointee
                    && fn_ir->type->pointee->pointee->kind
                           == TypeKind::Function) {
                    fn_ir->type = fn_ir->type->pointee;
                }
                IrNodePtr obj = lower_expr(*pm_callee->children[0]);
                if (obj && reject_invalid_member_pointer_receiver(*pm_callee, *obj, *cls))
                    return placeholder(n, "invalid member-pointer receiver");
                IrNodePtr this_ir;
                if (pm_callee->punct_id == PunctuatorId::ArrowStar) {
                    this_ir = to_rvalue(std::move(obj));
                } else {
                    obj = materialize_if_class_prvalue(std::move(obj), *pm_callee);
                    auto addr = make_node(IrKind::UnaryOp, *pm_callee);
                    addr->un_op = UnOp::AddrOf;
                    addr->type = module_->types.pointer_to(
                        module_->types.struct_of(cls));
                    addr->children.push_back(std::move(obj));
                    this_ir = std::move(addr);
                }
                if (fn_ir && this_ir && fn_ir->type
                    && fn_ir->type->kind == TypeKind::Pointer
                    && fn_ir->type->pointee
                    && fn_ir->type->pointee->kind == TypeKind::Function) {
                    auto out = make_node(IrKind::Call, n);
                    out->callee = nullptr;
                    out->int_value = 1;
                    out->type = fn_ir->type->pointee->return_type;
                    // The object is evaluated first ([expr.mptr.oper]/4), and
                    // the executors take the pointer first.
                    if (this_ir->type && !(result_lend::pure_place(*fn_ir)
                                           && result_lend::pure_place(*this_ir))) {
                        const TypePtr pt = this_ir->type;
                        this_ir = make_materialize(std::move(this_ir), pt, *pm_callee);
                        if (this_ir && this_ir->kind == IrKind::Materialize && this_ir->var_ref) {
                            auto kept = make_node(IrKind::VarRef, *pm_callee);
                            kept->var_ref = this_ir->var_ref;
                            kept->type = pt;
                            fn_ir = sequence_discarded(std::move(this_ir), std::move(fn_ir), *pm_callee);
                            this_ir = to_rvalue(std::move(kept));
                        }
                    }
                    out->children.push_back(std::move(fn_ir));
                    out->children.push_back(std::move(this_ir));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
            }
        }
    }

    // Free call (or static-resolved member call) via NameRef.
    // TemplateId callees (`f<args>(call_args)`) share the path —
    // `resolve_callee` has pinned `resolved_decl` on both the
    // TemplateId itself and its inner NameRef, so the standard
    // NameRef-style lookup uses the inner one. QualifiedName
    // callees (`std::meta::identifier_of(r)`) also share the
    // path — `resolve_callee` pins `resolved_decl` on the
    // QualifiedName and its leaf NameRef child.
    if (callee.kind == NodeKind::NameRef
        || callee.kind == NodeKind::TemplateId
        || callee.kind == NodeKind::QualifiedName) {
        // Two-pass refactor (slice 2): consult the binding-pass
        // side-table first; fall back to live resolution when
        // the binding walker couldn't bind this site (e.g. the
        // pre-populated `resolved_decl` got added during a
        // later instantiation, or the callee names a non-
        // function entity that's handled by the post-target
        // branches below).
        Function* target = nullptr;
        if (auto it = callsite_target_.find(NodeKey{&n});
            it != callsite_target_.end()) {
            target = it->second;
        } else {
            target = resolve_call_target_free(n, callee);
        }
        // C8 / P2573 — diagnostic for calling a deleted function.
        // The picker emits the same diagnostic when resolve_callee
        // narrows an overload set; this branch covers the single-
        // overload path where resolve_callee short-circuits and
        // bind_callsites pre-populates `callsite_target_` from the
        // resolved_decl pin directly.
        if (target && target->ast_back) {
            const Node* fn_ast = target->ast_back;
            if (fn_ast->is_deleted && !deleted_call_reported_.count(NodeKey{&n})) {
                deleted_call_reported_.insert(NodeKey{&n});
                DiagnosticLocation loc;
                loc.line = callee.start_loc.line;
                loc.column = callee.start_loc.column;
                std::string msg = "call to deleted function '";
                msg.append(target->name.data(), target->name.size());
                msg += "'";
                if (!fn_ast->deleted_reason.empty()) {
                    msg += ": ";
                    msg.append(fn_ast->deleted_reason.data(),
                                fn_ast->deleted_reason.size());
                }
                report_lowering_error(loc, std::move(msg));
            }
        }
        if (!target) {
            // Indirect call through a variable of function-pointer
            // type — `int (*fp)(int) = &f; fp(42);`. Lower the
            // callee NameRef to a VarRef (pointer rvalue) and
            // emit a `Call` with `callee == nullptr` and the
            // callee expr as the first child. The QualifiedName
            // spelling shares the path — `namespace N { int (*fp)();
            // } N::fp();` names a namespace-scope fn-ptr VARIABLE,
            // not a function, so the picker finds no target and the
            // GlobalRef the qualified name lowers to is the callee
            // expression (#582). TemplateId is skipped: it can't
            // name a variable in this shape and the picker owns its
            // error reporting.
            if (callee.kind == NodeKind::NameRef
                || callee.kind == NodeKind::QualifiedName) {
                IrNodePtr fp_expr = lower_expr(callee);
                if (IrNodePtr out = call_through_function_value(fp_expr, n)) return out;
            }
            // Callable-object dispatch: `cmp(args)` where `cmp` is a
            // class-type variable carrying `operator()`. The
            // semantic phase routed the call to that operator
            // (resolved_decl points at a method of the primary
            // template's class), but the IR Function for the
            // operator only exists on the instantiated class
            // — `fn_ast_to_ir_` keyed on the primary's AST misses
            // it. Re-look up the receiver variable, find
            // `operator()` on its CONCRETE class, and synthesise
            // the implicit-`this` member call directly. Same
            // shape the dedicated lambda lowering uses when
            // `auto f = lambda; f(args);`.
            if ((callee.kind == NodeKind::NameRef
                 || callee.kind == NodeKind::QualifiedName)
                && current_scope_) {
                // The receiver is the VARIABLE the name denotes — a
                // local (`var_map_`) or a namespace-scope / static-
                // member one (`global_var_map_`), spelled bare (`g()`,
                // the nearest one) or qualified (`ns::g()`, `S::fn()`,
                // walked by name). #1888: a global `Fn<int> g; g()`
                // used to miss this walk and land at "call target
                // unresolved". Its DECLARED type decides the dispatch
                // below, whichever storage holds it.
                Variable* recv_var = nullptr;
                GlobalVar* recv_global = nullptr;
                if (callee.kind == NodeKind::QualifiedName) {
                    find_qualified_receiver(callee, recv_var, recv_global);
                }
                // A bare name's receiver is the declaration UNQUALIFIED
                // LOOKUP finds ([basic.lookup.unqual]/1): the nearest
                // one hides every outer one. `lookup()` owns name
                // hiding, the class-member and base-class scopes and
                // the closure's `lambda_enclosing` edge, so a data
                // member (`Fn<int> fn` of the enclosing class) or a
                // captured local (`[g]`, `[&g]`) that shadows a same-
                // named global is found FIRST. That one variable is
                // then mapped to its storage — a lowered local
                // (`var_map_`) or a namespace-scope variable
                // (`global_var_map_`); a member, a capture, or any
                // declaration this body holds no Variable for gives NO
                // receiver here, and the member / capture routes below
                // take it. Never a climb past it to a hidden outer
                // variable (#1888 round 2).
                // [basic.scope.pdecl]: a block-scope variable declared
                // AFTER the call is not visible yet — `g(); Fn<int> g;`
                // calls the outer `g` — so a later local steps the walk
                // out of its block; `lookup_visible_at` applies the same
                // rule at namespace scope (#1601).
                if (callee.kind == NodeKind::NameRef) {
                    find_unqualified_receiver(callee, recv_var, recv_global);
                }
                const TypePtr recv_decl_t = recv_var ? recv_var->type
                                          : recv_global ? recv_global->type
                                                        : nullptr;
                auto make_recv_ref = [&]() -> IrNodePtr {
                    if (recv_var) {
                        auto r = make_node(IrKind::VarRef, n);
                        r->var_ref = recv_var;
                        r->type = recv_var->type;
                        return r;
                    }
                    auto r = make_node(IrKind::GlobalRef, n);
                    r->global_ref = recv_global;
                    r->type = recv_global->type;
                    return r;
                };
                // CB-139: peel a single Reference wrapper so a
                // `URBG& g` (typed `Reference(W<int>)`) callable-
                // object dispatch reaches `W<int>::operator()`.
                // Non-template-class receivers reach the
                // resolved_decl → fn_ast_to_ir_ fast path on
                // line 525 and skip this branch; class-template
                // instances miss that map (the primary's
                // operator()'s ast_node is the template-body's
                // unsubstituted form, and the instance's
                // operator() has a different ast_node) so we
                // land here with `target == nullptr`.
                TypePtr recv_t_peeled = recv_decl_t;
                if (recv_t_peeled
                    && recv_t_peeled->kind == TypeKind::Reference
                    && recv_t_peeled->pointee) {
                    recv_t_peeled = recv_t_peeled->pointee;
                }
                if (recv_t_peeled
                    && recv_t_peeled->kind == TypeKind::Struct
                    && recv_t_peeled->class_def) {
                    Class* cls = recv_t_peeled->class_def;
                    bool ambiguous = false;
                    int operator_arg_count = -1;
                    if (n.children.size() >= 2 && n.children[1]
                        && n.children[1]->kind == NodeKind::ArgList) {
                        operator_arg_count = static_cast<int>(
                            n.children[1]->children.size());
                    }
                    Function* method = find_method(cls,
                                                    std::string_view("operator()"),
                                                    ambiguous,
                                                    ast_receiver_is_const(callee),
                                                    operator_arg_count);
                    if (!method && ambiguous) {
                        method = repick_call_operator(cls, n);
                    }
                    if (method && method->is_static) {
                        // #692 — a `static operator()` on a class
                        // TEMPLATE instance: no receiver, and the
                        // receiver here is a plain named variable, so
                        // there is nothing to evaluate either.
                        auto out = make_node(IrKind::Call, n);
                        out->callee = method;
                        out->type = method->return_type;
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                    if (method) {
                        auto var_ref = make_recv_ref();
                        // When the receiver is a Reference, the
                        // `this` arg needs a Pointer to the
                        // referent class, not a Pointer to the
                        // Reference itself. The IR's VarRef of a
                        // Reference-typed local already produces a
                        // `Value*` payload (the binding's referent
                        // address); wrap it in AddrOf-of-referent
                        // by using the peeled struct type for the
                        // pointer type.
                        auto this_addr = make_node(IrKind::UnaryOp, n);
                        this_addr->un_op = UnOp::AddrOf;
                        this_addr->type =
                            module_->types.pointer_to(recv_t_peeled);
                        this_addr->children.push_back(std::move(var_ref));
                        auto out = make_node(IrKind::Call, n);
                        out->callee = method;
                        out->type = method->return_type;
                        out->children.push_back(std::move(this_addr));
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                }
            }
            // Same callable-object dispatch for the QUALIFIED-name
            // callee shape — `std::ranges::distance(b, e)`,
            // `ns::func(5)`, etc. CB-90 covered the unqualified
            // case; the qualified case ships every C++20 ranges /
            // views CPO so it's the canonical std-side spelling.
            // CB-98. Lower the QualifiedName to its GlobalRef /
            // VarRef, peek its class type, and synthesise the
            // implicit `this` address — same shape as the
            // unqualified path above.
            if (callee.kind == NodeKind::QualifiedName) {
                IrNodePtr recv_ir = lower_expr(callee);
                if (recv_ir && recv_ir->type
                    && recv_ir->type->kind == TypeKind::Struct
                    && recv_ir->type->class_def
                    && (recv_ir->kind == IrKind::VarRef
                         || recv_ir->kind == IrKind::GlobalRef)) {
                    Class* cls = recv_ir->type->class_def;
                    bool ambiguous = false;
                    int operator_arg_count = -1;
                    if (n.children.size() >= 2 && n.children[1]
                        && n.children[1]->kind == NodeKind::ArgList) {
                        operator_arg_count = static_cast<int>(
                            n.children[1]->children.size());
                    }
                    Function* method = find_method(cls,
                                                    std::string_view("operator()"),
                                                    ambiguous,
                                                    ast_receiver_is_const(callee),
                                                    operator_arg_count);
                    if (!method && ambiguous) {
                        method = repick_call_operator(cls, n);
                    }
                    if (method) {
                        TypePtr recv_type = recv_ir->type;
                        auto this_addr = make_node(IrKind::UnaryOp, n);
                        this_addr->un_op = UnOp::AddrOf;
                        this_addr->type =
                            module_->types.pointer_to(recv_type);
                        this_addr->children.push_back(std::move(recv_ir));
                        auto out = make_node(IrKind::Call, n);
                        out->callee = method;
                        out->type = method->return_type;
                        out->children.push_back(std::move(this_addr));
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                }
            }
            // Callable class FIELD: `del_(ptr_)` inside a method
            // body where `del_` is a class-typed field of the
            // enclosing class. The resolver pinned the NameRef's
            // `resolved_decl` to the field's class operator(),
            // but the IR can't lower a bare NameRef of a field
            // as a callable. Lower as `this->del_(ptr_)`: emit a
            // FieldAccess on this, find operator() on the field's
            // class, then call. CB-68 — unique_ptr's
            // `~unique_ptr() { ... del_(ptr_); }`.
            //
            // #802 — the field may be a REFERENCE to the callable
            // (`Callable& f;`, and every by-reference lambda capture
            // `[&f]`, whose closure field is typed `Reference(F)`).
            // Peel a single Reference wrapper to find the class —
            // the same CB-139 peel the local-variable form above
            // does. The FieldAccess keeps the DECLARED type: the
            // interpreter auto-derefs a bound reference field in
            // `enter_field_slot`, so `&field` is already the
            // referent's address; only the pointer TYPE has to name
            // the peeled class.
            if (callee.kind == NodeKind::NameRef
                && this_var_ && current_class_) {
                std::uint32_t f_idx = 0;
                TypePtr f_type = nullptr;
                TypePtr f_val_type = nullptr;
                if (find_own_field(current_class_, callee.text,
                                    f_idx, f_type)) {
                    f_val_type = f_type;
                    if (f_val_type
                        && f_val_type->kind == TypeKind::Reference
                        && f_val_type->pointee) {
                        f_val_type = f_val_type->pointee;
                    }
                }
                if (f_val_type
                    && f_val_type->kind == TypeKind::Struct
                    && f_val_type->class_def) {
                    Class* field_cls = f_val_type->class_def;
                    bool ambig = false;
                    int operator_arg_count = -1;
                    if (n.children.size() >= 2 && n.children[1]
                        && n.children[1]->kind == NodeKind::ArgList) {
                        operator_arg_count = static_cast<int>(
                            n.children[1]->children.size());
                    }
                    // Receiver is `(*this).field`: const when the
                    // enclosing method is const, or when the field
                    // itself is declared const.
                    Function* method = find_method(field_cls,
                                                    "operator()",
                                                    ambig,
                                                    (current_fn_
                                                     && current_fn_->is_const_method)
                                                        || ast_receiver_is_const(callee),
                                                    operator_arg_count);
                    if (method) {
                        // Build `(*this).field` as the lvalue.
                        auto this_vr = make_node(IrKind::VarRef, n);
                        this_vr->var_ref = this_var_;
                        this_vr->type = this_var_->type;
                        auto deref = make_node(IrKind::UnaryOp, n);
                        deref->un_op = UnOp::Deref;
                        deref->type = this_var_->type
                                       && this_var_->type->kind
                                            == TypeKind::Pointer
                                          ? this_var_->type->pointee
                                          : this_var_->type;
                        deref->children.push_back(std::move(this_vr));
                        auto fa = make_node(IrKind::FieldAccess, n);
                        fa->class_ref = current_class_;
                        fa->field_index = f_idx;
                        fa->type = f_type;
                        fa->children.push_back(std::move(deref));
                        auto this_addr = make_node(IrKind::UnaryOp, n);
                        this_addr->un_op = UnOp::AddrOf;
                        this_addr->type =
                            module_->types.pointer_to(f_val_type);
                        this_addr->children.push_back(std::move(fa));
                        auto out = make_node(IrKind::Call, n);
                        out->callee = method;
                        out->type = method->return_type;
                        out->children.push_back(std::move(this_addr));
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                }
            }
            // `T{args}` / `T(args)` brace-init or functional-cast
            // prvalue: the callee names a class type, the args are
            // either an `InitList` (from the `brace-construct-expr`
            // parser rule) or an `ArgList`.
            //
            // Both construction paths (ctor call / aggregate init)
            // live in `build_class_init_prvalue` — the call-argument
            // site shares them for the bare `f({args})` form.
            TypePtr cls_type = lower_type(callee);
            // `A{e0, e1}` with `using A = E[2];` — a temporary array
            // ([expr.type.conv]/2, list-initialised).
            if (cls_type && cls_type->kind == TypeKind::Array
                && cls_type->array.size > 0
                && n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::InitList) {
                return array_list_temporary(*n.children[1], cls_type);
            }
            if (cls_type && cls_type->kind == TypeKind::Struct
                && cls_type->class_def
                && n.children.size() >= 2 && n.children[1]) {
                const Node& args = *n.children[1];
                if (args.kind == NodeKind::InitList
                    || args.kind == NodeKind::ArgList) {
                    if (auto built =
                            build_class_init_prvalue(n, args, cls_type)) {
                        return built;
                    }
                }
            }
            // Value-init / functional-cast through a NameRef /
            // QualifiedName / TemplateId that alias-chases to a
            // builtin scalar:
            //   `using char_type = char; char_type()`            (NameRef)
            //   `using ct_t<T,U> = typename ct<T,U>::type;        (TemplateId)
            //    ct_t<int, int>(m)`
            // per [dcl.init]/8 — the alias-routed form lands here
            // because lookup found no Function target. The
            // BuiltinType functional-cast branch below already
            // handles `int()` directly; build a fresh callee
            // node so it fires here too. Without this the alias
            // path silently lands at "call target unresolved".
            // CB-29 / CB-60 / CB-97 / CB-132 (brace-init form,
            // `std::byte{0x33}` — args slot is `InitList` instead
            // of `ArgList`, but the value-conversion logic is the
            // same).
            if ((callee.kind == NodeKind::NameRef
                  || callee.kind == NodeKind::QualifiedName
                  || callee.kind == NodeKind::TemplateId)
                && n.children.size() >= 2
                && n.children[1]
                && (n.children[1]->kind == NodeKind::ArgList
                     || n.children[1]->kind == NodeKind::InitList)) {
                TypePtr alias_t = lower_type(callee);
                if (alias_t
                    && (alias_t->kind == TypeKind::Int
                         || alias_t->kind == TypeKind::Float
                         || alias_t->kind == TypeKind::Bool
                         || alias_t->kind == TypeKind::Pointer)) {
                    const Node& args = *n.children[1];
                    if (args.children.empty()) {
                        // Value-init: zero of target type.
                        if (alias_t->kind == TypeKind::Float) {
                            auto z = make_node(IrKind::FloatConst, n);
                            z->float_value = 0.0;
                            z->type = alias_t;
                            return z;
                        }
                        if (alias_t->kind == TypeKind::Bool) {
                            auto z = make_node(IrKind::BoolConst, n);
                            z->bool_value = false;
                            z->type = alias_t;
                            return z;
                        }
                        // CB-97 — pointer alias chain (`using T =
                        // typename iter_traits<It>::value_type;`
                        // resolving to `int*`) — `T()` value-inits
                        // to a null pointer.
                        // #2300 T7c-2a — and a pointer to member, the
                        // null member pointer ([dcl.init.general]/6.1).
                        if (alias_t->kind == TypeKind::Pointer || alias_t->member_of) {
                            auto z = make_node(IrKind::NullPtrConst, n);
                            z->type = alias_t;
                            return z;
                        }
                        auto z = make_node(IrKind::IntConst, n);
                        z->int_value = 0;
                        z->type = alias_t;
                        return z;
                    }
                    if (args.children.size() == 1
                        && args.children[0]) {
                        IrNodePtr inner =
                            lower_expr(*args.children[0]);
                        // #847 — a PERFECT-FORWARDING operand
                        // (`T(static_cast<A&&>(a))`, which is exactly
                        // std/variant's `emplace<T>` body) lowers to
                        // `AddrOf(VarRef)` carrying a `Reference(T)`
                        // type. `to_rvalue` only fires for structural
                        // lvalue kinds, so that shape survived
                        // untouched and the `inner->type = alias_t`
                        // stamp below relabelled an ADDRESS as the
                        // target scalar: `emplace<E1>(E1::c)` stored
                        // the argument slot's address into the enum
                        // field. Peel the AddrOf so the inner lvalue
                        // reads normally — the same peel the argument
                        // path already does for this shape.
                        if (inner && inner->type
                            && inner->type->kind == TypeKind::Reference
                            && inner->kind == IrKind::UnaryOp
                            && inner->un_op == UnOp::AddrOf
                            && !inner->children.empty()
                            && inner->children[0]) {
                            hoist_child(inner, 0);
                        }
                        // #2300 T7d-2a review r5 — a CLOSURE operand at
                        // a pointer alias (`using Fn = int (*)(int);
                        // Fn(l)`) converts through its conversion to a
                        // pointer to function ([expr.prim.lambda.closure]
                        // /8), which no declared member carries: the
                        // restamp below relabelled the closure (a null
                        // pointer, silently). The converter the stores
                        // and the other casts use.
                        if (alias_t->kind == TypeKind::Pointer && inner) {
                            if (IrNodePtr fp = closure_to_fn_ptr_arg(inner, alias_t, n))
                                return fp;
                        }
                        // #2160 — a CLASS operand reaches the scalar
                        // the alias names through its conversion
                        // function, exactly as the direct `long(s)`
                        // leg does (the same destination pick); the
                        // restamp below used to relabel the object.
                        if (TypePtr dst = functional_cast_conversion_dst(
                                inner ? inner->type : nullptr, alias_t, n,
                                &callee, args.children[0].get())) {
                            // H5 r2 — the alias NAME is the declared
                            // destination (`using LLT = long long;
                            // LLT(s)`: `long long`, not `long`).
                            inner = apply_user_conversion(
                                std::move(inner), dst, n, ConvInit::Direct,
                                args.children[0].get(), &callee);
                        }
                        inner = to_rvalue(std::move(inner));
                        if (!inner) {
                            return placeholder(n,
                                "functional-cast operand didn't lower");
                        }
                        return finish_scalar_functional_cast(
                            std::move(inner), alias_t, n);
                    }
                }
            }
            // #666 / [temp.variadic]/7 — an argument that `substitute`
            // left as an UNEXPANDED pack expansion because its pattern
            // names bound packs of different lengths is what made the
            // call unresolvable: no candidate takes a PackExpansion. The
            // program is ill-formed, so report the mismatch (as the
            // expression arm in lower_expr.cpp does for a marked node
            // lowered on its own) instead of the generic unresolved-call
            // Placeholder, which no diagnostic accompanies. Reached once
            // `(int)x...` parses with the whole cast as its pattern
            // (#2746) — before, the marked node sat under the cast and
            // was lowered as an operand.
            if (n.children.size() >= 2 && n.children[1]) {
                for (const auto& arg : n.children[1]->children) {
                    if (arg && arg->kind == NodeKind::PackExpansion
                        && arg->pack_length_mismatch) {
                        report_lowering_error(diag_loc(*arg),
                            "mismatched argument pack lengths while "
                            "expanding a pack expansion");
                        return placeholder(*arg,
                            "mismatched argument pack lengths");
                    }
                }
            }
            // Wave d08 (#1452) — `B::operator=(o)` in a member function of
            // `B` or of a class derived from it, where `B`'s assignment
            // is the implicitly-declared one: the call on `*this`'s `B`
            // subobject. (`resolve_call_target_free` keeps such a name
            // off its by-name rescues.)
            if (callee.kind == NodeKind::QualifiedName && this_var_
                && current_class_ && callee.children.size() >= 2
                && callee.children.back()
                && callee.children.back()->kind == NodeKind::NameRef
                && callee.children.back()->text == "operator="
                && callee.children[callee.children.size() - 2]) {
                if (Class* qcls = qualifier_class_of_this(
                        *callee.children[callee.children.size() - 2])) {
                    IrNodePtr self = synthesize_this_field_access(n, {});
                    if (IrNodePtr out =
                            lower_implicit_assign_by_name(n, self, qcls)) {
                        return out;
                    }
                }
            }
            {
                // #979 — name the callee and the argument shapes so a
                // whole-program ladder histograms this bucket by
                // WHICH callee, instead of clumping every unresolved
                // call target under one string.
                std::string tail = spell_ast_expr(callee);
                std::size_t argc = 0;
                std::string arg_kinds;
                if (n.children.size() >= 2 && n.children[1]) {
                    const Node& args = *n.children[1];
                    argc = args.children.size();
                    for (std::size_t i = 0; i < argc; ++i) {
                        if (i) arg_kinds += ", ";
                        arg_kinds += args.children[i]
                            ? spell_ast_expr(*args.children[i])
                            : std::string("?");
                    }
                }
                tail += " (" + std::to_string(argc) + " args"
                        + (argc ? ": " + arg_kinds : std::string())
                        + ")";
                return placeholder(n, "call target unresolved: " + tail);
            }
        }
        // #1241 — ONE road for "the callee resolved to a
        // CONSTRUCTOR", whatever the callee was SPELLED as. This leg
        // used to sit inside the receiver-synthesis block below,
        // which is gated on `callee.kind == NameRef ||
        // QualifiedName`; a class template naming ITSELF as a
        // template-id inside its own member (`return C<T>(v);`, the
        // `Inner<U>(x)` form too) therefore walked past it and
        // lowered as an ordinary `Call` on the ctor Function with NO
        // object — the mem-initializers then wrote through a null
        // `this`. A constructor is never a receiver-taking member
        // call, so the leg belongs BEFORE that block and applies to
        // every spelling. (The pin itself is spelling-independent:
        // `resolve_callee` pins the CtorDef on a NameRef, a
        // TemplateId and its inner NameRef alike.)
        // Constructor disguised as a call-by-class-name —
        // `return X(size_ / 2);` inside an `X::method()`
        // body resolves to `X::X(...)`. The implicit-`this`
        // path below would mis-thread the enclosing method's
        // `this` as the ctor's receiver, ending up writing
        // through the caller's object instead of allocating
        // a new temp. Emit a Construct node here that
        // allocates a fresh local temp and calls the ctor
        // on it — same shape the `!target` Construct branch
        // below uses for the no-resolver-pin case.
        //
        // Re-pick the ctor by arg types (don't trust the
        // resolver-pinned `target`): for a class with
        // multiple ctors the resolver may have landed on
        // the default ctor (`X()`) for a 0-arg name
        // reference, and `target` would carry that even
        // when the call has 2+ args. `pick_constructor`
        // narrows by arity AND by parameter-type score.
        if (target && target->is_constructor && current_fn_
            && target->owning_class
            && n.children.size() >= 2 && n.children[1]
            && (n.children[1]->kind == NodeKind::ArgList
                 || n.children[1]->kind == NodeKind::InitList)) {
            Class* tcls = target->owning_class;
            TypePtr tcls_t = module_->types.struct_of(tcls);
            const Node& args = *n.children[1];
            std::vector<IrNodePtr> arg_irs;
            std::vector<TypePtr> arg_types;
            // D3 — the argument's own AST is what `pass_arg`
            // reads the value category from.
            std::vector<const Node*> arg_asts;
            arg_irs.reserve(args.children.size());
            arg_types.reserve(args.children.size());
            arg_asts.reserve(args.children.size());
            bool args_ok = true;
            for (const auto& c : args.children) {
                if (!c) continue;
                IrNodePtr ir = lower_expr(*c);
                if (!ir) { args_ok = false; break; }
                arg_types.push_back(ir->type);
                arg_asts.push_back(c.get());
                arg_irs.push_back(std::move(ir));
            }
            Function* picked = nullptr;
            if (args_ok) {
                picked = pick_constructor(tcls, arg_types);
            }
            // CB-168 — when no concrete ctor matches, fall
            // through to the member-template-ctor fallback
            // (mirrors what `build_class_ctor_call_block` does
            // for the var-decl path). Required for shapes
            // like `return expected(unexpected<E>{...});` from
            // inside a templated member fn, where the matching
            // ctor is `template<class G> expected(const
            // unexpected<G>&)` and is only materialised on
            // demand. Without this, the call fell through to
            // the implicit-`this` branch below and silently
            // ctor'd the caller's `*this` (producing a void
            // return value, then a "FieldAccess parent is not
            // a struct value" at the caller's next member
            // access).
            if (!picked && args_ok && tcls->ast_back
                && n.children[1]->kind == NodeKind::ArgList) {
                picked = try_instantiate_ctor_template(
                    tcls, *n.children[1], n);
            }
            if (picked) {
                // #630 — full-expression temp.
                Variable* tmp = mint_temp(tcls_t, n,
                                          SlotPolicy::FullExpr);
                auto cn = make_node(IrKind::Construct, n);
                cn->class_ref = tcls;
                cn->callee = picked;
                cn->var_ref = tmp;
                cn->type = tcls_t;
                for (std::size_t i = 0; i < arg_irs.size(); ++i) {
                    TypePtr pt = nullptr;
                    const std::size_t pidx = i + 1;
                    if (pidx < picked->params.size()) {
                        const Variable* pv = picked->params[pidx].get();
                        if (pv) pt = pv->type;
                    }
                    // D3 (lower_byval.cpp): the `if (ref_t)
                    // bind_ref else to_rvalue` tail is `pass_arg`,
                    // which also builds the D2 caller-owned temp
                    // for a by-value class parameter.
                    const Node& asrc =
                        i < arg_asts.size() && arg_asts[i]
                            ? *arg_asts[i] : n;
                    cn->children.push_back(
                        pass_arg(std::move(arg_irs[i]), pt, asrc, InitCategory::AsWritten, picked, pidx));
                }
                // #544 — same trailing-default fill as every
                // other hand-built ctor invocation.
                append_ctor_default_args(*cn, *picked,
                                         arg_irs.size());
                return cn;
            }
        }
        // Callable-object dispatch via NameRef-pinned method: the
        // semantic phase resolved a primary class-template's
        // `operator()` for `cmp(args)`. `fn_ast_to_ir_` keyed on
        // the primary AST has nonetheless found the matching IR
        // Function (e.g. an instantiated specialisation copied
        // the primary's `ast_node` over). The receiver variable
        // sits in scope under the same name as the callee; pull
        // it back out and prepend the `this` pointer to the args.
        //
        // #692 — a STATIC member is excluded wholesale: this block
        // exists only to synthesise a receiver, and a static member
        // takes none. C++23's `static operator()` (P1169) makes that
        // reachable for a functor call too — `F f; f(2);` found `f`
        // in scope and prepended `&f`, shifting every source argument
        // by one slot (the same rule the explicit-receiver path spells
        // out for `s.static_member()`). Falling through lands on the
        // receiver-less `Call(target, args)` at the end of this
        // branch, which is what a static call wants.
        if (target->owning_class
            && !target->is_static
            && (callee.kind == NodeKind::NameRef
                 || callee.kind == NodeKind::QualifiedName
                 || callee.kind == NodeKind::TemplateId)
            && current_scope_) {
            Variable* recv_var = nullptr;
            {
                GlobalVar* recv_global = nullptr;
                // #1940 — a bare name's receiver is the variable
                // unqualified lookup finds (`::fn()` is the global, a
                // local `fn` hides it); the raw `find_direct` climb
                // below stays for the qualified leaf only.
                if (callee.kind == NodeKind::QualifiedName) {
                    find_qualified_receiver(callee, recv_var, recv_global);
                } else {
                    find_unqualified_receiver(callee, recv_var,
                                              recv_global);
                }
                if (recv_global) {
                    auto gref = make_node(IrKind::GlobalRef, n);
                    gref->global_ref = recv_global;
                    gref->type = recv_global->type;
                    TypePtr obj_t = recv_global->type;
                    if (obj_t && obj_t->kind == TypeKind::Reference
                        && obj_t->pointee) {
                        obj_t = obj_t->pointee;
                    }
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type = module_->types.pointer_to(obj_t);
                    this_addr->children.push_back(std::move(gref));
                    auto out = make_node(IrKind::Call, n);
                    out->callee = target;
                    out->type = target->return_type;
                    mark_virtual_operator_call(*out,
                        obj_t && obj_t->kind == TypeKind::Struct ? obj_t->class_def : nullptr);
                    out->children.push_back(std::move(this_addr));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
            }
            if (!recv_var && callee.kind == NodeKind::QualifiedName) {
                const std::string_view name_to_find =
                    (callee.kind == NodeKind::NameRef)
                        ? callee.text
                        : (callee.children.empty() || !callee.children.back()
                            ? std::string_view{}
                            : callee.children.back()->text);
                if (!name_to_find.empty()) {
                    for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
                        const auto* decls = s->find_direct(name_to_find);
                        if (!decls) continue;
                        for (Declaration* d : *decls) {
                            if (d->kind != DeclKind::Variable) continue;
                            auto it = var_map_.find(d);
                            if (it != var_map_.end()) {
                                recv_var = it->second;
                                break;
                            }
                        }
                        if (recv_var) break;
                    }
                }
            }
            // #1051 C6 family E — a functor reached through a
            // REFERENCE (`R call(F& f, …) { return f(a…); }`, the whole
            // of `std::function`'s invoker) used to miss this arm and
            // fall into the untyped-`this` fallback below, which builds
            // `AddrOf(VarRef f)` with NO type. The referent IS the
            // object, and the ordinary member-call route already spells
            // that `this` as `pointer_to(struct_of(class))` whether the
            // receiver is a reference or not (`obj.m()` on an `S&`), so
            // spell it the same way here instead of inventing a second
            // convention.
            TypePtr recv_obj_t = recv_var ? recv_var->type : nullptr;
            if (recv_obj_t && recv_obj_t->kind == TypeKind::Reference) {
                recv_obj_t = recv_obj_t->pointee;
            }
            if (recv_var && recv_obj_t
                && recv_obj_t->kind == TypeKind::Struct
                && recv_obj_t->class_def) {
                auto var_ref = make_node(IrKind::VarRef, n);
                var_ref->var_ref = recv_var;
                var_ref->type = recv_var->type;
                auto this_addr = make_node(IrKind::UnaryOp, n);
                this_addr->un_op = UnOp::AddrOf;
                this_addr->type =
                    module_->types.pointer_to(recv_obj_t);
                this_addr->children.push_back(std::move(var_ref));
                auto out = make_node(IrKind::Call, n);
                out->callee = target;
                out->type = target->return_type;
                mark_virtual_operator_call(*out, recv_obj_t->class_def);
                out->children.push_back(std::move(this_addr));
                lower_call_args(n, *out, /*this_arg=*/nullptr);
                return out;
            }
            // Receiver variable found but its type couldn't be
            // lowered (e.g. `ns::probe<>` for which TemplateId
            // lookup falls short). The method has owning_class
            // set so it expects `this`, but we have nothing
            // typed to point at. Fall back to the unbound-`this`
            // shape — the body must not actually dereference
            // `this` for this to be valid; the
            // tree-interp `call()` path nulls the slot in that
            // case and continues. Required by callable-object
            // dispatch when receiver-type lowering hasn't caught
            // up to the templated-class shape.
            if (recv_var) {
                auto var_ref = make_node(IrKind::VarRef, n);
                var_ref->var_ref = recv_var;
                var_ref->type = recv_var->type;
                auto this_addr = make_node(IrKind::UnaryOp, n);
                this_addr->un_op = UnOp::AddrOf;
                this_addr->children.push_back(std::move(var_ref));
                auto out = make_node(IrKind::Call, n);
                out->callee = target;
                out->type = target->return_type;
                out->children.push_back(std::move(this_addr));
                lower_call_args(n, *out, /*this_arg=*/nullptr);
                return out;
            }
            // The pinned `operator()` of an object is its class's own or
            // one it inherits ([class.member.lookup]): `lower_call_args`
            // takes the base subobject for `this`. Comparing the two
            // classes for identity sent the inherited one out with no
            // receiver, its first argument in the slot of `this`.
            auto object_has_target = [&](TypePtr object) {
                if (!object || object->kind != TypeKind::Struct
                    || !object->class_def) {
                    return false;
                }
                if (object->class_def == target->owning_class) return true;
                std::vector<std::size_t> base_path;
                bool base_ambig = false;
                return path_to_subobject(object->class_def,
                                         target->owning_class, base_path,
                                         base_ambig)
                    && !base_ambig;
            };
            // Callable class FIELD called from a method body:
            // `pred_(x)` where `pred_` is a field of the enclosing
            // class whose type carries `operator()`. The semantic
            // resolver pinned the call to the field's class
            // `operator()`, but there's no Variable named `pred_`
            // in scope — fields are not in `var_map_`. Synthesise
            // `(*this).pred_` as the implicit `this` argument so
            // the call reaches `operator()` on the field, not on
            // the enclosing object. CB-205 — filter_view's
            // `while (it != e && !pred_(*it)) ++it;`.
            //
            // #802 — a REFERENCE-typed field (`Callable& f;`, and
            // every by-reference lambda capture `[&f]`, whose
            // closure field is typed `Reference(F)`) must peel one
            // Reference wrapper before the class compare, or the
            // branch misses and the call goes out RECEIVER-LESS.
            // The FieldAccess keeps the declared Reference type so
            // the interpreter auto-derefs the binding
            // (`enter_field_slot`); only the `this` pointer type
            // names the peeled class.
            if (callee.kind == NodeKind::NameRef
                && target && target->owning_class
                && this_var_ && current_class_) {
                std::uint32_t f_idx = 0;
                TypePtr f_type = nullptr;
                TypePtr f_val_type = nullptr;
                if (find_own_field(current_class_, callee.text,
                                    f_idx, f_type)) {
                    f_val_type = f_type;
                    if (f_val_type
                        && f_val_type->kind == TypeKind::Reference
                        && f_val_type->pointee) {
                        f_val_type = f_val_type->pointee;
                    }
                }
                if (object_has_target(f_val_type)) {
                    auto this_vr = make_node(IrKind::VarRef, n);
                    this_vr->var_ref = this_var_;
                    this_vr->type = this_var_->type;
                    auto deref = make_node(IrKind::UnaryOp, n);
                    deref->un_op = UnOp::Deref;
                    deref->type = this_var_->type
                                   && this_var_->type->kind
                                        == TypeKind::Pointer
                                      ? this_var_->type->pointee
                                      : this_var_->type;
                    deref->children.push_back(std::move(this_vr));
                    auto fa = make_node(IrKind::FieldAccess, n);
                    fa->class_ref = current_class_;
                    fa->field_index = f_idx;
                    fa->type = f_type;
                    fa->children.push_back(std::move(deref));
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type =
                        module_->types.pointer_to(f_val_type);
                    this_addr->children.push_back(std::move(fa));
                    auto out = make_node(IrKind::Call, n);
                    out->callee = target;
                    out->type = target->return_type;
                    mark_virtual_operator_call(*out, f_val_type->class_def);
                    out->children.push_back(std::move(this_addr));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
                // The same field INHERITED from a base ([class.member.
                // lookup]): `struct D : HasFn { int g() { return
                // fn(4); } }`. Reach it through the base subobject
                // with the one field-path builder the MemberAccess
                // branch uses (`find_field` + `build_field_chain`),
                // then call the pinned `operator()` on it.
                std::vector<std::size_t> fpath;
                bool fambig = false;
                // #1940 r2 — never a member of a DEPENDENT base
                // ([temp.dep]/3): only `this->fn` / `B<T>::fn` reach it.
                if (!f_val_type
                    && !unqualified_field_only_in_dependent_bases(
                           callee.text)
                    && find_field(current_class_, callee.text, fpath,
                                  fambig, named_in_definition(st_, current_scope_, callee))
                    && !fambig && !fpath.empty()) {
                    auto this_vr = make_node(IrKind::VarRef, n);
                    this_vr->var_ref = this_var_;
                    this_vr->type = this_var_->type;
                    auto deref = make_node(IrKind::UnaryOp, n);
                    deref->un_op = UnOp::Deref;
                    deref->type = this_var_->type
                                   && this_var_->type->kind
                                        == TypeKind::Pointer
                                      ? this_var_->type->pointee
                                      : this_var_->type;
                    deref->children.push_back(std::move(this_vr));
                    auto fa = build_field_chain(std::move(deref),
                                                current_class_, fpath,
                                                /*subobj_after_first=*/false,
                                                n);
                    TypePtr fv = fa ? fa->type : nullptr;
                    if (fv && fv->kind == TypeKind::Reference
                        && fv->pointee) {
                        fv = fv->pointee;
                    }
                    if (object_has_target(fv)) {
                        auto this_addr = make_node(IrKind::UnaryOp, n);
                        this_addr->un_op = UnOp::AddrOf;
                        this_addr->type = module_->types.pointer_to(fv);
                        this_addr->children.push_back(std::move(fa));
                        auto out = make_node(IrKind::Call, n);
                        out->callee = target;
                        out->type = target->return_type;
                        mark_virtual_operator_call(*out, fv->class_def);
                        out->children.push_back(std::move(this_addr));
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                }
            }
            // #3057 — the QUALIFIED spelling of the same call, `S::nf(2)`
            // (or `SD::nf` / `Base::nf`) inside a member of S: a
            // qualified-id naming a non-static data member there is
            // `(*this).S::nf` ([expr.prim.id.qual]/2,
            // [class.mfct.non.static]/2), so `operator()` runs on that
            // member ([over.call.object]). The arm above reads only a
            // bare name, and this one went out receiver-less: the
            // operator's `this` was the first argument. The member is
            // looked up in the qualifier's subobject, as the qualified
            // data-member read does (`qualified_member_path`, #627).
            if (callee.kind == NodeKind::QualifiedName && !recv_var
                && target && target->owning_class
                && this_var_ && current_class_
                && callee.children.size() >= 2 && callee.children.back()
                && callee.children[callee.children.size() - 2]) {
                std::vector<std::size_t> qpath;
                bool qambig = false;
                if (qualified_member_path(
                        current_class_,
                        *callee.children[callee.children.size() - 2],
                        callee.children.back()->text, qpath, qambig)
                    && !qambig && !qpath.empty()) {
                    IrNodePtr fa = synthesize_this_field_access(n, qpath);
                    TypePtr fv = fa ? fa->type : nullptr;
                    if (fv && fv->kind == TypeKind::Reference
                        && fv->pointee) {
                        fv = fv->pointee;
                    }
                    if (object_has_target(fv)) {
                        auto this_addr = make_node(IrKind::UnaryOp, n);
                        this_addr->un_op = UnOp::AddrOf;
                        this_addr->type = module_->types.pointer_to(fv);
                        this_addr->children.push_back(std::move(fa));
                        auto out = make_node(IrKind::Call, n);
                        out->callee = target;
                        out->type = target->return_type;
                        mark_virtual_operator_call(*out, fv->class_def);
                        out->children.push_back(std::move(this_addr));
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                }
            }
            // Implicit-`this` call from inside another method body:
            // `m()` resolves to a method of the enclosing class
            // and there's no shadowing variable in scope. The
            // standard contract is identical to `this->m()`. Use
            // the current method's `this` param as the receiver.
            // Without this, IR emits a bare `Call(method, args)`
            // and the tree-interp leaves `this` null, surfacing
            // as a null-deref the moment the callee touches a
            // field. Required for any std-lib class with a
            // method-calls-method internal split (vector's
            // `push_back` → `_grow_storage` is the trigger).
            // A STATIC member of the enclosing class takes no
            // receiver: `add(2, 3)` inside `S::call()` must lower
            // to `Call(S::add, 2, 3)`, not `Call(S::add, this, 2,
            // 3)`. `collect_one_function` skips the implicit-`this`
            // param synthesis for statics, so prepending a receiver
            // here shifts every source param by one slot (#219 /
            // CB-230).
            //
            // #543 — the contract is the same for an INHERITED
            // member: `push(x)` inside `D::add`, where `push` is
            // `B::push`, means `this->push(x)`. `owning_class` is
            // then a BASE of the enclosing class, so an equality
            // test misses it and the call went out receiver-less —
            // a null deref the moment the callee touched a field.
            // Accept any unambiguous base and narrow the receiver
            // to that base's subobject below, exactly as the
            // explicit-receiver path does.
            // `L::g()` where `g` is of a base that this class has more than
            // once and `L` once: that of the `L` ([class.member.lookup]/1).
            Class* named_base = nullptr;
            const Node* const qualified = callee.kind == NodeKind::TemplateId && !callee.children.empty()
                ? callee.children[0].get() : &callee;
            if (target->owning_class && current_class_
                && qualified && qualified->kind == NodeKind::QualifiedName
                && qualified->children.size() >= 2
                && qualified->children[qualified->children.size() - 2]
                && base_is_repeated(current_class_, target->owning_class)) {
                named_base = class_for_qualifier(*qualified->children[qualified->children.size() - 2]);
                std::vector<std::size_t> path;
                bool ambig = false;
                if (named_base == current_class_
                    || !path_to_subobject(current_class_, named_base, path, ambig)
                    || !path_to_subobject(named_base, target->owning_class, path, ambig))
                    named_base = nullptr;
            }
            const bool implicit_owner_ok =
                target->owning_class
                && current_class_
                && (named_base
                    || target->owning_class == current_class_
                    || [&] {
                          std::vector<std::size_t> probe;
                          bool ambig = false;
                          return path_to_subobject(current_class_,
                                                   target->owning_class,
                                                   probe, ambig)
                                 && !ambig && !probe.empty();
                      }());
            if (this_var_ && current_class_
                && !target->is_static
                && implicit_owner_ok) {
                // Re-pick when the resolved target has a const
                // sibling and our enclosing method is const —
                // the implicit `this` is `const T*` in that
                // case, and the const overload is the well-
                // formed pick. The resolver doesn't track this
                // today, so do it here. find_method is happy
                // with a const receiver picking a non-const
                // overload as a last resort (matches the
                // `pick_by_const` fallback shape).
                if (current_fn_ && current_fn_->is_const_method
                    && !target->is_const_method) {
                    bool ambig = false;
                    if (Function* alt = find_method(
                            current_class_, target->name, ambig,
                            /*receiver_is_const=*/true)) {
                        if (!ambig && alt->is_const_method) {
                            target = alt;
                        }
                    }
                }
                // An inherited target's OWN field accesses are
                // relative to its owning class's subobject, but
                // `this` itself always points at the enclosing
                // method's (most-derived) receiver — narrowing it to
                // the base subobject breaks virtual dispatch and any
                // downcast the callee performs on `this` (#593). Same
                // rule, same reasoning, as the explicit-receiver path
                // in `lower_member_call` (#543).
                auto var_ref = make_node(IrKind::VarRef, n);
                var_ref->var_ref = this_var_;
                var_ref->type = this_var_->type;
                // #1050 B8 — `this` is a pointer, never an owner.
                IrNodePtr recv = decay(std::move(var_ref),
                                       "implicit `this` receiver", n);
                // The address of the `L`: base_adjust.cpp goes on from there.
                if (named_base) {
                    auto base = make_node(IrKind::UnaryOp, n);
                    base->un_op = UnOp::Deref;
                    base->type = module_->types.struct_of(current_class_);
                    base->children.push_back(std::move(recv));
                    recv = make_node(IrKind::UnaryOp, n);
                    recv->un_op = UnOp::AddrOf;
                    recv->type = module_->types.pointer_to(module_->types.struct_of(named_base));
                    recv->children.push_back(std::move(base));
                }
                // A virtual target still dispatches on the dynamic
                // type of `*this` — `m()` is `this->m()`, and an
                // override in a derived class must win. Emit the
                // same VirtualCall shape the explicit-receiver path
                // emits, with the slot taken from the enclosing
                // class's vtable.
                //
                // #639 — UNLESS the callee is written as a qualified
                // id: `B::f()` inside `D::f` is the canonical
                // extend-the-base idiom, and [expr.call]/expr.ref
                // says an explicitly qualified member name suppresses
                // dynamic dispatch. Routing it through the vtable
                // lands back in `D::f` → infinite recursion (the
                // interpreter hangs / OOMs). `this` still stays the
                // most-derived pointer, per the #593 rule above, so
                // virtual calls made *inside* `B::f` keep dispatching
                // dynamically and the callee's own base-subobject
                // field reads are remapped at runtime.
                const bool qualified_callee =
                    callee.kind == NodeKind::QualifiedName;
                const IrKind call_kind =
                    (target->is_virtual && !qualified_callee)
                    ? IrKind::VirtualCall
                    : IrKind::Call;
                auto out = make_node(call_kind, n);
                out->callee = target;
                out->type = target->return_type;
                if (call_kind == IrKind::VirtualCall) {
                    int slot = -1;
                    for (std::size_t i = 0;
                         i < current_class_->vtable.size(); ++i) {
                        if (matches_override(current_class_->vtable[i],
                                             target)) {
                            slot = static_cast<int>(i);
                            break;
                        }
                    }
                    if (slot < 0) slot = target->vtable_slot;
                    if (slot >= 0) {
                        out->field_index =
                            static_cast<std::uint32_t>(slot);
                    }
                }
                out->children.push_back(std::move(recv));
                lower_call_args(n, *out, /*this_arg=*/nullptr);
                return out;
            }
            // CPO invocation: callee NameRef resolves directly to an
            // `operator()` method (the resolver pinned through the
            // class-typed variable's type), but the call site has no
            // explicit receiver. Find the variable / global with the
            // callee's name whose class matches the target's owning
            // class and synthesise `&recv` as the implicit `this`.
            // CB-90 — `inline constexpr __fn func{}; func(5);` ships
            // every C++20 ranges/CPO API. The target's IR name is the
            // mangled `Cls::operator()<...>` form, so we check by
            // owning_class + ast_node kind (the FuncDef carries an
            // `OperatorName` with `LeftParen` punct for `()`).
            // Detect that `target` IS the `operator()` of some class.
            // The IR Function's name carries the mangled form
            // (`Cls::operator()` or `Cls::operator()<int>` for the
            // templated case), so we match the `operator()` marker
            // anywhere in the name and allow a `<` (template-args)
            // or the end of the string immediately after.
            auto target_is_call_operator = [](Function* fn) -> bool {
                if (!fn || !fn->owning_class) return false;
                const std::string_view marker = "operator()";
                auto pos = fn->name.find(marker);
                if (pos == std::string_view::npos) return false;
                const std::size_t after = pos + marker.size();
                if (after == fn->name.size()) return true;
                return fn->name[after] == '<';
            };
            if (callee.kind == NodeKind::NameRef
                && target_is_call_operator(target)
                && current_scope_) {
                Variable* recv_var = nullptr;
                GlobalVar* recv_global = nullptr;
                // #1940 — the receiver is the variable UNQUALIFIED
                // LOOKUP finds (name hiding, `::fn`, point of
                // declaration), the one walk the callable-object
                // route below uses too; a raw `find_direct` climb
                // took the first same-named Variable of any scope
                // (`Fn<int> S::fn{5}` for `::fn()`).
                find_unqualified_receiver(callee, recv_var, recv_global);
                TypePtr recv_type = recv_var ? recv_var->type
                                  : recv_global ? recv_global->type
                                                : nullptr;
                // C5 of #1051 — the CPO variable IS in scope but its
                // own type never lowered. Falling through emitted
                // `Call(callee = Cls::operator())` with NO `this`
                // child, and `lower_call_args` then filled the
                // receiver slot with the FIRST USER ARGUMENT: the
                // method body reads its `this` fields off, say, an
                // `int`. That is not a missing optimisation, it is a
                // silently mis-bound call, so say so. A receiver
                // variable that simply was not found keeps the old
                // fall-through (there is no operand to blame), and so
                // does a STATIC `operator()` (P1169): it takes no
                // receiver, so the no-`this` fall-through is right.
                if ((recv_var || recv_global) && !target->is_static) {
                    auto recv_probe = make_node(
                        recv_var ? IrKind::VarRef : IrKind::GlobalRef, n);
                    if (recv_var) recv_probe->var_ref = recv_var;
                    else          recv_probe->global_ref = recv_global;
                    recv_probe->type = recv_type;
                    if (auto ph = require_typed(*this, *recv_probe,
                                                TypePos::MemberBase,
                                                "call-operator receiver",
                                                nullptr, n)) {
                        return ph;
                    }
                }
                // #1940 — a REFERENCE to the functor (`F& gr = g;
                // gr()`) is the object it names: peel it exactly as
                // the CB-139 callable-object route does (a VarRef /
                // GlobalRef of a reference already yields the
                // referent's address). Without the peel the call fell
                // through below with NO `this` and the first argument
                // (or nothing) bound as the receiver — a null deref.
                if (recv_type && recv_type->kind == TypeKind::Reference
                    && recv_type->pointee) {
                    recv_type = recv_type->pointee;
                }
                if (object_has_target(recv_type)) {
                    IrNodePtr recv_ref;
                    if (recv_var) {
                        auto vr = make_node(IrKind::VarRef, n);
                        vr->var_ref = recv_var;
                        vr->type = recv_var->type;
                        recv_ref = std::move(vr);
                    } else {
                        auto gr = make_node(IrKind::GlobalRef, n);
                        gr->global_ref = recv_global;
                        gr->type = recv_global->type;
                        recv_ref = std::move(gr);
                    }
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type =
                        module_->types.pointer_to(recv_type);
                    this_addr->children.push_back(std::move(recv_ref));
                    auto out = make_node(IrKind::Call, n);
                    out->callee = target;
                    out->type = target->return_type;
                    mark_virtual_operator_call(*out, recv_type->class_def);
                    out->children.push_back(std::move(this_addr));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
            }
            // Without its object the first argument would be taken for `this`.
            if (target_is_call_operator(target) && !target->is_static && !names_member_function(callee, *target)) {
                return hard_placeholder(n, "the object that this call names was not found");
            }
        }
        // #3066 — [expr.prim.id.general]/3, [class.static.mfct]/2: a non-static
        // member named where there is no `*this` of its class.
        if (target->owning_class && !target->is_static && !target->is_constructor && !target->is_destructor
            && !target->params.empty() && target->params[0] && target->params[0]->name == "this"
            && names_member_function(callee, *target)) {
            report_lowering_error(diag_loc(n), "call to the non-static member function '"
                + std::string(target->owning_class->name) + "::" + member_function_name(*target)
                + "' without an object");
            if (!lowering_error_defers()) return hard_placeholder(n, "member call without an object (ill-formed)");
        }
        auto out = make_node(IrKind::Call, n);
        out->callee = target;
        out->type = target->return_type;
        lower_call_args(n, *out, /*this_arg=*/nullptr);
        return out;
    }

    // C++23 P0849 decay-copy `auto(x)` / `auto{x}`: a functional cast
    // whose destination is the `auto` placeholder. The value is the
    // operand read as a prvalue — which is exactly `to_rvalue`, since
    // that already performs the array-to-pointer decay [conv.array]
    // the decay-copy is usually reached for. `lower_type` cannot
    // spell the placeholder, so this leg has to run BEFORE the
    // builtin-destination branch below. `infer_type` gives the
    // matching answer on the semantics side (deduce_expressions.cpp).
    if (callee.kind == NodeKind::BuiltinType
        && callee.keyword_id == KeywordId::Auto
        && n.children.size() >= 2
        && n.children[1]
        && (n.children[1]->kind == NodeKind::ArgList
            || n.children[1]->kind == NodeKind::InitList)
        && n.children[1]->children.size() == 1
        && n.children[1]->children[0]) {
        const Node& operand = *n.children[1]->children[0];
        IrNodePtr inner = lower_expr(operand);
        // An object of a class is made by its constructor, chosen for the operand: `auto(v)` copies `v`.
        if (inner) {
            TypePtr value = inner->type;
            if (value && value->kind == TypeKind::Reference) value = value->pointee;
            if (value && value->kind == TypeKind::Struct)
                return own_class_prvalue(std::move(inner), value, operand);
        }
        inner = to_rvalue(std::move(inner));
        if (!inner) {
            return placeholder(n, "auto(x) operand didn't lower");
        }
        // `x` may be a reference; the value read through it is none.
        if (inner->kind == IrKind::LValueToRValue && inner->type
            && inner->type->kind == TypeKind::Reference && inner->type->pointee)
            inner->type = inner->type->pointee;
        return inner;
    }

    // Functional-cast / value-init through a builtin type:
    // `int(x)` → cast x to int. `int()` → zero-initialise int.
    // Surfaces in `allocator_traits::construct<int, int>` as
    // `*p = int(args_0)`, the cpplet-V1 stand-in for
    // placement-new of a builtin T.
    //
    // #697 — the destination may also be spelled `decltype(e)`
    // (`decltype(a)(a)`, and nested: `decltype(decltype(a)(a) + a)`).
    // `lower_type` types a DecltypeExpr off its operand, so the same
    // branch serves both spellings, with one split: when the answer
    // is a CLASS type the cast is a constructor call / aggregate
    // init, not a value conversion, so it goes to the same shared
    // builder the `T(args)` NameRef spelling uses — the restamp /
    // Convert logic below would silently mis-model it.
    //
    // #825 — and it may be a `PointerType` node. Source can't spell
    // `int*()` directly, but SUBSTITUTION produces exactly that: in
    // `template<class T> struct Box { T v; void set() { v = T(); } };`
    // the `T()` callee is a bare `NameRef T`, and instantiating
    // `Box<int*>` rewrites it in place to `PointerType(BuiltinType
    // int)`. Class/arithmetic `T` land on the NameRef / BuiltinType
    // spellings above and were fine; a pointer `T` matched no callee
    // shape at all and fell through to the "call callee shape not yet
    // lowered" Placeholder at the end of this function, which the
    // interpreter halts on. `std::unordered_map<K, V*>::operator[]`
    // is the headline casualty (`nn->kv.second = T();`).
    // #3273 — a CV-QUALIFIED destination is the same functional cast:
    // substitution turns the `T(s)` of `template <class T, class S> T
    // fcast(const S& s)` into `(QualifiedType const (BuiltinType
    // unsigned char))(s)` for `fcast<const unsigned char>` (and `T(a, b)`
    // into a `const Pt` callee for `T = const Pt`), which matched no
    // callee shape and fell through to the "call callee shape not yet
    // lowered" Placeholder. A prvalue of a non-class type has no cv
    // ([expr.type]/2), so a scalar destination is the cast to the
    // unqualified type, read below; a class one is the construction the
    // unqualified spelling builds ([expr.type.conv]/2).
    const Node* cv_core = &callee;
    while (cv_core->kind == NodeKind::QualifiedType
           && (cv_core->keyword_id == KeywordId::Const
               || cv_core->keyword_id == KeywordId::Volatile)
           && cv_core->children.size() == 1 && cv_core->children[0]) {
        cv_core = cv_core->children[0].get();
    }
    // `Pair<int>{e0, e1}` with `template <class T> using Pair = T[2];` — a temporary array, as with
    // the name of an array type above.
    if ((cv_core->kind == NodeKind::ArrayType || cv_core->kind == NodeKind::DecltypeExpr)
        && n.children.size() >= 2 && n.children[1] && n.children[1]->kind == NodeKind::InitList) {
        const TypePtr array = lower_type(*cv_core);
        if (array && array->kind == TypeKind::Array && array->array.size > 0)
            return array_list_temporary(*n.children[1], array);
    }
    TypePtr cv_target = nullptr;
    if (cv_core != &callee) {
        cv_target = lower_type(*cv_core);
        if (cv_target && cv_target->kind == TypeKind::Struct
            && cv_target->class_def && n.children.size() >= 2
            && n.children[1]
            && (n.children[1]->kind == NodeKind::InitList
                || n.children[1]->kind == NodeKind::ArgList)) {
            if (auto built = build_class_init_prvalue(
                    n, *n.children[1], cv_target)) {
                return built;
            }
        }
        if (!cv_target || !is_scalar_kind(cv_target)) cv_target = nullptr;
    }
    if (cv_target
        || callee.kind == NodeKind::BuiltinType
        || callee.kind == NodeKind::DecltypeExpr
        || callee.kind == NodeKind::PointerType
        || callee.kind == NodeKind::MemberPointerType) {   // #887
        TypePtr target_type = cv_target ? cv_target : lower_type(callee);
        if (target_type
            && callee.kind == NodeKind::DecltypeExpr
            && target_type->kind == TypeKind::Struct
            && target_type->class_def) {
            if (n.children.size() >= 2 && n.children[1]
                && (n.children[1]->kind == NodeKind::ArgList
                    || n.children[1]->kind == NodeKind::InitList)) {
                if (auto built = build_class_init_prvalue(
                        n, *n.children[1], target_type)) {
                    return built;
                }
            }
            return placeholder(n,
                "decltype functional cast to a class type");
        }
        // #836 — the BRACE spelling `int{5}` / `int{}` lands here with
        // an `InitList` args slot (the `brace-construct-expr` parser
        // rule builds `CallExpr(Type, InitList)` by design, so lowering
        // can tell `T{…}` from `T(…)`), while this leg accepted only
        // `ArgList`. Every builtin brace functional cast therefore fell
        // through to the "call callee shape not yet lowered"
        // Placeholder at the end of this function — including `T{}`
        // after substitution, which is why brace value-init failed for
        // EVERY `T` inside a template. The alias-routed twin above
        // (CB-132, `std::byte{0x33}`) already accepts both spellings;
        // this brings the direct-builtin / pointer leg in step.
        //
        // For a SCALAR destination the two spellings mean the same
        // thing — [dcl.init.list]/3.9 makes `int{5}` direct-init from
        // the single element, i.e. exactly `int(5)` — with one extra
        // restriction the braces add: narrowing is ill-formed. That is
        // a semantic check, and it stays where the other one lives
        // (compiler.cpp's brace-narrowing `validate_*` pass), not here:
        // by the time lowering runs, a rejected tree never reaches it.
        if (target_type
            && n.children.size() >= 2
            && n.children[1]
            && (n.children[1]->kind == NodeKind::ArgList
                || n.children[1]->kind == NodeKind::InitList)) {
            const Node& args = *n.children[1];
            if (args.children.empty()) {
                // Value-init: zero of target type.
                if (target_type->kind == TypeKind::Float) {
                    auto z = make_node(IrKind::FloatConst, n);
                    z->float_value = 0.0;
                    z->type = target_type;
                    return z;
                }
                if (target_type->kind == TypeKind::Bool) {
                    auto z = make_node(IrKind::BoolConst, n);
                    z->bool_value = false;
                    z->type = target_type;
                    return z;
                }
                // #825 — a pointer destination value-initialises to
                // the NULL POINTER, not to an integer 0 payload. The
                // alias-routed twin of this branch (the CB-97 arm in
                // the NameRef/QualifiedName/TemplateId leg above)
                // already emits `NullPtrConst`; keep the two in step
                // so `T()` behaves the same whichever spelling of the
                // pointer type reaches here.
                if (target_type->kind == TypeKind::Pointer
                    || target_type->member_of) {   // #2300 T7c-2a
                    auto z = make_node(IrKind::NullPtrConst, n);
                    z->type = target_type;
                    return z;
                }
                auto z = make_node(IrKind::IntConst, n);
                z->int_value = 0;
                z->type = target_type;
                return z;
            }
            if (args.children.size() == 1 && args.children[0]) {
                IrNodePtr inner = lower_expr(*args.children[0]);
                // #3122 — `void(e)` IS the cast expression `(void)e`
                // ([expr.type.conv]/2), so its operand is discarded the
                // same way: `void(L{})` destroys the temporary, and
                // `void(p->v)` reads nothing. Only the parenthesised
                // spelling: `void{e}` is ill-formed ([expr.type.conv]/2
                // allows only an empty braced list for `void`).
                if (inner && inner->type && target_type
                    && target_type->kind == TypeKind::Void
                    && args.kind == NodeKind::ArgList) {
                    if (IrNodePtr cv = discard_void_cast_operand(
                            inner, *args.children[0], n, target_type)) {
                        return cv;
                    }
                }
                inner = to_rvalue(std::move(inner));
                if (!inner) {
                    return placeholder(n,
                        "functional-cast operand didn't lower");
                }
                // #698 — [expr.type.conv]/2: `int(y)` is
                // direct-initialisation of the target from `y`, i.e.
                // an EXPLICIT conversion context, so a class operand
                // reaches the builtin destination through its
                // conversion function and `explicit operator int` IS
                // a candidate (same rule static_cast gets in
                // lower_expr's NamedCast branch). Without this the
                // fall-through below just RESTAMPED the struct's
                // payload as `int`, which the interpreter flattens to
                // 0 — silently. Re-lower the operand as an lvalue:
                // `apply_user_conversion` wants the receiver, not the
                // to_rvalue'd struct value.
                TypePtr inner_class_t = inner->type;
                if (inner_class_t
                    && inner_class_t->kind == TypeKind::Reference) {
                    inner_class_t = inner_class_t->pointee;
                }
                if (inner_class_t
                    && inner_class_t->kind == TypeKind::Struct
                    && inner_class_t->class_def
                    && is_scalar_kind(target_type)) {
                    const Node* fc_tid =
                        n.children.empty() ? nullptr : n.children[0].get();
                    if (TypePtr dst = functional_cast_conversion_dst(
                            inner_class_t, target_type, n, fc_tid,
                            args.children[0].get())) {
                        IrNodePtr recv = lower_expr(*args.children[0]);
                        IrNodePtr conv = recv
                            ? apply_user_conversion(std::move(recv),
                                                    dst, n,
                                                    ConvInit::Direct,
                                                    args.children[0].get(),
                                                    fc_tid)
                            : nullptr;
                        if (conv && (conv->kind == IrKind::Call
                                     || conv->kind == IrKind::VirtualCall)) {
                            inner = std::move(conv);
                        }
                    }
                }
                // C5 of #1051 — both remaining legs below MINT a
                // type for the operand: the reference leg wraps it
                // in an `LValueToRValue` stamped `target_type`, and
                // the last one RESTAMPS the operand's own node with
                // it. That is right for `int(x)` where `x` is
                // already an int-ish value, and wrong for an operand
                // with NO type — the stamp is then the only thing
                // that makes the node look typed, so a class value
                // whose type never resolved reaches `int(...)`,
                // becomes an `int`-stamped struct payload and the
                // interpreter flattens it to 0. That is the exact
                // silent failure the `operator int()` rescue above
                // was written for ("the fall-through below just
                // RESTAMPED the struct's payload as `int`, which the
                // interpreter flattens to 0 — silently"), and the
                // rescue cannot reach an untyped operand because
                // every conversion leg needs a KNOWN class. Refuse
                // it instead of minting a type for it. A `(Reference
                // ?)` half-type counts as untyped: `type_unusable`
                // peels one reference first.
                if (auto ph = require_typed(*this, *inner,
                                            TypePos::ConvertOperand,
                                            "functional cast operand",
                                            nullptr, n)) {
                    return ph;
                }
                return finish_scalar_functional_cast(
                    std::move(inner), target_type, n);
            }
        }
    }

    // Member call: callee is MemberAccess; punct_id is `.` or `->`.
    if (callee.kind == NodeKind::MemberAccess) {
        if (callee.children.size() < 2) {
            return placeholder(n, "member-call callee missing parts");
        }
        const Node& obj_ast = *callee.children[0];
        const bool is_dtor_call = callee.is_destructor_name;
        // CB-138: when the parser folds `obj.fn<I>(args)` it
        // produces `MemberAccess(obj, TemplateId(fn, <I>))` —
        // descend into the TemplateId head so the rest of this
        // path (which inspects `method_ast.text` /
        // `method_ast.resolved_decl`) sees the NameRef directly.
        // The resolver pins `resolved_decl` on both nodes. Skip
        // the descent for destructor calls: `p->~T()` after
        // substitution lands here as
        // `MemberAccess(~, TemplateId(NameRef pair, args))` and
        // the dtor-lookup path keys on the full
        // class-template-instance name (`~pair<int, int>`), not
        // the primary's bare name.
        const Node* method_ast_ptr = callee.children[1].get();
        // #812 — `b.A::f(x)`: a QUALIFIED call to a base-class member
        // function. The member slot is a `QualifiedName` naming the
        // base the function is looked up in, exactly as it is for the
        // DATA-member form `d.B1::x` that `lower_member_access` peels
        // (#627) — but this path only ever accepted a bare NameRef,
        // so every qualified CALL fell out at the "method not
        // NameRef" Placeholder below, hidden base overload or not.
        //
        // Two consequences follow from the qualifier and both are
        // handled below: the method is looked up in the QUALIFIER's
        // class (so a derived overload that hides the base one does
        // not win, [class.member.lookup]) and dynamic dispatch is
        // suppressed ([class.virtual]: explicit qualification with
        // `::` suppresses the virtual call mechanism — `b.A::v()` is
        // *the* way to devirtualise). The receiver stays the
        // most-derived pointer, per the #593 rule the
        // inherited-method path already follows.
        const auto member_name = ast_helpers::member_function_name(*method_ast_ptr);
        // `p->B::~B()` names the destructor of `B`, and that one runs.
        const bool qualified_dtor = is_dtor_call
            && method_ast_ptr->kind == NodeKind::QualifiedName && method_ast_ptr->is_destructor_name
            && member_name.qualified;
        NodePtr method_qualifier_owner = is_dtor_call && !qualified_dtor ? nullptr
            : ast_helpers::member_function_qualifier(member_name);
        const Node* method_qualifier = method_qualifier_owner.get();
        const Node* qualified_method_ast = is_dtor_call ? nullptr : member_name.qualified;
        const Node* method_template_id = is_dtor_call ? nullptr : member_name.template_id;
        if (!is_dtor_call || qualified_dtor) method_ast_ptr = member_name.leaf;
        const Node& method_ast = *method_ast_ptr;
        // Pseudo-destructor call on a non-class receiver
        // (`p->~int()` after `T = int` substitution) — no class
        // scope exists, no dtor to invoke, the call is a no-op per
        // [expr.call]/5. Decided BELOW at the `class_of` check, not
        // here: an unpinned dtor NAME is not evidence of a scalar
        // receiver — `t.~Str()` through an alias of a class-template
        // instance arrives unpinned too, and no-op'ing it here
        // skipped a real destructor (#601).
        if (!is_dtor_call && method_ast.kind != NodeKind::NameRef) {
            return placeholder(n, "member-call method not NameRef");
        }
        // `il.size()` / `il.begin()` / `il.end()` against a constexpr
        // `initializer_list` local that was substituted to its
        // brace-init list. The IL has no backing storage in the
        // interpreter, so we synthesize the answer from the
        // InitList's element count. `.begin()` and `.end()` return
        // a pointer at runtime, but inside a `static_assert` they
        // are only used as iterators against each other or to
        // index the list — neither requires a real pointer value,
        // and the matching subscript shortcut in
        // `lower_subscript_expr` reaches into the same InitList.
        if (obj_ast.kind == NodeKind::InitList) {
            if (method_ast.text == "size") {
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = static_cast<std::int64_t>(
                    obj_ast.children.size());
                out->type = size_t_ir_type();
                return out;
            }
            if (method_ast.text == "begin"
                || method_ast.text == "end") {
                // A fold of a constexpr `initializer_list` LOCAL gets
                // a real pointer into a hidden backing array, so
                // `*a.begin()` reads an element instead of trapping
                // on a null deref (#495).
                if (auto iter = build_const_il_iter(
                        obj_ast, method_ast.text == "end")) {
                    return iter;
                }
                // Otherwise: no real pointer — synthesize a typed
                // null. Used only by static_assert chains that
                // compare two such "pointers" or pass them to other
                // constexpr helpers that bottom out before
                // dereferencing.
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = (method_ast.text == "end")
                    ? static_cast<std::int64_t>(obj_ast.children.size())
                    : 0;
                out->type = size_t_ir_type();
                return out;
            }
        }
        IrNodePtr obj_ir = lower_expr(obj_ast);
        if (!obj_ir) return placeholder(n, "member-call obj didn't lower");
        if (callee.punct_id == PunctuatorId::Arrow) {
            // [expr.ref]/2: when `obj->m()` has class-typed `obj` with
            // a user-defined `operator->`, rewrite as
            // `(obj.operator->())->m()` and recurse until the result
            // is a pointer / reference. Mirrors the same chase in
            // `lower_member_access` (CB-123) — both arrow shapes
            // (`.->field` and `.->method()`) need the chase or the
            // call path bottoms out with "member-call on non-class
            // type" once an iterator's `operator->` returns the
            // raw pointee. CB-227.
            while (obj_ir && obj_ir->type) {
                TypePtr t = obj_ir->type;
                if (t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
                if (t->kind != TypeKind::Struct || !t->class_def) break;
                Class* arrow_cls = t->class_def;
                bool arrow_ambig = false;
                Function* op_arrow = find_method(arrow_cls, "operator->",
                                                  arrow_ambig,
                                                  /*receiver_is_const=*/true, 0);
                if (!op_arrow || arrow_ambig) break;
                obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
                auto this_addr = make_node(IrKind::UnaryOp, n);
                this_addr->un_op = UnOp::AddrOf;
                this_addr->type = module_->types.pointer_to(
                    module_->types.struct_of(arrow_cls));
                this_addr->children.push_back(std::move(obj_ir));
                auto call = make_node(IrKind::Call, n);
                call->callee = op_arrow;
                call->type = op_arrow->return_type;
                call->children.push_back(std::move(this_addr));
                obj_ir = std::move(call);
            }
            auto deref = make_node(IrKind::UnaryOp, callee);
            deref->un_op = UnOp::Deref;
            // #1140 — `->` takes a POINTER, so the operand's
            // lvalue-to-rvalue peel comes FIRST and the pointer deref
            // second. Peeling ONE level of "Pointer or Reference" is
            // one short for the `T*&` an `operator[]` / any
            // reference-returning accessor hands back: `v[0]->m` typed
            // the object `T*` instead of `T`, and only
            // `class_of_operand`'s extra pointer peel hid it — the same
            // peel that read `S**` as an `S`.
            if (TypePtr dt = deref_result_type(obj_ir->type)) {
                deref->type = dt;
            }
            obj_ir = pointer_operand_value(   // #1895
                to_rvalue(std::move(obj_ir)));
            deref->children.push_back(std::move(obj_ir));
            obj_ir = std::move(deref);
        }
        // C1 of #1051 — `Unknown` (an untyped receiver) still takes the
        // same exit as a KNOWN non-class type, as `class_of` did,
        // EXCEPT at the pseudo-destructor no-op below, which C5 armed.
        // #1140 — the OBJECT contract (require_typed.h): the `->`
        // arm above already emitted the deref, so a receiver still
        // typed `Pointer` is a pointer-to-pointer-to-class, not an
        // object. `class_of_operand` peels that second level and runs
        // the pointee's members on a pointer value — which is how
        // `p->~T()` with `T = S*` (`allocator_traits::construct` on a
        // `vector<unique_ptr<X>*>` element) ran `~unique_ptr<X>` on the
        // pointer. Answering `No` here routes it to the [expr.call]/5
        // scalar pseudo-destructor no-op just below, which is correct.
        Class* cls =
            class_of_object_operand(*obj_ir).class_or_null_folding_unknown();
        if (!cls) {
            // C5 of #1051 — the [expr.call]/5 no-op is for a receiver
            // whose type is KNOWN and scalar. An UNTYPED receiver is
            // not that: `p->~T()` on a variable whose own type never
            // resolved silently became "destroy nothing", so the
            // object's destructor never ran and its resource leaked
            // (or, for a by-address class, was freed twice later by
            // the owner that outlived it). The non-dtor leg below has
            // been loud since #979 — "member-call on non-class type" —
            // and this was the one exit that swallowed the same
            // evidence. `require_typed` answers null for a KNOWN type
            // (including a `Struct` with no `class_def`, which
            // `class_of_operand` also calls `Unknown`), so a genuine
            // scalar pseudo-destructor keeps the no-op.
            if (is_dtor_call) {
                if (auto ph = require_typed(*this, *obj_ir,
                                            TypePos::MemberBase,
                                            "pseudo-destructor receiver",
                                            nullptr, n)) {
                    return ph;
                }
            }
            // The deferred [expr.call]/5 no-op: a destructor call
            // whose receiver really is non-class (scalar pseudo-
            // destructor). See the comment above `method_ast`.
            // The object expression is evaluated: `d[--n].~T()`.
            if (is_dtor_call) {
                auto noop = make_node(IrKind::IntConst, n);
                noop->int_value = 0;
                noop->type = module_->types.void_t();
                return sequence_discarded(std::move(obj_ir), std::move(noop), n);
            }
            // #979 — name the receiver's IR type and the method being
            // called instead of a bare bucket.
            return placeholder(n, "member-call on non-class type: "
                + spell_ir_type_for_reason(obj_ir->type) + "."
                + std::string(method_ast.text));
        }

        // #812 — the class the METHOD NAME is looked up in. Normally
        // the receiver's class; for `b.A::f(x)` the qualifier's,
        // which is what makes a base overload hidden by a derived
        // one reachable without a `using`-declaration.
        Class* lookup_cls = cls;
        if (method_qualifier) {
            Class* qc = member_qualifier_class(cls, *method_qualifier);
            if (!qc) return placeholder(n, "member qualifier class unresolved");
            if (qc != cls && !callable_select::class_is_base_of(qc, cls)) {
                report_lowering_error(diag_loc(callee),
                    "qualified member class is not a base of the receiver");
                return placeholder(n, "unrelated member qualifier");
            }
            lookup_cls = qc;
        }

        // Receiver const-ness from the source-level AST — IR
        // types don't carry cv, so we ask the source. The dot
        // form (`x.method()`) inspects `obj_ast` directly; the
        // arrow form (`p->method()`) maps to the pointee's
        // const-ness via the pointer-deref helper.
        const bool recv_is_const = (callee.punct_id == PunctuatorId::Arrow)
            ? ast_pointer_deref_is_const(obj_ast)
            : ast_receiver_is_const(obj_ast);
        // Value category of the receiver — `&`/`&&` ref-qualified
        // overload selection ([over.match.funcs]/5). `p->m()` derefs a
        // pointer (lvalue); `x.m()` inspects the receiver expression.
        // CB-162.
        const bool recv_is_rvalue = (callee.punct_id == PunctuatorId::Arrow)
            ? false
            : ast_receiver_is_rvalue(obj_ast);
        // Member-template instances are stored on the class
        // with their full mangled name (e.g. `mul<int>`), so
        // looking them up by the source text (`mul`) misses.
        // Prefer the resolved_decl pinning when present —
        // `resolve_member_call` instantiated the template and
        // pinned the concrete spec onto the method NameRef.
        Function* method = nullptr;
        bool ambiguous = false;
        // Hoisted out of the `!method` branch below: the ambiguity
        // diagnostic needs it too, to tell an arity-dead call apart
        // from a real tie (#530).
        int call_arg_count = -1;
        if (n.children.size() >= 2 && n.children[1]
            && n.children[1]->kind == NodeKind::ArgList) {
            call_arg_count = static_cast<int>(
                n.children[1]->children.size());
        }
        // Two-pass refactor (slice 5 — member-call pinned target).
        // Binding pass pre-populates the side-table for the
        // common `method_ast.resolved_decl → fn_ast_to_ir_`
        // path. On miss fall back to live lookup; the
        // find_method-on-receiver-class branch below still
        // needs lowering-time `cls` so it stays inline.
        if (auto cs_it = callsite_target_.find(NodeKey{&n});
            cs_it != callsite_target_.end()) {
            method = cs_it->second;
        } else {
            method = resolve_member_call_target_pinned(method_ast);
            // #812 — for `b.A::f(x)` the semantic resolver pins the
            // target on the QualifiedName node, not on its leaf.
            if (!method && qualified_method_ast) {
                method = resolve_member_call_target_pinned(
                    *qualified_method_ast);
            }
        }
        // #812 — a pin is only usable here if it names a member of
        // the QUALIFIER's class (or one of its bases). A pin left on
        // the derived override would silently undo the qualification,
        // which is the one thing `b.A::f(...)` is written to prevent;
        // drop it and let the find_method below search `lookup_cls`.
        // #3164 — checked when the qualifier names the receiver's own
        // class too: the resolver may have pinned the member of the
        // class the qualifier names at the CALL SITE (a same-named
        // class shadowing the receiver's), which the member-qualified
        // lookup above has just overruled.
        if (method && method_qualifier) {
            bool pin_ok = (method->owning_class == lookup_cls);
            if (!pin_ok && method->owning_class) {
                std::vector<std::size_t> probe;
                bool probe_ambig = false;
                pin_ok = path_to_subobject(lookup_cls,
                                            method->owning_class,
                                            probe, probe_ambig)
                         && !probe_ambig;
            }
            if (!pin_ok) method = nullptr;
        }
        // CB-214 — a field-as-callable pin. `resolve_member_call`
        // (overload_calls.cpp, "CB-214 step 2") pins `obj.fn(args)`, where
        // `fn` is a class-typed DATA member, to `operator()` of the
        // FIELD's class, and RECORDS that on the member name
        // (`is_field_callable_pin`, #1788). That function is not
        // called with the receiver as `this` ([over.call.object]:
        // the object expression is `obj.fn`) — even when its class is
        // ALSO a base of the receiver (`struct D : Fn, H {}` with
        // `H::fn` a `Fn`), so the route is read from the producer's
        // record, never inferred from the pin's owner class. Keep the
        // pin aside for the field branch below, which builds `obj.fn`
        // (through the base subobject when `fn` is inherited, or the
        // static member object) and calls the pinned `operator()` on
        // it.
        Function* field_callable_pin = nullptr;
        if (method
            && (method_ast.is_field_callable_pin
                || (qualified_method_ast
                    && qualified_method_ast->is_field_callable_pin)
                || (callee.children[1]
                    && callee.children[1]->is_field_callable_pin))) {
            field_callable_pin = method;
            method = nullptr;
        }
        // Wave d08 (#1452) — `d.B::operator=(e)` / `this->B::operator=(o)`
        // with no pin: `B`'s assignment is the implicitly-declared one
        // (the name-only `find_method` below would take any other
        // one-parameter `operator=` B or ITS bases declare).
        if (!method && !field_callable_pin && method_qualifier && !is_dtor_call
            && method_ast.text == "operator=") {
            if (IrNodePtr out = lower_implicit_assign_by_name(n, obj_ir, lookup_cls))
                return out;
        }
        if (!method && !field_callable_pin) {
            // Pass the call's user-arg count so the picker
            // discriminates among same-name overloads on arity
            // (`compare(sv)` vs `compare(p, n, sv)`). Without
            // this, find_method matched by name alone and
            // returned whichever overload sorted last on the
            // class's method list — surfacing as a wrong-overload
            // dispatch (`a.compare(b)` evaluating the 3-arg body
            // with uninitialised params). Computed above.
            // Pseudo-destructor call (`p->~T()`): the parser stores
            // the trailing class name as a NameRef whose text is
            // just `T` (the `~` token is consumed and recorded as a
            // flag). The class's destructor lives in `cls->methods`
            // under the synthetic name `~ClassName`, so look it up
            // by that mangled form. Without this the lookup hit
            // every same-name ctor in the class — `struct P { P();
            // P(int); };` then ambig'd `p->~P()` against the two
            // `P` ctor entries. CB-91.
            std::string dtor_name_buf;
            std::string_view lookup_name = method_ast.text;
            if (is_dtor_call) {
                dtor_name_buf.reserve(method_ast.text.size() + 1);
                dtor_name_buf.push_back('~');
                dtor_name_buf.append(method_ast.text);
                lookup_name = dtor_name_buf;
            }
            method = find_method(lookup_cls, lookup_name, ambiguous,
                                  recv_is_const, call_arg_count,
                                  recv_is_rvalue);
            // #601: `p->~T()` where T is bound to an ALIAS of the
            // receiver's class (`using Str = Basic<char>`, T = Str)
            // spells `~Str`, which matches no method entry — the
            // dtor is registered as `~Basic<char>`. The name after
            // `~` only has to denote the receiver's type, so on a
            // miss dispatch to the receiver class's own destructor
            // entry directly.
            // `cls->methods` lists inherited entries first, so it is
            // `find_dtor` that answers, not the first destructor there;
            // and a template parameter spelled like a base (`p->~T()`
            // with `T` = `struct Obj : ::T`) finds the base's by name.
            // `p->~S<int>()` finds nothing by name.
            if (is_dtor_call && (!method || method->owning_class != lookup_cls)) {
                method = find_dtor(lookup_cls);
                ambiguous = false;
            }
            if (!method && is_dtor_call) {
                // No dtor entry at all — the class's destructor is
                // trivial/implicit, and invoking it is a no-op
                // ([class.dtor]/13 pseudo-dtor semantics). Without
                // this, `p->~T()` on a trivially-destructible class
                // type spelled via an alias lands on the "method
                // not found" Placeholder and traps at run time.
                auto noop = make_node(IrKind::IntConst, n);
                noop->int_value = 0;
                noop->type = module_->types.void_t();
                return sequence_discarded(std::move(obj_ir), std::move(noop), n);
            }
        }
        // Ambiguity tiebreak: when two same-name methods exist
        // at the same const-ness (e.g. `push_back(const T&)` +
        // `push_back(T&&)`), the resolver may pin
        // `method_ast.resolved_decl` on the PRIMARY template's
        // overload but the substituted instance's methods carry
        // a different `ast_node` — so `fn_ast_to_ir_` misses
        // and `find_method` reports the pair as ambiguous.
        // Lower the call's args here and rank each candidate by
        // its first user-param's ref kind (`&` vs `&&`) against
        // the arg's value category to pick the right
        // post-substitution method.
        if (ambiguous && n.children.size() >= 2 && n.children[1]
            && n.children[1]->kind == NodeKind::ArgList) {
            const Node& args_ast = *n.children[1];
            // [P5]-aware gather (#541): an overload set declared in a
            // base is rankable too, as long as the tie is not a
            // [P5b]/[P5c] subobject verdict — see `repick_candidates`.
            std::vector<Function*> hits =
                callable_select::repick_candidates(lookup_cls,
                                                   method_ast.text);
            // Pre-lower each arg once so we can ask its IR type
            // for type-based discrimination (class vs pointer,
            // int vs pointer). The pre-lower is read-only — the
            // real call-args lowering further down still owns
            // emit-side state. Costs one extra IR walk per
            // ambiguous candidate set; worth it because the
            // alternative ("same arity, same const-ness, same
            // ref-kind binding") tiebreak loses the canonical
            // `(X) vs (const CharT*)` case in class-template
            // member overload sets — every `<string_view>`
            // method dispatches against its `(const CharT*)`
            // sibling otherwise.
            std::vector<TypePtr> arg_types;
            std::vector<std::vector<TypePtr>> list_elem_types;
            SemanticBindingVeto veto;
            prelower_repick_args(args_ast, arg_types, list_elem_types,
                                 &veto);
            // Ambiguity-recovery re-pick — scoring + arity gate
            // live in callable_select (#471, policies [P1]/[P7]/
            // [P10]).
            if (Function* best = callable_select::repick_method_by_score(
            module_->target.info, hits, args_ast, arg_types, /*has_implicit_this=*/true,
                    &list_elem_types, &veto)) {
                method = best;
                ambiguous = false;
            }
        }
        if (ambiguous) {
            emit_ambiguous_member(n, *lookup_cls, method_ast.text,
                                   call_arg_count);
            return placeholder(n, "ambiguous member call");
        }
        // CB-156 — member-template call site (`h.cast_ptr<T>()`).
        // When the bare-name lookup misses an instantiated member
        // template (its `m->name` carries the mangled args, e.g.
        // `cast_ptr<int>`), rebuild the mangled name from the
        // TemplateId AST and retry. The resolver pins this on
        // direct calls but doesn't reliably pin from inside a
        // free fn template's body, so we do the lookup here.
        if (!method && method_template_id
            && method_template_id->children.size() >= 2
            && method_template_id->children[1]
            && method_template_id->children[1]->kind
                   == NodeKind::TemplateArgList) {
            std::string mangled;
            mangled.append(method_ast.text.data(), method_ast.text.size());
            mangled.push_back('<');
            const Node& args = *method_template_id->children[1];
            bool ok = true;
            for (std::size_t k = 0; k < args.children.size(); ++k) {
                if (k) mangled.append(", ");
                if (!args.children[k]
                    || !canonical::spell(*args.children[k], mangled, module_->target.info)) {
                    ok = false; break;
                }
            }
            if (ok) {
                mangled.push_back('>');
                // Try bare form first (`cast_ptr<int>`) — covers
                // ordinary class member templates whose instances
                // get registered without the class prefix.
                bool m_ambig = false;
                Function* m2 = find_method(lookup_cls, mangled, m_ambig,
                                            recv_is_const, -1);
                if (!m2 && !lookup_cls->name.empty()) {
                    // Member-template-of-class-template path
                    // registers with the prefixed form
                    // (`V<int>::eb<int, int>` /
                    // `holder::cast_ptr<int>`). Build that and
                    // retry.
                    // #1037 — the instantiator keys that Function off
                    // the DECLARATION's owner name, which is bare;
                    // `Class::name` carries the owner prefix since A6.
                    const std::string_view lc_leaf = lookup_cls->leaf;
                    std::string prefixed;
                    prefixed.reserve(lc_leaf.size() + 2 + mangled.size());
                    prefixed.append(lc_leaf.data(), lc_leaf.size());
                    prefixed.append("::");
                    prefixed.append(mangled);
                    m2 = find_method(lookup_cls, prefixed, m_ambig,
                                      recv_is_const, -1);
                }
                if (m2 && !m_ambig) method = m2;
            }
        }
        // CB-214 — call `operator()` on a class-typed member object
        // `fa` (a field access, a reference field, or a static member
        // object): the object is the `this` of the call, never the
        // enclosing receiver. Prefers the semantic pin
        // (`field_callable_pin`) when it names the member's class —
        // that is the overload `resolve_member_call` ranked — and
        // falls back to the arity pick otherwise. Null when `fa` is
        // not a class object with an `operator()`.
        auto call_field_functor = [&](IrNodePtr& fa) -> IrNodePtr {
            if (!fa || !fa->type) return nullptr;
            TypePtr fv = fa->type;
            if (fv->kind == TypeKind::Reference && fv->pointee) {
                fv = fv->pointee;
            }
            if (fv->kind != TypeKind::Struct || !fv->class_def) {
                return nullptr;
            }
            Class* fcls = fv->class_def;
            bool op_ambig = false;
            int op_arg_count = -1;
            if (n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ArgList) {
                op_arg_count = static_cast<int>(
                    n.children[1]->children.size());
            }
            // The pin may be a member of a base of the field's class: an
            // inherited `operator()`, or one a using-declaration names.
            bool pin_applies = field_callable_pin
                && field_callable_pin->owning_class == fcls;
            if (field_callable_pin && !pin_applies && field_callable_pin->owning_class) {
                std::vector<std::size_t> base_path;
                bool base_ambiguous = false;
                pin_applies = path_to_subobject(fcls, field_callable_pin->owning_class,
                                                base_path, base_ambiguous)
                    && !base_ambiguous;
            }
            Function* op_call = pin_applies
                ? field_callable_pin
                : find_method(fcls, "operator()", op_ambig,
                              ast_receiver_is_const(callee),
                              op_arg_count);
            if (!op_call) return nullptr;
            if (op_call->is_static) {
                // P1169 static `operator()`: no receiver; the member
                // access is still evaluated.
                auto out = make_node(IrKind::Call, n);
                out->callee = op_call;
                out->type = op_call->return_type;
                lower_call_args(n, *out, /*this_arg=*/nullptr);
                return sequence_static_receiver(n, std::move(out),
                                                std::move(fa));
            }
            auto this_addr = make_node(IrKind::UnaryOp, n);
            this_addr->un_op = UnOp::AddrOf;
            this_addr->type = module_->types.pointer_to(fv);
            this_addr->children.push_back(std::move(fa));
            auto out = make_node(IrKind::Call, n);
            out->callee = op_call;
            out->type = op_call->return_type;
            // #3226 — `this->v(a)`, `o.v(a)`, `p->v(a)` over a member
            // `V& v` call a virtual `operator()` through the vtable
            // ([class.virtual]/2, [over.call.object]), as the bare `v(a)`
            // arms do (30ef63ed); a non-virtual target is untouched.
            mark_virtual_operator_call(*out, fcls);
            out->children.push_back(std::move(this_addr));
            lower_call_args(n, *out, /*this_arg=*/nullptr);
            return out;
        };
        // `c.operator Pl()` where the class has a conversion function
        // template: the name's type is what it is deduced from
        // ([temp.mem]/8, [temp.deduct.conv]).
        if (!method && !field_callable_pin && method_ast.kind == NodeKind::NameRef
            && method_ast.children.size() == 1 && method_ast.children[0]
            && method_ast.children[0]->kind == NodeKind::OperatorName
            && method_ast.children[0]->children.size() == 1
            && method_ast.children[0]->children[0]) {
            const Node& written = *method_ast.children[0]->children[0];
            if (const TypePtr to = lower_type(written)) {
                method = instantiate_class_conversion_template(
                    lookup_cls, to, n, declared_scalar_builtin(&written, to), &written);
            }
        }
        if (!method) {
            // No method with this name on `cls` — try a field of
            // function-pointer type. `h.f(21)` where `Holder::f` is
            // a `int (*)(int)` field lowers to an indirect call
            // through the loaded field value. Mirrors the free
            // function-pointer call shape above (callee NameRef
            // resolving to a `Pointer(Function)` lvalue).
            // CB-129.
            std::vector<std::size_t> field_path;
            bool field_ambig = false;
            if (find_field(cls, method_ast.text, field_path, field_ambig)
                && !field_ambig
                && !field_path.empty()) {
                obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
                auto fa = build_field_chain(std::move(obj_ir), cls,
                                              field_path,
                                              /*subobj_after_first=*/false,
                                              n);
                if (IrNodePtr out = call_through_function_value(fa, n)) return out;
                // Callable class FIELD via MemberAccess callee:
                // `parent_->pred_(*it)` where `pred_` is a class-
                // typed field of `parent_` carrying `operator()`.
                // Find `operator()` on the field's class and emit
                // a member call with `&field` as `this`. Mirrors the
                // NameRef-callee field branch in `lower_call_expr`
                // (CB-205 follow-on for the MemberAccess-callee
                // shape — surfaces in `filter_view::iterator::
                // operator++`'s `parent_->pred_(*current_)`).
                if (IrNodePtr out = call_field_functor(fa)) return out;
            }
            // A STATIC data member of class type (`struct H { static
            // Fn fn; }; h.fn(4)`, own or inherited) is not in the
            // layout, so `find_field` misses it; the semantic pin
            // still names its class's `operator()`. Lower the member
            // access itself — it names the static object — and call
            // the pinned operator on it.
            if (field_callable_pin) {
                IrNodePtr sm = lower_expr(callee);
                if (IrNodePtr out = call_field_functor(sm)) return out;
            }
            // `c.p(1)` over `static int (*p)(int);`.
            if (obj_ir) {
                IrNodePtr sm = static_member_value_through_bases(cls, method_ast.text, n);
                if (IrNodePtr out = call_through_function_value(sm, n))
                    return sequence_discarded(std::move(obj_ir), std::move(out), n);
            }
            return placeholder(n, "method not found");
        }

        // A non-static call needs one base subobject. Static members do
        // not convert the receiver and remain usable through a repeated base.
        if (method_qualifier && !method->is_static && lookup_cls != cls) {
            std::vector<std::size_t> path;
            bool ambiguous = false;
            if (!path_to_subobject(cls, lookup_cls, path, ambiguous)) {
                report_lowering_error(diag_loc(callee),
                    "qualified member receiver has an ambiguous base subobject");
                return placeholder(n, "ambiguous qualified member receiver");
            }
        }

        // A `static` member reached through an object expression
        // (`s.add(1, 2)` / `p->add(1, 2)`) takes NO receiver:
        // `collect_one_function` synthesises no implicit `this`
        // param for statics, so handing one over shifts every
        // source argument by one slot (#219 / CB-230). The object
        // expression is still evaluated — the standard requires its
        // side effects — and its value discarded, unless it is a
        // plain lvalue read with nothing to evaluate.
        if (method->is_static) {
            auto out = make_node(IrKind::Call, n);
            out->callee = method;
            out->type = method->return_type;
            lower_call_args(n, *out, /*this_arg=*/nullptr);
            return sequence_static_receiver(n, std::move(out),
                                            std::move(obj_ir));
        }

        // A prvalue receiver (`make().foo()`) needs an addressable
        // identity for the synthesized `this` arg. Materialise it
        // first; the temp's dtor fires at scope exit.
        obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);

        // C8 / P2573 — diagnose if the picked method is deleted: ONE
        // report, `report_deleted_call_pick` (lower_class_init.cpp,
        // #1147), keyed and located on the callee node; the OPERATOR
        // routes (`lower_overloaded_bin_op`) take the same helper once
        // std/vector relocates by construction (#1368).
        report_deleted_call_pick(callee, *method);
        // With the nested-subobject layout, an inherited method's OWN
        // field accesses are relative to its owning class's subobject
        // — but `this` itself always points at the MOST-DERIVED
        // object, never a pointer narrowed to that subobject.
        // Narrowing broke two things: virtual dispatch (the subobject
        // Value's type IS the base class, so a virtual call from
        // inside an inherited method never reached an override) and
        // any downcast performed inside the method body itself — the
        // CRTP idiom `static_cast<Derived*>(this)->field` (#593): the
        // narrowed subobject Value has no link back to the enclosing
        // derived object, so a downcast from it can never reach a
        // sibling field. Base-class field accesses inside the callee
        // are remapped against the runtime (most-derived) class via
        // the same KFieldBase machinery already used when the same
        // object is reached through a base pointer (`B* p = &d; p->g();`).
        // Where the class of the method is a base of the object more than
        // once, the qualifier says which one (`d.L::f()`): the address is
        // that of the `L` ([class.member.lookup]/1, [expr.ref]/6), and
        // base_adjust.cpp goes on from there.
        const bool named_subobject = method_qualifier && lookup_cls != cls
            && base_is_repeated(cls, method->owning_class);
        TypePtr addr_pointee = module_->types.struct_of(named_subobject ? lookup_cls : cls);

        // Synthesise `this` argument as `AddrOf(obj)`. The object
        // must be an lvalue for AddrOf to make sense — in idiomatic
        // C++ `obj.m()` always has an lvalue receiver here.
        auto addr = make_node(IrKind::UnaryOp, callee);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(addr_pointee);
        addr->children.push_back(std::move(obj_ir));

        // Virtual methods dispatch at runtime: emit VirtualCall.
        // The static `method` ride-alongs only for return-type +
        // method-name; the interpreter walks the receiver's
        // dynamic class to pick the actual override. We also stash
        // the vtable slot (computed against the static receiver
        // class) so single-inheritance dispatches O(1) instead of
        // walking the method list by name.
        //
        // #812 — UNLESS the member name is explicitly qualified.
        // [class.virtual]: an explicitly qualified member name
        // suppresses the virtual call mechanism, so `b.A::v()` runs
        // the function qualified lookup found and not the override —
        // the standard way to devirtualise. This is the same
        // suppression
        // the implicit-receiver form `A::v()` already applies inside
        // a member body (#639); `this` still stays the most-derived
        // pointer, so calls made *inside* `A::v` keep dispatching
        // dynamically.
        const IrKind call_kind = (method->is_virtual && !method_qualifier)
            ? IrKind::VirtualCall
            : IrKind::Call;
        auto out = make_node(call_kind, n);
        out->callee = method;
        out->type = method->return_type;
        if (call_kind == IrKind::VirtualCall) {
            // Find the slot occupied by `method` in the receiver's
            // static-class vtable. Fall back to method's owning-
            // class slot if the receiver's vtable doesn't carry
            // it (shouldn't happen for well-formed code).
            int slot = -1;
            for (std::size_t i = 0; i < cls->vtable.size(); ++i) {
                if (matches_override(cls->vtable[i], method)) {
                    slot = static_cast<int>(i);
                    break;
                }
            }
            if (slot < 0) slot = method->vtable_slot;
            if (slot >= 0) {
                out->field_index = static_cast<std::uint32_t>(slot);
            }
        }
        out->children.push_back(std::move(addr));
        lower_call_args(n, *out, /*this_arg already added*/ nullptr);
        return out;
    }

    // Callable-EXPRESSION dispatch: the callee is an expression
    // whose static type is a class carrying `operator()`. Three
    // shapes share this code:
    //   * the IIFE `[]{ body }(args)` — `lower_lambdas` has already
    //     synthesised the closure class, so the LambdaExpr lowers to
    //     a prvalue of it;
    //   * the prvalue forms `T{args}(call-args)` /
    //     `make_obj()(call-args)`, where the callee is a CallExpr;
    //   * #623 — any other lvalue expression: `cs[0](2)` off an
    //     array of functors (the dispatch-table shape), `(*p)(2)`,
    //     `(c ? a : b)(2)`.
    // Lower the callee, materialise it if (and only if) it is a
    // prvalue so it has addressable storage — an lvalue passes
    // through, so the call runs against the real object, not a copy
    // — then synthesise the implicit-`this` member call.
    //
    // NameRef/QualifiedName callees are excluded on purpose: a named
    // callee has its own readings far above (the overload picker,
    // the class-typed-variable functor branch) and must keep losing
    // to them, exactly as it does for the fn-ptr branch below.
    if (callee.kind != NodeKind::NameRef
        && callee.kind != NodeKind::QualifiedName) {
        IrNodePtr recv_ir = lower_expr(callee);
        peel_forwarded_addrof(recv_ir);
        TypePtr recv_type = recv_ir ? recv_ir->type : nullptr;
        if (recv_type && recv_type->kind == TypeKind::Reference) {
            recv_type = recv_type->pointee;
        }
        if (recv_type && recv_type->kind == TypeKind::Struct
            && recv_type->class_def) {
            Class* cls = recv_type->class_def;
            bool ambiguous = false;
            int op_arg_count = -1;
            if (n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ArgList) {
                op_arg_count = static_cast<int>(
                    n.children[1]->children.size());
            }
            // #2260 — expression-call resolution ranked operator() with
            // the receiver's cv/ref category. Preserve that winner here.
            Function* method = resolve_member_call_target_pinned(n, cls);
            if (method && !method->owning_class) method = nullptr;
            if (!method) {
                method = find_method(cls, std::string_view("operator()"),
                                     ambiguous, ast_receiver_is_const(callee),
                                     op_arg_count, ast_receiver_is_rvalue(callee));
            }
            if (method && method->is_static) {
                // #692 — C++23 P1169: `make()(2)` on a class with a
                // `static operator()` passes no receiver, but the
                // callee expression still runs.
                auto out = make_node(IrKind::Call, n);
                out->callee = method;
                out->type = method->return_type;
                lower_call_args(n, *out, /*this_arg=*/nullptr);
                return sequence_static_receiver(n, std::move(out),
                                                std::move(recv_ir));
            }
            if (method) {
                recv_ir = materialize_if_class_prvalue(std::move(recv_ir), n);
                auto this_addr = make_node(IrKind::UnaryOp, n);
                this_addr->un_op = UnOp::AddrOf;
                this_addr->type =
                    module_->types.pointer_to(recv_type);
                this_addr->children.push_back(std::move(recv_ir));
                auto out = make_node(method->is_virtual
                    ? IrKind::VirtualCall : IrKind::Call, n);
                out->callee = method;
                out->type = method->return_type;
                if (method->is_virtual) {
                    int slot = method->vtable_slot;
                    for (std::size_t i = 0; i < cls->vtable.size(); ++i) {
                        if (matches_override(cls->vtable[i], method)) {
                            slot = static_cast<int>(i);
                            break;
                        }
                    }
                    if (slot >= 0) {
                        out->field_index = static_cast<std::uint32_t>(slot);
                    }
                }
                out->children.push_back(std::move(this_addr));
                lower_call_args(n, *out, /*this_arg=*/nullptr);
                return out;
            }
        }
    }

    // #620 — indirect call through an arbitrary function-pointer
    // EXPRESSION: `ops[0](args)` off a dispatch table, `(*g)(args)`,
    // `t.handler(args)` on a fn-ptr member. The NameRef spelling has
    // its own branch far above (it must lose to the named-callee
    // picker first); every other expression shape lands here, after
    // all the class-callable readings have been tried, so the check
    // is simply "does this expression evaluate to a function
    // pointer". Same emission as the NameRef leg: `callee == nullptr`
    // with the pointer expression as child 0.
    {
        IrNodePtr fp_expr = lower_expr(callee);
        // A reference cast carries the address of its referent. The
        // indirect call needs the stored function value, not that address.
        peel_forwarded_addrof(fp_expr);
        // `(*g)(args)` / `(**g)(args)`: dereferencing a function
        // pointer yields a function lvalue that decays straight back
        // to the same pointer ([conv.func]), so drop the Deref rather
        // than emitting one — reading through it traps.
        while (fp_expr && fp_expr->kind == IrKind::UnaryOp
               && fp_expr->un_op == UnOp::Deref
               && fp_expr->children.size() == 1
               && fp_expr->children[0]) {
            IrNode& inner = *fp_expr->children[0];
            TypePtr it = inner.type;
            if (it && it->kind == TypeKind::Reference && it->pointee) {
                it = it->pointee;
            }
            if (!it || it->kind != TypeKind::Pointer || !it->pointee
                || it->pointee->kind != TypeKind::Function) break;
            hoist_child(fp_expr, 0);
        }
        if (IrNodePtr out = call_through_function_value(fp_expr, n)) return out;
    }

    return placeholder(n, "call callee shape not yet lowered");
}

// #267 — `std::unordered_map<std::string, int> m; m["a"] = 7;` died
// with "FieldAccess parent is not a struct value". `operator[](Key k)`
// takes the key BY VALUE, and the `const char*` literal reached the
// callee's frame as a raw pointer Value: the hasher's `s.size()` then
// read a field off a scalar. `lower_call_args` only ever converted in
// the class → builtin direction (`apply_user_conversion`, CB-54 /
// CB-159); the builtin → class direction had no hook at all, so an
// argument that needs a converting constructor was passed unconverted
// — a crash at best, a silently wrong parameter at worst.
//
// Materialise a temp, run the converting ctor into it and pass that.
// The argument is normally a NON-class value (`int`, `const char*`, an
// array that decays to one, …):
//   - a same-class argument belongs to `copy_construct_by_value_arg`;
//   - a base/derived-related argument is the slicing case
//     `slice_to_base_subobject` owns.
// #516 adds the remaining direction: an UNRELATED class argument at a
// class-typed parameter runs the parameter class's converting ctor
// (`const_iterator(const iterator&)`). That one is opt-in per call
// site (`allow_class_arg`), because everywhere it does not fire the
// argument is still passed raw and "works" whenever the two layouts
// happen to agree.
// Ctors with no runtime body are skipped: calling one would trip
// "function has no body" in the interp, which is worse than the raw
// pass-through it would replace.
//
// #1062 — `init_ctx` closes the two accepts-invalid holes this used to
// carry. In a COPY-initialisation context (every funnel entry but the
// cast site: arguments, aggregate elements, base slots, `T x = e;`,
// `return e;`) [over.match.copy]/1 keeps `explicit` constructors OUT
// of the candidate set, so the pick runs filtered; when the filtered
// pick finds nothing and the unfiltered one crowns an explicit ctor
// that clears every gate below, the program is ill-formed and is
// REJECTED here instead of silently reaching the callee raw. A
// selected ctor that is `= delete`d is rejected the same way (it also
// has no runtime body, so before this it fell through into the same
// silent pass-through). Both diagnostics go through
// `report_lowering_error`, i.e. they are deferred and re-checked for
// an eagerly materialised template-instance body — the same
// one-sidedness #656's explicit-conversion rejection has.
//
// The temp joins the enclosing block's locals, so it lives until block
// exit — long enough for a `const S&` parameter to keep pointing at it.
//
// #1251 — this used to refuse outright when `current_fn_` is null, on
// the reading that "there is no block to park the temp in". That is not
// what the builder needs: everything it emits is ONE self-contained
// `ExprBlock(VarDecl tmp, ExprStmt(Call ctor, &tmp, arg), VarRef tmp)`,
// and `commit_temp` already routes a slot minted with no enclosing
// function to `Module::init_temps` — the interpreter binds it in
// whichever env evaluates the block, which for a default member
// initializer is the fresh per-object env `eval_standalone` pushes. The
// refusal was therefore a silent WRONG ANSWER, not a safety net: at the
// one lowering pass that really has no function (`lower_member_
// initializers`, which nulls `current_fn_` on purpose) a converting
// element reached its class slot RAW — `std::vector<W> v_{1, 2}` with
// `W(int)` put the bare ints in the backing array and the first member
// read trapped "FieldAccess parent is not a struct value", while the
// namespace-scope twin `std::vector<W> g{1, 2};` converted correctly
// only because `lower_global_initializers` runs with `lower_bodies`'
// LAST `current_fn_` still set (see "Other bugs" of #1251). The gate is
// gone; the other null-`current_fn_` site (`emit_aggregate_nsdmi_
// assigns`) reaches this only with SCALAR targets, which the caller's
// Struct check declines before the call.
// #1401 — [class.copy.ctor]/5 / [class.copy.assign]/5: "A member
// function template is never instantiated to produce such a constructor
// signature", i.e. the copy or move constructor of its own class. True
// when `f`'s single user parameter designates `cls` — `cls`, `cls&` or
// `cls&&`, any cv — which is exactly the signature a template may not
// supply. Judged on the `Class*` the INSTANTIATED parameter carries,
// because `Class::name` is not yet spelled while the lowerer runs
// (`Lowerer::qualify_class_names` fills it later), so a name comparison
// here reads unset storage.
// Any further parameter has a default argument ([class.copy.ctor]/1, #3319):
// a ctor template that deduced a parameter list one argument does not fill is
// not the copy/move signature.
static bool ctor_signature_is_copy_or_move(const Function& f,
                                           const Class* cls) {
    if (!cls || f.params.size() < 2 || !f.params[1]
        || !callable_select::ctor_accepts_arity(f, 1)) return false;
    TypePtr pt = f.params[1]->type;
    if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
    return pt && pt->kind == TypeKind::Struct && pt->class_def == cls;
}

// #2249 — nullptr_t and void* share an IR carrier. Keep the AST type
// proof shared by every constructor selection route.
bool Lowerer::is_nullptr_argument(const IrNode& arg, const Node* ast) {
    TypePtr type = arg.type;
    while (type && type->kind == TypeKind::Reference) type = type->pointee;
    bool arg_is_null_constant = arg.kind == IrKind::NullPtrConst;
    if (!arg_is_null_constant && ast && type && type->kind == TypeKind::Pointer
        && type->pointee && type->pointee->kind == TypeKind::Void) {
        arg_is_null_constant = expr_type_is_nullptr_t(*ast);
    }
    return arg_is_null_constant;
}

// #2511 — the AST half of the proof above: does the expression `ast`
// have type `std::nullptr_t`? Asked by a site that already knows its
// operand lowered to the `Pointer(Void)` carrier and must tell the two
// types apart; a `NullPtrConst` node alone does not answer it, since a
// null `void*` constant can lower to one too.
bool Lowerer::expr_type_is_nullptr_t(const Node& ast) {
    NodePtr t = infer_type(ast, st_, current_scope_, &reg_);
    NodePtr denoted;
    const Node* ty = t.get();
    for (int hops = 0; ty && hops < 8; ++hops) {
        if ((ty->kind == NodeKind::ReferenceType
             || ty->kind == NodeKind::QualifiedType)
            && !ty->children.empty()) {
            ty = ty->children[0].get();
            continue;
        }
        // A variable DECLARED `decltype(nullptr)` (std::nullptr_t's
        // own alias) answers its declared type: resolve it the way
        // `lower_type`'s DecltypeExpr arm does.
        if (ty->kind == NodeKind::DecltypeExpr) {
            denoted = infer_decltype_type(*ty, st_, current_scope_, &reg_);
            ty = denoted.get();
            continue;
        }
        // …and one spelled through the alias (`std::nullptr_t`).
        if (const Node* aliased = value_category::alias_hop_through_pin(ty)) {
            ty = aliased;
            continue;
        }
        // …or through a template, `std::remove_cvref_t<std::nullptr_t>`.
        const Node* const behind = peel_type_alias_chain(ty, st_, current_scope_, &reg_);
        if (!behind || behind == ty) break;
        ty = behind;
    }
    return ty && ty->kind == NodeKind::BuiltinType
        && ty->keyword_id == KeywordId::Nullptr;
}

// #1500 — conservative fallback for a constructor that has no concrete
// template-instance flag. #2021 instances carry the evaluated specifier
// from their semantic declaration and bypass this class-wide estimate.
static bool every_ctor_template_is_explicit(const Class* cls, const target::TargetInfo& ti) {
    std::size_t explicit_n = 0, plain_n = 0;
    callable_select::count_ctor_templates_by_explicitness(cls, explicit_n,
                                                          plain_n, ti);
    return explicit_n > 0 && plain_n == 0;
}

static bool ctor_decl_is_explicit(const Function* f, const target::TargetInfo& ti) {
    if (!f) return false;
    if (f->is_explicit) return true;
    const Node* d = f->ast_back;
    if (!d) return false;
    for (const auto& c : d->children) {
        if (!c || c->kind != NodeKind::DeclModifierList) continue;
        for (std::size_t k = 0; k < c->children.size(); ++k) {
            const Node* m = c->children[k].get();
            if (!m || m->kind != NodeKind::TokenKw) continue;
            if (m->keyword_id != KeywordId::Explicit) continue;
            if (k + 1 < c->children.size() && c->children[k + 1]
                && semantics::explicit_condition_is_false(
                       *c->children[k + 1], ti)) {
                continue;
            }
            return true;
        }
    }
    return false;
}

// Contract in lower_internal.h.
std::optional<ObjectBinding> Lowerer::conversion_function_yielding(
        const Class* cls, TypePtr source, const Node& e, ConvInit init) {
    if (source && source->kind == TypeKind::Reference) source = source->pointee;
    if (!cls || !cls->ast_back || !source || source->kind != TypeKind::Struct || !source->class_def
        || source->class_def == cls || callable_select::class_is_base_of(cls, source->class_def)
        || callable_select::class_is_base_of(source->class_def, cls)) return std::nullopt;
    const bool direct = init == ConvInit::Direct;
    const bool const_operand = ast_receiver_is_const(e);
    const bool rvalue = ast_receiver_is_rvalue(e);
    using Ref = Function::RefQualifier;
    std::optional<ObjectBinding> best;
    const auto consider = [&](const Function* m, bool is_template) {
        if (!m || !m->return_type || (m->is_explicit && !direct)) return;
        const bool reference = m->return_type->kind == TypeKind::Reference;
        const TypePtr to = reference ? m->return_type->pointee : m->return_type;
        if (!to || to->kind != TypeKind::Struct || to->class_def != cls || (reference && direct)) return;
        if ((const_operand && !m->is_const_method)
            || (m->ref_qualifier == Ref::Rvalue && !rvalue)
            || (m->ref_qualifier == Ref::Lvalue && rvalue && !m->is_const_method)) return;
        const ObjectBinding c{m->is_const_method && !const_operand,
                              m->ref_qualifier == Ref::None ? ObjectBinding::Ref::None
                                  : m->ref_qualifier == Ref::Rvalue ? ObjectBinding::Ref::Rvalue : ObjectBinding::Ref::Lvalue,
                              is_template};
        const int order = best ? compare_object_bindings(c, *best, rvalue) : 1;
        if (order > 0 || (order == 0 && best->is_template && !is_template)) best = c;
    };
    for (const Function* m : callable_select::conversion_functions_in_hierarchy(source->class_def))
        if (m && !m->is_template_instance) consider(m, false);
    // A template is asked for where it is used: when no function gives a `cls`.
    if (!best && callable_select::class_declares_conversion_template(source->class_def, 0, /*class_yielding_only=*/true, direct))
        consider(instantiate_class_conversion_template(source->class_def, module_->types.struct_of(const_cast<Class*>(cls)), e), true);
    return best;
}

// Contract in lower_internal.h.
std::optional<CopyRoute> Lowerer::constructor_against_conversion(
        const Class* cls, TypePtr source, const Node& e, ConvInit init) {
    const std::optional<ObjectBinding> best = conversion_function_yielding(cls, source, e, init);
    const Scope* const body = best ? st_.scope_for(cls->ast_back) : nullptr;
    if (!body || !body->owning_decl) return std::nullopt;
    const bool direct = init == ConvInit::Direct;
    const std::optional<ConvertingConstructor> ctor =
        converting_constructor_for(e, *body->owning_decl, st_, current_scope_, direct);
    if (!ctor) return std::nullopt;
    return constructor_against_function(*ctor, *best, ast_receiver_is_const(e), ast_receiver_is_rvalue(e), direct);
}

void Lowerer::report_tied_conversion(const Class* cls, TypePtr source, const Node& e) {
    if (source && source->kind == TypeKind::Reference) source = source->pointee;
    if (!source || !source->class_def || !deleted_call_reported_.insert(NodeKey{&e}).second) return;
    report_lowering_error(diag_loc(e), "conversion from '" + std::string(source->class_def->name) + "' to '"
        + std::string(cls->name) + "' is ambiguous: a constructor and a conversion function are equally good "
          "([over.match.copy], [over.match.best])");
}

// Contract in lower_internal.h.
bool Lowerer::declares_a_value(const Node* t) {
    for (int hop = 0; t && hop < 32; ++hop) {
        if (t->kind == NodeKind::BuiltinType) return t->keyword_id != KeywordId::Auto;
        if (t->kind == NodeKind::VarDecl || t->kind == NodeKind::ParamDecl || t->kind == NodeKind::QualifiedType)
            t = t->children.empty() ? nullptr : t->children[0].get();
        else
            t = value_category::alias_hop_through_pin(t);
    }
    return false;
}

// Contract in lower_internal.h.
bool Lowerer::yield_one_type(const std::vector<Function*>& fns, const Node* scalar) {
    const auto yielded = [](const Function* f) {
        return f->return_type->kind == TypeKind::Reference ? f->return_type->pointee : f->return_type;
    };
    for (const Function* f : fns) {
        if (f->constraint_satisfied || f->constraint_dependent || f->is_template_instance
            || f->ref_qualifier != Function::RefQualifier::None || yielded(f) != yielded(fns.front())) return false;
        if (yielded(f)->kind == TypeKind::Struct) continue;
        const Node* const t = declared_scalar_builtin(f->ret_type_ast, yielded(f));
        if (!t || (scalar && !same_declared_scalar(*scalar, *t))) return false;
        scalar = t;
    }
    return true;
}

// Contract in lower_internal.h.
bool Lowerer::report_tied_class_conversion(const Class& from, const Class& to, Function& a, Function& b, bool src_const,
                                           int src_category, const Node& src) {
    if (!same_implicit_object(a, b, src_const, src_category) || !yield_one_type({&a, &b}) || source_is_volatile(src)
        || callable_select::class_declares_conversion_template(&from) || callable_select::class_declares_ctor_template(&to)
        || std::any_of(to.methods.begin(), to.methods.end(), [&](const Function* m) {
               return m && m->is_constructor && m->params.size() > 1 && !callable_select::is_copy_or_move_ctor(*m, &to); }))
        return false;
    if (deleted_call_reported_.insert(NodeKey{&src}).second)
        report_lowering_error(diag_loc(src), "conversion from '" + std::string(from.name) + "' to '" + std::string(to.name)
            + "' is ambiguous: more than one conversion function is equally good ([over.match.best])");
    return true;
}

// Contract in lower_internal.h.
Function* Lowerer::conversion_to_reference(const Class* from, TypePtr to, const Node* declared,
                                           const Node& e, ConvInit init, const IrNode* object) {
    if (!from || !to || to->kind != TypeKind::Reference || !to->pointee || source_is_volatile(e)
        || callable_select::class_declares_conversion_template(from)) return nullptr;
    const auto is_const = [](const Node* t) { return (callable_select::declared_cv_levels(t).front() & 1u) != 0; };
    const auto is_volatile = [](const Node* t) {
        return (callable_select::declared_cv_levels(t).front() & 2u) != 0;
    };
    using Ref = Function::RefQualifier;
    const bool const_operand = ast_receiver_is_const(e);
    const int category = conversion_source_category(object, e);
    const bool to_const = declared_reference_constness(declared) == RefConst::Const;
    const bool to_volatile = is_volatile(declared);
    // Those that yield an lvalue for `T&` come first, those that yield an object or an rvalue
    // for `T&&` and next for `const T&` ([dcl.init.ref]/5.1.2, /5.3.2).
    std::vector<Function*> lvalues, rvalues;
    for (Function* m : callable_select::conversion_functions_in_hierarchy(from)) {
        if (!m || !m->return_type || (m->is_explicit && init != ConvInit::Direct)) continue;
        const bool reference = m->return_type->kind == TypeKind::Reference;
        if ((reference ? m->return_type->pointee : m->return_type) != to->pointee) continue;
        if (m->ref_qualifier != Ref::None && category == 0) return nullptr;
        if ((const_operand && !m->is_const_method)
            || (m->ref_qualifier == Ref::Rvalue && category == 1)
            || (m->ref_qualifier == Ref::Lvalue && category == 2 && !m->is_const_method)) continue;
        if (reference && ((!to_const && is_const(m->ret_type_ast))
                          || (!to_volatile && is_volatile(m->ret_type_ast)))) continue;
        (reference && !m->return_type->ref_is_rvalue ? lvalues : rvalues).push_back(m);
    }
    const std::vector<Function*>& candidates = !to->ref_is_rvalue && (!lvalues.empty() || !to_const) ? lvalues : rvalues;
    Function* const best = pick_by_implicit_object(candidates, const_operand, category);
    Function* tied = nullptr;
    for (Function* m : candidates)
        if (m != best && same_implicit_object(*m, *best, const_operand, category)) tied = m;
    if (!tied) return best && best->return_type->kind == TypeKind::Reference ? best : nullptr;
    // [over.match.best]/2: the object does not order the two, and `to` binds what either returns
    // alike.
    if (yield_one_type({best, tied}) && deleted_call_reported_.insert(NodeKey{&e}).second)
        report_lowering_error(diag_loc(e), "ambiguous conversion from '" + std::string(from->name)
            + "' to a reference: more than one conversion function is equally good ([over.match.best])");
    return nullptr;
}

IrNodePtr Lowerer::call_conversion_to_reference(IrNodePtr object, Function* fn, Class* cls, const Node& src) {
    object = materialize_if_class_prvalue(std::move(object), src);
    if (!object) return placeholder(src, "conversion: operand didn't lower");
    auto this_addr = make_node(IrKind::UnaryOp, src);
    this_addr->un_op = UnOp::AddrOf;
    this_addr->type = module_->types.pointer_to(module_->types.struct_of(cls));
    this_addr->children.push_back(std::move(object));
    return make_conversion_call(fn, cls, std::move(this_addr), src);
}

// #1488 — see lower_internal.h. Hoisted out of the #1500 leg below so
// the direct-init constructor routes ask the SAME question instead of
// growing a copy of it.
bool Lowerer::convert_via_source_conversion_fn(IrNodePtr& arg,
                                               TypePtr class_t,
                                               const Node& src,
                                               ConvInit init_ctx,
                                               const Node* operand) {
    if (!arg || !arg->type || !class_t) return false;
    if (class_t->kind != TypeKind::Struct || !class_t->class_def) return false;
    TypePtr src_t = arg->type;
    if (src_t->kind == TypeKind::Reference) src_t = src_t->pointee;
    if (!src_t || src_t->kind != TypeKind::Struct || !src_t->class_def
        || src_t->class_def == class_t->class_def) {
        return false;
    }
    {
        // [class.conv.fct]/1: a conversion function is never used to
        // convert to (a reference to) the SAME class or a BASE of it —
        // that is a derived-to-base copy, not this leg. A conversion to
        // a DERIVED class is allowed (`B::operator D()` for `D : B`),
        // so only the one direction declines (#1488 r2, probe z: the
        // second, reversed early-out used to bar `D d(b);` / `D(b)`).
        std::vector<std::size_t> path;
        bool ambig = false;
        if (path_to_subobject(src_t->class_def, class_t->class_def, path,
                              ambig)
            || ambig) return false;
    }
    IrNodePtr conv = apply_user_conversion(std::move(arg), class_t, src,
                                           init_ctx, operand);
    // #1223 r2 — a reference-returning conversion (`operator const
    // T&()`) comes back as the `T` object the funnel copy-constructed
    // from the returned glvalue — a `Construct`, not the `Call`. The
    // source is a DIFFERENT class, so a result typed `T` can only be
    // the conversion's. #2730 — for a class the funnel copies BITWISE
    // (no constructor to run), that object is the `LValueToRValue`
    // load of the returned glvalue, which keeps the call's
    // `Reference(T)` type: the same value `T t = s;` stores. Declining
    // it sent `M a(s);` with `S::operator const M&()` to the P0960
    // aggregate route, which stored `s` into `a.v` (silent).
    TypePtr conv_t = conv ? conv->type : nullptr;
    if (conv_t && conv_t->kind == TypeKind::Reference
        && conv->kind == IrKind::LValueToRValue) {
        conv_t = conv_t->pointee;
    }
    const bool converted =
        conv_t && conv_t->kind == TypeKind::Struct
        && conv_t->class_def == class_t->class_def;
    arg = std::move(conv);
    return converted;
}

// w21 r4 — see the declaration (lower_internal.h). ONE-SIDED: every
// shape not spelled out below answers false (Unknown), never a guess.
bool Lowerer::ctor_probe_provably_formable(const Function& cand,
                                           const IrNode& arg,
                                           const Node& src) {
    if (cand.params.size() < 2 || !cand.params[1]) return false;
    const Variable& pv = *cand.params[1];
    TypePtr pt = pv.type;
    const Node* pd = pv.ast_back;
    if (!pt || !pd || pd->kind != NodeKind::ParamDecl
        || pd->children.empty() || !pd->children[0]) {
        return false;
    }
    const Node* ty = pd->children[0].get();
    const auto is_arith = [](TypePtr t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                     || t->kind == TypeKind::Float);
    };
    // The argument expression with its parentheses peeled.
    const Node* a = &src;
    while (a->kind == NodeKind::ParenExpr && a->children.size() == 1
           && a->children[0]) {
        a = a->children[0].get();
    }
    const bool arg_is_literal = a->kind == NodeKind::IntegerLit
        || a->kind == NodeKind::FloatLit || a->kind == NodeKind::CharLit
        || a->kind == NodeKind::BoolLit;
    TypePtr at = arg.type;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    // The type node the source spells for the argument, top-level cv
    // and reference peeled. Null = not spelled (never guessed).
    const Node* aty = arg_is_literal ? nullptr : ast_expr_type_node(src);
    if (aty && aty->kind == NodeKind::ReferenceType) {
        aty = aty->children.empty() ? nullptr : aty->children[0].get();
    }
    if (aty && aty->kind == NodeKind::QualifiedType) {
        aty = aty->children.empty() ? nullptr : aty->children[0].get();
    }
    // (b) a pointer parameter taken by value.
    if (ty->kind == NodeKind::PointerType) {
        if (pt->kind != TypeKind::Pointer) return false;
        if (arg.kind == IrKind::NullPtrConst) return true;
        if (a->kind == NodeKind::IntegerLit && a->int_value == 0
            && arg.kind == IrKind::IntConst && arg.int_value == 0) {
            return true;
        }
        return aty && aty->kind == NodeKind::PointerType
            && !aty->children.empty() && aty->children[0]
            && aty->children[0]->kind != NodeKind::QualifiedType
            && at && at == pt;
    }
    // (a) a non-enum arithmetic parameter: a BuiltinType by value,
    // under `const &`, or under `&&` (the last binds a prvalue only).
    bool need_prvalue = false;
    const Node* core = ty;
    if (core->kind == NodeKind::ReferenceType) {
        if (core->children.empty() || !core->children[0]) return false;
        const Node* in = core->children[0].get();
        if (core->punct_id == PunctuatorId::Amp) {
            if (in->kind != NodeKind::QualifiedType
                || in->keyword_id != KeywordId::Const
                || in->children.empty() || !in->children[0]) {
                return false;
            }
            core = in->children[0].get();
        } else if (core->punct_id == PunctuatorId::LogicalAnd) {
            need_prvalue = true;
            core = in;
        } else {
            return false;
        }
    } else if (core->kind == NodeKind::QualifiedType) {
        // `const int` by value.
        if (core->keyword_id != KeywordId::Const || core->children.empty()
            || !core->children[0]) {
            return false;
        }
        core = core->children[0].get();
    }
    TypePtr pcore = pt->kind == TypeKind::Reference ? pt->pointee : pt;
    if (!is_arith(pcore) || !is_arith(at)) return false;
    // w21 r5 — the argument -> parameter step is the ONE AST-level
    // standard-conversion predicate the conversion-function leg asks
    // too: arithmetic and unscoped enum to arithmetic, an enum only to
    // itself ([conv.prom] / [conv.integral]; nothing converts TO an
    // enum implicitly).
    const AstScalarCat pcat = ast_type_scalar_category(core, pcore);
    if (pcat.kind != AstScalarCat::Arith && pcat.kind != AstScalarCat::Enum) {
        return false;
    }
    // `T&&` binds a prvalue: a literal is one; anything else is not
    // proven here.
    if (need_prvalue && !arg_is_literal) return false;
    return standard_conversion_between(
               ast_operand_scalar_category(src, arg), at, pcat, pcore)
        == StdConv::Yes;
}

// #1940 — does the AST the ctor-template rescue deduces from denote the
// IR argument type `t` (references peeled on both sides)? The one
// question that makes a deduction miss cacheable under (class, `t`).
bool Lowerer::ctor_tmpl_source_denotes(const Node& src, TypePtr t) {
    NodePtr at = infer_type(src, st_, current_scope_);
    if (!at) return false;
    TypePtr lt = lower_type(*at);
    while (lt && lt->kind == TypeKind::Reference) lt = lt->pointee;
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    return lt && lt == t;
}

void Lowerer::convert_arg_for_udc_ctor(IrNodePtr& arg, TypePtr param_t,
                                       const Node& site, const Node* arg_ast,
                                       const Function* callee,
                                       std::size_t param_index) {
    if (maybe_convert_arg_via_ctor(arg, param_t, site, /*bind_reference=*/true,
                                   /*allow_class_arg=*/true, ConvInit::Copy,
                                   arg_ast, InitCategory::AsWritten, callee, param_index)) {
        return;
    }
    if (!arg || arg->kind == IrKind::Placeholder || !arg->type || !param_t) return;
    TypePtr at = arg->type;
    if (at->kind == TypeKind::Reference) at = at->pointee;
    TypePtr pt = param_t;
    if (pt->kind == TypeKind::Reference) pt = pt->pointee;
    // #3124 r3 — an UNRELATED class source at a REFERENCE parameter:
    // its conversion function makes the object the reference binds
    // ([dcl.init.ref]/5.2.1.2 — the temporary of a by-value result, or
    // the lvalue a reference-returning one yields), run through the one
    // argument funnel's class leg with the declared parameter as its
    // binding proof (a refused binding is reported there). Without the
    // callee that leg stays shut and the reference bound the source.
    if (callee && param_t->kind == TypeKind::Reference && at && pt
        && at->kind == TypeKind::Struct && pt->kind == TypeKind::Struct
        && at->class_def && pt->class_def && at->class_def != pt->class_def
        && !callable_select::class_is_base_of(at->class_def, pt->class_def)
        && !callable_select::class_is_base_of(pt->class_def, at->class_def)
        && callable_select::class_converts_to_class(at->class_def,
                                                    pt->class_def)) {
        arg = convert_argument_via_user_function(std::move(arg), param_t,
                                                 arg_ast ? *arg_ast : site,
                                                 callee, param_index);
        return;
    }
    if (!at || !pt || at->kind != TypeKind::Struct || pt->kind != TypeKind::Struct
        || !at->class_def || !pt->class_def || at->class_def == pt->class_def
        || callable_select::class_is_base_of(at->class_def, pt->class_def)
        || callable_select::class_is_base_of(pt->class_def, at->class_def)
        || callable_select::class_converts_to_class(at->class_def, pt->class_def)) {
        return;
    }
    const std::string reason = "no viable converting constructor for '"
        + std::string(pt->class_def->name) + "'";
    report_lowering_error(diag_loc(arg_ast ? *arg_ast : site), reason);
    arg = placeholder(arg_ast ? *arg_ast : site, reason);
}

bool Lowerer::convert_arg_via_ctor(IrNodePtr& arg, TypePtr class_t,
                                   TypePtr ref_type, const Node& src,
                                   ConvInit init_ctx, const Node* arg_ast,
                                   InitCategory cat, CtorProbe* probe,
                                   const Function* callee,
                                   std::size_t param_index) {
    // #1086 — the ctor-template rescue below DEDUCES against this node,
    // so it must be the argument EXPRESSION. At an argument site that is
    // `src` itself; the RETURN route's site node is the `return`
    // STATEMENT (it stays `src`, since every location and `pass_arg`'s
    // value-category read are written against it) and hands the
    // returned expression here instead.
    // `{1}` for a class is the argument 1 of its constructors ([over.match.list]/1).
    const Node* operand = arg_ast ? arg_ast : &src;
    while (operand->kind == NodeKind::InitList && operand->children.size() == 1 && operand->children[0]
           && operand->children[0]->kind != NodeKind::DesignatedInit && arg && arg->type
           && arg->type->kind != TypeKind::Struct && arg->type->kind != TypeKind::Reference
           && arg->type->kind != TypeKind::Array)
        operand = operand->children[0].get();
    const Node& deduce_src = *operand;
    if (!arg || !arg->type || !class_t) return false;
    if (class_t->kind != TypeKind::Struct || !class_t->class_def) return false;
    TypePtr probe_t = arg->type;
    TypePtr array_t = nullptr;   // of an array operand, which `probe_t` decays
    switch (probe_t->kind) {
        case TypeKind::Int:
        case TypeKind::Bool:
        case TypeKind::Float:
        case TypeKind::Pointer:
            break;
        case TypeKind::Array:
            // Array-to-pointer decay ([conv.array]) — `char buf[8]`
            // matches `S(const char*)`, and `to_rvalue` emits the
            // decay for the actual ctor argument below.
            if (!probe_t->array.elem) return false;
            array_t = probe_t;
            probe_t = module_->types.pointer_to(probe_t->array.elem);
            break;
        case TypeKind::Function:   // `*pf`; [conv.func]
            probe_t = module_->types.pointer_to(probe_t);
            break;
        case TypeKind::Struct:
        case TypeKind::Reference: {
            // #1269 — a reference to a NON-CLASS type first. It is a
            // glvalue of a scalar (`int&& r`, a forwarded `M&&` with
            // `M = int`, the `static_cast<M&&>(v)` a forwarding
            // wrapper spells), and [conv.lval] loads it to a prvalue
            // of the REFERENT type before any user-defined conversion
            // is even considered ([over.ics.user]: the standard
            // conversion sequence runs first, then the converting
            // ctor). The class gate below asks the referent to be a
            // class, so `int&` / `int&&` returned false and the raw
            // ADDRESS was left in the class slot — `S s; int&& r =
            // …; s = r;` stored the reference image and the next
            // member read trapped "FieldAccess parent is not a struct
            // value" (the same defect #823 fixed for a plain scalar
            // RHS and #776 for a ctor template, one value category
            // over). Probe with the referent; the argument node needs
            // no rewrite, because `pass_arg` below hands a
            // reference-typed operand to a scalar parameter exactly
            // as the working copy-init route already does.
            if (probe_t->kind == TypeKind::Reference && probe_t->pointee
                && probe_t->pointee->kind != TypeKind::Struct) {
                TypePtr referent = probe_t->pointee;
                switch (referent->kind) {
                    case TypeKind::Int:
                    case TypeKind::Bool:
                    case TypeKind::Float:
                    case TypeKind::Pointer:
                        probe_t = referent;
                        break;
                    case TypeKind::Array:
                        // #3114 — a glvalue of array type (a call
                        // returning `const char (&)[4]`, the
                        // `std::forward<T>(t)` of a forwarded string
                        // literal) decays like a plain array operand
                        // ([conv.array]), and `pass_arg` -> `to_rvalue`
                        // emits that decay for the argument itself
                        // (#1612's Reference-to-array arm) — the
                        // follow-up the note below asked for.
                        if (!referent->array.elem) return false;
                        array_t = probe_t->ref_is_rvalue ? probe_t : referent;
                        probe_t = module_->types.pointer_to(
                            referent->array.elem);
                        break;
                    case TypeKind::Function:   // `int (&r)(int)`
                        probe_t = module_->types.pointer_to(referent);
                        break;
                    default:
                        // A reference to an ARRAY is NOT decayed here
                        // (#1269 review, REJECT r1): decaying only the
                        // PROBE type while handing the argument on
                        // unchanged built `Str(&arr_ref)` with no
                        // ArrayToPointer — a SILENT null where the prefix
                        // trapped loudly. Declining keeps the loud trap;
                        // a real [conv.array] decay of the argument is
                        // the follow-up.
                        return false;
                }
                break;
            }
            // #516 — class → class converting ctor. Only for a class
            // UNRELATED to the parameter's or a BASE of it (#2930,
            // below): same class is a copy, and a class DERIVED from
            // the parameter's belongs to `slice_to_base_subobject` /
            // the up-cast paths, which must keep seeing the
            // un-rewritten argument.
            //
            // A REFERENCE-typed argument is a glvalue of some class — a
            // `T&&`-returning call (`std::move(x)`), the
            // `static_cast<U&&>(x)` a forwarding pack spells — and used
            // to fall into `default: return false`, so
            // `set.add(std::move(up_derived))` at a `unique_ptr<Base>`
            // by-value parameter reached the callee as a bitwise image
            // of the caller's object: moved from inside, still owned
            // outside, freed twice (the parser rung's `~Rule` storm,
            // #964/#983). Gate on the referent's class; keep the
            // Reference as the probe so the picker reads the argument
            // as an xvalue and lands on `UP(UP<U>&&)`.
            TypePtr cls_t = probe_t->kind == TypeKind::Reference
                                ? probe_t->pointee : probe_t;
            if (!cls_t || cls_t->kind != TypeKind::Struct
                || !cls_t->class_def) return false;
            if (cls_t->class_def == class_t->class_def) return false;
            // #2930 — only the DERIVED-to-base direction is a slice. An
            // argument of a BASE of the parameter's class has no standard
            // conversion to it at all ([conv], [dcl.init.ref]/5: a
            // reference to the derived class does not bind a base
            // object), so a converting constructor `D(const B&)` is its
            // only route — the same user-defined conversion an unrelated
            // class takes. Declining it here left the raw `B` in the `D`
            // slot: `d = b` copied the base slice (or trapped "a B value
            // stored into an object of type D"), and `f(b)` at an
            // `f(D)` parameter passed the `B` bits.
            {
                std::vector<std::size_t> path;
                bool ambig = false;
                if (path_to_subobject(cls_t->class_def,
                                      class_t->class_def, path, ambig)
                    || ambig) return false;
            }
            break;
        }
        default:
            return false;
    }
    // #1157 — the #801 hatch that used to read
    //     allow_explicit = init_ctx == Direct || arg_is_null_constant
    // is GONE, on its own terms. It existed because
    // `ctor_param_score`'s `nullptr_t` arm scored the null constant -1,
    // so the NON-explicit `unique_ptr(nullptr_t)` was not even a
    // candidate and what actually matched `Res{…, nullptr}` was the
    // EXPLICIT `unique_ptr(pointer)`; filtering explicit ctors out for
    // that one argument shape would have rejected a well-formed
    // program. Its own note said "remove it when `nullptr` carries a
    // real `nullptr_t`" — and it now effectively does at the pick:
    // `arg_is_null_constant` travels into the score, the `nullptr_t`
    // ctor scores 70 and wins. Keeping the hatch after that is not
    // neutral, because it can no longer only ACCEPT: with a viable
    // non-explicit candidate now present, an unfiltered set lets an
    // `explicit` ctor WIN a copy-initialisation. `struct X { explicit
    // X(nullptr_t); X(int*); }; X x = nullptr;` picked the explicit one
    // (clang picks `X(int*)`), and a class whose ONLY nullptr ctor is
    // `explicit` ran it silently instead of being diagnosed as the
    // ill-formed [over.match.copy]/1 program it is. Both are now right,
    // and the `blocked_explicit` machinery below is what reports the
    // second.
    const bool arg_is_null_constant = is_nullptr_argument(*arg, &deduce_src);
    // The conversion route has the same inherited-template candidates
    // as direct initialization. Its cheap gate must see using B::B too.
    const bool ctor_template_candidates =
        class_has_ctor_template_candidates(class_t->class_def);
    // w21 r3 — under the probe a class that declares a constructor
    // TEMPLATE is Unknown unless a non-template ctor below proves the
    // sequence: a gate rejecting the non-template pick says nothing
    // about the template, which only deduction could vet.
    if (probe && class_t->class_def->ast_back
        && ctor_template_candidates) {
        *probe = CtorProbe::Unknown;
    }
    const bool allow_explicit = init_ctx == ConvInit::Direct;
    const std::vector<bool> null_args{arg_is_null_constant};
    // #1381 — [class.copy.elision]/3. The probe the PICK sees, and only
    // it: every structural gate below (the pointer exactness rule, the
    // `probe_t->kind == Struct` class-identity rule, the ctor-template
    // rescue's cache key) keeps reading `probe_t`, because none of them
    // is about the operand's value category.
    //
    // A bare `Struct` probe is `pick_constructor`'s spelling of "this
    // argument is an LVALUE" (#592), so a `return m;` of a local `M`
    // into a DIFFERENT class — `std::optional<M> f() { … return m; }` —
    // scored `optional(const M&)` at 100 and `optional(M&&)` at 80 and
    // crowned the COPY, whose `storage_(v)` then needs `M`'s copy
    // constructor: for a move-only `M` that is the #1337 Placeholder
    // "assignment RHS of M: no callable copy constructor" (the parser's
    // `try_match` returning a local `Match` as `optional<Match>` — the
    // `scopes` rung trap). The paragraph says the FIRST resolution
    // treats the named object as an rvalue whatever the destination
    // type is, and `Reference(Struct, RValue)` is how that reads here;
    // the standard's SECOND round (fall back to the lvalue) is
    // `pick_constructor`'s own behaviour when no `&&` candidate exists,
    // since `ctor_param_score` still scores `const M&` 90 for an rvalue
    // argument rather than rejecting it.
    //
    // #1391 — and the mirror. A Reference-typed class operand IS the
    // picker's xvalue signal (#516's arm keeps it deliberately), so a
    // CONST xvalue — `static_cast<const M&&>(cm)`, `std::move` of a
    // const object — would crown a `C(M&&)` that [dcl.init.ref]/5
    // forbids from binding it. `Lvalue` demotes the probe to the
    // referent, which is the picker's lvalue spelling; the standard's
    // fallback needs nothing else, since `ctor_param_score` still
    // scores `const M&` for it.
    TypePtr pick_probe_t = probe_t;
    // #2767 — a `ConstRvalue` is an xvalue too: the `&&` probe ranks
    // `W(const C&&)` over `W(const C&)`, and the veto below — an
    // xvalue (`proven_xvalue`) of the operand's declared const type —
    // refuses the `W(C&&)` the cv-less probe would otherwise crown.
    if (init_category_is_xvalue(cat) && probe_t
        && probe_t->kind == TypeKind::Struct) {
        pick_probe_t = module_->types.reference_to(probe_t, RefKind::RValue);
    } else if (cat == InitCategory::Lvalue && probe_t
               && probe_t->kind == TypeKind::Reference && probe_t->pointee
               && probe_t->pointee->kind == TypeKind::Struct) {
        pick_probe_t = probe_t->pointee;
    } else if (cat == InitCategory::AsWritten && probe_t
               && probe_t->kind == TypeKind::Struct
               && deduce_src.kind != NodeKind::InitList) {
        // #2930 — a class PRVALUE (`d = X{}`, `f(mk())`) lowers to the
        // same bare `Struct` type an lvalue does, so the probe above
        // read it as an lvalue and crowned `D(const X&)` over `D(X&&)`,
        // which [over.ics.rank]/3.2.3 orders the other way. Ask the one
        // syntactic classifier the var-decl ctor pick uses (#592): it
        // promotes a non-lvalue, non-const argument to the `&&` probe
        // and leaves every other one as it is. `member_proof_of` is
        // [expr.ref]/6's datum (#1129): a member of a prvalue
        // (`mkh().x`) is an xvalue only when the lowered access proves
        // a plain data member.
        pick_probe_t = ctor_pick_arg_type(deduce_src, probe_t,
                                          member_proof_of(arg.get(), deduce_src));
    } else if (!probe && (array_t || deduce_src.kind == NodeKind::StringLit)) {
        // The picker ranks a reference to the array against the pointer it decays to.
        pick_probe_t = array_t ? array_t : ctor_pick_arg_type(deduce_src, probe_t, value_category::MemberProof::Unknown);
    }
    // refbind S5 (#2275) — the [dcl.init.ref]/5 veto on the one
    // argument. Not under the probe: the probe's answer stays the
    // historical one (only a proof it can whitelist reads Formable).
    SemanticBindingVeto veto_store;
    const SemanticBindingVeto* veto = nullptr;
    if (!probe && deduce_src.kind != NodeKind::InitList) {
        veto_store = binding_veto({&deduce_src}, {arg.get()}, cat);
        veto = &veto_store;
    }
    const std::optional<CopyRoute> route = probe ? std::nullopt
        : constructor_against_conversion(class_t->class_def, probe_t, deduce_src, init_ctx);
    if (route == CopyRoute::Tie) report_tied_conversion(class_t->class_def, probe_t, deduce_src);
    if (route == CopyRoute::Function && !ref_type
        && convert_via_source_conversion_fn(arg, class_t, src, init_ctx, &deduce_src)) return true;
    if (route == CopyRoute::Function && ref_type && callee && init_ctx == ConvInit::Copy) {
        Function* converted_by = nullptr;
        arg = convert_argument_via_user_function(std::move(arg), ref_type, deduce_src,
                                                 callee, param_index, &converted_by);
        if (converted_by || !arg || arg->kind == IrKind::Placeholder) return true;
    }
    Function* ctor = callable_select::pick_constructor_by_types(
        module_->target.info, class_t->class_def, {pick_probe_t}, /*allow_udc=*/false,
        allow_explicit, &null_args, /*arg_brace_elems=*/nullptr,
        /*arg_is_const=*/nullptr, veto);
    // #1944 — a better-matching constructor TEMPLATE beats it
    // ([over.match.best]/2.1 before the /2.4 non-template tiebreak).
    // Not under the probe: only deduction could tell, and it
    // instantiates.
    if (ctor && !probe) {
        Node ctor_args;
        ctor_args.kind = NodeKind::ArgList;
        ctor_args.start_loc = src.start_loc;
        ctor_args.end_loc = src.end_loc;
        ctor_args.children.push_back(deep_copy(deduce_src));
        // #2089 — and the [over.ics.rank]/3.2.3 leg every other ctor
        // pick runs first (`select_init_ctor`, the new / placement-new
        // routes): an rvalue class argument binds a forwarding
        // template's `U&&` better than the crowned `C(const X&)`.
        // `prefer_better_ctor_template` below leaves class positions to
        // this leg, so without it `W w = std::move(x);` (and `W w =
        // X{}`) ran `W(const X&)` beside `template<class U> W(U&&)`.
        const std::vector<const Node*> fwd_asts{&deduce_src};
        ctor = prefer_forwarding_ctor_template(
            class_t->class_def, ctor, {pick_probe_t}, &fwd_asts, ctor_args,
            deduce_src, allow_explicit);
        ctor = prefer_better_ctor_template(class_t->class_def, ctor,
                                           {pick_probe_t}, &null_args,
                                           ctor_args, deduce_src,
                                           allow_explicit, veto);
    }
    // #1062 — the ctor the UNFILTERED pick would have crowned, when the
    // filtered one found nothing because it is `explicit`. Kept so the
    // gates below can vet it exactly like a real pick and the program
    // is diagnosed instead of silently passing the operand raw.
    Function* blocked_explicit = nullptr;
    // One-sided (found by the self-interp sweep at 59fb9447): an argument
    // with NO usable type (`type_unusable`, C1 of #1051) cannot prove
    // that the explicit ctor was the only match — `std::string out; out
    // += text;` with an untyped `text` reported "only constructor ... is
    // explicit" and rejected cpplet's own merge_out_of_line_template_
    // members.cpp. An untyped source stays on the silent pre-#1062 path.
    // The report was WITHDRAWN on 2026-08-29 night (b4814798, 0a0a9e20)
    // after it refused two more TUs of cpplet's own src/ — both were the
    // report telling the truth about a wrong pick upstream: #1089 (the
    // callsite-binding pass memoised a blind `operator+=` pick) and
    // #1095 (a declared-only cross-TU ctor sent a var-decl into the
    // aggregate route, whose positional field assignment reached here
    // with the wrong target class). Both fixed the same day; re-armed
    // with the full self-interp sweep clean under it.
    if (!ctor && !allow_explicit && !type_unusable(*arg) && !probe) {
        // #1157 — the same null-constant bit, or this unfiltered probe
        // would score an `explicit C(nullptr_t)` -1 and find nothing to
        // report for `f(nullptr)` at a `C` parameter.
        blocked_explicit = callable_select::pick_constructor_by_types(
        module_->target.info, class_t->class_def, {pick_probe_t}, /*allow_udc=*/false,
            /*allow_explicit=*/true, &null_args, /*arg_brace_elems=*/nullptr,
            /*arg_is_const=*/nullptr, veto);
        if (blocked_explicit && !blocked_explicit->is_explicit) {
            blocked_explicit = nullptr;
        }
    }
    // #776 — a CONSTRUCTOR TEMPLATE (`template<class T> V(const T&)`,
    // the shape std/variant's converting ctor uses) owns no concrete
    // `Function` on the class until something instantiates it, so
    // `pick_constructor` — which only scans `cls->methods` — found
    // nothing and the argument reached the callee UNCONVERTED: a raw
    // `int` in a `V` slot, i.e. "FieldAccess parent is not a struct
    // value" at the callee's first member access (`v = 7` on a
    // `std::variant<int, long>` converts through the converting ctor
    // before the copy-assign binds). Same deduce-and-instantiate
    // fallback `build_class_ctor_call_block` has carried for var-decl
    // initialisers since CB-72; the guards below still vet whatever it
    // hands back, so a deduced ctor whose parameter does not name the
    // argument's type is rejected exactly like a concrete one.
    //
    // Both gates are about COST, not correctness: this runs at every
    // argument position of every call, and a full deduce +
    // instantiate attempt per miss made std-heavy programs ~50%
    // slower. `class_declares_ctor_template` is an O(class-body) scan
    // that skips the (overwhelmingly common) class with no ctor
    // template at all; `ctor_tmpl_conv_misses_` remembers the
    // (class, argument-type) pairs that already failed, since the same
    // pair recurs at every call site in the program.
    // A filtered-out explicit ctor does NOT skip the rescue: a viable
    // non-explicit ctor TEMPLATE is the candidate clang picks for
    // `V v = 5;` beside `explicit V(int)` (#1062 review finding).
    if (!ctor && class_t->class_def->ast_back
        && ctor_template_candidates) {
        // w21 — the probe stops here: only deduction could say whether
        // the template forms the sequence, and deduction instantiates.
        if (probe) {
            *probe = CtorProbe::Unknown;
            return false;
        }
        // #1500 (1) - [over.match.copy]/1: the candidate set of a
        // copy-initialisation holds BOTH the converting constructors of
        // the target AND the conversion functions of the SOURCE, ranked
        // by the ordinary rules. `pick_constructor_by_types` above has
        // already seen every NON-template constructor, so arriving here
        // with `!ctor` means the only constructor still standing is a
        // TEMPLATE - and [over.match.best]/2.5 prefers a non-template
        // function to a template specialisation when neither conversion
        // sequence is better. So `struct Src { operator Box() const; }`
        // WINS over `template<class U> Box(U)`: clang runs the
        // conversion function (probe run/local/1355rv-h.in = 70), the
        // rescue ran the template (61) and main before #1355 ran
        // neither (60, a bitwise image).
        //
        // This is the RANKING rule, not "conversion function first":
        // the question is asked only where the template would otherwise
        // be crowned, so a conversion function to a DIFFERENT type
        // still loses to a non-template constructor whose parameter
        // matches exactly (that pick already returned non-null and
        // never reaches here), and a conversion function whose target
        // needs a further user conversion is not a candidate at all -
        // `apply_user_conversion`'s class arm matches on the EXACT
        // destination class, so the template keeps the call.
        //
        // `apply_user_conversion` owns the emission and the
        // [over.match.conv]/1 explicit filter, which reads `init_ctx`
        // here rather than a hard-coded `Direct`, so an `explicit
        // operator Box()` is no candidate in copy-initialisation and
        // the template is crowned again, as clang does.
        //
        // #1488 — the question itself lives in
        // `convert_via_source_conversion_fn`, shared with the direct-init
        // constructor routes. The base/derived gate it adds is already
        // true here (the class arm above returned false for a related
        // pair), so nothing about this leg's verdict moves. `deduce_src`
        // is the operand AST whose constness picks among several
        // yielding conversion functions (#1223 r2).
        if (!ref_type && route != CopyRoute::Constructor
            && convert_via_source_conversion_fn(arg, class_t, src,
                                                init_ctx, &deduce_src)) {
            return true;
        }
        const CtorTmplConvKey key{class_t->class_def, probe_t};
        if (!ctor_tmpl_conv_misses_.count(key)) {
            Node ctor_args;
            ctor_args.kind = NodeKind::ArgList;
            ctor_args.start_loc = src.start_loc;
            ctor_args.end_loc = src.end_loc;
            ctor_args.children.push_back(deep_copy(deduce_src));
            const std::size_t category_refusals_before =
                ctor_tmpl_category_refusals_;
            ctor = try_ctor_template_for_init(
                class_t->class_def, ctor_args, deduce_src, allow_explicit, cat);
            const bool category_refused =
                ctor_tmpl_category_refusals_ != category_refusals_before;
            // #1401 — [class.copy.ctor]/5: "A member function template
            // is never instantiated to produce such a constructor
            // signature". If the deduction just produced one anyway,
            // UNDO it: the instance was appended to `cls->methods` by
            // `try_instantiate_ctor_template` as a side effect, and
            // leaving it there is what breaks the class. Judged on the
            // instantiated parameter's `Class*` — the only identity
            // available in this phase, since `Class::name` is not yet
            // spelled when the lowerer runs.
            //
            // The identity gate at the top of this function already
            // declines an ARGUMENT whose class IS the target's, so this
            // only ever fires where two DISTINCT `Class*` denote one
            // type (the alias-keyed duplicate instance of the #1024
            // family): `auto it = block->cleanup.rbegin();` deduced
            // `template<class U> reverse_iterator(const
            // reverse_iterator<U>&)` into the copy constructor's own
            // signature and registered it on
            // `reverse_iterator<unique_ptr<IrNode>*>`, after which the
            // ownership funnel's copy pick (lower_byval.cpp,
            // `ConsumerKind::VarDeclInit`) no longer found a callable
            // copy and replaced a working bitwise copy with
            // "initializer of reverse_iterator<…>: no callable copy
            // constructor" in `operator++(int)` / `operator--(int)`.
            if (ctor && ctor_signature_is_copy_or_move(*ctor,
                                                       class_t->class_def)) {
                auto& ms = class_t->class_def->methods;
                for (std::size_t i = ms.size(); i-- > 0;) {
                    if (ms[i] == ctor) { ms.erase(ms.begin() + (long)i); break; }
                }
                ctor = nullptr;
            }
            // #1500 (2) - the leg #1069 wrote and held back. The
            // rescue deduces and instantiates directly, so it never
            // passes through `pick_constructor_by_types` and is the one
            // route by which an `explicit` constructor can still be
            // selected for a COPY-initialisation after #1062:
            // `template<class T> explicit Box(T)` made `Box f() {
            // return 3; }` run (probe run/local/1355rv-d.in = 42) where
            // clang rejects it, while the non-template twin was already
            // refused (probe -i). [over.match.copy]/1 admits only
            // converting (non-`explicit`) constructors, so hand the
            // candidate to `blocked_explicit` - which reports the
            // program as ill-formed exactly as it does for a concrete
            // explicit ctor - and crown nothing. Direct-initialisation
            // (`Box b(3)`, `Box{3}`, a functional cast,
            // `static_cast<Box>(3)`) arrives with `ConvInit::Direct`,
            // i.e. `allow_explicit`, and still runs the template.
            //
            // NOT cached as a miss: the cache would make the SECOND
            // site of the same (class, argument-type) pair skip the
            // rescue entirely, leaving `blocked_explicit` null, `cand`
            // null and the operand passed RAW - the silent wrong value
            // this whole function exists to prevent.
            bool explicit_tmpl_refused = false;
            if (ctor && !allow_explicit
                && (ctor_decl_is_explicit(ctor, module_->target.info)
                    || (!ctor->is_template_instance
                        && every_ctor_template_is_explicit(class_t->class_def, module_->target.info)))) {
                if (!blocked_explicit) blocked_explicit = ctor;
                ctor = nullptr;
                explicit_tmpl_refused = true;
            }
            // #1940 — a miss is a FACT about the (class, argument-type)
            // pair only when the deduction actually saw that argument
            // type. Deduction reads the argument's AST (`deduce_src`),
            // not the IR operand, so when the AST's own type is
            // something else — or nothing — the failure belongs to the
            // SOURCE of this one call site, and caching it under the
            // IR type poisons every later site of the pair: `v =
            // Less{}(1, 2)` (the AST typed the call as `Less` while the
            // IR operand is `bool`) made each later `v = (a < b)` of
            // the TU skip the rescue and bind a raw `bool` to `const
            // V&` — the `execute` rung's mechanism 11
            // (interp_ops.cpp `out.payload = …`).
            //
            // #2067 round 3 — and only when no candidate was refused for
            // the argument's VALUE CATEGORY (an `X&&` parameter that is
            // not a forwarding reference, refused for an lvalue): that
            // verdict belongs to this site's argument, not to the
            // (class, argument-type) pair the key names. Cached, it made
            // `W<B> f(W<D>&& r) { return r; }`'s refused attempt (before
            // the implicit-move fix in lower_return) answer every later
            // `W<B> a = std::move(d);` with "no candidate" — the
            // instance was filed and never emitted.
            if (!ctor && !explicit_tmpl_refused && !category_refused
                && ctor_tmpl_source_denotes(deduce_src, probe_t)) {
                ctor_tmpl_conv_misses_.insert(key);
            }
        }
    }
    // #1069 — the rescue above deduces and instantiates directly; it
    // never passes through `pick_constructor_by_types`, so it is the
    // one route by which an `explicit` ctor can still reach a
    // COPY-initialisation after #1062: `template<class T> explicit
    // W(const T&)` as W's only ctor makes `take(7)` (parameter `W w`)
    // compile and run, which clang rejects. The one-line closure is
    //
    //     if (ctor && !allow_explicit && ctor->is_explicit) {
    //         if (!blocked_explicit) blocked_explicit = ctor;
    //         ctor = nullptr;
    //     }
    //
    // plus propagating the template's `DeclModifierList` into the late
    // instance (`instantiate_member_template_late` collects it with an
    // EMPTY `DeclMods`, so the instance's `is_explicit` is always
    // false). Both are written and verified, and both are held back:
    // std/string's `operator basic_string_view<CharT, Traits>()` never
    // FOLDS (a conversion-function-id whose target is a template-id is
    // left as loose `OperatorName` + `<` … `>` tokens by the parser, so
    // the operator is absent from basic_string's method list), and
    // `sv == s` only ever compiled because string_view's `explicit`
    // range ctor template silently stood in for it. Closing this leg
    // therefore turns an accepts-invalid into a REJECTS-VALID on
    // tests/std/string_view/mixed_operand_compare.in. BLOCKED on that
    // parser gap; 15-line repro in the #1069 report.
    // #1062 — the candidate every gate below vets. It is the real pick
    // unless the only viable ctor was excluded by [over.match.copy]/1,
    // in which case it is that excluded one and the gates decide
    // whether the program is provably ill-formed (diagnose) or the
    // conversion was never going to fire anyway (stay silent).
    Function* cand = ctor ? ctor : blocked_explicit;
    if (!cand) {
        // A completed constructor-template search is a refusal, not
        // permission to pass an unrelated object's raw representation.
        // The AST/IR agreement guard is the same one that admits the
        // cached miss; speculative probes retain their Unknown answer.
        // Reference binding may still create a temporary through a source
        // conversion function; its ownership funnel runs after this query.
        TypePtr source = probe_t;
        if (source && source->kind == TypeKind::Reference) source = source->pointee;
        if (!probe && (!ref_type || callee) && !type_unusable(*arg)
            && source && source->kind == TypeKind::Struct
            && failed_cross_instance_conversion_is_provable(source->class_def, class_t->class_def)
            && ctor_tmpl_source_denotes(deduce_src, probe_t)) {
            if (ref_type && callee) {
                Function* converted_by = nullptr;
                arg = convert_argument_via_user_function(std::move(arg), ref_type,
                    deduce_src, callee, param_index, &converted_by);
                if (converted_by || !arg || arg->kind == IrKind::Placeholder)
                    return true;
            }
            const std::string reason = "no viable converting constructor for '"
                + std::string(class_t->class_def->name) + "'";
            report_lowering_error(diag_loc(src), reason);
            arg = placeholder(src, reason);
            return true;
        }
        // #2949 — a class source in COPY-initialisation whose every
        // converting constructor is refused by [dcl.init.ref]/5 (the
        // veto, asked with this argument's category): `Box(M&&)` for a
        // `const M` xvalue or an `M` lvalue. Ill-formed, and every route
        // here — the declaration, the `return`, the argument — otherwise
        // leaves the raw `M` in the `Box` slot. The proof is
        // `report_no_viable_copy_init`'s (a complete, template-free
        // constructor set; a source with no conversion function).
        if (!probe && init_ctx == ConvInit::Copy && !type_unusable(*arg)
            && source && source->kind == TypeKind::Struct
            && report_no_viable_copy_init(class_t->class_def, *arg,
                                          deduce_src, cat, src)) {
            arg = placeholder(src, "no viable conversion in "
                                   "copy-initialisation");
            return true;
        }
        return false;
    }
    const bool cand_deleted = cand->ast_back && cand->ast_back->is_deleted;
    // A deleted ctor has no runtime body either, so it has to be let
    // past this gate to reach the diagnosis below.
    if (!cand_deleted && !callable_select::ctor_has_runtime_body(cand)) {
        return false;
    }
    const bool ellipsis_arg = cand->params.size() == 1
        && callable_select::ctor_has_c_ellipsis(*cand);
    TypePtr ctor_param_t = cand->params.size() > 1 && cand->params[1]
                               ? cand->params[1]->type
                               : TypePtr{};
    // A pointer argument only feeds a ctor taking that EXACT pointer
    // type (`const char*` → `basic_string(const CharT*)`), or `void*`
    // from a pointer to an OBJECT type ([conv.ptr]/2, #2300 T7c review
    // r1): `H(void*)` IS the converting constructor of `f(&x)` at an
    // `H` parameter, and cpplet's coroutine desugaring hands
    // `await_suspend(coroutine_handle<>)` the frame pointer, which
    // `coroutine_handle(void*)` turns into a real handle object here.
    // Before, the raw pointer reached the class slot and the executor
    // guessed — "a class whose one member is a pointer" — what it
    // meant. A derived → base pointer conversion is accepted below
    // (#2716); every other pointer conversion stays excluded.
    //
    // #801 — a NULL POINTER CONSTANT is the standing exception. The
    // `nullptr` literal lowers to `NullPtrConst` typed `Pointer(Void)`
    // (lower_expr.cpp's NullPtrLit arm synthesises that placeholder
    // type; cpplet's IR has no `nullptr_t` kind), so the exactness
    // rule above rejected every real target: `Ptr(decltype(nullptr))`
    // has an UNLOWERABLE parameter type (`ctor_param_t == nullptr`)
    // and `unique_ptr(T*)`-style ctors take a pointer that is not
    // `void*`. Both are conversions [conv.ptr]/[conv.lval] actually
    // allows from a null pointer constant, and what the rejection left
    // behind was the raw null dropped into the class slot. Stays
    // one-sided: the argument must literally BE the null constant, and
    // `ctor_param_score` still rejects arithmetic and foreign-class
    // parameters for it, so a class with no nullptr-compatible ctor
    // finds none here and keeps the old pass-through.
    if (probe_t->kind == TypeKind::Pointer && !arg_is_null_constant
        && !ellipsis_arg) {
        // The EXACT-type rule compares through one reference layer:
        // std/variant's converting ctor is `template<class T>
        // variant(const T&)`, so with T deduced to the argument's own
        // pointer type the parameter lowers to Reference(Pointer(X)) —
        // still "that exact pointer type", just bound by reference
        // (cpplet's IR carries no const, so the pointee IS probe_t).
        // A catch-all `C(void*)` stays rejected either way.
        //
        // #2020 — [conv.bool] is the one standard conversion a pointer
        // takes to a NON-pointer parameter, and it is not a catch-all:
        // `B(bool)` converts an `int*` exactly as `B b = ip;` spells it
        // (`pass_arg` below emits the null test), which is what the
        // elements of `std::vector<B>{ip, ip}` / `vb.insert(pos, {ip,
        // ip})` need — before this the raw pointer was left in the `B`
        // slot of the initializer_list's backing array.
        TypePtr pp = ctor_param_t;
        if (pp && pp->kind == TypeKind::Reference) pp = pp->pointee;
        const bool function_conversion = pp && pp->kind == TypeKind::Pointer
            && function_pointer_type_compatible(probe_t->pointee, pp->pointee);
        const bool to_void_ptr = pp && pp->kind == TypeKind::Pointer
            && pp->pointee && pp->pointee->kind == TypeKind::Void
            && probe_t->pointee && probe_t->pointee->kind != TypeKind::Function;
        // #2716 — [conv.ptr]/3: a pointer to a class converts to a
        // pointer to an unambiguous base, and that standard conversion
        // may precede the converting constructor ([over.ics.user]/1):
        // `H(B*)` IS the converting constructor of `get(&d)` at an `H`
        // parameter when `D : B`, and of `H h = &d;`. The parameter is
        // the pointer or a reference to a temporary made of it, `B*&&` or
        // `B* const&` (`pass_arg` below emits the base
        // adjustment, a non-zero offset included); an ambiguous base
        // stays refused.
        bool derived_to_base = false;
        if (pp && pp->kind == TypeKind::Pointer
            && (ctor_param_t->kind != TypeKind::Reference || ctor_param_t->ref_is_rvalue
                || callable_select::declared_referent_cv(*cand, 0) == 1)
            && pp->pointee && pp->pointee->kind == TypeKind::Struct
            && pp->pointee->class_def && probe_t->pointee
            && probe_t->pointee->kind == TypeKind::Struct
            && probe_t->pointee->class_def
            && probe_t->pointee->class_def != pp->pointee->class_def) {
            std::vector<std::size_t> path;
            bool ambig = false;
            derived_to_base = path_to_subobject(probe_t->pointee->class_def,
                                                pp->pointee->class_def,
                                                path, ambig)
                && !ambig;
        }
        // #3114 — a string literal (still the decayed `StringConst`
        // pointer) at a reference-to-ARRAY parameter binds as the lvalue
        // array it is (#1696, `string_literal_binds_as_array`, which
        // `pass_arg`'s reference binding applies): the forwarding
        // constructor template `template<class T> V(T&&)` deduces
        // `T = const char (&)[6]` for `V x = "hello";`.
        const bool literal_array_ref =
            string_literal_binds_as_array(module_->target.info, arg.get(),
                                          ctor_param_t)
            || (array_t && pp == (array_t->kind == TypeKind::Reference ? array_t->pointee : array_t));
        // A function (its name is lowered as its address) at `F&&` / `R (&)(A)`.
        const bool function_ref = pp && pp->kind == TypeKind::Function
            && (probe_t->pointee == pp || function_pointer_type_compatible(probe_t->pointee, pp));
        if (pp != probe_t && !function_conversion && !to_void_ptr
            && !derived_to_base && !literal_array_ref && !function_ref
            && !callable_select::ctor_param_takes_pointer_as_bool(pp)) {
            return false;
        }
    }
    // w21 r3 — [conv.ptr]/1: an ARITHMETIC argument converts to a
    // POINTER parameter only as a null pointer constant. The pick
    // scores every builtin pair 30 (`ctor_param_score`'s tail), so a
    // non-null `5` / `false` used to reach `R(int*)` / `R(bool*)` and
    // the raw integer was passed as the pointer (a silent wrong
    // conversion — and, under the [expr.cond]/4.3 probe, a false
    // "ambiguous" next to a real `operator int`). A literal `0` is
    // still a null pointer constant ([conv.ptr]/1), so an `IntConst`
    // zero keeps the pre-w21 path.
    {
        TypePtr pp = ctor_param_t;
        if (pp && pp->kind == TypeKind::Reference) pp = pp->pointee;
        const bool arith_arg = probe_t->kind == TypeKind::Int
            || probe_t->kind == TypeKind::Bool
            || probe_t->kind == TypeKind::Float;
        const bool null_int_literal = probe_t->kind == TypeKind::Int
            && arg->kind == IrKind::IntConst && arg->int_value == 0;
        if (arith_arg && pp && pp->kind == TypeKind::Pointer
            && !null_int_literal) {
            return false;
        }
        // Under the probe only — [over.best.ics]/4: the parameter of a
        // converting constructor selected for a copy-initialisation by
        // user-defined conversion takes no second user-defined
        // conversion, so a scalar argument never forms a sequence to a
        // CLASS parameter (the implicit `W(const W&)` the pick's
        // AST-fallback arm scores for an `int`). The real pick keeps
        // its behaviour: its direct-initialisation callers may need
        // that nested conversion.
        if (probe && arith_arg && pp && pp->kind == TypeKind::Struct) {
            return false;
        }
        // A parameter type the lowering could not produce (the
        // AST-fallback arm's accept) proves nothing about the sequence:
        // the probe answers Unknown, never Formable.
        if (probe && !pp) {
            *probe = CtorProbe::Unknown;
            return false;
        }
    }
    // #516 — likewise for a class argument: only a ctor that actually
    // names the argument's class converts it. `pick_constructor` scores
    // loosely enough to hand back e.g. a single-`int` ctor for a struct
    // operand, and running that would be a fresh miscompile rather than
    // the raw pass-through it replaces.
    if (probe_t->kind == TypeKind::Struct && !ellipsis_arg) {
        TypePtr cp = ctor_param_t;
        if (cp && cp->kind == TypeKind::Reference) cp = cp->pointee;
        // refbind S5 (#2275) — or a BASE of it: `W(const B&)` /
        // `W(B)` converts a `D` ([dcl.init.ref]/5.1 binds the base
        // subobject; a by-value `B` is sliced from it, the band
        // `ctor_param_score` scores). The rule's point — a ctor that
        // takes some UNRELATED type is no conversion of this operand —
        // is unchanged.
        if (!cp || cp->kind != TypeKind::Struct || !cp->class_def
            || (cp->class_def != probe_t->class_def
                && !callable_select::class_is_base_of(
                       cp->class_def, probe_t->class_def))) {
            return false;
        }
    }

    // #1062 — every gate above passed, so `cand` IS the converting
    // constructor this initialisation selects. If it is deleted, or if
    // it is only reachable because we ignored [over.match.copy]/1, the
    // program is ill-formed: say so instead of leaving the operand raw
    // in a class slot (a silent wrong value or a later
    // "FieldAccess parent is not a struct value" trap).
    // Report the blocked explicit ctor only when the rescue found no
    // other candidate either.
    if (probe) {
        // `blocked_explicit` is never computed under a probe, so
        // `cand` is the non-explicit pick that passed every gate.
        // w21 r4 — the pick is not an [over.best.ics] check, so it
        // answers Formable only on a PROVABLE whitelist read from the
        // AST (the IR has dropped enum-ness and cv), Unknown otherwise.
        *probe = ctor_probe_provably_formable(*cand, *arg, src)
                     ? CtorProbe::Formable
                     : CtorProbe::Unknown;
        return false;
    }
    // An excluded explicit constructor is not the only copy-initialisation
    // route when the source has a conversion function. For a reference
    // parameter, reuse the argument funnel's declared-cv binding proof.
    // Wait until template selection is finished: a viable non-explicit
    // constructor must keep participating in overload ranking.
    if (blocked_explicit && !ctor && ref_type && callee
        && init_ctx == ConvInit::Copy) {
        Function* converted_by = nullptr;
        arg = convert_argument_via_user_function(std::move(arg), ref_type,
            deduce_src, callee, param_index, &converted_by);
        if (converted_by || !arg || arg->kind == IrKind::Placeholder) {
            return true;
        }
    }
    if (cand_deleted || (blocked_explicit && !ctor)) {
        if (!deleted_call_reported_.count(NodeKey{&src})) {
            deleted_call_reported_.insert(NodeKey{&src});
            std::string msg;
            if (cand_deleted) {
                msg = "copy-initialisation selects deleted constructor '";
                msg.append(cand->name.data(), cand->name.size());
                msg += "'";
                if (cand->ast_back && !cand->ast_back->deleted_reason.empty()) {
                    msg += ": ";
                    msg.append(cand->ast_back->deleted_reason.data(),
                               cand->ast_back->deleted_reason.size());
                }
            } else {
                msg = "no viable conversion in copy-initialisation: the only"
                      " constructor of '";
                msg.append(class_t->class_def->name.data(),
                           class_t->class_def->name.size());
                msg += "' that matches is explicit";
            }
            report_lowering_error(diag_loc(src), std::move(msg));
        }
        return false;
    }
    // #2930 — [class.access]/4 + [over.match]/3: the converting
    // constructor this conversion selected must be accessible where the
    // conversion happens (`d = b` through a private `D(const B&)` is
    // ill-formed). An argument of a call (`callee`) is vetted at the
    // call site by `implicit_conversion_access_error`; every other route
    // through here — an assignment's right operand, a copy-initialised
    // variable, a returned operand — asks the shared #2940 check, and so
    // does an argument that `implicit_conversion_access_error` says nothing
    // about: `f("q")` (#3108). The
    // conversion is still built, so the tree stays well-formed for the
    // lowering gate that rejects the program.
    report_ambiguous_inherited_ctor_pick(src, *ctor, 1);
    report_inaccessible_ctor_pick(src, *ctor, class_t->class_def,
                                  "selected implicit conversion is inaccessible");

    // #630 — dies with the full-expression, but this builder does not
    // register it: the caller (`own_class_prvalue`) decides, so the
    // policy is `ConsumerOwns` (#1050 B8).
    Variable* tmp = mint_temp(class_t, src, SlotPolicy::ConsumerOwns);

    auto block = make_node(IrKind::ExprBlock, src);
    block->type = ref_type ? ref_type : class_t;
    auto vd = make_node(IrKind::VarDecl, src);
    vd->var_ref = tmp;
    // #787 — bare storage: the constructor called below applies the
    // default member initializers ([class.base.init]/9), so the storage
    // build must not, or each ran twice.
    vd->ctor_init_storage = true;
    block->children.push_back(std::move(vd));

    auto tmp_ref = make_node(IrKind::VarRef, src);
    tmp_ref->var_ref = tmp;
    tmp_ref->type = class_t;
    auto this_addr = make_node(IrKind::UnaryOp, src);
    this_addr->un_op = UnOp::AddrOf;
    this_addr->type = module_->types.pointer_to(class_t);
    this_addr->children.push_back(std::move(tmp_ref));
    auto call = make_node(IrKind::Call, src);
    call->callee = ctor;
    call->type = ctor->return_type;
    call->children.push_back(std::move(this_addr));
    // D3 (lower_byval.cpp): the converting ctor's own parameter may be a
    // by-value CLASS (`H(T v)` reached from a `T` lvalue) — the one
    // funnel copies/moves it into a full-expression temp and passes the
    // address; the pre-D3 `bind_ref`/`to_rvalue` split handed the ctor a
    // bitwise image of the caller's live object, which its mem-init
    // then moved out of (#965 review 1, probe u03).
    //
    // #2949 — which copy/move constructor builds that parameter object
    // is the ARGUMENT's category, read off the argument expression or
    // stated by the caller (`cat`), never off the declaration or the
    // `return` statement a copy-initialisation route hands in as `src`:
    // there `Box b = static_cast<const M&&>(m);` and `return
    // static_cast<const M&&>(m);` read as a plain xvalue, so `Box(M)`'s
    // parameter was MOVE-constructed out of the const `m` ([dcl.init.ref]
    // /5: `M&&` does not bind a const rvalue, `M(const M&)` does). A
    // reference parameter keeps `src`: its binding is not this question.
    const bool byval_class_param = ctor_param_t
        && ctor_param_t->kind == TypeKind::Struct && ctor_param_t->class_def;
    call->children.push_back(pass_arg(std::move(arg), ctor_param_t,
                                      byval_class_param ? deduce_src : src,
                                      byval_class_param
                                          ? cat : InitCategory::AsWritten));
    // `basic_string(const CharT*, const Allocator& = Allocator())` is
    // the shape that motivated this: the picker accepts it for a
    // one-argument conversion, so the allocator slot must be filled.
    append_ctor_default_args(*call, *ctor, /*supplied=*/1);
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(call));
    block->children.push_back(std::move(stmt));

    // Only now is the temp really constructed — register it for
    // scope-exit destruction after the ctor call is committed.
    register_with_frame(tmp);

    auto result = make_node(IrKind::VarRef, src);
    result->var_ref = tmp;
    result->type = class_t;
    if (ref_type) {
        auto addr = make_node(IrKind::UnaryOp, src);
        addr->un_op = UnOp::AddrOf;
        addr->type = ref_type;
        addr->children.push_back(std::move(result));
        block->children.push_back(std::move(addr));
    } else {
        block->children.push_back(std::move(result));
    }
    arg = std::move(block);
    return true;
}

// Is `param` declared an lvalue reference to an array of elements that are not
// const? A positive answer only: an alias or a template parameter gives none.
static bool refers_to_mutable_array(const Variable* param) {
    const Node* t = param && param->ast_back && !param->ast_back->children.empty()
        ? param->ast_back->children[0].get() : nullptr;
    if (!t || t->kind != NodeKind::ReferenceType || t->punct_id != PunctuatorId::Amp) return false;
    do t = t->children.empty() ? nullptr : t->children[0].get();
    while (t && t->kind == NodeKind::ArrayType);
    return t && (t->kind == NodeKind::PointerType
                 || (t->kind == NodeKind::BuiltinType && t->keyword_id != KeywordId::Auto)
                 || (t->kind == NodeKind::NameRef && t->resolved_decl
                     && t->resolved_decl->kind == DeclKind::Type && t->resolved_decl->ast_node
                     && (t->resolved_decl->ast_node->kind == NodeKind::ClassDecl
                         || t->resolved_decl->ast_node->kind == NodeKind::EnumDecl)));
}

// May the list initialize a parameter of the array type `t`? Not with more
// clauses than elements, nor with elided braces ([over.ics.list]/6).
static bool list_fits_array(const Node& list, TypePtr t) {
    if (list.children.size() > static_cast<std::size_t>(t->array.size)) return false;
    const TypePtr elem = t->array.elem;
    return !elem || elem->kind != TypeKind::Array
        || std::all_of(list.children.begin(), list.children.end(), [&](const NodePtr& c) {
               return c && (c->kind == NodeKind::StringLit
                            || (c->kind == NodeKind::InitList && list_fits_array(*c, elem)));
           });
}

// #1290 / #1285 — the ONE brace-list-at-a-PARAMETER route, lifted out
// of `lower_call_args` so the OVERLOADED-OPERATOR call route can ask
// the same question. `x = {…}` on a class with a user-declared
// `operator=` is `x.operator=({…})` ([expr.ass]/9), an ordinary call
// whose argument is a braced-init-list — but `lower_overloaded_bin_op`
// built its argument with a bare `lower_expr`, which has no target
// type: `{a, b}` came back as `Placeholder "multi-element brace-init
// not yet supported"` and `{x}` collapsed to the bare element. So
// `std::vector<int> v; v = {1, 2, 3};` trapped, while the identical
// `f({1, 2, 3})` at the same parameter had worked since #112.
//
// `param_full` is the parameter's declared type (a reference is peeled
// here, exactly as the argument site did). The target type decides the
// route, in [over.match.list] order:
//   * an `initializer_list<E>` parameter takes the list AS an il
//     (#853's block-scope builder) — this is what makes
//     `v = {1, 2, 3}` pick vector's `operator=(initializer_list<T>)`
//     and end with size 3 ([sequence.reqmts]);
//   * a class parameter takes it as `T{…}` through `select_il_ctor`
//     then the shared prvalue selector `build_class_init_prvalue`,
//     which itself falls to the aggregate `lower_class_construct` when
//     the class has no constructor that claims the list;
//   * an empty list at a scalar parameter is a zero.
// Returns nullptr when none of those apply, leaving the caller on its
// own generic path. #1052: ONE selection, no second copy.
IrNodePtr Lowerer::build_brace_list_for_param(const Node& list,
                                              TypePtr param_full, const Variable* param) {
    TypePtr param_t = param_full;
    if (param_t && param_t->kind == TypeKind::Reference
        && param_t->pointee) {
        param_t = param_t->pointee;
    }
    const bool is_il_param = callable_select::is_initializer_list_type(param_t);
    if (is_il_param) {
        if (auto eb = build_il_call_arg_block(
                list, param_t)) {
            return eb;
        }
    }
    // #112 — the same brace-init arg against a plain
    // class-typed parameter: `f({2, 3})` where `f` takes
    // `P` / `const P&`. `lower_expr(InitList)` has no
    // target type to build against, so it bails at
    // "multi-element brace-init not yet supported" (and
    // the single-element shape `f({5})` silently yields
    // the element's own value, which then trips
    // "FieldAccess parent is not a struct value" in the
    // callee). Route through the same builder the
    // functional-cast spelling `f(P{2, 3})` uses, so a
    // user ctor runs when one matches and aggregate init
    // fills the fields otherwise.
    // #751 — the EMPTY list `f({})` belongs here too. It is
    // value-initialisation of the parameter
    // ([dcl.init.list]/3.4), which for a class means its
    // default constructor runs. This arm used to require a
    // non-empty list, so `{}` fell through to the generic
    // path where `lower_expr(InitList)` answers a bare
    // nullptr — the Call kept a NULL argument child and the
    // callee's parameter slot was never constructed (no ctor
    // call at all for a by-value param; "use of uninitialised
    // reference" for a `const T&` / `T&&` one).
    // `build_class_init_prvalue` already handles an empty
    // argument list: `select_il_ctor` declines it by spelling
    // ([dcl.init.list]/3.4 again — `T{}` is not
    // list-initialisation from an initializer_list),
    // `pick_constructor` picks the default ctor, and a class
    // with no reachable ctor falls back to the aggregate
    // value-init `Construct`. That is the same route the
    // named spelling `f(T{})` has always taken.
    if (!is_il_param && param_t
        && param_t->kind == TypeKind::Struct
        && param_t->class_def) {
        // [dcl.init.list]/3.2 — a single element that is
        // already a `P` copy-initialises the parameter;
        // it is NOT field 0's value. Leave that shape to
        // the generic path below, which lowers the lone
        // element and copies it.
        // `f({{x}})`: the inner list is no object of the class, it initialises
        // the parameter of its copy or move constructor (/3.7).
        bool copy_init_single = false;
        if (list.children.size() == 1 && list.children[0]
            && list.children[0]->kind != NodeKind::InitList) {
            FullExprFrame dropped(*this, FrameKind::Speculative);
            const IrNodePtr probe = lower_expr(*list.children[0]);
            TypePtr t = probe ? probe->type : nullptr;
            // A reference binds the object itself, one of a derived class too (/3.9).
            const bool bind = param_full->kind == TypeKind::Reference;
            if (bind && t && t->kind == TypeKind::Reference) t = t->pointee;
            copy_init_single = t && t->kind == TypeKind::Struct
                && (t->class_def == param_t->class_def
                    || (bind && t->class_def && callable_select::class_is_base_of(param_t->class_def, t->class_def)));
        }
        // [over.match.list]/1 — a ctor taking a single
        // `initializer_list<E>` outranks per-element
        // matching, so probe for it before the generic
        // ctor / aggregate builder. Skipping this would
        // let a `vector<int>` parameter aggregate-init
        // its private members from `{1, 2, 3}` — a silent
        // miscompile, not a placeholder. #860: through the
        // shared predicate, so `f({"abc"})` against a
        // `std::string` parameter reaches
        // `basic_string(const CharT*)` like every other
        // spelling of the same initialisation instead of
        // building an `initializer_list<char>` over a
        // pointer. `select_il_ctor` probes the elements
        // itself here — this site has no lowered arg list.
        Class* il_cls = nullptr;
        Function* il_ctor =
            copy_init_single
                ? nullptr
                : select_il_ctor(param_t->class_def, list,
                                 /*arg_types=*/nullptr, il_cls);
        if (il_ctor) {
            // #630 — full-expression temp; registered only
            // once the builder commits (below), so the mint is
            // `ConsumerOwns` (#1050 B8). #1251 — no `current_fn_`
            // requirement: `commit_temp` parks a function-less
            // temp with the module and the builder's `VarDecl`s
            // are INSIDE the block, so a brace argument in a
            // default member initializer (`struct A { int n_ =
            // take({1, 2, 3}); };`) builds the same way. It used
            // to fall past both this arm and the `!il_ctor`
            // prvalue arm below into `lower_expr(InitList)`, i.e.
            // a Placeholder (or, before phase 1 reached this
            // context at all, an aggregate write of the elements
            // into the container's own private fields).
            Variable* tmp = mint_temp(param_t, list,
                                      SlotPolicy::ConsumerOwns);
            if (auto blk = build_il_ctor_call_block(
                    list, tmp, list, il_ctor, il_cls)) {
                // Only now is the temp really constructed
                // — register it for scope-exit destruction
                // after the builder commits, so a failed
                // build doesn't leave a never-initialised
                // local for the dtor pass to walk.
                register_with_frame(tmp);
                // The var-decl-shaped Block becomes an
                // ExprBlock whose trailing expression is
                // the constructed temp's lvalue.
                auto eb = make_node(IrKind::ExprBlock, list);
                eb->type = param_t;
                for (auto& ch : blk->children) {
                    eb->children.push_back(std::move(ch));
                }
                auto vr = make_node(IrKind::VarRef, list);
                vr->var_ref = tmp;
                vr->type = param_t;
                eb->children.push_back(std::move(vr));
                return eb;
            }
        }
        if (!copy_init_single && !il_ctor) {
            if (auto built = build_class_init_prvalue(
                    list, list, param_t)) {
                return built;
            }
        }
    }
    // #751 — `f({})` at a SCALAR parameter. Value-initialising
    // one is a zero ([dcl.init]/8.4), and a BY-VALUE slot
    // survives the null child by accident (the interpreter
    // reads an absent argument as zero), but a `const int&` /
    // `int&&` slot hands the null to `bind_ref` and the
    // callee dies on "use of uninitialised reference" —
    // `v.push_back({})` on a `vector<int>` is the everyday
    // spelling of it. Materialise the zero so the reference
    // has something to bind.
    if (!is_il_param && list.children.empty() && param_t
        && (param_t->kind == TypeKind::Int
            || param_t->kind == TypeKind::Float
            || param_t->kind == TypeKind::Bool
            || param_t->kind == TypeKind::Pointer)) {
        auto z = make_node(
            param_t->kind == TypeKind::Float ? IrKind::FloatConst
            : param_t->kind == TypeKind::Bool ? IrKind::BoolConst
                                              : IrKind::IntConst,
            list);
        z->int_value = 0;
        z->float_value = 0.0;
        z->bool_value = false;
        z->type = param_t;
        return z;
    }
    // [dcl.init.list]/3.9 — a reference to an array binds a temporary array
    // that the list initialises: `T(const int (&a)[2])` from `T({1, 2})`.
    if (param_full && param_full->kind == TypeKind::Reference && param_t && !list.children.empty()
        && param_t->kind == TypeKind::Array && param_t->array.size == 0
        && list.children[0] && list.children[0]->kind != NodeKind::StringLit)   // `int (&&a)[]` from `{1, 2}`
        param_t = module_->types.array_of(param_t->array.elem, static_cast<std::uint32_t>(list.children.size()));
    if (param_full && param_full->kind == TypeKind::Reference && param_t
        && param_t->kind == TypeKind::Array && param_t->array.size > 0
        && list_fits_array(list, param_t) && !refers_to_mutable_array(param)
        && !lone_element_is_object_of(list, param_t)) {
        return array_list_temporary(list, param_t);
    }
    return nullptr;
}

// #2933 — declared in lower_internal.h. [dcl.init.list]/3.9 binds a
// reference DIRECTLY to a lone element only when the referenced type is
// reference-related to the element's; otherwise /3.10 makes a prvalue of
// the referenced type, copy-list-initialised from the list, and binds
// the reference to that temporary. A lone element of CLASS type against
// a reference to a NON-class type is always the second case: the
// conversion function runs and its result is READ into the temporary,
// so `const int& r = {w};` with `W::operator int&()` does not alias
// `w.v` (unlike `const int& r = w;`, [dcl.init.ref]/5.1.2). The class
// destination (a copy constructor reached through the conversion) is
// not handled here. An lvalue reference to a provably non-const type
// cannot bind the temporary (ill-formed) and keeps its old lowering.
bool Lowerer::list_init_ref_via_temporary(IrNodePtr& elem, const Node& list,
                                          TypePtr ref_t,
                                          const Node* ref_type_ast) {
    if (!elem || list.kind != NodeKind::InitList) return false;
    if (!ref_t || ref_t->kind != TypeKind::Reference || !ref_t->pointee)
        return false;
    std::size_t live = 0;
    const Node* only = nullptr;
    for (const auto& c : list.children) {
        if (!c) continue;
        ++live;
        only = c.get();
    }
    if (live != 1 || !only || only->kind == NodeKind::InitList
        || only->kind == NodeKind::DesignatedInit)
        return false;
    const TypePtr u = ref_t->pointee;
    switch (u->kind) {
        case TypeKind::Int:
        case TypeKind::Float:
        case TypeKind::Bool:
        case TypeKind::Pointer:
            break;
        default:
            return false;
    }
    TypePtr e = elem->type;
    if (e && e->kind == TypeKind::Reference) e = e->pointee;
    if (!e || e->kind != TypeKind::Struct || !e->class_def) return false;
    if (!ref_t->ref_is_rvalue
        && declared_reference_constness(ref_type_ast) == RefConst::NonConst)
        return false;
    IrNodePtr conv = apply_user_conversion(std::move(elem), u, *only,
                                           ConvInit::Copy, only);
    TypePtr ct = conv ? conv->type : nullptr;
    if (ct && ct->kind == TypeKind::Reference) ct = ct->pointee;
    if (!ct || ct->kind == TypeKind::Struct) {
        elem = std::move(conv);
        return false;
    }
    // A VALUE of `U` (a reference-returning conversion's read relabelled
    // to the referent), so `bind_ref` materialises it.
    elem = promote_integral_if_needed(
        u, referent_value(to_rvalue(std::move(conv))), *only);
    return true;
}

// #2124 r4 — declared in lower_internal.h. ONE reader for every
// indirect callee kind: the member-pointer operand of `.*` / `->*`
// through `member_pointer_type_of` (the reader the #611 call arm
// uses), every other expression through `infer_type` — a variable's or
// parameter's written type (`long (*fp)(long)`, a deduced `F f` in an
// instance, `auto fp = &id`), a function name's synthesised
// `FunctionType`, a forwarding call's return type (`std::forward<F>(f)`
// in `std::invoke`). Pointer / reference / cv layers and pinned aliases
// are peeled to the `FunctionType`; its ParamList holds the ParamDecl.
// This shared reader keeps the AST signature, including C ellipsis and
// parameter packs that are absent from the IR parameter vector.
const Node* Lowerer::indirect_callee_function_type(const Node& callee_expr) {
    const Node* e = &callee_expr;
    while (e->kind == NodeKind::ParenExpr && e->children.size() == 1
           && e->children[0]) {
        e = e->children[0].get();
    }
    NodePtr owner;
    const Node* t = nullptr;
    if (e->kind == NodeKind::BinaryOp && !e->resolved_decl && e->children.size() >= 2
        && e->children[1]
        && (e->punct_id == PunctuatorId::DotStar
            || e->punct_id == PunctuatorId::ArrowStar)) {
        const Node* mpt = nullptr;
        owner = member_pointer_type_of(*e->children[1], mpt);
        t = (mpt && !mpt->children.empty()) ? mpt->children[0].get()
                                            : nullptr;
    } else {
        owner = infer_type(*e, st_, current_scope_, &reg_);
        t = owner.get();
    }
    for (int hop = 0; t && hop < 16; ++hop) {
        switch (t->kind) {
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
                t = t->children.empty() ? nullptr : t->children[0].get();
                continue;
            case NodeKind::QualifiedType:
                t = t->children.empty() ? nullptr : t->children.back().get();
                continue;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                const Declaration* d = t->resolved_decl;
                if (!d && t->kind == NodeKind::QualifiedName
                    && !t->children.empty() && t->children.back()) {
                    d = t->children.back()->resolved_decl;
                }
                const Node* ad = d ? d->ast_node.get() : nullptr;
                if (ad && ad->children.size() >= 2
                    && ad->kind == NodeKind::UsingAliasDecl) {
                    t = ad->children[1].get();
                    continue;
                }
                if (ad && ad->children.size() >= 2
                    && ad->kind == NodeKind::TypedefDecl) {
                    t = ad->children[0].get();
                    continue;
                }
                return nullptr;
            }
            case NodeKind::DecltypeExpr: {
                // `decltype(&f) fp = f;` — the type it denotes, by the
                // inference `lower_type`'s own DecltypeExpr arm asks.
                NodePtr denoted = infer_decltype_type(*t, st_, current_scope_,
                                                      &reg_);
                if (!denoted) return nullptr;
                t = denoted.get();
                module_->synth_ast_nodes.push_back(std::move(denoted));
                continue;
            }
            case NodeKind::FunctionType: {
                if (t->children.size() < 2 || !t->children[1]
                    || t->children[1]->kind != NodeKind::ParamList) {
                    return nullptr;
                }
                // The answer may live in an inferred type; retain its owner
                // for both conversion binding and arity readers.
                if (owner) module_->synth_ast_nodes.push_back(std::move(owner));
                return t;
            }
            default:
                return nullptr;
        }
    }
    return nullptr;
}

const Node* Lowerer::indirect_callee_param_decl(const Node& callee_expr,
                                               std::size_t arg_index) {
    const Node* type = indirect_callee_function_type(callee_expr);
    if (!type) return nullptr;
    const Node& pl = *type->children[1];
    if (arg_index >= pl.children.size()) return nullptr;
    for (std::size_t k = 0; k <= arg_index; ++k) {
        const Node* pd = pl.children[k].get();
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack)
            return nullptr;
    }
    return pl.children[arg_index].get();
}

IrNodePtr Lowerer::call_through_function_value(IrNodePtr& fn, const Node& call_ast) {
    TypePtr t = fn ? fn->type : nullptr;
    // A reference to a function holds the pointer too, and `auto&&` may have left the function's own type.
    if (t && t->kind == TypeKind::Reference) t = t->pointee;
    if (t && t->kind == TypeKind::Pointer) t = t->pointee;
    if (!t || t->kind != TypeKind::Function) return nullptr;
    auto out = make_node(IrKind::Call, call_ast);
    out->callee = nullptr;
    out->type = t->return_type;
    IrNodePtr pointer = to_rvalue(std::move(fn));
    // `lower_call_args` reads the parameters from a pointer to function.
    pointer->type = module_->types.pointer_to(t);
    out->children.push_back(std::move(pointer));
    lower_call_args(call_ast, *out, /*this_arg=*/nullptr);
    return out;
}

bool Lowerer::includes_cstdarg() {
    if (includes_cstdarg_ < 0) {
        includes_cstdarg_ = 0;
        if (const auto* namespaces = st_.root().find_direct("std"))
            for (const Declaration* ns : *namespaces)
                if (ns && ns->kind == DeclKind::Namespace && ns->introduced_scope
                    && ns->introduced_scope->find_direct("va_list")) includes_cstdarg_ = 1;
    }
    return includes_cstdarg_ == 1;
}

void Lowerer::lower_call_args(const Node& call_ast, IrNode& call_out,
                      IrNodePtr /*this_arg*/) {
    if (call_ast.children.size() < 2) return;
    const Node& args = *call_ast.children[1];
    if (args.kind != NodeKind::ArgList) return;
    if (call_out.callee && call_out.callee->name == "operator()") report_inaccessible_operator(call_ast, *call_out.callee);
    // For reference-typed parameters, pass the argument as a
    // `Value*` binding (AddrOf of the lvalue) so the callee shares
    // storage with the caller. Non-reference params keep the
    // existing rvalue-decay behaviour. Member calls have already
    // pushed `this` into `call_out.children`; the offset accounts
    // for that.
    const Function* callee = call_out.callee;
    // Indirect call (`callee == nullptr`): derive param types from
    // the function-pointer's pointee `Function` type so reference
    // params still get `AddrOf` binding. The fn-ptr expression is
    // call_out.children[0]; its type is `Pointer(Function(ret,
    // params))`. Without this, `void(*)(const S&)` indirect calls
    // pass class refs by value and the callee sees an uninitialised
    // reference.
    const std::vector<TypePtr>* indirect_param_types = nullptr;
    std::size_t indirect_offset = 0;
    if (!callee && !call_out.children.empty() && call_out.children[0]) {
        TypePtr fp_t = call_out.children[0]->type;
        if (fp_t && fp_t->kind == TypeKind::Pointer
            && fp_t->pointee
            && fp_t->pointee->kind == TypeKind::Function) {
            indirect_param_types = &fp_t->pointee->param_types;
            // First call_out child is the fn-ptr expr itself,
            // subsequent children are args — eval_call's arg loop
            // starts at child[1]. param-types index runs from 0.
            indirect_offset = 1;
        }
    }
    // #2215: a function pointer/reference carries no default arguments.
    // Its IR function type omits C ellipsis, so ask the shared AST signature
    // reader only when the supplied arity differs from the fixed IR slots.
    // The AST count excludes the implicit member receiver already emitted.
    // Where <cstdarg> is there the callee may read its ellipsis (#2561), so
    // the call is marked with the children in front of it (c_varargs.cpp).
    const bool other_arity = indirect_param_types
        && (args.children.size() + call_out.children.size() - indirect_offset
                != indirect_param_types->size()
            || (indirect_param_types->size() == 1
                && (*indirect_param_types)[0]
                && (*indirect_param_types)[0]->kind == TypeKind::Void));
    if (indirect_param_types && !call_ast.children.empty()
        && call_ast.children[0] && (other_arity || includes_cstdarg())) {
        const Node* type = indirect_callee_function_type(*call_ast.children[0]);
        bool known = type && !tree_has_dependent_name_ref(*type);
        bool ellipsis = false;
        std::size_t required = 0;
        if (known) {
            const Node& params = *type->children[1];
            for (const auto& pd : params.children) {
                if (pd && pd->kind == NodeKind::VariadicEllipsis) {
                    ellipsis = true;
                } else if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack
                           || pd->children.empty() || !pd->children[0]) {
                    known = false;
                } else if (!(params.children.size() == 1
                             && pd->children.size() == 1
                             && pd->children[0]->kind == NodeKind::BuiltinType
                             && pd->children[0]->keyword_id == KeywordId::Void)) {
                    ++required;
                }
            }
        }
        for (const auto& arg : args.children) {
            if (!arg || arg->kind == NodeKind::PackExpansion) known = false;
        }
        if (known && other_arity
            && (args.children.size() < required
                || (!ellipsis && args.children.size() > required))) {
            report_lowering_error(diag_loc(call_ast),
                "wrong number of arguments in indirect function call");
            return;
        }
        if (known && ellipsis)
            call_out.field_index = static_cast<std::uint32_t>(call_out.children.size() + required);
    }
    const std::size_t param_base = call_out.children.size();
    std::size_t i = 0;
    auto param_type_at = [&](std::size_t pidx) -> TypePtr {
        if (callee) {
            if (pidx < callee->params.size()
                && callee->params[pidx]) {
                return callee->params[pidx]->type;
            }
            return nullptr;
        }
        if (indirect_param_types) {
            // pidx counts call_out.children index; subtract the
            // fn-ptr slot offset to land on the right param.
            if (pidx >= indirect_offset
                && pidx - indirect_offset < indirect_param_types->size()) {
                return (*indirect_param_types)[pidx - indirect_offset];
            }
        }
        return nullptr;
    };
    for (const auto& a : args.children) {
        if (!a) continue;
        const std::size_t pidx = param_base + i;
        if (a->kind == NodeKind::InitList && callee && pidx < callee->params.size()
            && callee->params[pidx] && callee->params[pidx]->ast_back) {
            const Node& param = *callee->params[pidx]->ast_back;
            if (param.kind == NodeKind::ParamDecl && !param.children.empty()) {
                const Scope* target_scope = callee->ast_back
                    ? st_.scope_for(callee->ast_back) : nullptr;
                if (!target_scope && call_ast.resolved_decl)
                    target_scope = call_ast.resolved_decl->owning_scope;
                if (const char* error = braced_argument_initialization_error(
                        *a, *param.children[0], st_, current_scope_, target_scope, &reg_))
                    report_lowering_error(diag_loc(*a), error);
            }
        }
        if (callee && pidx < callee->params.size() && callee->params[pidx]
            && callee->params[pidx]->ast_back && constexpr_if_depth_ == 0 && !written_elsewhere()) {
            const Node& param = *callee->params[pidx]->ast_back;
            if (param.kind == NodeKind::ParamDecl && !param.children.empty() && param.children[0]) {
                const Scope* target_scope = callee->ast_back ? st_.scope_for(callee->ast_back) : nullptr;
                bool deleted_constructor = false;
                const char* const error = implicit_conversion_access_error(*a, *param.children[0], st_, current_scope_,
                                                                           target_scope, &deleted_constructor);
                if (error && !deleted_constructor) {
                    report_lowering_error(diag_loc(*a), error);
                    deleted_call_reported_.insert(NodeKey{a.get()});
                }
            }
        }
        TypePtr ref_type = nullptr;
        TypePtr pt = param_type_at(pidx);
        if (pt && pt->kind == TypeKind::Reference) {
            ref_type = pt;
        }
        // CB-47 call-site form: a brace-init arg `f({1, 2, 3})`
        // targeting an `initializer_list<E>` parameter expands
        // to a hidden IL local set up just before the call, with
        // the local's lvalue passed as the actual arg. The shape
        // mirrors the var-decl form's `build_il_var_init_block`
        // — same backing-array + struct-init sequence — wrapped
        // in an `ExprBlock` so the call's child slot resolves to
        // a value while the setup stmts run as part of the
        // surrounding expression. Single-element `f({x})` shares
        // the path because [over.match.list] still prefers the
        // IL ctor and the IL backing array must hold the lone
        // element.
        // #1290 — the brace-list-at-a-parameter route now lives in
        // `build_brace_list_for_param`, which the overloaded-operator
        // call route asks too.
        // Through a pointer, `p({1, 2})`, the type of the parameter says it all.
        if (a->kind == NodeKind::InitList && (callee ? pidx < callee->params.size() : pt != nullptr)) {
            const Variable* p = callee ? callee->params[pidx].get() : nullptr;
            if (auto built = build_brace_list_for_param(
                    *a, pt, p)) {
                call_out.children.push_back(
                    pass_arg(std::move(built), pt, *a,
                             InitCategory::AsWritten, callee, pidx));
                ++i;
                continue;
            }
        }
        // #690 — the parameter type is the [over.over] target, so an
        // overloaded function name passed by name (`g(f)` where `g`
        // takes `int (*)(double)`) narrows to one candidate. `pt` is
        // null for a variadic / unknown slot, which just leaves the
        // target unset.
        IrNodePtr lowered;
        {
            TargetTypeScope tts(*this, pt);
            lowered = lower_expr(*a);
        }
        // Captureless lambda → function-pointer conversion at the
        // argument site — #1873: the ONE rule `pass_arg` also asks
        // (`closure_to_fn_ptr_arg`, lower_byval.cpp), so the call and
        // the constructor routes convert alike.
        if (callee && pidx < callee->params.size()
            && callee->params[pidx]) {
            if (IrNodePtr fp = closure_to_fn_ptr_arg(
                    lowered, callee->params[pidx]->type, *a)) {
                call_out.children.push_back(std::move(fp));
                ++i;
                continue;
            }
        }
        // CB-159 / CB-54 — user-defined conversion at a by-value
        // parameter. `f(s)` where `s`'s class has `operator int()`
        // / `operator U()` and the param is `int` / `U` must run
        // that operator, exactly as `int x = s;` does in
        // `lower_var_decl`. Without it the struct's payload is
        // passed raw and the callee reads the class's first field.
        // Reference params are left alone: binding a `const U&` to
        // a converted temp needs lifetime handling `bind_ref`
        // doesn't do yet.
        if (ref_type && a->kind == NodeKind::InitList
            && list_init_ref_via_temporary(
                   lowered, *a, ref_type,
                   callee ? spelled_param_type(callee, pidx) : nullptr)) {
            // #2933 — `f({w})` at a `const int&` parameter binds a
            // temporary ([dcl.init.list]/3.10); `pass_arg` materialises
            // the prvalue below.
        } else if (!ref_type && pt) {
            // #2124 r3 — the callee's ParamDecl is the declared
            // destination a conversion template deduces T from. r4: an
            // INDIRECT call (`fp(s)`, `(x.*pm)(s)`, a deduced callable)
            // reads it off the callee expression's function type —
            // asked only for a class argument, the one kind a
            // conversion function applies to.
            const Node* param_decl =
                (callee && pidx < callee->params.size()
                 && callee->params[pidx])
                    ? callee->params[pidx]->ast_back : nullptr;
            if (!callee && lowered && lowered->type
                && !call_ast.children.empty() && call_ast.children[0]) {
                TypePtr at = lowered->type;
                if (at->kind == TypeKind::Reference && at->pointee) {
                    at = at->pointee;
                }
                if (at->kind == TypeKind::Struct) {
                    param_decl = indirect_callee_param_decl(
                        *call_ast.children[0], i);
                }
            }
            lowered = apply_user_conversion(std::move(lowered), pt, *a,
                                            ConvInit::Copy, nullptr,
                                            param_decl);
        } else if (ref_type && pt && pt->pointee
                   && pt->pointee->kind == TypeKind::Struct) {
            // #1223 r2 — ... except where no temporary is involved: a
            // reference to an unrelated class binds DIRECTLY to the
            // glvalue a reference-returning conversion function yields
            // ([dcl.init.ref]/5.1.2), which is the only conversion
            // `apply_user_conversion`'s reference arm performs. Left
            // alone, `f(s)` with `f(const W&)` and `S::operator const
            // W&()` bound the parameter to `s` itself, read as a `W`.
            const Node* param_decl = !callee && !call_ast.children.empty()
                    && call_ast.children[0]
                ? indirect_callee_param_decl(*call_ast.children[0], i) : nullptr;
            // Through a pointer the temporary is bound here as well:
            // `pass_arg` knows a declared type only by the callee.
            if (param_decl && !param_decl->children.empty() && param_decl->children[0]) {
                lowered = convert_argument_via_user_function(
                    std::move(lowered), pt, *a, nullptr, 0, nullptr,
                    param_decl->children[0].get());
            } else {
                // The IR type of an `M&` is the one of a `const M&`, the declared types are not.
                if (callee && pidx < callee->params.size() && callee->params[pidx]) {
                    SemanticBindingVeto declared;
                    declared.st = &st_;
                    if (const Node* const t = declared.parameter_type(*callee, *callee->params[pidx]))
                        lowered = convert_to_lvalue_of(std::move(lowered), pt, *a, ConvInit::Copy, *a, t);
                }
                lowered = apply_user_conversion(std::move(lowered), pt, *a);
            }
        }
        // #267 — the mirror direction: a non-class argument at a
        // class-typed parameter runs that class's converting ctor.
        // #516 extends it to an unrelated-class argument, which is the
        // `erase(const_iterator)` / `eq(B, B)` shape.
        if (maybe_convert_arg_via_ctor(lowered, pt, *a,
                                        /*bind_reference=*/true,
                                        /*allow_class_arg=*/true, ConvInit::Copy,
                                        nullptr, InitCategory::AsWritten,
                                        callee, pidx)) {
            // The converted temp is a prvalue this lowering owns; at a
            // by-value class parameter it IS the parameter object and
            // `pass_arg` hands over its address. (A reference
            // parameter already received `&temp` from the converter;
            // `pass_arg` returns that unchanged.)
            call_out.children.push_back(pass_arg(std::move(lowered), pt, *a,
                         InitCategory::AsWritten, callee, pidx));
            ++i;
            continue;
        }
        // The one funnel (D3, lower_byval.cpp): a reference parameter
        // binds, a by-value class parameter is constructed as the
        // full-expression's temporary and passed by address (D2, with
        // the CB-183 AddrOf peel, the #475 base slice and the #469
        // copy/move construction inside), anything else decays.
        call_out.children.push_back(pass_arg(std::move(lowered), pt, *a,
                         InitCategory::AsWritten, callee, pidx));
        ++i;
    }
    // Fill in trailing default arguments: the picker has already
    // accepted this candidate with `n_args < pc` because every
    // missing param carries a default initializer. Find each
    // missing param's ParamDecl in the callee's AST and lower its
    // init slot in place. Without this the IR Call would be
    // under-arity and bind a stale slot inside the callee frame.
    if (!callee || !callee->ast_back) return;
    const Node& fn_ast = *callee->ast_back;
    if (fn_ast.kind != NodeKind::FuncDef
        && fn_ast.kind != NodeKind::FuncDecl) return;
    if (fn_ast.children.size() < 3) return;
    const Node& pl = *fn_ast.children[2];
    if (pl.kind != NodeKind::ParamList) return;
    // #1734 — an `extern "C"` function is ONE entity across namespaces
    // ([dcl.link]/6), so `callee` may be its definition in another
    // namespace than the declaration the call NAMED; the defaults are
    // still that declaration's scope's ([dcl.fct.default]/4).
    const Scope* defaults_scope = nullptr;
    const Function* defaults_fn = callee;
    if (!call_ast.children.empty() && call_ast.children[0]) {
        const Node& named = *call_ast.children[0];
        const Declaration* d = named.resolved_decl;
        if (!d && named.kind == NodeKind::QualifiedName
            && !named.children.empty() && named.children.back()) {
            d = named.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Function
            && (callee->c_language_linkage
                || (d->owning_scope && (d->owning_scope->kind == ScopeKind::Block
                                        || d->owning_scope->kind == ScopeKind::Function)))) {
            defaults_scope = function_namespace_owner(d);
            // #2887 — a BLOCK-scope declaration (`int f(int x = 42);`
            // in a body) has no namespace owner; its defaults are its
            // OWN ([dcl.fct.default]/4), read off its IR twin, never
            // the definition's namespace's.
            if (!defaults_scope && d->ast_node) {
                auto it = fn_ast_to_ir_.find(NodeKey{d->ast_node});
                if (it != fn_ast_to_ir_.end() && it->second
                    && it->second != callee
                    && callable_select::same_signature(*it->second,
                                                       *callee)) {
                    defaults_fn = it->second;
                    defaults_scope = it->second->home_scope;
                }
            }
        }
    }
    std::vector<const Node*> param_decls;
    bool has_pack = false;
    bool has_ellipsis = false;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::ParamDecl) {
            param_decls.push_back(c.get());
            has_pack = has_pack || c->is_pack;
        } else if (c && c->kind == NodeKind::VariadicEllipsis) {
            has_ellipsis = true;
        }
    }
    const std::size_t supplied = i;
    // The selected function is concrete here, and defaults are read from
    // all its declarations below. The early AST validator cannot reject
    // a missing argument before an out-of-line definition adds a default.
    if (!callee->is_intrinsic_stub && !has_pack && !has_ellipsis
        && param_base + supplied > callee->params.size()) {
        report_lowering_error(diag_loc(call_ast),
            "too many arguments to function '" + std::string(callee->name) + "'");
        return;
    }
    for (std::size_t k = supplied; k < param_decls.size(); ++k) {
        // #763 — the default may be spelled on a DIFFERENT declaration
        // of this same function: `int g(int a, int b = 40);` followed by
        // a bare `int g(int a, int b) { … }`. Defaults accumulate across
        // a function's declarations ([dcl.fct.default]/4), but cpplet
        // gives each declaration its own IR Function, so the bound one
        // may be the bare one. Left unhandled the argument was silently
        // dropped and the callee frame read an uninitialised slot.
        const Node* init = callable_select::default_arg_for_param(
            *module_, *defaults_fn, k, defaults_scope);
        if (!init) {
            if (!callee->is_intrinsic_stub && !has_pack
                && param_base + k < callee->params.size()) {
                report_lowering_error(diag_loc(call_ast),
                    "too few arguments to function '"
                        + std::string(callee->name) + "'");
            }
            return;
        }
        const Node& init_ast = *init;
        const std::size_t pidx = param_base + k;
        TypePtr p_type = nullptr;
        if (pidx < callee->params.size()) {
            const Variable* p = callee->params[pidx].get();
            if (p) p_type = p->type;
        }
        // #1322 — a braced default argument (`P p = {2, 3}`)
        // list-initialises the parameter exactly like a written braced
        // argument does (#1290).
        // docs/design/on-use-units.md — this call site USES the default
        // argument; its code is the default argument's unit.
        UnitScope defarg_unit(*this, UnitKey::default_arg(callee, static_cast<int>(k)),
                              /*edge=*/true);
        // #2940 — access in the default argument is the declaring
        // function's ([dcl.fct.default]/5), not this caller's.
        AccessContextScope defarg_access(
            *this, callee->ast_back ? st_.scope_for(callee->ast_back) : nullptr);
        IrNodePtr lowered = init_ast.kind == NodeKind::InitList
            ? build_brace_list_for_param(init_ast, p_type) : nullptr;
        if (!lowered) lowered = lower_expr(init_ast);
        if (!lowered) return;
        // A default argument is evaluated in the CALLER's
        // full-expression ([intro.execution]/5), so its temporaries —
        // including a by-value class parameter's object — belong to
        // the frame the call sits in; the same funnel as above.
        // #983 — a default initializer is an argument like any other;
        // run the class-typed parameter's converting ctor the way the
        // explicit-argument loop above does (#267/#516).
        maybe_convert_arg_via_ctor(lowered, p_type, init_ast,
                                   /*bind_reference=*/true,
                                   /*allow_class_arg=*/true, ConvInit::Copy,
                                   nullptr, InitCategory::AsWritten, callee, pidx);
        call_out.children.push_back(pass_arg(std::move(lowered), p_type, init_ast,
                         InitCategory::AsWritten, callee, pidx));
    }
}

void Lowerer::check_unlowered_default_args() {
    const std::size_t n_fns = module_->functions.size();
    for (std::size_t fi = 0; fi < n_fns; ++fi) {
        Function* f = module_->functions[fi].get();
        if (!f || !f->ast_back) continue;
        const std::size_t base = takes_this(*f) ? 1 : 0;
        for (std::size_t k = 0; base + k < f->params.size(); ++k) {
            const UnitKey u = UnitKey::default_arg(f, static_cast<int>(k));
            if (defargs_lowered_.count(u)) continue;
            const UnitKey unit = canonical_unit(u);
            if (unit == u && unit_on_use(u)) continue;   // [temp.inst]/3
            const Node* init = callable_select::default_arg_for_param(
                *module_, *f, k);
            if (!init) continue;
            const Variable* p = f->params[base + k].get();
            TypePtr p_type = p ? p->type : nullptr;
            auto frame = std::make_unique<Function>();
            frame->name = "__default_argument_check";
            Function* saved_fn = current_fn_;
            Class* saved_cls = current_class_;
            Scope* saved_scope = current_scope_;
            current_fn_ = frame.get();
            current_class_ = f->owning_class;
            if (Scope* s = st_.scope_for(f->ast_back)) current_scope_ = s;
            {
                UnitScope defarg_unit(*this, u, /*edge=*/false);
                IrNodePtr lowered = init->kind == NodeKind::InitList
                    ? build_brace_list_for_param(*init, p_type) : nullptr;
                if (!lowered) lowered = lower_expr(*init);
                if (lowered) {
                    maybe_convert_arg_via_ctor(lowered, p_type, *init,
                                               /*bind_reference=*/true,
                                               /*allow_class_arg=*/true, ConvInit::Copy,
                                               nullptr, InitCategory::AsWritten,
                                               f, base + k);
                    auto stmt = make_node(IrKind::ExprStmt, *init);
                    stmt->children.push_back(
                        pass_arg(std::move(lowered), p_type, *init,
                                 InitCategory::AsWritten, f, base + k));
                    auto block = make_node(IrKind::Block, *init);
                    block->children.push_back(std::move(stmt));
                    frame->body = std::move(block);
                }
            }
            current_fn_ = saved_fn;
            current_class_ = saved_cls;
            current_scope_ = saved_scope;
            if (frame->body) {
                defarg_checks_.push_back({std::move(frame), unit});
            }
        }
    }
}

}  // namespace detail
}  // namespace ir
