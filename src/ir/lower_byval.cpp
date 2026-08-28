// lower_byval.cpp — by-value CLASS parameters: who constructs the
// parameter object, how it reaches the callee, who destroys it.
// Design: docs/design/by-value-param-ownership.md (D1–D6, decided
// 2026-08-27). The short version:
//
//   D1  the IR is explicit and the interpreter knows no C++ rule —
//       every construction and destruction is a node emitted here;
//   D2  the CALLER constructs the parameter object as a temporary of
//       the full-expression and destroys it at the end of that
//       full-expression ([expr.call]/7 lets either side; this is the
//       Itanium convention). A class that is "non-trivial for the
//       purposes of calls" is passed BY ADDRESS: the argument child is
//       `&temp`, the callee's parameter slot holds that `Value*`, and
//       the interpreter's `VarRef` arms dereference it exactly like a
//       reference cell (`Class::passed_by_address`). So a callee that
//       moves out of its parameter empties the caller's temporary —
//       one object, one destruction. A class whose copy, move and
//       destructor are all trivial keeps the plain `Value` copy: the
//       bitwise copy IS its semantics;
//   D3  `pass_arg` is the ONE funnel binding a lowered argument to its
//       parameter type. A site that appends a child to a `Call` /
//       `VirtualCall` / ctor `Construct` / `New` ctor leg without it
//       is what `verify_by_value_args` (CPPLET_DBG_OWNERSHIP=1)
//       reports, so completeness is measured, not audited.
//
// The rejected model — the callee owns and destroys its parameters —
// was proved through four fix rounds of #965 and rejected each round
// because one more argument shape (ternary, comma, `operator[]`,
// `new`-expression ctor args, a converting ctor) reached a by-value
// parameter without the matching construct/release. With the object
// passed by address nothing on the callee side changes, and a site
// this funnel has not reached yet degrades to today's value copy (the
// callee's by-address arm falls through for a non-pointer payload).
// That is NOT harmless — it is today's aliasing, and a callee that
// MOVES out of the image leaves two owners (the #977 double free), now
// observable sooner because full-expression temps die on time. Which
// is why completeness is measured (`verify_by_value_args`), not hoped.
#include "ir/lower_internal.h"
#include "ir/callable_select.h"
#include "semantics/value_category.h"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

namespace ir {
namespace detail {

bool Lowerer::class_passed_by_address(Class* cls) {
    if (!cls) return false;
    if (cls->passed_by_address >= 0) return cls->passed_by_address == 1;
    // Stamp "no" first: a subobject graph that reaches itself (the
    // walks below cap at depth 8, conservatively "yes") must not
    // re-enter this memo forever.
    cls->passed_by_address = 0;
    const bool by_addr = class_needs_destruction(cls)
        || class_has_nontrivial_copy_or_move(cls);
    cls->passed_by_address = by_addr ? 1 : 0;
    return by_addr;
}

void Lowerer::peel_forwarded_addrof(IrNodePtr& arg) {
    if (arg && arg->type
        && arg->type->kind == TypeKind::Reference
        && arg->kind == IrKind::UnaryOp
        && arg->un_op == UnOp::AddrOf
        && !arg->children.empty()
        && arg->children[0]) {
        arg = std::move(arg->children[0]);
    }
}

Variable* Lowerer::mint_temp(TypePtr t, const Node& src, bool reg) {
    auto var = std::make_unique<Variable>();
    std::string nm = current_fn_ ? "__tmp_" : "__ginit_";
    nm.append(std::to_string(temp_counter_++));
    var->name = st_.intern(nm);
    var->type = t;
    var->start_loc = src.start_loc;
    var->ast_back = &src;
    var->is_temp = true;
    Variable* v = var.get();
    if (current_fn_) {
        current_fn_->locals.push_back(std::move(var));
        if (reg && !block_locals_.empty()) block_locals_.back().push_back(v);
    } else {
        // A namespace-scope initialiser: the slot lives with the
        // module. Nothing destroys these today (D5 table, §4).
        module_->init_temps.push_back(std::move(var));
    }
    return v;
}

// #1012 — see lower_internal.h.
void Lowerer::unregister_temp(Variable* v) {
    if (!v) return;
    for (auto it = block_locals_.rbegin(); it != block_locals_.rend(); ++it) {
        for (auto e = it->begin(); e != it->end(); ++e) {
            if (*e == v) { it->erase(e); return; }
        }
    }
}

// #1012 — the slot a prvalue computes its result object in. The
// class-prvalue builders in lower_call.cpp hand back either a bare
// `Construct` carrying `var_ref`, a `Materialize` over one, or an
// `ExprBlock` whose statements fill a slot its tail then names.
Variable* Lowerer::prvalue_result_slot(const IrNode& n) {
    switch (n.kind) {
        case IrKind::Construct:
        case IrKind::Materialize:
            return n.var_ref;
        case IrKind::ExprBlock:
        case IrKind::Block:
            if (!n.children.empty() && n.children.back()) {
                return prvalue_result_slot(*n.children.back());
            }
            return nullptr;
        case IrKind::LValueToRValue:
            if (!n.children.empty() && n.children[0]) {
                return prvalue_result_slot(*n.children[0]);
            }
            return nullptr;
        case IrKind::VarRef:
            return (n.var_ref && n.var_ref->is_temp) ? n.var_ref : nullptr;
        default:
            return nullptr;
    }
}

IrNodePtr Lowerer::pass_arg(IrNodePtr arg, TypePtr param_t, const Node& src) {
    if (!arg) return arg;
    if (param_t && param_t->kind == TypeKind::Reference) {
        return bind_ref(std::move(arg), param_t, src);
    }
    if (param_t && param_t->kind == TypeKind::Struct && param_t->class_def) {
        return init_by_value_param(std::move(arg), param_t, src);
    }
    peel_forwarded_addrof(arg);
    return to_rvalue(std::move(arg));
}

namespace {

// Does this `ExprBlock` yield a temp it DECLARES itself — the shape
// the converting-ctor route and the initializer_list builders
// produce (`bind_ref` recognises the same one, #853)? Such a block is
// a prvalue this lowering owns, however lvalue-shaped its tail is.
bool expr_block_owns_tail(const IrNode& n) {
    if (n.children.empty() || !n.children.back()) return false;
    const IrNode& tail = *n.children.back();
    if (tail.kind != IrKind::VarRef || !tail.var_ref) return false;
    for (std::size_t k = 0; k + 1 < n.children.size(); ++k) {
        const IrNodePtr& c = n.children[k];
        if (c && c->kind == IrKind::VarDecl && c->var_ref == tail.var_ref) {
            return true;
        }
    }
    return false;
}

// The D2 table's row selector. What kind of thing is the lowered
// argument?
//   Prvalue    — an object this lowering owns (a `Construct`, a
//                by-value call result, a materialised temp, an
//                owned-tail block): it may BE the parameter object
//                ([class.copy.elision]/1).
//   Glvalue    — names a live object the caller still owns: the
//                parameter is a fresh object copy- or move-constructed
//                from it per the argument's value category.
//   AliasImage — a VALUE that is a bitwise image of a live object
//                (`LValueToRValue`, a mixed conditional): a fresh
//                object COPIED from the image; never a move, because
//                the image's heap pointers are somebody else's.
enum class ArgShape { Prvalue, Glvalue, AliasImage };

ArgShape classify_arg(const IrNode& n) {
    // Reference-typed: a call returning `C&` / `C&&`, an `AddrOf`, a
    // reference-typed Ternary / block — all yield the object's address.
    if (n.type && n.type->kind == TypeKind::Reference) return ArgShape::Glvalue;
    switch (n.kind) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
        case IrKind::MemberPtrAccess:
        case IrKind::Subscript:
            return ArgShape::Glvalue;
        case IrKind::UnaryOp:
            return n.un_op == UnOp::Deref ? ArgShape::Glvalue
                                          : ArgShape::Prvalue;
        case IrKind::Materialize:
            // The slot is an object of its own unless
            // `make_materialize` filled it with a live object's image
            // (and then refused it a destructor).
            return (!n.children.empty() && n.children[0]
                    && value_aliases_glvalue(*n.children[0]))
                       ? ArgShape::AliasImage
                       : ArgShape::Prvalue;
        case IrKind::LValueToRValue:
            return ArgShape::AliasImage;
        case IrKind::Ternary:
            if (is_glvalue_ternary(n)) return ArgShape::Glvalue;
            // [expr.cond]/4-6: a prvalue conditional. Both arms prvalues
            // (`c ? T(1) : T(2)`) — the chosen arm's object is the
            // parameter; an lvalue arm was read to a value image.
            return value_aliases_glvalue(n) ? ArgShape::AliasImage
                                                     : ArgShape::Prvalue;
        case IrKind::ExprBlock:
        case IrKind::Block:
            if (expr_block_owns_tail(n)) return ArgShape::Prvalue;
            if (!n.children.empty() && n.children.back()) {
                // [expr.comma]/1: the block IS its tail, value category
                // included.
                return classify_arg(*n.children.back());
            }
            return ArgShape::Prvalue;
        default:
            // `Construct`, a by-value `Call` / `VirtualCall`, `Convert`,
            // an operator call's result, …
            return ArgShape::Prvalue;
    }
}

// #1023 — the D2 table has no row for "the argument has no type". An
// argument whose lowered IR type is absent — a call through a callee
// that stayed an unresolved template (`move<auto&>`), a variable whose
// own declared type never resolved (`(Reference ?)`) — cannot be
// classified, cannot pick a constructor, and used to fall through to
// `to_rvalue`: a BITWISE IMAGE of a by-address class. That is the #977
// double free with no diagnostic in front of it (the #1018 shape:
// `push_back(std::move(c))` inside a range-for whose `auto&` never
// resolved handed the callee an image of a `unique_ptr` the caller
// still owned, and both freed it). A by-address class has no honest
// value image, so this is a Placeholder — loud at lowering, and a trap
// with #980's backtrace if the site is ever reached.
//
// Only a MISSING type qualifies. A KNOWN type that is simply not `cls`
// is the "conversion declined" row and keeps its existing behaviour.
bool arg_type_unusable(const IrNode& arg) {
    TypePtr t = arg.type;
    if (t && t->kind == TypeKind::Reference) t = t->pointee;
    return !t;
}

std::string untyped_arg_reason(const char* what, Class* cls,
                               const Node& src) {
    std::string reason = what;
    reason.append(cls->name);
    reason.append(": argument has no type (");
    reason.append(spell_ast_expr(src));
    reason.append(")");
    return reason;
}

}  // namespace

IrNodePtr Lowerer::init_by_value_param(IrNodePtr arg, TypePtr param_t,
                                       const Node& src) {
    if (!arg || !param_t || param_t->kind != TypeKind::Struct
        || !param_t->class_def) {
        return to_rvalue(std::move(arg));
    }
    if (arg->kind == IrKind::Placeholder) return arg;
    peel_forwarded_addrof(arg);
    // #475 — a `D` argument at a `B` by-value parameter slices to the
    // base subobject FIRST, so the copy below sees a real `B`.
    slice_to_base_subobject(arg, param_t, src);
    Class* cls = param_t->class_def;
    if (!class_passed_by_address(cls)) {
        // Trivial copy, trivial destructor: the bitwise `Value` copy
        // is the semantics, and the callee's slot is its own object.
        return to_rvalue(std::move(arg));
    }
    if (arg_type_unusable(*arg)) {
        // #1023 — no type at all: never an image of a by-address class.
        return placeholder(src,
                           untyped_arg_reason("by-value parameter of ", cls,
                                              src));
    }
    TypePtr arg_t = arg->type;
    if (arg_t && arg_t->kind == TypeKind::Reference) arg_t = arg_t->pointee;
    if (!arg_t || arg_t->kind != TypeKind::Struct || arg_t->class_def != cls) {
        // A value of some other type reaching a class parameter. The
        // conversions that could have made it a `cls` object
        // (`maybe_convert_arg_via_ctor`, `apply_user_conversion`) run
        // BEFORE this funnel and declined; passing the value keeps
        // today's behaviour — the callee's by-address arm falls
        // through to value semantics for a non-pointer payload.
        return to_rvalue(std::move(arg));
    }
    TypePtr addr_t = module_->types.reference_to(param_t, RefKind::LValue);
    const ArgShape shape = classify_arg(*arg);
    if (shape == ArgShape::Prvalue) {
        // [class.copy.elision]/1 — the prvalue's result object IS the
        // parameter object: no constructor runs, and whatever temp the
        // prvalue lives in is already registered with the enclosing
        // full-expression frame (or `bind_ref` materialises it into
        // one now). Pass its address.
        return bind_ref(std::move(arg), addr_t, src);
    }
    // A glvalue, or a value image of one: the parameter is a DISTINCT
    // object, constructed from the argument. Which constructor is the
    // argument's value category — read off the AST by
    // `ctor_pick_arg_type` (lvalue → `C(const C&)`, xvalue →
    // `C(C&&)`, a const rvalue → the copy, #648/#793) — except for an
    // image, which is copied from whatever it is an image of: a
    // mixed conditional `c ? a : T(9)` copy-initialises from the
    // lvalue arm ([expr.cond]/4), so the caller's `a` must survive.
    // DEVIATION FROM CLANG, deliberate: on the prvalue arm this costs
    // one extra copy (clang initialises the parameter from the arm's
    // temporary directly). Safe beats exact — the alternative is a
    // per-arm construction into one parameter slot.
    IrNodePtr built = copy_or_move_into_slot(std::move(arg), param_t, src,
                                             static_cast<int>(shape),
                                             /*reg=*/true,
                                             "by-value parameter of ");
    if (!built || built->kind == IrKind::Placeholder) return built;
    // `Construct` + `var_ref` → `ExprBlock{ ExprStmt(Construct);
    // &tmp }` (bind_ref's #652 carve-out): the object is built in the
    // registered slot and its address is the argument. A `Materialize`
    // (the dtor-only bitwise copy) binds the same way.
    return bind_ref(std::move(built), addr_t, src);
}

// The D2 copy/move core shared by `init_by_value_param` (registered
// slot, address wanted) and `own_aggregate_element` (unregistered slot,
// value wanted): construct `arg` — a glvalue or an alias image of class
// `param_t` — into a fresh slot with the constructor its value category
// selects. Returns the `Construct` (or the `Materialize` of a dtor-only
// bitwise copy), both carrying `var_ref` = the slot, or a Placeholder
// prefixed with `what` when the copy/move cannot run.
IrNodePtr Lowerer::copy_or_move_into_slot(IrNodePtr arg, TypePtr param_t,
                                          const Node& src, int shape_i,
                                          bool reg, const char* what) {
    Class* cls = param_t->class_def;
    const ArgShape shape = static_cast<ArgShape>(shape_i);
    // An image is copied from whatever it is an image of: a mixed
    // conditional `c ? a : T(9)` copy-initialises from the lvalue arm
    // ([expr.cond]/4), so the caller's `a` must survive. DEVIATION
    // FROM CLANG, deliberate: on the prvalue arm this costs one extra
    // copy (clang initialises from the arm's temporary directly). Safe
    // beats exact — the alternative is a per-arm construction into one
    // slot.
    const bool force_copy = shape == ArgShape::AliasImage;
    TypePtr probe;
    if (force_copy) {
        probe = param_t;
    } else if (arg->type && arg->type->kind == TypeKind::Reference) {
        probe = ctor_pick_arg_type(src, arg->type);
    } else {
        probe = ctor_pick_arg_type(
            src, module_->types.reference_to(param_t, RefKind::RValue));
    }
    Function* ctor = pick_constructor(cls, std::vector<TypePtr>{probe});
    if (!ctor || !callable_select::ctor_has_runtime_body(ctor)) {
        if (!class_has_nontrivial_copy_or_move(cls)) {
            // The class is passed by address for its DESTRUCTOR only
            // (`struct D { int v; ~D(); }`): no copy/move ctor is
            // user-provided anywhere in its subobject graph, so the
            // lowerer synthesized none (a memberwise body over trivial
            // members would be a no-op), and the bitwise copy IS the
            // implicit copy constructor. Park that copy in a fresh
            // slot — registered, a distinct object with its own
            // destructor call at the end of the full-expression, for a
            // parameter; unregistered for an aggregate element the
            // field takes over. Not `make_materialize`: that refuses an
            // `LValueToRValue` image a registration, which is right for
            // an image that merely stands in for a live object, and
            // wrong for one that IS the copy.
            Variable* copy = mint_temp(param_t, src, reg);
            auto mat = make_node(IrKind::Materialize, src);
            mat->var_ref = copy;
            mat->type = param_t;
            mat->children.push_back(to_rvalue(std::move(arg)));
            return mat;
        }
        // Loud, never a raw copy: a by-address class whose copy/move
        // cannot run has no honest value image.
        std::string reason = what;
        reason.append(cls->name);
        reason.append(force_copy || value_category::is_lvalue_expr_shape(src)
                          ? ": no callable copy constructor"
                          : ": no callable move constructor");
        return placeholder(src, reason);
    }
    if (force_copy) {
        // Give the image an addressable identity — an UNREGISTERED
        // slot (`make_materialize` refuses an alias a destructor) —
        // for the copy constructor's reference to bind.
        arg = make_materialize(std::move(arg), param_t, src);
    }
    Variable* tmp = mint_temp(param_t, src, reg);
    auto cn = make_node(IrKind::Construct, src);
    cn->class_ref = cls;
    cn->callee = ctor;
    cn->var_ref = tmp;
    cn->type = param_t;
    TypePtr ctor_param_t = ctor->params.size() > 1 && ctor->params[1]
                               ? ctor->params[1]->type
                               : TypePtr{};
    cn->children.push_back(pass_arg(std::move(arg), ctor_param_t, src));
    append_ctor_default_args(*cn, *ctor, /*supplied=*/1);
    return cn;
}

// #1000 — see lower_internal.h. The conditional-arm half of D2.
IrNodePtr Lowerer::own_conditional_arm(IrNodePtr val, TypePtr target,
                                       const Node& src) {
    if (!val || !target || target->kind != TypeKind::Struct
        || !target->class_def) {
        return val;
    }
    if (val->kind == IrKind::Placeholder) return val;
    Class* cls = target->class_def;
    if (!class_passed_by_address(cls)) return val;
    peel_forwarded_addrof(val);
    TypePtr vt = val->type;
    if (vt && vt->kind == TypeKind::Reference) vt = vt->pointee;
    if (!vt || vt->kind != TypeKind::Struct || vt->class_def != cls) {
        // A derived arm, or some other type: the conversion routes own
        // whatever they build, and a slice here would be a second
        // policy for [expr.cond]/6. Leave it to the consumer.
        return val;
    }
    const ArgShape shape = classify_arg(*val);
    // A prvalue arm already computes its result object in a slot of its
    // own — [class.copy.elision]/1 makes that object the conditional's
    // result. Nothing to do.
    if (shape == ArgShape::Prvalue) return val;
    IrNodePtr built = copy_or_move_into_slot(std::move(val), target, src,
                                             static_cast<int>(shape),
                                             /*reg=*/true,
                                             "conditional operand of ");
    return built;
}

// #1004 — see lower_internal.h. The element half of D2: same
// classification as a by-value parameter, but the object is built in an
// UNREGISTERED slot and its VALUE is what the aggregate stores, so the
// field is the one owner and nothing destroys the slot behind it.
IrNodePtr Lowerer::own_aggregate_element(IrNodePtr val, TypePtr target,
                                         const Node& src) {
    // `val` is the RAW lowered expression (not yet `to_rvalue`'d): the
    // classification below reads the same shapes `init_by_value_param`
    // sees from a call site. Every pass-through path decays it.
    if (!val || !target || target->kind != TypeKind::Struct
        || !target->class_def) {
        return to_rvalue(std::move(val));
    }
    if (val->kind == IrKind::Placeholder) return val;
    Class* cls = target->class_def;
    peel_forwarded_addrof(val);
    // #1013 — a DERIVED element at a base-class slot (`struct SB { B b;
    // int k; }; SB s{d, 1}` with `struct D : B`, and the C++17
    // aggregate-with-base form `struct DA : B { int k; }; DA da{src,
    // 8}`) narrows to its base subobject FIRST, exactly as #475 does at
    // a by-value parameter. Without it the classification below sees
    // `vt->class_def != cls`, passes the value through, and the field
    // took a bitwise image of the WHOLE `D` — no copy ctor ran, the
    // source kept owning what the aggregate held (double free at exit)
    // and, for a base at a non-zero offset, the field read garbage.
    slice_to_base_subobject(val, target, src);
    if (!class_passed_by_address(cls)) return to_rvalue(std::move(val));
    if (arg_type_unusable(*val)) {
        // #1023 — same rule at an aggregate element: an untyped value
        // stored into a by-address field is the same unowned image.
        return placeholder(src,
                           untyped_arg_reason("aggregate element of ", cls,
                                              src));
    }
    TypePtr vt = val->type;
    if (vt && vt->kind == TypeKind::Reference) vt = vt->pointee;
    if (!vt || vt->kind != TypeKind::Struct || vt->class_def != cls) {
        // Some other type at a class-typed element: not ours to own.
        // A converting-ctor source must reach this funnel through
        // `own_converted_aggregate_element` (#1042), which converts
        // FIRST and then hands the prvalue back here; a caller that
        // converts after this call keeps a registered slot alive.
        return to_rvalue(std::move(val));
    }
    const ArgShape shape = classify_arg(*val);
    if (shape == ArgShape::Prvalue) {
        // [class.copy.elision]/1 — the prvalue's result object IS the
        // element; whatever slot it lives in is not destroyed behind
        // the aggregate.
        //
        // #1012 — that used to be asserted ("the aggregate builders
        // never register one") rather than enforced, and it was false:
        // `T(1)` at an element reaches `lower_call_expr`'s ctor-call
        // prvalue route (lower_call.cpp), which registers its result
        // slot with the enclosing full-expression frame the moment it
        // mints it — before it can know who consumes the value. The
        // aggregate then STORED that object's image into the field and
        // the frame ran `~T` on the slot at the end of the declaration
        // statement, so `One o{T(1), 2}` left `o.t` a destroyed image
        // (an RAII counter read 0 while `o` was alive; for an owning
        // member, a freed pointer). Revoke the registration: the field
        // is now the object's one owner and the enclosing class's
        // destructor is what ends its life.
        if (Variable* slot = prvalue_result_slot(*val)) {
            unregister_temp(slot);
        }
        return to_rvalue(std::move(val));
    }
    IrNodePtr built = copy_or_move_into_slot(std::move(val), target, src,
                                             static_cast<int>(shape),
                                             /*reg=*/false,
                                             "aggregate element of ");
    if (!built || built->kind == IrKind::Placeholder) return built;
    if (built->kind == IrKind::Materialize) {
        // `Materialize` stores into the slot and yields the value.
        return built;
    }
    // `ExprBlock{ ExprStmt(Construct); tmp }` — build, then read the
    // slot back as the element's value.
    Variable* tmp = built->var_ref;
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(built));
    auto read = make_node(IrKind::VarRef, src);
    read->var_ref = tmp;
    read->type = target;
    auto eb = make_node(IrKind::ExprBlock, src);
    eb->type = target;
    eb->children.push_back(std::move(stmt));
    eb->children.push_back(to_rvalue(std::move(read)));
    return eb;
}

// #1042 — see lower_internal.h. Convert FIRST, then own: the funnel's
// [class.copy.elision]/1 arm is what revokes the registration the
// converting route stamps on the prvalue it builds, so the tail has to
// run on the way IN, not after.
IrNodePtr Lowerer::own_converted_aggregate_element(IrNodePtr val,
                                                   TypePtr target,
                                                   const Node& src) {
    if (val && val->kind != IrKind::Placeholder && target
        && target->kind == TypeKind::Struct && target->class_def) {
        // One-sided, exactly as at the four tail sites it replaces: it
        // declines a class-typed source (so a same-class element keeps
        // the copy/move path below) and declines when no viable
        // converting constructor exists. `bind_reference=false` — an
        // element is a VALUE, never an address (#1004).
        maybe_convert_arg_via_ctor(val, target, src,
                                   /*bind_reference=*/false);
    }
    return own_aggregate_element(std::move(val), target, src);
}

// ---------------------------------------------------------------------
// CPPLET_DBG_OWNERSHIP=1 — the D3 completeness check (#1050 B1).
//
// Two invariants, one walk, one `ConsumerKind` tally each:
//
//   PARAMETER slots (`Call` / `VirtualCall` / ctor `Construct` /
//   `New` 3-4) — an argument at a by-address class parameter must be
//   an ADDRESS (a Reference-typed child) or a Placeholder; anything
//   else bypassed `pass_arg`. This is the original check, unchanged.
//
//   VALUE slots (aggregate `Construct` children, `Assign` RHS,
//   `VarDecl` init, `Return` operand, `New` 2/5 init, `Materialize`)
//   — a by-address class value stored into one of these must be an
//   object this lowering CONSTRUCTED (an `ArgShape::Prvalue`, or a
//   block/read naming a temp `prvalue_result_slot` recognises), never
//   an `AliasImage` (`to_rvalue` of a live object) and never a bare
//   glvalue. `own_aggregate_element` yields exactly the first shape;
//   the twelve bypass rows of docs/design/consolidation/ownership.md
//   yield the second. Deliberately NOT the parameter invariant: an
//   aggregate `Construct` child is a field VALUE, never an address
//   (#1004).
//
// The value-slot arms are a MEASUREMENT, not a gate: their baseline is
// non-zero by construction (#1045-#1048 are the known bypasses), and
// recording it is the point — #1004, #1006, #1013 and #1042 all landed
// while this census read 0 because it walked call arguments only.
// ---------------------------------------------------------------------
namespace {

enum class ConsumerKind {
    // Parameter slots — the address invariant.
    CallArg, VirtualCallArg, CtorArg, NewCtorArg,
    // Value slots — the "constructed, not imaged" invariant.
    AggregateElement, AssignRhs, VarDeclInit, ReturnValue, NewInit,
    MaterializeInit,
    Count
};

const char* consumer_name(ConsumerKind k) {
    switch (k) {
        case ConsumerKind::CallArg:          return "Call";
        case ConsumerKind::VirtualCallArg:   return "VirtualCall";
        case ConsumerKind::CtorArg:          return "Construct";
        case ConsumerKind::NewCtorArg:       return "New";
        case ConsumerKind::AggregateElement: return "AggregateElement";
        case ConsumerKind::AssignRhs:        return "AssignRhs";
        case ConsumerKind::VarDeclInit:      return "VarDeclInit";
        case ConsumerKind::ReturnValue:      return "ReturnValue";
        case ConsumerKind::NewInit:          return "NewInit";
        case ConsumerKind::MaterializeInit:  return "MaterializeInit";
        default:                             return "?";
    }
}

constexpr std::size_t kConsumerCount =
    static_cast<std::size_t>(ConsumerKind::Count);

struct ByValVerifier {
    std::function<bool(Class*)> by_address;   // the D2 predicate
    // A bool predicate on purpose: `std::function<Variable*(const IrNode&)>`
    // — a function type with a POINTER return inside the template argument
    // — is mis-handled by cpplet itself (#1056), and this file is part of
    // the self-interpretation corpus; the `bool(...)` shape is the one
    // `by_address` already proved lowerable.
    std::function<bool(const IrNode&)> owned_slot;   // prvalue_result_slot != null
    const Function* fn = nullptr;
    std::size_t bad = 0;
    std::size_t checked = 0;
    std::size_t skipped_untyped_params = 0;   // the lower_byval.cpp:542 skip
    std::size_t skipped_untyped_slots = 0;    // value slots with no IR type
    std::size_t per_checked[kConsumerCount] = {};
    std::size_t per_bad[kConsumerCount] = {};

    // Is `t` a class this lowering passes / owns by address?
    Class* by_addr_class(TypePtr t) {
        if (!t || t->kind != TypeKind::Struct || !t->class_def) return nullptr;
        // Ask the predicate, never the memo: a class reached ONLY by
        // unmigrated sites has never been stamped, and those sites are
        // exactly what this walk exists to find (#965 review 1).
        return by_address(t->class_def) ? t->class_def : nullptr;
    }

    void check_arg(const IrNode& call, const IrNode* child,
                   const Variable* param, const char* what,
                   ConsumerKind kind) {
        if (param && !param->type && child) ++skipped_untyped_params;
        if (!param || !param->type || !child) return;
        TypePtr pt = param->type;
        if (!by_addr_class(pt)) return;
        ++checked;
        ++per_checked[static_cast<std::size_t>(kind)];
        if (child->kind == IrKind::Placeholder) return;
        if (child->type && child->type->kind == TypeKind::Reference) return;
        ++bad;
        ++per_bad[static_cast<std::size_t>(kind)];
        std::fprintf(stderr,
                     "[ownership] %s:%u:%u: %s: by-value `%.*s` parameter "
                     "`%.*s` of `%.*s` passed as a value (child kind %d)\n",
                     fn && fn->name.data() ? "fn" : "?",
                     static_cast<unsigned>(call.start_loc.line),
                     static_cast<unsigned>(call.start_loc.column), what,
                     static_cast<int>(pt->class_def->name.size()),
                     pt->class_def->name.data(),
                     static_cast<int>(param->name.size()), param->name.data(),
                     static_cast<int>(call.callee ? call.callee->name.size()
                                                  : 0),
                     call.callee ? call.callee->name.data() : "",
                     static_cast<int>(child->kind));
    }

    // A VALUE slot: the stored object must be one this lowering built.
    void check_slot(const IrNode& parent, const IrNode* child, TypePtr target,
                    ConsumerKind kind, std::string_view what) {
        if (!child) return;
        // The value-slot mirror of the `!param->type` skip: a slot with no
        // IR type cannot be classified — counted and published, not hidden
        // (review nit a on B1).
        if (!target) { ++skipped_untyped_slots; return; }
        Class* cls = by_addr_class(target);
        if (!cls) return;
        ++per_checked[static_cast<std::size_t>(kind)];
        if (child->kind == IrKind::Placeholder) return;
        // The funnel's own output: `ExprBlock{ ExprStmt(Construct); read }`
        // and the bare `Construct` / `Materialize` both name a temp
        // `prvalue_result_slot` recognises as this lowering's object.
        if (owned_slot && owned_slot(*child)) return;
        const ArgShape shape = classify_arg(*child);
        if (shape == ArgShape::Prvalue) return;
        ++per_bad[static_cast<std::size_t>(kind)];
        std::fprintf(stderr,
                     "[ownership] %.*s @%u:%u: %s: `%.*s` %.*s is %s "
                     "(child kind %d)\n",
                     static_cast<int>(fn ? fn->name.size() : 1),
                     fn ? fn->name.data() : "?",
                     static_cast<unsigned>(parent.start_loc.line),
                     static_cast<unsigned>(parent.start_loc.column),
                     consumer_name(kind),
                     static_cast<int>(cls->name.size()), cls->name.data(),
                     static_cast<int>(what.size()), what.data(),
                     shape == ArgShape::AliasImage
                         ? "not built by the funnel (an image of a live object)"
                         : "not built by the funnel (a glvalue at a value slot)",
                     static_cast<int>(child->kind));
    }

    // `Construct` with no callee: children are FIELD VALUES in the
    // class's flattened layout order (#1004), not constructor args.
    void check_aggregate(const IrNode& n) {
        if (!n.class_ref) return;
        const auto& fields = n.class_ref->fields;
        for (std::size_t i = 0; i < n.children.size() && i < fields.size();
             ++i) {
            check_slot(n, n.children[i].get(), fields[i].type,
                       ConsumerKind::AggregateElement, fields[i].name);
        }
    }

    void walk(const IrNode& n) {
        switch (n.kind) {
            case IrKind::Call:
                if (n.callee) {
                    // Direct: children = args, `this` included as
                    // args[0] for a member.
                    for (std::size_t i = 0; i < n.children.size(); ++i) {
                        if (i < n.callee->params.size()) {
                            check_arg(n, n.children[i].get(),
                                      n.callee->params[i].get(), "Call",
                                      ConsumerKind::CallArg);
                        }
                    }
                }
                break;
            case IrKind::VirtualCall:
                if (n.callee) {
                    for (std::size_t i = 0; i < n.children.size(); ++i) {
                        if (i < n.callee->params.size()) {
                            check_arg(n, n.children[i].get(),
                                      n.callee->params[i].get(),
                                      "VirtualCall",
                                      ConsumerKind::VirtualCallArg);
                        }
                    }
                }
                break;
            case IrKind::Construct:
                if (n.callee && n.class_ref) {
                    for (std::size_t i = 0; i < n.children.size(); ++i) {
                        if (i + 1 < n.callee->params.size()) {
                            check_arg(n, n.children[i].get(),
                                      n.callee->params[i + 1].get(),
                                      "Construct", ConsumerKind::CtorArg);
                        }
                    }
                } else if (!n.callee) {
                    check_aggregate(n);
                }
                break;
            case IrKind::New:
                if (n.callee && (n.int_value == 3 || n.int_value == 4)) {
                    const std::size_t lead = n.int_value == 4 ? 1 : 0;
                    for (std::size_t i = lead; i < n.children.size(); ++i) {
                        const std::size_t pidx = i - lead + 1;
                        if (pidx < n.callee->params.size()) {
                            check_arg(n, n.children[i].get(),
                                      n.callee->params[pidx].get(), "New",
                                      ConsumerKind::NewCtorArg);
                        }
                    }
                } else if ((n.int_value == 2 || n.int_value == 5)
                           && !n.children.empty()) {
                    // Modes 2 (scalar-with-init) and 5 (class-implicit-
                    // copy): `children[0]` is copied into the freshly
                    // allocated cell, so it is a VALUE slot of the
                    // pointee type (#1047).
                    TypePtr pointee = n.type && n.type->kind
                                                    == TypeKind::Pointer
                                          ? n.type->pointee
                                          : nullptr;
                    check_slot(n, n.children[0].get(), pointee,
                               ConsumerKind::NewInit, "new-expression init");
                }
                break;
            case IrKind::Assign:
                if (n.children.size() >= 2 && n.children[0]) {
                    check_slot(n, n.children[1].get(), n.children[0]->type,
                               ConsumerKind::AssignRhs, "assignment RHS");
                }
                break;
            case IrKind::VarDecl:
                if (!n.children.empty() && n.var_ref) {
                    check_slot(n, n.children[0].get(), n.var_ref->type,
                               ConsumerKind::VarDeclInit, n.var_ref->name);
                }
                break;
            case IrKind::Return:
                if (!n.children.empty() && fn) {
                    check_slot(n, n.children[0].get(), fn->return_type,
                               ConsumerKind::ReturnValue, "return object");
                }
                break;
            case IrKind::Materialize:
                if (!n.children.empty()) {
                    check_slot(n, n.children[0].get(),
                               n.var_ref ? n.var_ref->type : n.type,
                               ConsumerKind::MaterializeInit, "temp");
                }
                break;
            default:
                break;
        }
        for (const auto& c : n.children) if (c) walk(*c);
        for (const auto& c : n.cleanup) if (c) walk(*c);
    }
};

}  // namespace

void Lowerer::verify_by_value_args() {
    static const bool on = std::getenv("CPPLET_DBG_OWNERSHIP") != nullptr;
    if (!on || !module_) return;
    ByValVerifier v;
    v.by_address = [this](Class* c) { return class_passed_by_address(c); };
    v.owned_slot = [this](const IrNode& n) { return prvalue_result_slot(n) != nullptr; };
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->body) continue;
        v.fn = fn.get();
        v.walk(*fn->body);
    }
    std::fprintf(stderr, "[ownership] %zu by-address arguments checked, "
                 "%zu passed as values\n", v.checked, v.bad);
    for (std::size_t i = 0; i < kConsumerCount; ++i) {
        if (!v.per_checked[i] && !v.per_bad[i]) continue;
        std::fprintf(stderr, "[ownership] %-16s checked=%zu bad=%zu\n",
                     consumer_name(static_cast<ConsumerKind>(i)),
                     v.per_checked[i], v.per_bad[i]);
    }
    // #1050 C0 disclosure: the parameter arm gives up on a parameter
    // with no IR type at all (the `!param->type` skip above), so an
    // untyped by-value class parameter — the #1018/#1023 shape — has
    // never been counted here. Removing the skip is step B8/D4; until
    // then the number is published.
    std::fprintf(stderr, "[ownership] skipped untyped params = %zu, "
                 "skipped untyped value slots = %zu\n",
                 v.skipped_untyped_params, v.skipped_untyped_slots);
}

// ---------------------------------------------------------------------
// CPPLET_DBG_UNTYPED=1 — the untyped-operand census (#1051 C0).
//
// Walks every lowered body and counts operands that reach a
// type-deciding consumer carrying NO type (`type == nullptr`) or a
// HALF type (a `Pointer`/`Reference` whose pointee is null — what
// `--dump-tree-ir` prints as `(Pointer ?)` / `(Reference ?)`,
// lower_type.cpp:261/:321's 1515-site majority producer).
//
// Split exempt / non-exempt, because the raw count is mostly noise:
// an uninstantiated primary or a dependent-key instance body
// (#854's gate; `min<T>`, `array<T,…>`) legitimately has no types,
// as does anything already under a Placeholder and any discarded
// value. Only the NON-exempt sites are the debt of
// docs/design/consolidation/untyped.md.
// ---------------------------------------------------------------------
namespace {

enum class TypePos {
    CallArg, MemberBase, SubscriptBase, BinaryOperand, AssignOperand,
    ReturnValue, InitValue, UnaryOperand, ConvertOperand, Condition,
    ValueRead, DiscardedValue,
    Count
};

const char* pos_name(TypePos p) {
    switch (p) {
        case TypePos::CallArg:       return "call-arg";
        case TypePos::MemberBase:    return "member-base";
        case TypePos::SubscriptBase: return "subscript-base";
        case TypePos::BinaryOperand: return "binary-operand";
        case TypePos::AssignOperand: return "assign-operand";
        case TypePos::ReturnValue:   return "return";
        case TypePos::InitValue:     return "init";
        case TypePos::UnaryOperand:  return "unary-operand";
        case TypePos::ConvertOperand:return "convert-operand";
        case TypePos::Condition:     return "condition";
        case TypePos::ValueRead:     return "value-read";
        case TypePos::DiscardedValue:return "discarded";
        default:                     return "?";
    }
}

constexpr std::size_t kPosCount = static_cast<std::size_t>(TypePos::Count);

// Why an untyped operand is not (yet) a defect. Mirrors the
// `pos_exempt` list of docs/design/consolidation/untyped.md.
enum class Exempt { No, DependentKey, UnderPlaceholder, Discarded, Count };

const char* exempt_name(Exempt e) {
    switch (e) {
        case Exempt::DependentKey:     return "dependent-key body";
        case Exempt::UnderPlaceholder: return "under a Placeholder";
        case Exempt::Discarded:        return "discarded value";
        default:                       return "-";
    }
}

constexpr std::size_t kExemptCount = static_cast<std::size_t>(Exempt::Count);

enum class Untyped { Ok, Null, Half };

Untyped classify_type(TypePtr t) {
    if (!t) return Untyped::Null;
    if ((t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference)
        && !t->pointee) {
        return Untyped::Half;
    }
    return Untyped::Ok;
}

struct TypedVerifier {
    const Function* fn = nullptr;
    bool fn_dependent = false;      // the #854 dependent-key exemption
    std::size_t null_ct[kPosCount] = {};
    std::size_t half_ct[kPosCount] = {};
    std::size_t bad_ct[kPosCount] = {};
    std::size_t exempt_ct[kExemptCount] = {};
    std::size_t reported = 0;

    static std::string_view spell(const IrNode& n) {
        if (n.var_ref) return n.var_ref->name;
        if (n.callee) return n.callee->name;
        if (n.global_ref) return n.global_ref->name;
        if (n.class_ref) return n.class_ref->name;
        return std::string_view("<expr>");
    }

    void check(const IrNode& child, TypePos pos, Exempt why) {
        // A Placeholder is already loud at lowering (#979 spells the
        // reason and the location); counting it again is double-
        // reporting, not a measurement.
        if (child.kind == IrKind::Placeholder) return;
        const Untyped u = classify_type(child.type);
        if (u == Untyped::Ok) return;
        const std::size_t p = static_cast<std::size_t>(pos);
        if (u == Untyped::Null) ++null_ct[p]; else ++half_ct[p];
        if (why != Exempt::No) {
            ++exempt_ct[static_cast<std::size_t>(why)];
            return;
        }
        ++bad_ct[p];
        // Cap the per-site listing: a whole-program run has thousands
        // and the totals are the measurement.
        if (++reported > 200) return;
        std::string_view what = spell(child);
        std::fprintf(stderr,
                     "[untyped] %.*s @%u:%u: %s: `%.*s` has %s "
                     "(node kind %d)\n",
                     static_cast<int>(fn ? fn->name.size() : 1),
                     fn ? fn->name.data() : "?",
                     static_cast<unsigned>(child.start_loc.line),
                     static_cast<unsigned>(child.start_loc.column),
                     pos_name(pos),
                     static_cast<int>(what.size()), what.data(),
                     u == Untyped::Null ? "no type" : "a half type",
                     static_cast<int>(child.kind));
    }

    void at(const IrNode& n, std::size_t idx, TypePos pos, Exempt why) {
        if (idx < n.children.size() && n.children[idx]) {
            check(*n.children[idx], pos, why);
        }
    }

    void walk(const IrNode& n, Exempt why) {
        // A node under a Placeholder is a subtree the lowerer already
        // gave up on.
        Exempt child_why = why;
        if (why == Exempt::No && n.kind == IrKind::Placeholder) {
            child_why = Exempt::UnderPlaceholder;
        }
        switch (n.kind) {
            case IrKind::Call:
            case IrKind::VirtualCall:
            case IrKind::Construct:
            case IrKind::New:
                for (std::size_t i = 0; i < n.children.size(); ++i) {
                    at(n, i, TypePos::CallArg, why);
                }
                break;
            case IrKind::FieldAccess:
            case IrKind::MemberPtrAccess:
                at(n, 0, TypePos::MemberBase, why);
                break;
            case IrKind::Subscript:
                at(n, 0, TypePos::SubscriptBase, why);
                break;
            case IrKind::BinaryOp:
                at(n, 0, TypePos::BinaryOperand, why);
                at(n, 1, TypePos::BinaryOperand, why);
                break;
            case IrKind::UnaryOp:
                at(n, 0, TypePos::UnaryOperand, why);
                break;
            case IrKind::Assign:
                at(n, 0, TypePos::AssignOperand, why);
                at(n, 1, TypePos::AssignOperand, why);
                break;
            case IrKind::Return:
                at(n, 0, TypePos::ReturnValue, why);
                break;
            case IrKind::VarDecl:
            case IrKind::Materialize:
                at(n, 0, TypePos::InitValue, why);
                break;
            case IrKind::Convert:
                // `(void)e` — [expr]/11 again, one node lower.
                if (n.type && n.type->kind == TypeKind::Void) {
                    at(n, 0, TypePos::DiscardedValue, Exempt::Discarded);
                } else {
                    at(n, 0, TypePos::ConvertOperand, why);
                }
                break;
            case IrKind::ExprStmt:
                // [expr]/11 — the VALUE of an expression statement is
                // discarded, so this node's own type decides nothing.
                // The exemption stops here: every operand INSIDE the
                // statement is still consumed by something, and is
                // checked at its own position by the recursion below.
                // (`Discarded` also WINS over an inherited reason, so a
                // statement inside a dependent-key body lands in the
                // `discarded` bucket. Only the split between two exempt
                // reasons moves; the exempt/non-exempt totals do not.)
                at(n, 0, TypePos::DiscardedValue, Exempt::Discarded);
                break;
            case IrKind::LValueToRValue:
                at(n, 0, TypePos::ValueRead, why);
                break;
            case IrKind::If:
            case IrKind::While:
            case IrKind::Ternary:
                at(n, 0, TypePos::Condition, why);
                break;
            default:
                break;
        }
        for (const auto& c : n.children) if (c) walk(*c, child_why);
        for (const auto& c : n.cleanup) if (c) walk(*c, child_why);
    }
};

}  // namespace

void Lowerer::verify_typed_operands() {
    static const bool on = std::getenv("CPPLET_DBG_UNTYPED") != nullptr;
    if (!on || !module_) return;
    TypedVerifier v;
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->body) continue;
        v.fn = fn.get();
        // #854's gate one phase later: a body that still names a
        // template parameter is an uninstantiated primary or a
        // dependent-key instance. It is lowered speculatively and is
        // never what runs, so its untyped operands are noise — 93 % of
        // the raw count, per docs/design/consolidation/untyped.md.
        v.fn_dependent = fn->ast_back
                         && tree_has_dependent_name_ref(*fn->ast_back);
        v.walk(*fn->body, v.fn_dependent ? Exempt::DependentKey : Exempt::No);
    }
    std::size_t null_total = 0, half_total = 0, bad_total = 0, ex_total = 0;
    for (std::size_t i = 0; i < kPosCount; ++i) {
        null_total += v.null_ct[i];
        half_total += v.half_ct[i];
        bad_total += v.bad_ct[i];
    }
    for (std::size_t i = 0; i < kExemptCount; ++i) ex_total += v.exempt_ct[i];
    for (std::size_t i = 0; i < kPosCount; ++i) {
        if (!v.null_ct[i] && !v.half_ct[i]) continue;
        std::fprintf(stderr,
                     "[untyped] %-16s null=%zu half=%zu non-exempt=%zu\n",
                     pos_name(static_cast<TypePos>(i)), v.null_ct[i],
                     v.half_ct[i], v.bad_ct[i]);
    }
    for (std::size_t i = 1; i < kExemptCount; ++i) {
        if (!v.exempt_ct[i]) continue;
        std::fprintf(stderr, "[untyped] exempt (%s) = %zu\n",
                     exempt_name(static_cast<Exempt>(i)), v.exempt_ct[i]);
    }
    std::fprintf(stderr,
                 "[untyped] %zu untyped operands (%zu null, %zu half), "
                 "%zu exempt, %zu NON-EXEMPT\n",
                 null_total + half_total, null_total, half_total, ex_total,
                 bad_total);
}

}  // namespace detail
}  // namespace ir
