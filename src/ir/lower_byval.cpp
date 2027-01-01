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
#include "ir/object_init.h"
#include "ir/result_lend.h"
#include "ir/callable_select.h"
#include "semantics/ast_helpers.h"
#include "semantics/constraint_values.h"
#include "semantics/deferred_members.h"
#include "semantics/resolve_auto.h"
#include "semantics/value_category.h"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <unordered_map>
#include <unordered_set>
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


void Lowerer::peel_forwarded_addrof(IrNodePtr& arg, TypePtr* peeled_ref_t) {
    // Answer "no peel" explicitly: `TypePtr` is a raw pointer, so a
    // caller's uninitialised local would otherwise read as a type.
    if (peeled_ref_t) *peeled_ref_t = nullptr;
    if (arg && arg->type
        && arg->type->kind == TypeKind::Reference
        && arg->kind == IrKind::UnaryOp
        && arg->un_op == UnOp::AddrOf
        && !arg->children.empty()
        && arg->children[0]) {
        // #1050 B3 r2 — the reference type coming off IS the value
        // CATEGORY of the expression (`&&` = xvalue, `&` = lvalue);
        // the node underneath carries the referred-to VARIABLE's type
        // instead, so a caller that classifies after the peel must be
        // handed this, not `arg->type`. See `copy_or_move_into_slot`.
        if (peeled_ref_t) *peeled_ref_t = arg->type;
        hoist_child(arg, 0);
    }
}

// #1050 B8 step 1 — the uncommitted half. No name and no
// `temp_counter_` draw yet: `commit_temp` does both, so a builder that
// declines leaves no gap in the numbering (see the declaration).
std::unique_ptr<Variable> Lowerer::make_temp_slot(TypePtr t, const Node& src,
                                                  TempSpec spec) {
    auto var = std::make_unique<Variable>();
    var->type = t;
    var->start_loc = src.start_loc;
    var->ast_back = &src;
    var->is_temp = spec.is_temp;
    return var;
}

// #1050 B8 step 1 — the committing half: name, file, apply the policy.
Variable* Lowerer::commit_temp(std::unique_ptr<Variable> var,
                               SlotPolicy policy, TempSpec spec) {
    if (!var) return nullptr;
    if (spec.prefix.empty()) {
        spec.prefix = current_fn_ ? std::string_view("__tmp_")
                                  : std::string_view("__ginit_");
    }
    if (spec.numbered) {
        std::string nm(spec.prefix);
        nm.append(std::to_string(temp_counter_++));
        var->name = st_.intern(nm);
    } else {
        var->name = st_.intern(spec.prefix);
    }
    Variable* v = var.get();
    if (current_fn_ && policy != SlotPolicy::ModuleStatic) {
        current_fn_->locals.push_back(std::move(var));
        if (policy == SlotPolicy::FullExpr) register_with_frame(v);
    } else {
        // A namespace-scope initialiser: the slot lives with the
        // module. A full-expression temporary of a global's initializer
        // joins that initializer's frame, which destroys it
        // (`GlobalVar::init_cleanup`); any other `__ginit_` slot is
        // still never destroyed (D5 table, §4).
        module_->init_temps.push_back(std::move(var));
        if (ginit_full_expr_ && policy == SlotPolicy::FullExpr) register_with_frame(v);
    }
    return v;
}

// #1050 B8 step 2 — see the declaration in lower_internal.h.
//
// Parked as a named constant, per C5's lesson: flipping it to `false`
// turns every refusal below back into today's silent image in one
// place, which is what a "this trapped a VALID program" report needs.
// It ships ARMED because the triage measured these positions at ZERO
// by-address class operands over the whole gate corpus — a hit here is
// a NEW bypass, which is precisely what B8 is for.
//
// **What arming refuses, now that #1150 is CLOSED.** cpplet used not to
// apply a class's user-defined CONVERSION OPERATOR at a built-in operand
// position — a subscript index, an `if`-init condition, a `delete` /
// `new T[n]` / placement-`new` operand — so the class value was read
// BITWISE and the garbage used as the integer / bool / pointer. Arming
// turned that silent wrong answer into a named refusal but did not make
// the program work. `contextual_convert` (below) is the fix: it runs
// the conversion function first, and the five positions call it
// immediately before `decay`. So what reaches this refusal today is a
// by-address class with NO usable conversion function at a position
// that demands one — which is exactly what makes the program
// ill-formed, so the refusal is now PROVABLY right rather than merely
// loud. That is also what let the three `new`/`delete` positions, once
// parked in lower_call.cpp because their bitwise read happened to hold
// the right bits, be armed as well.
static constexpr bool kArmDecayRefusesByAddressClass = true;

// #1150 — see the declaration in lower_internal.h for the contract.
IrNodePtr Lowerer::contextual_convert(IrNodePtr expr, BuiltinOperand target,
                                      std::string_view what, const Node& src) {
    if (!expr || !expr->type) return expr;
    TypePtr self = expr->type;
    if (self->kind == TypeKind::Reference && self->pointee) {
        self = self->pointee;
    }
    if (self->kind != TypeKind::Struct || !self->class_def) return expr;
    Class* cls = self->class_def;

    if (target == BuiltinOperand::Bool) {
        if (IrNodePtr converted = closure_to_fn_ptr_arg(
                expr, module_->types.bool_t(), src)) return converted;
        // #2160 r3 — [conv.general]/4: contextual conversion to bool IS
        // the direct-initialisation `bool t(e);`, so WHICH conversion
        // function runs is the one pick every other scalar destination
        // asks (`callable_select::pick_scalar_conversion`, #1052):
        // the class's and its bases' functions, an `explicit` one only
        // when it yields `bool` itself, a const source's non-const
        // functions out, the implicit object compared first (a
        // non-const `operator int()` beats `operator bool() const` on a
        // non-const object), then the second standard conversion
        // (`operator long` beats `operator int*`, whose pointer->bool
        // is ranked last, [over.ics.rank]/4.1). The tier walk below,
        // which called that pair "ambiguous", now serves only the
        // integral / pointer positions ([conv.general]/5's
        // unique-destination rule).
        // H5 r1 — asked with the full question (the source's value
        // category for a ref-qualified function, a conversion
        // template deduced for `bool`), the one every scalar
        // destination asks. #2534 — with the declared destination
        // `bool`: `operator E()` of an `enum E : bool` lowers onto the
        // same IR `Bool` but is a promotion, not the identity, so
        // `operator bool()` beats it ([over.match.best]/2.2) instead
        // of tying "unproven" and taking the first declared.
        const bool bsrc_const = ast_receiver_is_const(src);
        callable_select::ScalarConversionPick p =
            pick_class_scalar_conversion(
                cls, module_->types.bool_t(), /*allow_explicit=*/true,
                bsrc_const, conversion_source_category(expr.get(), src),
                bool_type_decl(), src);
        if (p.unproven) p.fn = p.first;
        if (p.ambiguous && !p.fn) {
            std::string msg = "ambiguous conversion of class `";
            msg.append(cls->name.data(), cls->name.size());
            msg += "` at ";
            msg.append(what.data(), what.size());
            msg += ": more than one conversion function applies "
                   "([over.match.conv]) — #1150";
            return placeholder(src, std::move(msg));
        }
        if (p.fn) {
            const TypePtr rt = p.fn->return_type;
            if (p.fn->owning_class == cls && rt
                && rt->kind != TypeKind::Bool
                && rt->kind != TypeKind::Reference) {
                // Own tier, a non-bool destination: the established
                // emitter, told the picked function's own return type
                // (#2124 r3), which it finds again through the same
                // pick. A reference-returning `operator const int&()`
                // is no scalar destination to it: the direct call
                // below, which reads its referent (#2529).
                expr = peel_lvalue_to_rvalue(std::move(expr));
                return apply_user_conversion(std::move(expr), rt, src,
                                             ConvInit::Direct, nullptr,
                                             p.fn->ret_type_ast);
            }
            // `operator bool` (the shape `contextual_to_bool` builds and
            // every `if (opt)` in std/ depends on) or a BASE's function:
            // the call on the DERIVED object, `this` stamped with it.
            expr = peel_lvalue_to_rvalue(std::move(expr));
            expr = materialize_if_class_prvalue(std::move(expr), src);
            auto this_addr = make_node(IrKind::UnaryOp, src);
            this_addr->un_op = UnOp::AddrOf;
            this_addr->type =
                module_->types.pointer_to(module_->types.struct_of(cls));
            this_addr->children.push_back(std::move(expr));
            // #2529 — a reference-returning `operator const bool&()`
            // yields an LVALUE of its referent ([over.match.conv]/1),
            // and what is converted to `bool` is that object's value
            // ([conv.lval]). Returned as the call, the `!` / `&&` /
            // `||` / condition callers applied the built-in operation
            // to the bound ADDRESS: `!s` read `false` whatever the
            // referent held, so the pick of the identity conversion
            // over `operator int()` ran and was then ignored.
            auto call = make_conversion_call(p.fn, cls, std::move(this_addr), src);
            const TypePtr referent = rt && rt->kind == TypeKind::Reference ? rt->pointee : nullptr;
            if (referent && (referent->kind == TypeKind::Array || referent->kind == TypeKind::Function))
                return to_rvalue(std::move(call));   // #2536
            return referent_value(to_rvalue(std::move(call)));
        }
        // No ordinary conversion function: the pre-r3 by-name step (a
        // filed specialisation the pick skips), then — #2159 — a
        // conversion-function TEMPLATE (`template<class U> operator
        // U()`), which owns no `Function` until something instantiates
        // it: [temp.deduct.conv] deduces U = bool, the specialisation
        // `apply_user_conversion` instantiates for a `bool` destination
        // (it also owns the loud const-source refusal).
        expr = contextual_to_bool(std::move(expr), src);
        if (!expr || !expr->type) return expr;
        TypePtr after = expr->type;
        if (after->kind == TypeKind::Reference && after->pointee) {
            after = after->pointee;
        }
        if (after->kind != TypeKind::Struct) return expr;   // it fired
        expr = apply_user_conversion(std::move(expr),
                                     module_->types.bool_t(), src,
                                     ConvInit::Direct);
        // Still the class: no conversion function reached `bool`. The
        // built-in `!` / condition / `&&` over a class VALUE is no
        // operation the interpreter has — evaluated, it read the
        // object's bytes and answered silently (`struct S {}; if (s)`
        // took the false branch, `!s` was 1, and a C++23
        // explicit-object `operator!` cpplet does not fold yet ran as
        // that). Loud instead.
        if (expr && expr->type && expr->kind != IrKind::Placeholder) {
            TypePtr res = expr->type;
            if (res->kind == TypeKind::Reference && res->pointee)
                res = res->pointee;
            if (res->kind == TypeKind::Struct) {
                std::string msg = "no conversion of class `";
                msg.append(cls->name.data(), cls->name.size());
                msg += "` to `bool` at ";
                msg.append(what.data(), what.size());
                msg += " ([conv]/4, [over.match.conv])";
                return placeholder(src, std::move(msg));
            }
        }
        return expr;
    }

    // Can a conversion function returning `rt` serve THIS position?
    auto usable = [&](const TypePtr& rt) {
        if (!rt) return false;
        switch (target) {
        case BuiltinOperand::Integral:
            // Integral (`bool` is) or unscoped enumeration; an enumeration
            // has the kind of its underlying type.
            return (rt->kind == TypeKind::Int || rt->kind == TypeKind::Bool)
                && (!rt->enum_of || callable_select::is_unscoped_enumeration(rt));
        case BuiltinOperand::Bool:
            // Any scalar reaches `bool` by a standard conversion, so
            // every scalar conversion function is a candidate for the
            // direct-initialisation of a `bool`.
            return is_scalar_kind(rt);
        case BuiltinOperand::Pointer:
            return rt->kind == TypeKind::Pointer;
        }
        return false;
    };
    // Destination IDENTITY: `operator int` and `operator unsigned` (and,
    // since #2300 T3, `operator long` and `operator long long`) are two
    // destinations, and the pick below must not silently take whichever
    // came first. Two destinations is the ambiguity the standard
    // rejects, and it has to be SEEN to be said.
    auto same_destination = [](const TypePtr& a, const TypePtr& b) {
        if (a == b) return true;               // types are interned
        if (!a || !b || a->kind != b->kind) return false;
        // #2300 T3 — by KIND: `operator long` and `operator long long`
        // are two destinations on every target.
        if (a->kind == TypeKind::Int) return same_int_kind_identity(a, b);
        return false;
    };
    // [over.match.conv] admits an EXPLICIT conversion function only for
    // a direct-initialisation, and of these five positions only the
    // contextual conversion to bool is one ([conv]/4) — and there only
    // a function whose return type is cv `bool` qualifies, because what
    // is direct-initialised is a `bool`. `explicit operator int()`
    // alone therefore does NOT make `if (I i = mk())` well-formed
    // (clang rejects it); round 2's p17. Such a class finds no
    // candidate here and stays the `decay` refusal.
    auto admissible = [&](const Function* m) {
        if (!m->is_explicit) return true;
        return target == BuiltinOperand::Bool && m->return_type
               && m->return_type->kind == TypeKind::Bool;
    };
    // #2159 — the implicit object parameter of a conversion function
    // is `cv S&` with the member's own cv ([over.match.funcs]/4-5), so
    // a NON-const `operator long()` is no candidate for a const source
    // — the same `viable_on_object` filter `apply_user_conversion`
    // applies at every copy-init site. Read once, conservatively
    // (unknown → non-const, never a rejection by mistake).
    const bool src_const = ast_receiver_is_const(src);
    Function* cv_blocked = nullptr;

    // [over.match.conv] considers the conversion functions of the class
    // AND of its base classes; [class.member.lookup] drops a base's
    // function that a nearer class hides by declaring the same name.
    // Round 2 of #1150: the round-1 search was own-tier only, so at the
    // three positions whose #1050 B8 park it lifted, an INHERITED
    // `operator int*()` found nothing and `decay` refused a program the
    // prefix ran correctly (`struct D : B {}; delete d;`, review p1).
    // The `Bool` arm above never had the bug because `find_method`
    // walks bases — so this is the same walk, once, for all three
    // destinations.
    //
    // Nearest-tier-first breadth walk. `seen_dests` carries the
    // conversion DESTINATIONS already taken from a NEARER tier, which
    // is the hiding rule: `operator int` on the derived class hides
    // `operator int` on the base.
    //
    // Round 3 of #1150 — the key is the DESTINATION TYPE, never the
    // function's NAME. cpplet spells every integral conversion operator
    // `operator int` (`--dump-tree-ir` prints `B::operator int (Returns
    // (Int long))` for an `operator long`), so a name key falsely
    // hid a base's `operator long` behind a derived `operator int` and
    // the promised "two DISTINCT destinations = ambiguous" Placeholder
    // silently became a wrong index (review r9: `a[d]` returned 12,
    // clang 11). `same_destination` is the same predicate the ambiguity
    // test below uses, so the two can never disagree again.
    std::vector<Class*> tier{cls};
    std::vector<Class*> visited{cls};
    std::vector<TypePtr> seen_dests;
    TypePtr only = nullptr;
    Function* only_fn = nullptr;
    Class* only_owner = nullptr;
    while (!tier.empty()) {
        std::vector<TypePtr> tier_dests;
        for (Class* c : tier) {
            if (!c) continue;
            for (Function* m : c->methods) {
                if (!m || m->owning_class != c) continue;
                if (!is_conversion_op(m)) continue;
                bool hidden = false;
                for (const TypePtr& d : seen_dests) {
                    if (same_destination(d, m->return_type)) {
                        hidden = true;
                        break;
                    }
                }
                if (hidden) continue;
                // Recorded whether or not it is USABLE here: hiding is
                // name lookup and does not depend on the position.
                tier_dests.push_back(m->return_type);
                // #3017 — `operator const int&()` yields an lvalue of
                // `int`, whose value the position reads: its destination
                // is the referent (the funnel's `builtin_operand_target`).
                const TypePtr dest = builtin_operand_target(m->return_type);
                if (!usable(dest)) continue;
                if (!admissible(m)) continue;
                if (!viable_on_object(m, src_const)) {
                    if (!cv_blocked) cv_blocked = m;
                    continue;
                }
                if (!only) {
                    only = dest;
                    only_fn = m;
                    only_owner = c;
                    continue;
                }
                if (same_destination(only, dest)) continue;
                std::string msg = "ambiguous conversion of class `";
                msg.append(cls->name.data(), cls->name.size());
                msg += "` at ";
                msg.append(what.data(), what.size());
                msg += ": more than one conversion function applies "
                       "([over.match.conv]) — #1150";
                return placeholder(src, std::move(msg));
            }
        }
        for (const TypePtr& d : tier_dests) seen_dests.push_back(d);
        std::vector<Class*> next;
        for (Class* c : tier) {
            if (!c) continue;
            for (Class* b : c->bases) {
                if (!b) continue;
                bool been = false;
                for (Class* v : visited) if (v == b) { been = true; break; }
                if (been) continue;              // a virtual base once
                visited.push_back(b);
                next.push_back(b);
            }
        }
        tier = std::move(next);
    }
    if (!only_fn) {
        // A const source whose only fitting conversion function is not
        // const-qualified: ill-formed ([over.match.funcs]/5); calling
        // it anyway, or reading the object bitwise, would be a silent
        // wrong value. Loud, once per site.
        if (cv_blocked) report_cv_blocked_conversion(src, cls, cv_blocked);
        return expr;
    }

    // The conversion applies to the EXPRESSION, not to a loaded copy of
    // it: the operator takes `this`, so peel the `LValueToRValue` a
    // caller may already have wrapped on (#900's lesson, verbatim from
    // `contextual_to_bool`).
    expr = peel_lvalue_to_rvalue(std::move(expr));
    const bool by_ref = only_fn->return_type
        && only_fn->return_type->kind == TypeKind::Reference;
    if (only_owner == cls && !by_ref) {
        // Own tier: the established emitter. The candidate set was
        // filtered above, so `Direct` keeps `apply_user_conversion`
        // from filtering the same set a second time
        // (`contextual_to_integral` passes `Direct` for the same
        // reason).
        // #2124 r3 — the destination IS the picked function's own
        // return type, so its written return type is the declared
        // destination (a specialisation of a conversion template is
        // then found again under its own T, never re-deduced from the
        // IR type).
        return apply_user_conversion(std::move(expr), only, src,
                                     ConvInit::Direct, nullptr,
                                     only_fn->ret_type_ast);
    }
    // The function lives on a BASE. LEDGER (H5 r1): this second
    // emission path predates `apply_user_conversion`'s one pick, which
    // now sees the bases too (`pick_class_scalar_conversion`); it stays
    // for a reference-returning base function, which that emitter's
    // scalar arm does not take, and shares the call builder
    // (`make_conversion_call`, virtual dispatch included).
    // Built in exactly the shape `contextual_to_bool` builds for an
    // INHERITED `operator bool()`: the receiver stays the DERIVED
    // object and `this` is stamped with the derived class. That is the
    // whole `this` adjustment cpplet needs, because the interpreter
    // reaches a base subobject by class identity rather than by byte
    // offset — a plain inherited member call on a NON-ZERO-offset base
    // (`struct D : A, B {}; d.get()`) has always worked the same way,
    // and round 2's non-zero-offset test pins it for this path.
    expr = materialize_if_class_prvalue(std::move(expr), src);
    auto this_addr = make_node(IrKind::UnaryOp, src);
    this_addr->un_op = UnOp::AddrOf;
    this_addr->type = module_->types.pointer_to(module_->types.struct_of(cls));
    this_addr->children.push_back(std::move(expr));
    // #3017 — a reference-returning function (own tier or a base's)
    // yields the bound address; the position reads the referent's VALUE
    // ([conv.lval]), as the `Bool` arm above does (#2529).
    if (by_ref) {
        return referent_value(to_rvalue(make_conversion_call(
            only_fn, cls, std::move(this_addr), src)));
    }
    return make_conversion_call(only_fn, cls, std::move(this_addr), src);
}

IrNodePtr Lowerer::decay(IrNodePtr expr, std::string_view what,
                         const Node& src) {
    if (kArmDecayRefusesByAddressClass && expr && expr->type
        && expr->type->kind == TypeKind::Struct) {
        // The operand must BE the class value, not a pointer or a
        // reference to one: `class_of_operand` answers `Yes` for both,
        // and a `T*` at a subscript base is the normal case.
        const detail::ClassOf co = detail::class_of_operand(*expr);
        if (co.answer == detail::ClassAnswer::Yes
            && class_passed_by_address(co.cls)) {
            std::string msg = "by-address class `";
            msg.append(co.cls->name.data(), co.cls->name.size());
            msg += "` read as a value at a non-owning position (";
            msg.append(what.data(), what.size());
            msg += "): that is a bitwise image of a live object, not an "
                   "owned copy (#1050 B8)";
            return placeholder(src, msg);
        }
    }
    return to_rvalue(std::move(expr));
}

Variable* Lowerer::mint_temp(TypePtr t, const Node& src, SlotPolicy policy,
                             TempSpec spec) {
    return commit_temp(make_temp_slot(t, src, spec), policy, spec);
}

void Lowerer::register_with_frame(Variable* v) {
    if (v && !block_locals_.empty()) block_locals_.back().push_back(v);
}

// #1050 B7 — see lower_internal.h.
std::vector<Variable*> Lowerer::FullExprFrame::close(bool extend) {
    std::vector<Variable*> temps;
    if (!open_ || lw_.block_locals_.empty()) return temps;
    open_ = false;
    std::vector<Variable*> frame = std::move(lw_.block_locals_.back());
    lw_.block_locals_.pop_back();
    for (Variable* v : frame) {
        if (!v) continue;
        if (v->is_temp && !v->lives_with_declaration
            && (!extend || v->discarded_operand_temp)
            && kind_ == FrameKind::FullExpr) {
            temps.push_back(v);
        } else {
            lw_.register_with_frame(v);
        }
    }
    return temps;
}

IrNodePtr Lowerer::FullExprFrame::close_around(IrNodePtr stmt,
                                               const Node& src,
                                               bool extend) {
    std::vector<Variable*> temps = close(extend);
    if (temps.empty() || !stmt) return stmt;
    // Only a temporary with something to DESTROY earns the wrapper: an
    // `int` backing array (#1002 registers every `__il_arr`) has no
    // destructor, and a `Block{ stmt }` with an empty cleanup would be
    // IR noise in every `f({1, 2, 3})`.
    std::vector<Variable*> rev(temps.rbegin(), temps.rend());
    IrNode* roots[1] = {stmt.get()};            // #1184
    std::vector<IrNodePtr> dtors = lw_.emit_frame_temp_dtors(
        rev, roots, roots + (stmt ? 1 : 0), src);
    if (dtors.empty()) return stmt;
    auto wrap = lw_.make_node(IrKind::Block, src);
    wrap->children.push_back(std::move(stmt));
    for (auto& d : dtors) wrap->cleanup.push_back(std::move(d));
    return wrap;
}

void Lowerer::FullExprFrame::close_scope(IrNode& block, const Node& src) {
    if (!open_ || lw_.block_locals_.empty()) return;
    open_ = false;
    std::vector<Variable*> frame = std::move(lw_.block_locals_.back());
    lw_.block_locals_.pop_back();
    std::vector<IrNode*> roots;                 // #1184
    roots.reserve(block.children.size());
    for (const auto& c : block.children) roots.push_back(c.get());
    std::vector<Variable*> rev(frame.rbegin(), frame.rend());
    for (auto& dtor : lw_.emit_frame_temp_dtors(
             rev, roots.data(), roots.data() + roots.size(), src)) {
        block.cleanup.push_back(std::move(dtor));
    }
}

void Lowerer::FullExprFrame::give_back(const std::vector<Variable*>& temps) {
    for (Variable* v : temps) lw_.register_with_frame(v);
}

void Lowerer::SpanFrame::close() {
    if (!frame_.open()) return;
    std::vector<Variable*> temps = frame_.close();
    if (temps.empty() || block_.children.size() <= before_) return;
    std::vector<IrNode*> roots;                     // #1184
    for (std::size_t i = before_; i < block_.children.size(); ++i) {
        roots.push_back(block_.children[i].get());
    }
    std::vector<Variable*> rev(temps.rbegin(), temps.rend());
    std::vector<IrNodePtr> dtors = lw_.emit_frame_temp_dtors(
        rev, roots.data(), roots.data() + roots.size(), src_);
    if (dtors.empty()) return;
    auto wrap = lw_.make_node(IrKind::Block, src_);
    for (std::size_t i = before_; i < block_.children.size(); ++i) {
        wrap->children.push_back(std::move(block_.children[i]));
    }
    block_.children.resize(before_);
    // The unwind ladder (#764) reads the slot stamp off the prologue's
    // direct children: carry the span's last stamp onto the wrapper.
    if (!wrap->children.empty() && wrap->children.back()) {
        wrap->ctor_inits_slot = wrap->children.back()->ctor_inits_slot;
    }
    for (auto& d : dtors) wrap->cleanup.push_back(std::move(d));
    block_.children.push_back(std::move(wrap));
}

void Lowerer::FullExprFrame::drop() {
    if (!open_) return;
    open_ = false;
    if (!lw_.block_locals_.empty()) lw_.block_locals_.pop_back();
}

std::vector<Variable*> Lowerer::FullExprFrame::take() {
    std::vector<Variable*> frame;
    if (!open_) return frame;
    open_ = false;
    if (lw_.block_locals_.empty()) return frame;
    frame = std::move(lw_.block_locals_.back());
    lw_.block_locals_.pop_back();
    return frame;
}

void Lowerer::FullExprFrame::abandon() {
    open_ = false;
    if (lw_.block_locals_.empty()) return;
    std::vector<Variable*> frame = std::move(lw_.block_locals_.back());
    lw_.block_locals_.pop_back();
    if (kind_ == FrameKind::Speculative && !committed_) return;
    for (Variable* v : frame) lw_.register_with_frame(v);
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

IrNodePtr Lowerer::convert_argument_via_user_function(
    IrNodePtr arg, TypePtr param_t, const Node& src,
    const Function* callee, std::size_t param_index,
    Function** selected_conversion, const Node* declared_type) {
    if (selected_conversion) *selected_conversion = nullptr;
    if (!arg) return arg;
    // #2160 / #2139 — the other direction: a CLASS operand at a SCALAR
    // parameter (`long`, or a reference to one, `const int&`) is that
    // scalar only through the class's conversion function
    // ([over.ics.user], [dcl.init.ref]/5.2: a `const int&` binds to the
    // TEMPORARY the conversion produces). Some routes converted before
    // calling here (`lower_call_args` at a by-value parameter), others
    // never did — a constructor's parameter on every construction
    // route, a `const scalar&` parameter, a user `operator=(const
    // int&)` — and bound or loaded the raw class object as the scalar.
    // The conversion runs HERE, in the one argument funnel, through
    // the one copy-initialisation emitter `apply_user_conversion` (its
    // candidate set: [over.match.conv]/1's explicit filter, the const
    // source's viability, a conversion template deduced against the
    // destination; a provably ill-formed source is reported there).
    // A caller that already converted hands a scalar, so this is a
    // no-op for it.
    if (arg->kind != IrKind::Placeholder && arg->type && param_t) {
        TypePtr dst = param_t;
        if (dst->kind == TypeKind::Reference && dst->pointee) {
            dst = dst->pointee;
        }
        TypePtr at = arg->type;
        if (at->kind == TypeKind::Reference && at->pointee) at = at->pointee;
        // #2286: a parameter of an unrelated class needs the same
        // conversion-function step before a reference can bind to it.
        // Constructor routes have already had their chance; related
        // classes retain the standard base-subobject conversion.
        const bool unrelated_class = at->kind == TypeKind::Struct
            && at->class_def && dst && dst->kind == TypeKind::Struct
            && dst->class_def && at->class_def != dst->class_def
            && !callable_select::class_is_base_of(dst->class_def, at->class_def)
            && !callable_select::class_is_base_of(at->class_def, dst->class_def);
        SemanticBindingVeto conversion_binding;
        conversion_binding.st = &st_;
        const Node* parameter_ast = nullptr;
        if (unrelated_class && param_t->kind == TypeKind::Reference
            && callee && param_index < callee->params.size()
            && callee->params[param_index]) {
            parameter_ast = conversion_binding.parameter_type(
                *callee, *callee->params[param_index]);
        } else if (unrelated_class && param_t->kind == TypeKind::Reference && !callee) {
            // A call through a pointer: the caller read the type off it.
            parameter_ast = declared_type;
        }
        if (parameter_ast) {
            if (const Node* alias = canonical::peel_alias_target(*parameter_ast)) {
                parameter_ast = alias;
            }
        }
        // IR reference types erase cv. Only extend class conversion when
        // the declared parameter is available to prove the resulting bind.
        const bool class_conversion = unrelated_class
            && (param_t->kind != TypeKind::Reference || parameter_ast);
        Function* converted_by = nullptr;
        if (at->kind == TypeKind::Struct && at->class_def && param_t->kind == TypeKind::Reference
            && (is_scalar_kind(dst) || class_conversion)) {
            const Variable* const p = callee && param_index < callee->params.size()
                ? callee->params[param_index].get() : nullptr;
            if (Function* fn = conversion_to_reference(
                    at->class_def, param_t,
                    p ? conversion_binding.parameter_type(*callee, *p) : declared_type, src, ConvInit::Copy,
                    arg.get())) {
                if (selected_conversion) *selected_conversion = fn;
                return call_conversion_to_reference(std::move(arg), fn, at->class_def, src);
            }
        }
        if (class_conversion && param_t->kind == TypeKind::Reference) {
            arg = apply_user_conversion(std::move(arg), param_t, src,
                                        ConvInit::Copy, nullptr, nullptr, &converted_by,
                                        InitCategory::AsWritten, /*bound_to=*/{param_t, parameter_ast});
            if (!arg || !arg->type) return arg;
            at = arg->type;
            if (at->kind == TypeKind::Reference) at = at->pointee;
        }
        if (at && at->kind == TypeKind::Struct && at->class_def
            && (is_scalar_kind(dst)
                || (class_conversion && at->class_def != dst->class_def))) {
            // wave-d10 — a POINTER parameter's declared pointee cv picks
            // between `operator const int*&()` and `operator int*&()`,
            // one IR type (`pick_class_scalar_conversion`).
            const Node* pointer_decl = nullptr;
            if (is_scalar_kind(dst) && callee
                && param_index < callee->params.size()
                && callee->params[param_index]) {
                pointer_decl = conversion_binding.parameter_type(
                    *callee, *callee->params[param_index]);
            }
            if (dst->kind == TypeKind::Struct && param_t->kind == TypeKind::Reference) {
                dst = class_reference_conversion_target(at->class_def, dst->class_def,
                                                        /*allow_explicit=*/false);
            }
            arg = apply_user_conversion(std::move(arg), dst, src,
                                        ConvInit::Copy, nullptr, pointer_decl,
                                        &converted_by);
            if (!arg) return arg;
        }
        if (selected_conversion) *selected_conversion = converted_by;
        if (converted_by && parameter_ast) {
            const Node* result_type = converted_by->ret_type_ast;
            // The selected function's lowered return type is concrete,
            // even when its AST still spells an alias template (string).
            const TypePtr returned = converted_by->return_type;
            const refbind::Category category = !returned
                ? refbind::Category::Unknown
                : returned->kind == TypeKind::Reference
                    ? (returned->ref_is_rvalue ? refbind::Category::XValue
                                               : refbind::Category::LValue)
                    : refbind::Category::PRValue;
            const ReferenceParamAnswer answer = result_type
                ? reference_param_binding(*parameter_ast, *result_type, category,
                                           st_, current_scope_,
                                           callee && callee->ast_back
                                               ? st_.scope_for(callee->ast_back)
                                               : nullptr)
                : ReferenceParamAnswer::Unknown;
            if (answer != ReferenceParamAnswer::Binds) {
                const std::string why = "cannot bind reference parameter to result of '"
                    + std::string(converted_by->name) + "'";
                if (answer == ReferenceParamAnswer::Refuses) {
                    report_lowering_error(diag_loc(src), why);
                }
                return placeholder(src, why);
            }
        }
    }
    return arg;
}

IrNodePtr Lowerer::pass_arg(IrNodePtr arg, TypePtr param_t, const Node& src,
                            InitCategory cat, const Function* callee,
                            std::size_t param_index) {
    if (!arg) return arg;
    // #1940 (3) — a SCALAR operand at a class parameter (`const V&`,
    // `V&&`, a by-value `V`) is a class object only through a
    // user-defined conversion ([over.ics.user]), which every caller
    // attempts BEFORE handing the operand here. Arriving here still
    // scalar means none was found: binding the scalar's bytes as the
    // `V` is a silent wrong value (the `execute` rung's mechanism 11 —
    // a raw `bool` bound to `const variant&`). Refuse it loudly, where
    // the judge, the census and the interpreter all see it.
    if (arg->kind != IrKind::Placeholder && arg->type && param_t) {
        TypePtr pc = param_t;
        if (pc->kind == TypeKind::Reference) pc = pc->pointee;
        TypePtr at = arg->type;
        if (at->kind == TypeKind::Reference) at = at->pointee;
        //
        // A POINTER too, at a by-value class parameter and at a
        // reference to a class alike (#2300 T7c review r1/r2): the
        // coroutine lowering's frame pointer at `coroutine_handle<void>`
        // no longer arrives raw (`convert_arg_via_ctor` applies
        // `coroutine_handle(void*)`), so a pointer still here is a missed
        // conversion — a reference to a class bound to a pointer's
        // address read the pointer's frame neighbours as the object
        // (`map::erase(it)` resolved to `erase(const Key&)`, #2395: a
        // silent 50 where the cell model trapped). The wrong picks of
        // #2395 in cpplet's own src/ are refused here too, loudly, until
        // that issue fixes the pick.
        if (pc && pc->kind == TypeKind::Struct && pc->class_def && at
            && (at->kind == TypeKind::Int || at->kind == TypeKind::Bool
                || at->kind == TypeKind::Float
                || at->kind == TypeKind::Pointer)) {
            return placeholder(src, "no conversion from "
                                        + spell_ir_type_for_reason(at)
                                        + " to "
                                        + spell_ir_type_for_reason(pc));
        }
    }
    arg = convert_argument_via_user_function(std::move(arg), param_t, src,
                                             callee, param_index);
    if (!arg) return arg;
    // Likewise an object of a class at a parameter of an unrelated one with a
    // constructor template: the callers have converted it where a conversion
    // exists, and its bytes are no object of the other class. For a class without
    // a constructor template it is an error (class_slot_check.cpp).
    if (arg->kind != IrKind::Placeholder && arg->type && param_t) {
        const TypePtr pc = param_t->kind == TypeKind::Reference ? param_t->pointee : param_t;
        const TypePtr at = arg->type->kind == TypeKind::Reference ? arg->type->pointee : arg->type;
        if (pc && at && pc->kind == TypeKind::Struct && at->kind == TypeKind::Struct
            && pc->class_def && at->class_def && pc->class_def != at->class_def
            && !callable_select::class_is_base_of(pc->class_def, at->class_def)
            && !callable_select::class_is_base_of(at->class_def, pc->class_def)
            && callable_select::class_declares_ctor_template(pc->class_def)) {
            return placeholder(src, "no conversion from " + spell_ir_type_for_reason(at)
                                        + " to " + spell_ir_type_for_reason(pc));
        }
    }
    if (param_t && param_t->kind == TypeKind::Reference) {
        const Node* decl_t = param_type_node(callee, param_index);
        return bind_ref(std::move(arg), param_t, src, RefBind::Initialise, decl_t);
    }
    if (param_t && param_t->kind == TypeKind::Struct && param_t->class_def) {
        return init_by_value_param(std::move(arg), param_t, src, cat);
    }
    // An argument for `...` stays the closure it is.
    if (param_t) {
        if (IrNodePtr fp = closure_to_fn_ptr_arg(arg, param_t, src)) return fp;
    }
    peel_forwarded_addrof(arg);
    return promote_integral_if_needed(param_t, to_rvalue(std::move(arg)), src);
}

Function* Lowerer::generic_closure_conversion_trap(TypePtr target) {
    auto it = generic_closure_trap_stubs_.find(target);
    if (it != generic_closure_trap_stubs_.end()) return it->second;
    auto fn = std::make_unique<Function>();
    fn->name = "__cpplet_unsupported_generic_closure_conversion";
    fn->return_type = target;
    fn->is_intrinsic_stub = true;
    Function* raw = fn.get();
    module_->functions.push_back(std::move(fn));
    generic_closure_trap_stubs_.emplace(target, raw);
    return raw;
}

IrNodePtr Lowerer::closure_to_fn_ptr_arg(IrNodePtr& arg,
                                         const TypePtr& param_t,
                                         const Node& src) {
    TypePtr target = param_t;
    if (target && target->kind == TypeKind::Reference) target = target->pointee;
    const bool to_bool = target && target->kind == TypeKind::Bool;
    if (!arg || arg->kind == IrKind::Placeholder) return nullptr;
    if (target && !to_bool && (target->kind != TypeKind::Pointer
        || !target->pointee || target->pointee->kind != TypeKind::Function)) {
        return nullptr;
    }
    // #2300 T7d-2a review r4 — a pointer to MEMBER function is not a
    // destination of the closure's conversion ([expr.prim.lambda.closure]/8
    // names a pointer to function): `pm = [](S*, int) {};` matched the
    // member pointer's function type (its first parameter is the object
    // pointer) and the call then ran nothing. Declined: the store keeps
    // the closure, and `verify_class_into_scalar_stores` rejects it.
    if (target && !to_bool && target->member_of) return nullptr;
    TypePtr source = arg->type;
    if (source && source->kind == TypeKind::Reference) source = source->pointee;
    if (!source || source->kind != TypeKind::Struct || !source->class_def
        || !source->class_def->ast_back) return nullptr;
    const auto availability =
        source->class_def->ast_back->lambda_pointer_conversion;
    if (availability == LambdaPointerConversion::Unavailable
        || availability == LambdaPointerConversion::ExplicitObjectNoCapture) {
        const std::string reason = "lambda has no conversion to a function pointer";
        report_lowering_error(diag_loc(src), reason);
        return placeholder(src, reason);
    }
    // Reference destinations must go through pass_arg/bind_ref after
    // the referent conversion, rather than bypassing reference binding.
    if ((param_t && param_t->kind == TypeKind::Reference)
        || !callable_select::closure_has_function_pointer_conversion(source->class_def)) {
        return nullptr;
    }
    // #2300 T7d-2a review r4/r5 — a GENERIC closure converts through a
    // conversion function TEMPLATE ([expr.prim.lambda.closure]/9): the
    // call operator's template arguments are deduced from the pointer's
    // parameter types, by the resolver (`make_call_operator_for_target`,
    // #1419); the closure then holds the `operator()<…>` of that type.
    //   * At a place where the resolver does not ask yet (an argument of a
    //     constructor, an element of a list) the program is valid: r4
    //     declined and left a NULL pointer that a comparison read silently
    //     wrong. It is the conversion's own TRAP — a call of the r5 intrinsic, typed as the
    //     pointer, that ends the program when the conversion EXECUTES (an
    //     untaken branch still compiles and runs). Never a value.
    //   * At `bool` it is ILL-FORMED: no `T` makes the template's result
    //     `bool`, and a pointer cannot be deduced from `bool`.
    {
        bool plain_call_operator = false;
        for (const Function* m : source->class_def->methods) {
            if (m && m->name == "operator()" && !m->is_template_instance) {
                plain_call_operator = true;
                break;
            }
        }
        if (!plain_call_operator && to_bool) {
            const std::string reason =
                "no viable conversion from a generic lambda to bool";
            report_lowering_error(diag_loc(src), reason);
            return placeholder(src, reason);
        }
        if (!plain_call_operator && target
            && !callable_select::closure_call_operator_of_type(source->class_def, target->pointee)) {
            auto call = make_node(IrKind::Call, src);
            call->callee = generic_closure_conversion_trap(target);
            call->type = target;
            return sequence_static_receiver(src, std::move(call), std::move(arg));
        }
    }
    Function* method = target && !to_bool
        ? callable_select::closure_call_operator_of_type(source->class_def, target->pointee) : nullptr;
    if (target && !to_bool && !method) {
        const std::string reason = "lambda conversion has incompatible function pointer type";
        report_lowering_error(diag_loc(src), reason);
        return placeholder(src, reason);
    }
    bool ambig = false;
    if (!method) method = find_method(source->class_def,
                                      std::string_view("operator()"), ambig,
                                      /*receiver_is_const=*/false);
    if (!method || ((!target || to_bool) && method->is_template_instance)) return nullptr;
    auto out = make_node(IrKind::FuncAddr, src);
    out->callee = method;
    if (!target || to_bool) {
        std::vector<TypePtr> params;
        const std::size_t first = method->is_static ? 0 : 1;
        for (std::size_t i = first; i < method->params.size(); ++i) {
            params.push_back(method->params[i]->type);
        }
        out->type = module_->types.pointer_to(
            module_->types.function_of(method->return_type, std::move(params),
                                      method->is_noexcept ? kFnQualNoexcept : 0));
    } else {
        out->type = target;
    }
    if (to_bool) {
        auto cv = make_node(IrKind::Convert, src);
        cv->type = target;
        cv->children.push_back(std::move(out));
        out = std::move(cv);
    }
    return sequence_static_receiver(src, std::move(out), std::move(arg));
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
            // One copied into a temporary of its own (`own_conditional_arm`)
            // is an object, whatever read wraps it.
            return value_aliases_glvalue(n) && !ternary_arms_all_elidable(n, n.type)
                       ? ArgShape::AliasImage
                       : ArgShape::Prvalue;
        case IrKind::Assign:
            // #1183 — [expr.ass]/1: an assignment is an LVALUE designating
            // its left operand (a placement store is a construction, not
            // an assignment expression). As a by-value argument or an
            // initializer it is COPIED from that object; called a prvalue,
            // the parameter object WAS the left operand (`byval(a = b)`
            // with the implicit `operator=` let the callee write `a`).
            return yields_operand_lvalue(n) ? ArgShape::Glvalue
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

// wave-d10 — is `e`, as WRITTEN, an explicit type conversion to a
// class by value: `static_cast<C>(x)`, `(C)x`, `C(x)` or `C{x}`
// ([expr.static.cast]/4, [expr.cast]/4, [expr.type.conv]/2)? Its result
// is a PRVALUE of `C` whose own lowering selected the constructor that
// built it. One-sided: a target type this cannot prove a non-reference
// class (an alias, a template-id, anything dependent) answers false.
bool spelled_class_prvalue_conversion(const Node& e) {
    const Node* x = &e;
    for (int guard = 0; x && x->kind == NodeKind::ParenExpr && guard < 8;
         ++guard) {
        x = x->children.size() == 1 ? x->children[0].get() : nullptr;
    }
    if (!x) return false;
    const Node* type = nullptr;
    switch (x->kind) {
        case NodeKind::NamedCast:
            if (x->keyword_id != KeywordId::StaticCast) return false;
            [[fallthrough]];
        case NodeKind::CastExpr:
            type = x->children.empty() ? nullptr : x->children[0].get();
            if (!type || value_category::return_type_category(type)
                             != value_category::OpCallCategory::PRValue) {
                return false;
            }
            while (type->kind == NodeKind::QualifiedType
                   && !type->children.empty() && type->children[0]) {
                type = type->children[0].get();
            }
            break;
        case NodeKind::CallExpr:   // `C(x)` / `C{x}`: the callee is the type
            type = x;
            break;
        default:
            return false;
    }
    const Declaration* d = type->resolved_decl;
    if (!d && type->kind == NodeKind::QualifiedName && !type->children.empty()
        && type->children.back()) {
        d = type->children.back()->resolved_decl;
    }
    return d && d->kind == DeclKind::Type && !d->is_dependent && d->ast_node
        && d->ast_node->kind == NodeKind::ClassDecl;
}

// #1050 B2 — everything the D2 table used to say three times, said
// once per consumer. `slice_to_base` and `peel_early` are the only
// two places the three entry points genuinely disagreed on the ORDER
// of the pre-classification rewrites, so they are parameters rather
// than a merged sequence: merging them would change the node a
// DECLINED value passes through, which is IR the consumer keeps.
struct OwnTraits {
    TypePos     type_pos;       // #1023's guard, per position
    const char* what;           // the Placeholder reason's prefix
    bool        slice_to_base;  // #475 / #1013 derived → base narrowing
    bool        peel_early;     // peel a forwarded `&` BEFORE the
                                // by-address gate (a parameter and an
                                // element decay on decline and so must
                                // peel either way; a conditional arm
                                // passes its raw node to the consumer,
                                // so it peels only once the funnel has
                                // committed to owning it)
    // #1050 B6 — does the funnel park a BITWISE copy (a class passed
    // by address for its DESTRUCTOR only, with no nontrivial copy or
    // move anywhere in its subobject graph) in a slot of its own?
    // True for the three B2 consumers, where the copy has to become a
    // distinct object the enclosing frame can destroy or a field can
    // adopt. False for the value slots B6 added: an `Assign` and a
    // `New` init COPY the bits themselves, so a temp in front of them
    // would hold the same bits, be destroyed by nobody
    // (`ConsumerOwns`) and change nothing — the store IS the implicit
    // copy constructor for such a class. Those slots therefore
    // DECLINE and keep byte-identical IR, and the funnel's remaining
    // arms (a real copy/move ctor, and the loud refusal when there is
    // none) are what they are there for.
    bool        materialize_bitwise = true;
    // #1050 B4 — the two elisions only a RETURN owns. `nrvo`: a bare
    // `VarRef` naming a registered block-local of the slot's class is
    // the return object itself ([class.copy.elision]/1.1, #460) — no
    // constructor runs, the consumer adopts the local. `elide_
    // conditional`: a prvalue conditional (`return c ? T(1) : T(2);`)
    // computes its result object in ONE slot every arm is retargeted
    // at (#1000), instead of the per-arm temps the return would read
    // out as an image and then destroy. B5 turns both on for the
    // declared object; every other row keeps them off, so the node a
    // parameter / element passes through is unchanged.
    bool        nrvo = false;
    bool        elide_conditional = false;
    // #1050 B8 remainder — what is LEFT of B5's
    // `decline_unconstructible` once the decline itself is gone. B5
    // kept a bitwise tail for the declared object because `C callable
    // = *p;` in std/thread's `__thread_entry<C>` copied an
    // INSTANTIATED closure class with no synthesized special members
    // at all (#1127); that is fixed (dbf5cac6), so the declared object
    // is now as loud as every other row (#1019: a class with no
    // callable copy/move constructor is a Placeholder, never a silent
    // bitwise image).
    //
    // The row still owns ONE thing the other rows do not: the C8 /
    // P2573 report for a DELETED pick. `S b = a;` with `S(const S&) =
    // delete` is ill-formed at the DECLARATION, and that is where the
    // ctor-call route reported it before B5 moved the shape onto the
    // funnel (`deleted_ctor_in_called_instance_member`). It stays a
    // per-row trait rather than becoming unconditional because turning
    // it on for a parameter / return / element would WIDEN a
    // compile-time rejection into positions that answer with a
    // Placeholder today — a separate step with its own std gate.
    // #2800 took that step for the RETURN object: `return p;` of a
    // `const` local whose copy constructor is deleted is ill-formed
    // whether or not the copy is elided, and answered a run-time
    // Placeholder (or, under NRVO, nothing at all). #2972 / #3172 took
    // it for a by-value PARAMETER and an aggregate / array ELEMENT,
    // behind the gates `own_into` states.
    bool        report_deleted_pick = false;
};

// #2962 — does consumer `kind` COPY-initialise its object
// ([dcl.init.general]/15: a by-value argument, a `return` / `throw`
// operand, `T t = e;`)? There [over.match.ctor]/1 and
// [over.match.copy]/1 make the CONVERTING constructors the only
// candidates. A declared object is copy-initialised unless its
// initializer is parenthesised or braced (the same Direct / Copy
// reading of the form `lower_var_decl` and the namespace-scope route
// take), and so is an element of an aggregate or array
// ([dcl.init.aggr]/4.2), but not what a closure captures (`direct_init`
// of `own_into`). Every other row — the whole-object
// `P(t)` / `P{t}` prvalue, an assignment RHS (a mem-initializer
// too), a new-initializer — keeps the full set.
bool consumer_copy_initialises(ConsumerKind kind, const Variable* into, SlotPolicy policy) {
    switch (kind) {
        case ConsumerKind::AggregateElement:
            return policy == SlotPolicy::ConsumerOwns;
        case ConsumerKind::ByValueParam:
        case ConsumerKind::ReturnValue:
        case ConsumerKind::ThrowObject:
            return true;
        case ConsumerKind::VarDeclInit: {
            const Node* d = into ? into->ast_back : nullptr;
            if (!d || d->kind != NodeKind::VarDecl || d->children.size() < 3
                || !d->children[2]) {
                return false;
            }
            const NodeKind k = d->children[2]->kind;
            return k != NodeKind::ParenExpr && k != NodeKind::InitList;
        }
        default:
            return false;
    }
}

OwnTraits traits_for(ConsumerKind kind) {
    switch (kind) {
        // #2972 / #3172 — both copy-initialise their object from the
        // source ([dcl.init.aggr]/4.2, [expr.call]/7), so a DELETED
        // copy / move constructor the source selects is ill-formed
        // there exactly as at a declaration: the deleted-pick report
        // is on (gated in `own_into` like the return object's).
        case ConsumerKind::AggregateElement:
            return OwnTraits{TypePos::AggregateElement,
                             "aggregate element of ", true, true, true,
                             false, false, true};
        case ConsumerKind::CondArm:
            return OwnTraits{TypePos::ConditionalArm,
                             "conditional operand of ", false, false};
        case ConsumerKind::ByValueParam:
            return OwnTraits{TypePos::ByValueParam,
                             "by-value parameter of ", true, true, true,
                             false, false, true};
        // #1050 B6 — the two VALUE slots this step routes through the
        // funnel. Both narrow a derived source to the slot's base
        // subobject (an `Assign` to a base-typed slot slices,
        // [class.copy.assign]/2) and both decay on decline, so the
        // forwarded-`&` peel has to happen before the by-address gate
        // exactly as it does for an element.
        case ConsumerKind::AssignRhs:
            return OwnTraits{TypePos::AssignOperand,
                             "assignment RHS of ", true, true, false};
        case ConsumerKind::NewInit:
            return OwnTraits{TypePos::InitValue,
                             "new-expression initializer of ", true, true,
                             false};
        // #1050 B4 — the return object. Slices a derived operand to
        // the base subobject first (#475: a slice is a real copy, the
        // local keeps its destructor); peels a forwarded `&` only once
        // the funnel has committed to owning the value (`peel_early`
        // false), because a DECLINED operand goes back to the return
        // statement's own tail, whose #765 read-through net is written
        // against the unpeeled `AddrOf` shape; parks a dtor-only
        // class's bitwise copy in a slot of its own (the slot IS the
        // return object); and owns the two return-only elisions.
        case ConsumerKind::ReturnValue:
            return OwnTraits{TypePos::ReturnValue,
                             "return object of ", true, false, true,
                             true, true, true};
        // #1050 B5 — the declared object (`T t = …;`). Slices a derived
        // source (#475), peels late like the return (a DECLINED value
        // goes back to `lower_var_decl`'s own `to_rvalue` tail), and
        // does NOT park a dtor-only class's bitwise copy in a slot: the
        // VarDecl's own binding copies the bits into `t`, so the store
        // IS the implicit copy constructor (same reading as `Assign` /
        // `New`). No NRVO (a declaration is never a return), and the
        // conditional is retargeted arm by arm at `into` through
        // `elide_prvalue_into`, not parked in a fresh slot. Since the
        // B8 remainder it does NOT decline an unconstructible class
        // either (#1127 fixed): the last flag is the deleted-pick
        // report, not a bitwise tail.
        case ConsumerKind::VarDeclInit:
            return OwnTraits{TypePos::InitValue,
                             "initializer of ", true, false, false,
                             false, false, true};
        // #1050 B8 / #1149 — the EXCEPTION object. [except.throw]/3
        // copy-initialises it from the operand, and its type IS the
        // operand's own (cv- and reference-stripped) type, so there is
        // no base slot to narrow to: `slice_to_base` is off, and a
        // `throw d;` of a derived object throws a `D`, never a sliced
        // `B`. Peels a forwarded `&` EARLY like a parameter, because a
        // DECLINED operand decays (`lower_throw` hands the runtime the
        // value image it always did) and `throw static_cast<S&&>(s);`
        // must reach the funnel as the `VarRef` its category was taken
        // off, not as the `AddrOf` whose reference type used to become
        // the THROWN type (a `catch (const S&)` then matched nothing —
        // the c3 shape of the report). Does NOT park a dtor-only
        // class's bitwise copy in a slot of its own: the interpreter's
        // unwind register copies the bits ITSELF, so the slot would
        // hold the same bits and change nothing — the same reading
        // `Assign` / `New` init take, and the same one C++ takes (a
        // class whose copy constructor is the memberwise default has a
        // bitwise exception object, destroyed once at the throw site
        // and once when the last handler exits).
        // #2972 — and the operand copy-initialises the exception object
        // like a by-value argument, so a DELETED copy constructor an
        // lvalue operand selects (`throw g;`) is reported on the same
        // gated terms (the implicit move of `throw local;` is the
        // consumer's `Rvalue` and selects the move constructor).
        case ConsumerKind::ThrowObject:
            return OwnTraits{TypePos::ThrowOperand,
                             "exception object of ", false, true, false,
                             false, false, true};
        // #1173 — the DISCARDED value. There is no consumer slot and
        // no conversion: the temporary's type IS the prvalue's own
        // ([class.temporary]/4), so there is no base subobject to
        // narrow to (`slice_to_base` false) and nothing whose category
        // a peel would decide (`peel_early` false — the adapter only
        // ever hands this row a prvalue, which no peel touches).
        // Every remaining flag is dead for the same reason: the
        // copy/move stage below is unreachable from a row that only
        // ever sees a prvalue, so `materialize_bitwise` and
        // `report_deleted_pick` decide nothing. `elide_conditional` is
        // deliberately OFF even though `c ? f() : g();` needs #1000's
        // one-slot retargeting: its FALLBACK constructs a copy of a
        // non-elidable conditional, and a discarded prvalue must never
        // be copied ([class.temporary]/4 — the prvalue's result object
        // IS the temporary). A `Ternary` therefore leaves the funnel as
        // an `Elided` value naming no slot, and the adapter's
        // `make_materialize` tail runs the SAME #1000 retargeting with
        // no copy behind it.
        case ConsumerKind::Discarded:
            return OwnTraits{TypePos::DiscardedValue,
                             "discarded value of ", false, false, true,
                             false, false, false};
        default:
            // B2 review nit 1: a consumer kind without traits must not
            // silently borrow the by-value-parameter row — B3/B6 add a
            // row per kind they route through `own_into`.
            std::cerr << "own_into: no OwnTraits for consumer kind "
                      << static_cast<int>(kind) << '\n';
            std::abort();
    }
}

// #1337 — does `c` carry a DELETED copy or move constructor, in either
// spelling (a user `= delete`, or the one
// `synthesize_implicit_constructors` defined as deleted because a
// subobject's is)? Asked only where the funnel is about to DECLINE a
// class as "trivially copyable for the purposes of calls": a class whose
// copy/move constructor is deleted is not — the initialisation is
// ill-formed, and declining hands the consumer a bitwise store that
// silently duplicates ownership. One scan of the class's OWN ctor set,
// no recursion: a deleted subobject member has already been folded into
// this class's own deleted member by the synthesis.
static bool class_has_deleted_copy_or_move_ctor(const Class* c) {
    if (!c) return false;
    for (const Function* m : c->methods) {
        if (m && callable_select::is_copy_or_move_ctor(*m, c)
            && callable_select::is_deleted_function(m)) return true;
    }
    return false;
}

// #2800 — can the copy/move pick (`pick_copy_or_move_ctor`, which ranks
// the class's constructors on cv-less IR types) be TRUSTED to name the
// constructor a source selects? Not when the class declares a
// constructor template (`template<class U> M(U&&)` — the pick does not
// deduce one, so a deleted copy constructor looks like the only match)
// or a constructor taking a cv-qualified rvalue reference to its own
// class (`M(const M&&)` reads as the move constructor, and the const
// xvalue's lvalue probe then crowns the deleted copy). Asked only by the
// RETURN object's compile-time report, which an untrusted pick must not
// turn into a refusal of a valid program; the declared object's report
// (`VarDeclInit`) keeps its own behaviour.
// A constructor TEMPLATE the pick cannot see may outrank the candidate
// it picks for a source of the class's own type only through its first
// parameter: a bare template type parameter (`U&&`, `const U&`, `U`, a
// pack) deduces to the class itself, and an rvalue reference to anything
// else dependent (`unique_ptr(unique_ptr<U, E>&&)`) binds a NON-const
// xvalue better than `const X&`. For a CONST source (`const_source`) the
// latter is not viable unless its referent is const too
// ([temp.deduct.call]/4 deduces `U`, and [dcl.init.ref]/5 then refuses
// `X<U>&&` for `const X`). An lvalue-reference or by-value template-id
// parameter never beats the non-template copy constructor (a tie goes to
// the non-template, [over.match.best]/2.4). An unread shape is "may".
static bool ctor_template_may_outrank(const Class* c, bool const_source) {
    if (!c || !c->ast_back) return true;
    const Node* body = nullptr;
    for (const auto& ch : c->ast_back->children)
        if (ch && ch->kind == NodeKind::ClassBody) { body = ch.get(); break; }
    if (!body) return true;
    for (const auto& member : body->children) {
        const Node* ctor = nullptr;
        const Node* tparams = nullptr;
        if (!member
            || !callable_select::member_is_ctor_template(*member, &ctor, &tparams))
            continue;
        std::vector<std::string_view> names;
        if (tparams) {
            for (const auto& tp : tparams->children) {
                if (tp && tp->kind == NodeKind::TemplateTypeParam
                    && !tp->children.empty() && tp->children[0]
                    && tp->children[0]->kind == NodeKind::NameRef)
                    names.push_back(tp->children[0]->text);
            }
        }
        const Node* params = nullptr;
        for (const auto& part : ctor->children)
            if (part && part->kind == NodeKind::ParamList) { params = part.get(); break; }
        if (!params) return true;
        const Node* pd = nullptr;
        for (const auto& x : params->children)
            if (x && x->kind == NodeKind::ParamDecl) { pd = x.get(); break; }
        if (!pd) continue;   // `template<...> X()` takes no source
        if (pd->is_pack || pd->children.empty() || !pd->children[0]) return true;
        const Node* t = pd->children[0].get();
        bool rref = false;
        if (t->kind == NodeKind::ReferenceType) {
            if (t->punct_id != PunctuatorId::Amp
                && t->punct_id != PunctuatorId::LogicalAnd) return true;
            rref = t->punct_id == PunctuatorId::LogicalAnd;
            if (t->children.empty() || !t->children[0]) return true;
            t = t->children[0].get();
        }
        bool cq = false;
        while (t->kind == NodeKind::QualifiedType && !t->children.empty()
               && t->children[0]) {
            if (t->keyword_id == KeywordId::Const) cq = true;
            t = t->children[0].get();
        }
        // A placeholder (`auto&&`, `const C auto&`) is an invented
        // template type parameter ([dcl.fct]/22): it deduces too.
        if (t->kind == NodeKind::ConstrainedAutoType || ast_helpers::is_auto_builtin(*t))
            return true;
        if (t->kind == NodeKind::NameRef) {
            for (std::string_view nm : names)
                if (t->text == nm) return true;
            if (!rref) continue;
        }
        if (rref && (!const_source || cq)) return true;
    }
    return false;
}

// #2972 / #3172 — is the source expression `e`, as WRITTEN, provably an
// LVALUE of the built-in shapes? A name, `*p`, `p->m`, `o.m` of a proven
// lvalue `o`, and `a[i]` of a proven lvalue `a` (an array lvalue's
// element is an lvalue, a pointer is always one, [expr.sub]/2). Anything
// else — a call, a cast, `std::move(arr)[1]`, which the shared
// classifier still reads as the historical lvalue — is "not proven". A
// user-defined operator in one of these shapes lowers to a call whose IR
// reference type the copy/move pick reads first, so it selects the move
// constructor for an `&&` result whatever this answers.
static bool source_provably_lvalue(const Node* e, int depth = 0) {
    while (e && depth < 16
           && (e->kind == NodeKind::ParenExpr || e->kind == NodeKind::InitList)
           && e->children.size() == 1) {
        e = e->children[0].get();
        ++depth;
    }
    if (!e || depth >= 16) return false;
    switch (e->kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            return true;
        case NodeKind::UnaryOp:
            return e->punct_id == PunctuatorId::Star;
        case NodeKind::MemberAccess:
            if (e->is_destructor_name) return false;
            if (e->punct_id == PunctuatorId::Arrow) return true;
            return e->punct_id == PunctuatorId::Dot && !e->children.empty()
                   && source_provably_lvalue(e->children[0].get(), depth + 1);
        case NodeKind::SubscriptExpr:
            return !e->children.empty()
                   && source_provably_lvalue(e->children[0].get(), depth + 1);
        default:
            return false;
    }
}

static bool copy_move_pick_trusted(const Class* c, bool const_source,
                                   bool trust_implicit_move) {
    if (!c || ctor_template_may_outrank(c, const_source)) return false;
    for (const Function* m : c->methods) {
        if (!m || m->owning_class != c || !m->is_constructor) continue;
        if (!callable_select::ctor_accepts_arity(*m, 1) || m->params.size() < 2
            || !m->params[1]) continue;
        const Variable& p = *m->params[1];
        if (!callable_select::param_is_rvalue_ref(p)) continue;
        const Type* pt = p.type ? p.type->pointee : nullptr;
        if (pt && (pt->kind != TypeKind::Struct || pt->class_def != c)) continue;
        // #2972 — an IMPLICITLY-declared move constructor is `X(X&&)`
        // ([class.copy.ctor]/8): never cv-qualified, though it has no
        // spelling to read. Unless it is deleted: a defaulted move
        // defined as deleted is ignored by overload resolution
        // ([class.copy.ctor]/10), which the pick may not model.
        // Only where the caller asks: the return object keeps #2800's
        // reading inside a templated entity (see `own_into`).
        if (trust_implicit_move && m->implicitly_declared
            && !callable_select::is_deleted_function(m))
            continue;
        const Node* tn = p.ast_back && !p.ast_back->children.empty()
                             ? p.ast_back->children[0].get()
                             : nullptr;
        if (!tn) return false;   // unknown spelling: not provable
        if (value_category::is_cv_qualified_type(tn, KeywordId::Const, {})
            || value_category::is_cv_qualified_type(tn, KeywordId::Volatile, {}))
            return false;
    }
    return true;
}

// #2581 — the slot a class PRVALUE `raw` of type `target` builds its
// result object in, in the two shapes whose `OwnedValue::as_value`
// ELIDED form is that slot built and then its one relocating read: a
// constructor-running `Construct` into the slot, or an `ExprBlock`
// whose tail names it (the converting-constructor and
// `initializer_list` routes). Null for anything else — a by-value call
// (its return object is lent by the executor already), a value image,
// a static slot (a relocating read moves out of a frame slot only).
Variable* prvalue_slot_built_in_place(const IrNode& raw, TypePtr target) {
    if (!target || raw.type != target) return nullptr;
    Variable* slot = nullptr;
    if (raw.kind == IrKind::Construct && raw.callee) {
        slot = raw.var_ref;
    } else if (raw.kind == IrKind::ExprBlock && !raw.children.empty()
               && raw.children.back()
               && raw.children.back()->kind == IrKind::VarRef) {
        slot = raw.children.back()->var_ref;
    }
    if (!slot || slot->type != target || slot->is_static
        || slot->is_thread_local)
        return nullptr;
    return slot;
}

}  // namespace

// Contract in lower_internal.h.
bool xvalue_of_temporary(const IrNode& e) {
    return e.kind == IrKind::UnaryOp && e.un_op == UnOp::AddrOf && e.type
        && e.type->kind == TypeKind::Reference && !e.children.empty() && e.children[0]
        && (classify_arg(*e.children[0]) == ArgShape::Prvalue
            || copies_other_temporary(*e.children[0]));
}

// ---------------------------------------------------------------------
// #1050 B2 — the one funnel. See lower_internal.h for the vocabulary.
// Reading order below IS the D2 table: is this a class slot at all →
// is it a Placeholder already → narrow / peel → is the class passed by
// address → does the value have a usable type (#1023) → is it an
// object of that class → classify → elide or copy/move → record the
// lifetime. Every `return` hands back a token; NOTHING here decides
// the SHAPE the consumer needs, which is why the address-vs-value
// split (#1004) is an accessor and not a fourth code path.
// ---------------------------------------------------------------------
// wave-d10 — is `pick` one of `cls`'s own copy / move constructors (a
// non-template whose first parameter is `cls`, through one reference)?
// A template instance, or a constructor taking another class (`B(const
// D&)`), is not.
static bool ctor_is_own_copy_or_move(const Function* pick, const Class* cls) {
    if (!pick || pick->is_template_instance) return false;
    TypePtr q = pick->params.size() > 1 && pick->params[1]
                    ? pick->params[1]->type
                    : TypePtr{};
    if (q && q->kind == TypeKind::Reference) q = q->pointee;
    return !q || q->kind != TypeKind::Struct || q->class_def == cls;
}

// wave-d10 — is `n` (through a value read or a materialisation) a
// conditional whose arms are objects of DIFFERENT classes? Its static
// type is then the common one the other arm converts to ([expr.cond]
// /4.1: `t ? d : other` with a `D` and a `B` lvalue is a `B` lvalue),
// whatever class the lowered node is typed with — never the derived
// arm's.
static bool conditional_of_mixed_classes(const IrNode& n) {
    const IrNode* x = &n;
    for (int hop = 0; x && hop < 8; ++hop) {
        if ((x->kind == IrKind::LValueToRValue
             || x->kind == IrKind::Materialize)
            && x->children.size() == 1 && x->children[0]) {
            x = x->children[0].get();
            continue;
        }
        break;
    }
    if (!x || x->kind != IrKind::Ternary || x->children.size() != 3
        || !x->children[1] || !x->children[2]) {
        return false;
    }
    const auto class_of = [](const IrNode& a) -> const Class* {
        TypePtr t = a.type;
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
    };
    const Class* a = class_of(*x->children[1]);
    const Class* b = class_of(*x->children[2]);
    return a && b && a != b;
}

// wave-d10 r2 — contract in lower_internal.h.
static const Node* cast_target_type_node(const Node& e) {
    if ((e.kind == NodeKind::NamedCast || e.kind == NodeKind::CastExpr)
        && e.children.size() >= 2 && e.children[0]) {
        return e.children[0].get();
    }
    if (e.kind == NodeKind::CallExpr) {
        return value_category::functional_cast_target(e);
    }
    return nullptr;
}

bool Lowerer::source_cast_class(const Node& src, TypePtr& out, int depth) {
    out = nullptr;
    // Past any reasonable nesting: decided, and unknown.
    if (depth > 16) return true;
    const auto one = [](const Node& n) -> const Node* {
        return n.children.size() == 1 ? n.children[0].get() : nullptr;
    };
    switch (src.kind) {
        case NodeKind::ParenExpr:
        case NodeKind::ReturnStmt:
        case NodeKind::CoReturnStmt:
        case NodeKind::ThrowExpr:
        case NodeKind::InitList: {
            const Node* c = one(src);
            return c && source_cast_class(*c, out, depth + 1);
        }
        case NodeKind::CommaExpr:
            return !src.children.empty() && src.children.back()
                   && source_cast_class(*src.children.back(), out,
                                        depth + 1);
        case NodeKind::TernaryExpr: {
            if (src.children.size() != 3 || !src.children[1]
                || !src.children[2]) {
                return false;
            }
            TypePtr a = nullptr, b = nullptr;
            const bool da = source_cast_class(*src.children[1], a, depth + 1);
            const bool db = source_cast_class(*src.children[2], b, depth + 1);
            if (!da && !db) return false;
            // One arm cast, or the arms disagree: the conditional's type
            // is not read here, so it is decided as unknown.
            out = da && db && a && b && a->class_def == b->class_def ? a
                                                                     : nullptr;
            return true;
        }
        case NodeKind::UnaryOp: {
            // `*static_cast<B*>(&d)` — the pointee of a cast pointer.
            if (src.punct_id != PunctuatorId::Star) return false;
            const Node* op = one(src);
            while (op && op->kind == NodeKind::ParenExpr) op = one(*op);
            const Node* t = op ? cast_target_type_node(*op) : nullptr;
            if (!t) return false;
            TypePtr pt = lower_type(*t);
            if (pt && pt->kind == TypeKind::Pointer && pt->pointee
                && pt->pointee->kind == TypeKind::Struct
                && pt->pointee->class_def) {
                out = pt->pointee;
            }
            return true;
        }
        default:
            break;
    }
    const Node* t = cast_target_type_node(src);
    if (!t) return false;
    TypePtr ct = lower_type(*t);
    if (ct && ct->kind == TypeKind::Reference) ct = ct->pointee;
    if (ct && ct->kind == TypeKind::Struct && ct->class_def) out = ct;
    return true;
}

// wave-d10 — contract in lower_internal.h.
bool Lowerer::derived_glvalue_selects_other_ctor(const IrNode& raw,
                                                 TypePtr target,
                                                 const Node& src,
                                                 TypePtr peeled_ref_t,
                                                 InitCategory cat,
                                                 bool copy_init,
                                                 bool const_xvalue_cat) {
    if (raw.kind == IrKind::Placeholder || !target
        || target->kind != TypeKind::Struct || !target->class_def) {
        return false;
    }
    const Class* cls = target->class_def;
    TypePtr rt = raw.type;
    if (rt && rt->kind == TypeKind::Reference) rt = rt->pointee;
    if (!rt || rt->kind != TypeKind::Struct || !rt->class_def
        || rt->class_def == cls || classify_arg(raw) != ArgShape::Glvalue
        || !callable_select::class_is_base_of(cls, rt->class_def)) {
        return false;
    }
    Function* pick = pick_copy_or_move_ctor(
        raw, target, src, static_cast<int>(ArgShape::Glvalue), peeled_ref_t,
        cat, copy_init, const_xvalue_cat);
    return pick && !callable_select::is_deleted_function(pick)
           && !ctor_is_own_copy_or_move(pick, cls);
}

// wave-d11 — contract in lower_internal.h.
bool Lowerer::derived_prvalue_slices_to_base(const IrNode& raw,
                                             TypePtr target,
                                             const Node& src,
                                             bool copy_init) {
    if (raw.kind != IrKind::Call && raw.kind != IrKind::VirtualCall
        && raw.kind != IrKind::Construct) {
        return false;
    }
    if (!target || target->kind != TypeKind::Struct || !target->class_def) {
        return false;
    }
    Class* cls = target->class_def;
    TypePtr rt = raw.type;
    if (!rt || rt->kind != TypeKind::Struct || !rt->class_def
        || rt->class_def == cls || classify_arg(raw) != ArgShape::Prvalue
        || !callable_select::class_is_base_of(cls, rt->class_def)
        || class_passed_by_address(cls)) {
        return false;
    }
    Function* pick = pick_copy_or_move_ctor(
        raw, target, src, static_cast<int>(ArgShape::Prvalue),
        /*peeled_ref_t=*/nullptr, InitCategory::AsWritten, copy_init);
    return !pick || ctor_is_own_copy_or_move(pick, cls);
}

// The element of a list with one element, `{x}`; with `all` through lists in it, `{{x}}`.
static const Node& lone_element(const Node& e, bool all) {
    const Node* n = &e;
    if ((n->kind == NodeKind::ArgList || n->kind == NodeKind::ParenExpr) && n->children.size() == 1
        && n->children[0] && n->children[0]->kind == NodeKind::InitList) {
        n = n->children[0].get();   // `T({x})`: the argument of the constructor is `{x}`
        if (!all) return *n;
    }
    while (n->kind == NodeKind::InitList && n->children.size() == 1 && n->children[0]
           && n->children[0]->kind != NodeKind::DesignatedInit) {
        n = n->children[0].get();
        if (!all) break;
    }
    return *n;
}

OwnedValue Lowerer::own_into(IrNodePtr raw, TypePtr target, const Node& written,
                             ConsumerKind kind, SlotPolicy policy,
                             InitCategory cat, Variable* into, bool direct_init) {
    // `take({x})`: the object `x` itself arrives here, for a list that builds an object is
    // lowered before. Its constructor is called with `x` ([dcl.init.list]/3.7), an lvalue.
    const Node& src = raw && classify_arg(*raw) != ArgShape::Prvalue ? lone_element(written, false) : written;
    // B2 review nit 2: `ModuleStatic` has no producer until the
    // `__ginit_` hole is closed — with `reg` false and nothing adopting
    // the slot, such a value would be built into an unregistered temp
    // nobody destroys. Loud until a step defines its lifetime.
    // (`ElidedInto` has had one since B4: the return object.)
    if (policy == SlotPolicy::ModuleStatic) {
        std::cerr << "own_into: SlotPolicy " << static_cast<int>(policy)
                  << " has no producer yet (B5)\n";
        std::abort();
    }
    // #2767 — an xvalue of a CONST type (`InitCategory::ConstRvalue`,
    // [class.copy.elision]/3's answer for a const entity) can bind only
    // `const T&` / `const T&&`. This funnel's copy/move pick is cv-less
    // (IR types carry no cv), so it spells that rvalue as #648 does —
    // with the lvalue probe — and the COPY constructor is selected for
    // whatever node reaches it: the bare name, a derived-to-base slice
    // `FieldAccess`, the read through a `const D&&` parameter.
    // #2938 — the fold loses the one fact the cv-less pick cannot read
    // off the node: the source is an XVALUE of a const type, which a
    // declared `T(const T&&)` binds better than the copy constructor.
    // Kept beside the folded category for the pick alone.
    const bool const_xvalue_cat = cat == InitCategory::ConstRvalue;
    const bool const_source = const_xvalue_cat;   // #2800
    if (cat == InitCategory::ConstRvalue) cat = InitCategory::Lvalue;
    const OwnTraits tr = traits_for(kind);
    // #2962 — whether this consumer COPY-initialises (explicit
    // constructors are no candidates then).
    const bool copy_init = !direct_init && consumer_copy_initialises(kind, into, policy);
    // Not a class-typed slot: nothing to own. The raw node goes back
    // untouched and the accessor decides whether it decays.
    if (!raw || !target || target->kind != TypeKind::Struct
        || !target->class_def) {
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Declined, policy, kind);
    }
    // Already the loud form: never wrapped, never decayed.
    if (raw->kind == IrKind::Placeholder) {
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Refused, policy, kind);
    }
    Class* cls = target->class_def;
    // #2800 — the RETURN object reports a deleted pick only where the
    // pick is trustworthy (see `copy_move_pick_trusted`).
    // #2972 / #3172 — so do a by-value parameter and an aggregate
    // element, and only in code proven instantiated as far as `if
    // constexpr` goes (`cx_arm_proven_live`): an arm whose condition
    // does not fold may be the discarded one (#1478), and a deleted
    // pick there is no error ([stmt.if]/2). Silence leaves the loud
    // Placeholder below, the run-time answer these rows always gave.
    const bool widened_row = kind == ConsumerKind::ByValueParam
                             || kind == ConsumerKind::AggregateElement
                             || kind == ConsumerKind::ThrowObject;
    // #2838 — and only OUTSIDE a templated entity (instance code, which
    // is what `lowering_error_defers` names: a function template's
    // instance, a member of a class template's instance, a lambda inside
    // one). Selecting a deleted function is not yet a substitution
    // failure in cpplet, so `requires { T(t); }` / `requires { take(t);
    // }` / `decltype(take(t))` hold for a move-only `T` and a guarded
    // branch that is instantiated but never runs reaches this report.
    // There these rows keep the run-time Placeholder they always gave;
    // so does the return object's widening below (the implicit move
    // constructor read as trusted). Outside a template the gate is
    // sound: a discarded statement there is still fully checked.
    const bool templated_unit = lowering_error_defers();
    // The pick reads an unproven source as the historical lvalue, so
    // these rows also want the source PROVEN one: by the consumer
    // (`Lvalue`) or by its written shape (`source_provably_lvalue`), or an xvalue.
    // #1988 — a closure field copied from an entity a `[=]`
    // capture-default captured is never judged (cpplet over-captures;
    // an explicit `[m]` is).
    // The return object, too, reports only in code proven instantiated
    // as far as `if constexpr` goes.
    const bool report_deleted =
        tr.report_deleted_pick
        && ((kind != ConsumerKind::ReturnValue && !widened_row)
            || copy_move_pick_trusted(cls, const_source,
                                      /*trust_implicit_move=*/!templated_unit))
        && (!widened_row
            || (!templated_unit && cx_arm_proven_live()
                && implicit_copy_capture_depth_ == 0
                && (cat == InitCategory::Lvalue
                    || source_provably_lvalue(&src)
                    || (cat == InitCategory::AsWritten
                        && argument_value_category(src, nullptr, st_, current_scope_) == refbind::Category::XValue))))
        && (kind != ConsumerKind::ReturnValue || cx_arm_proven_live());
    // …and never for a value IMAGE (`ArgShape::AliasImage`: a mixed
    // conditional, an `LValueToRValue`), which `copy_or_move_into_slot`
    // always COPIES whatever the source's category was — `take(c ?
    // static_cast<M&&>(a) : M(4))` moves from the xvalue arm
    // ([expr.cond]/7), so a deleted copy constructor is no error there.
    const bool report_deleted_image = report_deleted && !widened_row;
    // #1050 B3 r2 — the peel is the ONE rewrite in this funnel that
    // destroys a signal the copy/move stage reads: it replaces
    // `AddrOf(VarRef a)` typed `T&&` with `VarRef a`, whose `T&` is
    // the declared type of the reference VARIABLE and no longer the
    // category of the expression, and `copy_or_move_into_slot` then
    // scored the COPY constructor for `T{static_cast<T&&>(a)}`.
    // Carry what the peel took off, past both peel points and past
    // `slice_to_base_subobject`, and let it decide the category.
    TypePtr peeled_ref_t = nullptr;   // `TypePtr` is a RAW pointer
    // The slot is another object, constructed from the one named.
    const bool names_temporary = xvalue_of_temporary(*raw);
    // `static_cast<R&>(t)` names the base `R` of `t`: a way to `B` may lead through it alone.
    const auto peel = [&] {
        const auto class_of = [](TypePtr t) -> Class* {
            if (t && t->kind == TypeKind::Reference) t = t->pointee;
            return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
        };
        peel_forwarded_addrof(raw, &peeled_ref_t);
        Class* const named = class_of(peeled_ref_t);
        if (named && named != cls && class_of(raw->type) != named) slice_to_base_subobject(raw, peeled_ref_t->pointee, src);
    };
    if (tr.peel_early && !names_temporary) peel();
    // #475 at a by-value parameter, #1013 at an aggregate element: a
    // DERIVED argument at a base-class slot narrows to its base
    // subobject FIRST, so the copy below sees a real `cls` object.
    // wave-d10 — unless the derived GLVALUE selects a constructor that
    // takes it as what it is (`B(const D&)`, `template<class T> B(T&&)`
    // with T = D&, [over.ics.rank]/4.4): the slice would hand the pick
    // a `B` and only the copy constructor could bind it (`B a = d;`,
    // `take(d)`). The rows below construct from the unsliced glvalue
    // (the by-address row's derived glvalue, the shortcut's derived
    // source) with that same pick.
    const bool keep_derived =
        tr.slice_to_base
        && derived_glvalue_selects_other_ctor(*raw, target, src,
                                              peeled_ref_t, cat, copy_init,
                                              const_xvalue_cat);
    if (tr.slice_to_base && !keep_derived) {
        slice_to_base_subobject(
            raw, target, src,
            raw && derived_prvalue_slices_to_base(*raw, target, src,
                                                  copy_init));
    }
    // #1050 B5 — `ElidedInto` with a NAMED slot: the prvalue's result
    // object IS `into`'s object ([dcl.init]/16.6.1, #662). Retarget the
    // slot the prvalue computes in — a `Construct`, a `Materialize`, an
    // owning `ExprBlock`, or every arm of a `Ternary` of those — at
    // `into`, and revoke the temps' own registrations: `into`'s
    // declaration is the one owner. This sits BEFORE the untyped guard
    // and BEFORE the by-address gate, exactly where the #662 leg ran
    // (it elided for ANY class: `V d = V(13);` of a trivially-copied
    // `V` retargets too, or the temp keeps a cleanup entry the
    // declaration statement then runs on storage `d` copied bitwise),
    // for two reasons the corpus pins: (1) the elision is decided by the
    // SLOT the prvalue names, whose type `elide_prvalue_into` checks,
    // not by the node's own type — the aggregate / converting-ctor
    // routes hand back an `ExprBlock` / `Construct` with NO type on the
    // node, and refusing or declining those would leave the temp
    // registered, destroyed at the end of the declaration statement,
    // with the variable an image of it (`copy_init_var_decl_explicit_
    // filter`, `aggregate_omitted_element_runs_ctor`); (2) a
    // conditional whose lvalue arm `own_conditional_arm` already
    // materialised into a slot of the FUNNEL's own reads as
    // `LValueToRValue(Materialize …)`, which the classifier calls an
    // alias image, and copying it would make two objects of one
    // declaration (`conditional_prvalue_lvalue_arm_ownership`, check
    // 70). Nothing to retarget means a glvalue, an image, or a by-value
    // call — the rows below decide, on the `ClassAnswer::Yes` half only
    // (C5's rule; an untyped value keeps the consumer's own tail).
    if (into) {
        std::vector<Variable*> elided;
        elide_prvalue_into(*raw, into, elided);
        if (!elided.empty()) {
            // w61 — a MIXED conditional (`T v = c ? lv : make();`): the
            // arms retargeted above build IN `into`, so a by-value call
            // arm must land there too — through the same
            // `materialize_call_arms_into` the return / funnel-slot route
            // uses (#1000 r2). Otherwise the declaration is not "in
            // place" (`in_place_init_var` needs EVERY arm) and re-binds
            // `into` from an IMAGE of itself: a class pointing into its
            // own storage (`self = &buf`) keeps naming
            // the replaced cells — the execute rung's `Value val = (i <
            // args.size()) ? args[i] : default_value(p);` read every
            // guest parameter as 0.
            IrNode& tern = prvalue_behind_commas(*raw);
            if (tern.kind == IrKind::Ternary)
                materialize_call_arms_into(tern, into, target, src);
            // EVERY registration of an elided temp goes, in every frame
            // (what the #662 leg did): a converting-ctor route's temp can
            // sit in the statement's full-expression frame as well as
            // the block's, and one surviving entry is one `~T` on
            // storage the variable now owns.
            for (Variable* e : elided) {
                for (auto& frame : block_locals_) {
                    frame.erase(std::remove(frame.begin(), frame.end(), e),
                                frame.end());
                }
            }
            into->owned_by_funnel = true;
            return OwnedValue(std::move(raw), target, into,
                              OwnDecision::Elided, policy, kind);
        }
    }
    // #1370 — a class this funnel does NOT pass by address has exactly
    // two honest answers, and `Declined` is one of them: its parameter
    // slot, field or variable holds the `Value` itself, so every
    // decision but `Declined` (which the accessors read as "the node is
    // the value") and `Refused` (the loud Placeholder) hands the
    // consumer an ADDRESS of a slot it does not own — `as_address`
    // turns `Elided` / `Constructed` into `&tmp` and the callee then
    // reads a field of a pointer (`FieldAccess parent is not a struct
    // value`). Kept in one variable so every arm below can say so.
    const bool by_value_class = !class_passed_by_address(cls);
    // The object of such a class built by the constructor `pick_copy_or_move_
    // ctor` names when that is neither its copy nor its move constructor
    // (a template instance, a `B(D&&)`): in a temporary, handed back as that
    // temporary's VALUE. `materialise`: `raw` is a prvalue of `from`, a class
    // derived from `cls`, bound as an xvalue ([conv.rval]). `peeled`: the
    // reference type a peel took off `raw`, which decides its category.
    const auto build_by_value = [&](bool materialise, TypePtr from,
                                    TypePtr peeled) -> OwnedValue {
        if (materialise) raw = make_materialize(std::move(raw), from, src);
        IrNodePtr built = copy_or_move_into_slot(
            raw, target, src, static_cast<int>(ArgShape::Glvalue),
            /*reg=*/false, tr.what, peeled, cat,
            /*into=*/nullptr, report_deleted, copy_init, const_xvalue_cat);
        if (built && built->var_ref
            && (built->kind == IrKind::Construct
                || built->kind == IrKind::Materialize)) {
            Variable* tmp = built->var_ref;
            OwnedValue made(std::move(built), target, tmp,
                            OwnDecision::Constructed, policy, kind);
            return OwnedValue(made.as_value(*this, src), target, nullptr,
                              OwnDecision::Declined, policy, kind);
        }
        if (built && built->kind != IrKind::Placeholder) {
            return OwnedValue(std::move(built), target, nullptr,
                              OwnDecision::Declined, policy, kind);
        }
        if (!built) {
            built = placeholder(src, "copy through a constructor template: no value");
        }
        return OwnedValue(std::move(built), target, nullptr,
                          OwnDecision::Refused, policy, kind);
    };
    // `Declined` for such a class: the node is the value.
    const auto declined_by_value = [&]() -> OwnedValue {
        // #1893 — a GLVALUE conditional of the class ([expr.cond]/4:
        // `c ? bx.get() : b`, a `N&`-returning call against an `N`
        // lvalue) names one of its operands, and the trivial copy reads
        // that operand's object ([conv.lval]) through the conditional's
        // PLACE. Evaluated as a bare value it yielded each arm's own
        // VALUE form — the bound address for the reference-returning arm
        // — and the slot stored an address as the object ("a N value
        // (not an object) stored into an object of type N").
        if (raw->kind == IrKind::Ternary && is_glvalue_ternary(*raw)) {
            TypePtr vt = raw->type;
            if (vt && vt->kind == TypeKind::Reference) vt = vt->pointee;
            if (vt && vt->kind == TypeKind::Struct) {
                auto load = make_node(IrKind::LValueToRValue, src);
                load->type = vt;
                load->children.push_back(std::move(raw));
                raw = std::move(load);
            }
        }
        // Likewise a comma whose right operand is a reference cast or a call that returns a reference,
        // `take((n++, static_cast<N&&>(o)))` ([expr.comma]/1): the block yielded the bound address.
        for (IrNode* e = raw.get(); e->kind == IrKind::ExprBlock && !e->children.empty() && e->children.back()
                 && e->type && e->type->kind == TypeKind::Reference && e->type->pointee
                 && e->type->pointee->kind == TypeKind::Struct; e = e->children.back().get()) {
            e->type = e->type->pointee;
            IrNodePtr& tail = e->children.back();
            if (tail->kind != IrKind::ExprBlock) tail = referent_value(std::move(tail));
        }
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Declined, policy, kind);
    };
    if (by_value_class && !class_has_deleted_copy_or_move_ctor(cls)) {
        // Trivial copy, trivial destructor: the bitwise `Value` copy IS
        // the semantics and the consumer's slot is its own object.
        //
        // #1370 — unless one of the class's own copy/move constructors
        // is DELETED (either spelling: a user `= delete`, or the one
        // `synthesize_implicit_constructors` defined as deleted because
        // a base or member's is). Such a class is NOT trivially
        // copyable ([class.prop]/1 wants at least one eligible,
        // non-deleted copy/move constructor), and the initialisation
        // this shortcut is about to make bitwise may be the ill-formed
        // one — `struct B { B(const B&) = delete; B(B&&) = default; };
        // struct D { B b; }; D d2 = d;` ran a silent memberwise copy.
        // Which category is selected is not known here (the shape is
        // classified below), so the class only loses the SHORTCUT: the
        // `by_value_class` gate below asks the pick and declines again
        // — same node, same IR — for every source whose constructor is
        // not deleted. `class_needs_destruction` is deliberately not
        // part of this: a class that needs destruction is already by
        // address.
        //
        // #2581 — except the one row where "the slot's own object" is
        // not what the program sees: an aggregate ELEMENT initialised
        // from a PRVALUE of its class that computes its result object in
        // a slot of its own (`A x{0, P(5)}`). [dcl.init.general]/16.6.1
        // makes the element itself that result object, so a constructor
        // that stores `this` must see the element's address; declining
        // built `P(5)` in the temp and copied its bits into `x.p`, every
        // pointer to `this` left naming the dead temp. The by-address
        // row's elision below is the answer, and its `as_value` form
        // (the slot built, then its ONE relocating read) is a VALUE,
        // which a by-value element slot takes: the executor builds the
        // object at the element (`collect_aggregate_lends`).
        //
        // #2995 — and the bitwise copy IS the trivial copy / move
        // constructor only when that constructor is the one selected.
        // Initialisation from a GLVALUE of the class is overload
        // resolution over all its constructors ([dcl.init.general]
        // /16.6.2, [over.match.ctor]), templates included, and
        // `template<class T> M(T&&)` binds a non-const lvalue (`T = M&`)
        // better than the implicit `M(const M&)` ([over.ics.rank]
        // /3.2.6): `M d = t;`, `take(t)`, `M f{t}` and a by-copy
        // capture copied the bits and never ran it, while `M e(t)` did.
        // The pick is the by-address row's own (`pick_copy_or_move_
        // ctor`, which asks `prefer_self_ctor_template`); when it names
        // a template instance, the object is built by it in a temporary
        // and handed back as that temporary's VALUE — the form a slot
        // of a by-value class holds (#1370: `Declined`, the node is the
        // value). A prvalue (elided) and an alias image (always the
        // copy) keep the shortcut.
        //
        // wave-d10 — and from an object of a DERIVED class (`B b =
        // mk();` for `D mk()`, a glvalue the slice above could not
        // narrow): the pick is asked with the derived argument
        // (`pick_copy_or_move_ctor`'s derived leg), so `template<class
        // T> B(T&&)` (T = D) or a `B(D&&)` beats the copy / move
        // constructor's derived-to-base Conversion; a derived PRVALUE is
        // materialised first ([conv.rval]), as the by-address row below
        // does. A pick that is the class's own copy / move keeps the
        // shortcut.
        {
            TypePtr rt = raw->type;
            if (rt && rt->kind == TypeKind::Reference) rt = rt->pointee;
            const ArgShape shape0 = classify_arg(*raw);
            const bool own_glvalue =
                rt && rt->kind == TypeKind::Struct && rt->class_def == cls
                && shape0 == ArgShape::Glvalue
                && callable_select::class_declares_ctor_template(cls);
            const bool derived_src =
                rt && rt->kind == TypeKind::Struct && rt->class_def
                && rt->class_def != cls
                && (shape0 == ArgShape::Glvalue
                    || shape0 == ArgShape::Prvalue)
                && callable_select::class_is_base_of(cls, rt->class_def);
            Function* pick = nullptr;
            if (own_glvalue || derived_src) {
                pick = pick_copy_or_move_ctor(
                    *raw, target, src,
                    static_cast<int>(ArgShape::Glvalue),
                    /*peeled_ref_t=*/nullptr, cat, copy_init,
                    const_xvalue_cat);
            }
            if (pick && !ctor_is_own_copy_or_move(pick, cls)
                && !callable_select::is_deleted_function(pick)) {
                return build_by_value(shape0 == ArgShape::Prvalue, rt,
                                      /*peeled=*/nullptr);
            }
        }
        Variable* slot = nullptr;
        if (kind == ConsumerKind::AggregateElement
            && policy == SlotPolicy::ConsumerOwns
            && classify_arg(*raw) == ArgShape::Prvalue
            && (slot = prvalue_slot_built_in_place(*raw, target))) {
            unregister_temp(slot);
            slot->owned_by_funnel = true;
            return OwnedValue(std::move(raw), target, slot,
                              OwnDecision::Elided, policy, kind);
        }
        return declined_by_value();
    }
    if (!tr.peel_early && !names_temporary) peel();
    // #1050 B5 — under a NAMED slot, an untyped value that elided
    // nothing declines back to the declaration's own tail (C5's rule:
    // the `Yes` half only is armed; an untyped operand is producer debt).
    if (into && class_of_operand(*raw).answer != ClassAnswer::Yes) {
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Declined, policy, kind);
    }
    // #1050 B4 (review finding, second shape) — a LATE peel can expose
    // a derived reference the slice above never saw: `return
    // static_cast<D&&>(d);` is `AddrOf(VarRef d)` typed `D&&` at the
    // first slice (not a place the slice accepts) and a reference-typed
    // `VarRef d` after it. Slice again — idempotent when the first one
    // already narrowed, and the peeled reference type still decides the
    // category (`copy_or_move_into_slot` re-expresses it over the
    // slot's own class, so `B(B&&)` is what a `D&&` moves through).
    if (tr.slice_to_base && !tr.peel_early && peeled_ref_t && !keep_derived) {
        slice_to_base_subobject(raw, target, src);
    }
    // #1023 / #1044 — no type at all is never an honest image of a
    // by-address class. One predicate, one reason spelling and one
    // entry guard for all three positions (require_typed.h: C1 of
    // #1051 minted the predicate, D4 of #1052 named the guard).
    if (IrNodePtr ph = reject_if_untyped_by_address(*this, *raw, target,
                                                    tr.type_pos, tr.what,
                                                    src)) {
        return OwnedValue(std::move(ph), target, nullptr,
                          OwnDecision::Refused, policy, kind);
    }
    // #1370 — the guard above answers null for a class that is NOT
    // passed by address (`reject_if_untyped_by_address` asks
    // `class_passed_by_address` first), and since this funnel now walks
    // past the shortcut for such a class the D4 proof below no longer
    // covers it. Restate the missing half rather than weaken the proof:
    // an untyped or half-typed operand of a by-value class keeps the
    // consumer's own tail exactly as the shortcut would have handed it
    // back — this funnel has nothing to add and must not deref a type
    // that is not there.
    if (by_value_class && type_unusable(*raw)) {
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Declined, policy, kind);
    }
    TypePtr vt = raw->type;
    if (vt->kind == TypeKind::Reference) vt = vt->pointee;  // non-null: see below
    // D4 of #1052 — no `!vt` disjunct here. PROOF: the guard above
    // answered null, and at THIS call site (past the Struct/class_def
    // early-out and past `class_passed_by_address`) null can only mean
    // `type_unusable(*raw)` was false, i.e. `raw->type` peeled of one
    // Reference is non-null — which is the very derivation these two
    // lines repeat, on an unmodified `raw`. A KNOWN type that is not
    // `cls` is a different answer and keeps its own row below.
    // #1050 B4 (review round 3) — a value of a DERIVED class that the
    // slice above could not narrow: a glvalue conditional of two `D&`,
    // a comma / block tail, a `D` prvalue or image at a `B` slot. Never
    // an image of the live `D` (round 1 and 2 each found one shape the
    // slice's place list lacked). The row is closed instead of the
    // list extended: the value is copy/move-constructed through `cls`'s
    // OWN constructor with the derived object bound to its
    // base-reference parameter — the derived→base step happens at the
    // bind, exactly as the deleted #469 leg's `bind_ref(expr, const B&)`
    // did — and a derived prvalue / image is copied FROM (an elision
    // would hand out an object of the wrong class). Only an unrelated
    // class still declines: the conversions that could have made it a
    // `cls` object (`maybe_convert_arg_via_ctor`, `apply_user_
    // conversion`) run before this funnel and declined, and passing
    // the value keeps today's behaviour there.
    bool derived_unsliced = false;
    if (vt->kind != TypeKind::Struct || !vt->class_def) {
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Declined, policy, kind);
    }
    if (vt->class_def != cls) {
        std::vector<std::size_t> path;
        bool ambiguous = false;
        if (!path_to_subobject(vt->class_def, cls, path, ambiguous)
            || ambiguous || path.empty()) {
            return OwnedValue(std::move(raw), target, nullptr,
                              OwnDecision::Declined, policy, kind);
        }
        derived_unsliced = true;
    }
    // #1050 B4 — NRVO ([class.copy.elision]/1.1, #460): `return local;`
    // of a registered block-local hands the local itself out — no
    // constructor runs, and the consumer adopts it (`Return::var_ref`,
    // which the interpreter's return unwind skips so the one object is
    // not destroyed as the callee's local AND as the caller's value).
    // Only a genuine block-local qualifies: a parameter is not in
    // `block_locals_` and keeps its semantics (it is implicitly MOVED
    // instead — `InitCategory::Rvalue`, below). Before `classify_arg`
    // because to it a bare `VarRef` is a glvalue to copy from. And only
    // when the operand WAS the bare name: `peel_forwarded_addrof` above
    // has already turned `return static_cast<S&&>(l);` / `return
    // std::move(l);` into the same `VarRef l`, and [class.copy.elision]
    // /1.1 grants NRVO to the name alone — an xvalue of the local is
    // moved from (or, for `const S&&`, copied — #648), never elided.
    // `peeled_ref_t` is exactly the record of that peel.
    // #1370 — `!by_value_class`: a class whose slot holds the `Value`
    // cannot express an elision. It is here at all only because it has
    // a DELETED copy/move constructor, and the answer it needs is the
    // yes/no below, not a slot; before the shortcut lost that class
    // this arm was simply unreachable for it.
    if (tr.nrvo && !by_value_class && policy == SlotPolicy::ElidedInto
        && (kind != ConsumerKind::ReturnValue || nrvo_permitted_)   // #2420
        && !peeled_ref_t
        && !derived_unsliced
        && raw->kind == IrKind::VarRef && raw->var_ref
        && is_registered_block_local(raw->var_ref)) {
        // #2800 — the elision omits the copy/move, not its selection:
        // the constructor the operand selects must still be usable
        // ([class.copy.elision]/1, [dcl.fct.def.delete]/2). A `const`
        // local's xvalue (`ConstRvalue`, read here as the lvalue probe)
        // selects the COPY constructor, so `return p;` of a `const
        // unique_ptr` is ill-formed even though no copy would run. Not so a
        // coroutine's result (`is_init_assign`), which nothing copies.
        if (report_deleted && !src.is_init_assign) {
            Function* pick = pick_copy_or_move_ctor(
                *raw, target, src, static_cast<int>(classify_arg(*raw)),
                peeled_ref_t, cat);
            if (callable_select::is_deleted_function(pick)) {
                report_deleted_ctor_pick(src, *pick);
            }
        }
        Variable* local = raw->var_ref;
        local->owned_by_funnel = true;
        return OwnedValue(std::move(raw), target, local, OwnDecision::Elided,
                          policy, kind);
    }
    ArgShape shape = classify_arg(*raw);
    // A derived PRVALUE at a base slot is never elided: its result
    // object is a `D`, the slot wants a `B`. [conv.rval] materialises
    // it, and that temporary is an XVALUE ([basic.lval]/1.2), so the
    // slot is constructed from it by whichever constructor of `cls`
    // overload resolution picks for an rvalue `D` ([over.match.ctor],
    // [over.ics.rank]/3.2.3) — `B(B&&)` binding its base subobject when
    // `B` has one, the copy constructor otherwise — and the temporary
    // is destroyed with the full-expression. It used to be an
    // `AliasImage`, which always COPIES: a move-only `B` was refused
    // "no callable copy constructor" (`take(mk())`, `B b{mk()}`,
    // `B b = mk();`) and a `B` with both ran the copy. The category is
    // read off the source as written (`pick_copy_or_move_ctor`'s bare-
    // `Struct` row: `mk()` is an rvalue, a const one keeps the copy).
    const bool derived_prvalue =
        derived_unsliced && shape == ArgShape::Prvalue;
    if (derived_prvalue) shape = ArgShape::Glvalue;
    // wave-d10 — an initializer that is a class PRVALUE of `cls` by its
    // spelling (`spelled_class_prvalue_conversion`): [dcl.init.general]
    // /16.6.1 makes this slot its result object, so no constructor is
    // selected HERE — the conversion's own lowering selected (and ran,
    // or for a trivial one had nothing to run) the one that built it.
    // For a class whose copy and move are both trivial that value is a
    // bitwise image of whatever it was built from, which `classify_arg`
    // cannot tell from a live object's image, so it was copied a second
    // time: `M b = static_cast<M>(static_cast<M&&>(a));` and `B s =
    // B(static_cast<D&&>(d));` with a deleted copy constructor were
    // refused "call to deleted constructor". A class with a non-trivial
    // copy or move never reaches here as an image of a conversion: its
    // conversion builds a `Construct`.
    if (shape == ArgShape::AliasImage && !derived_unsliced
        && !class_has_nontrivial_copy_or_move(cls)
        && spelled_class_prvalue_conversion(src)) {
        shape = ArgShape::Prvalue;
    }
    // #1370 — the whole of what a BY-VALUE class (one this funnel does
    // not pass by address) is doing past the shortcut: it has a DELETED
    // copy or move constructor, so the shortcut's bitwise store may be
    // an ill-formed initialisation, and this is the one place with both
    // the shape and the category in hand to ask WHICH constructor the
    // source selects. Two answers only — `Declined` (the node the
    // shortcut would have handed back, unchanged: the arms below all
    // yield a slot, and a by-value consumer cannot take one) and
    // `Refused` (the loud Placeholder / the C8 diagnostic).
    //
    // A PRVALUE selects no constructor at all ([dcl.init]/16.6.1: the
    // result object IS the destination), so it declines without asking
    // — `take(mk(42))`, `take(D{B{}, 42})` and the ternary of two such
    // prvalues are valid C++ that clang runs, and the round-1 shape of
    // this gate mis-lowered every one of them into an address.
    // Nor does a coroutine's result (`is_init_assign`).
    if (by_value_class) {
        if (shape != ArgShape::Prvalue && !src.is_init_assign) {
            // `f({static_cast<M&&>(x)})`, `return {{static_cast<M&&>(x)}};` (#3400): the list has
            // been read as the value of `x`, but its element says which constructor takes it.
            const Node& element = lone_element(written, true);
            const bool xvalue_in_list = shape == ArgShape::AliasImage && &element != &written && !const_source
                && argument_value_category(element, nullptr, st_, current_scope_) == refbind::Category::XValue;
            Function* pick = pick_copy_or_move_ctor(*raw, target, xvalue_in_list ? element : src,
                                                    static_cast<int>(xvalue_in_list ? ArgShape::Glvalue : shape),
                                                    peeled_ref_t, cat,
                                                    copy_init,
                                                    const_xvalue_cat);
            if (callable_select::is_deleted_function(pick)) {
                if (shape == ArgShape::AliasImage ? report_deleted_image
                                                  : report_deleted) {
                    report_deleted_ctor_pick(
                        into && into->ast_back ? *into->ast_back : src, *pick);
                }
                // #2800 — `Lvalue` here is also a `ConstRvalue` the entry
                // demoted (a const object selects the copy), as in
                // `copy_or_move_into_slot`'s #1403 reason.
                const bool copy_shape =
                    shape == ArgShape::AliasImage
                    || cat == InitCategory::Lvalue
                    || (cat != InitCategory::Rvalue
                        && value_category::is_lvalue_expr_shape(
                               src, member_proof_of(raw.get(), src)));
                std::string reason = tr.what;
                reason.append(cls->name);
                reason.append(copy_shape ? ": no callable copy constructor"
                                         : ": no callable move constructor");
                return OwnedValue(placeholder(src, reason), target, nullptr,
                                  OwnDecision::Refused, policy, kind);
            }
            // #3194 — the constructor selected is another one: `template
            // <class U> T(U&)` binds a non-const lvalue better than the
            // deleted `T(const T&)`, so the object is built by it, as for
            // a class with no deleted constructor (#2995 above). Not for a
            // prvalue of a derived class: the pick reads that xvalue as an
            // lvalue against `T(U&)`, where only `T(T&&)` is viable.
            if (shape == ArgShape::Glvalue && !derived_prvalue && pick
                && !ctor_is_own_copy_or_move(pick, cls)) {
                return build_by_value(/*materialise=*/false, vt, peeled_ref_t);
            }
        }
        return declined_by_value();
    }
    if (shape == ArgShape::Prvalue) {
        // #1050 B5 — a prvalue that names no slot of its own under a
        // NAMED destination: a by-value `Call`, whose callee builds the
        // return object and hands it back as a value — the binding
        // stores it in `into`, which is the elision already.
        if (into) {
            return OwnedValue(std::move(raw), target, nullptr,
                              OwnDecision::Elided, policy, kind);
        }
        // #1050 B4 — a prvalue CONDITIONAL (#1000): each arm computed
        // its result object in a registered temp of its own, and the
        // conditional as a whole names no single slot
        // (`prvalue_result_slot` answers null for a `Ternary`), so an
        // adopting consumer would read the chosen arm's slot out as an
        // image and then destroy that very slot at scope exit. Point
        // every arm at ONE slot (`elide_conditional_into_slot`, which
        // also revokes the arms' registrations and materialises a
        // by-value call arm into it) and yield that slot:
        // `ExprBlock{ VarDecl slot; ExprStmt(tern); read(slot) }`. An
        // arm the retargeting cannot reach (`ternary_arms_all_elidable`
        // false) makes the whole conditional an alias image of some
        // arm's temp — copied below, never handed out raw.
        //
        // An aggregate ELEMENT (`Q{c ? T(4) : T(3), 1}`, `new P{c ? t :
        // T(3), …}`) is that consumer too (C03 r2): before, the chosen
        // arm's registered temp was both destroyed at the end of the
        // full-expression AND the element's image, which the aggregate
        // destroyed again — and, since #1174 unwinds a partly built
        // aggregate, a later element that throws destroyed it a third
        // time. One slot the element owns (`ConsumerOwns`: unregistered)
        // makes the element the one owner on both paths; a conditional
        // whose arms cannot be retargeted is COPIED into the element's
        // slot below, its arms left to the full-expression.
        // So is a new-expression's object and a member's (or a
        // delegated-to object's) constructing store, `AssignRhs` under
        // `ConsumerOwns`: `new T(c ? T(4) : T(5))` and `: m(c ? T(7) :
        // throw 5)` build the chosen arm in the object, once. And the
        // exception object: `throw c ? T(1) : T(2)` destroyed the arm's
        // temporary at the throw and its image in the handler.
        const bool elide_cond = tr.elide_conditional
            || ((kind == ConsumerKind::AggregateElement
                 || kind == ConsumerKind::NewInit
                 || kind == ConsumerKind::ThrowObject
                 || kind == ConsumerKind::AssignRhs)
                && policy == SlotPolicy::ConsumerOwns);
        IrNode& built_by = prvalue_behind_commas(*raw);
        if (elide_cond && built_by.kind == IrKind::Ternary) {
            if (Variable* slot = elide_conditional_into_slot(
                    built_by, target, src, /*reg=*/policy == SlotPolicy::FullExpr)) {
                IrNodePtr blk = yield_conditional_slot(std::move(raw), slot, src);
                // An element's slot (`ConsumerOwns`) is read ONCE, as the
                // relocating read `as_value` makes of a bare `VarRef` tail
                // (`Variable::relocated_by_read`): the element IS the slot's
                // object, built in place when its storage is lent.
                if (policy != SlotPolicy::ConsumerOwns)
                    blk->children.back() = to_rvalue(std::move(blk->children.back()));
                slot->owned_by_funnel = true;
                return OwnedValue(std::move(blk), target, slot,
                                  OwnDecision::Elided, policy, kind);
            }
            IrNodePtr built = copy_or_move_into_slot(
                raw, target, src,
                static_cast<int>(ArgShape::AliasImage),
                /*reg=*/policy == SlotPolicy::FullExpr, tr.what, nullptr, cat,
                into, report_deleted_image, copy_init);
            if (!built || built->kind == IrKind::Placeholder) {
                return OwnedValue(std::move(built), target, nullptr,
                                  OwnDecision::Refused, policy, kind);
            }
            Variable* slot = built->var_ref;
            if (slot) slot->owned_by_funnel = true;
            return OwnedValue(std::move(built), target, slot,
                              OwnDecision::Constructed, policy, kind);
        }
        // [class.copy.elision]/1 — the prvalue's result object IS the
        // slot's object: no constructor runs. Under `ConsumerOwns` the
        // consumer (a field, an aggregate) becomes that object's one
        // owner, so the eager registration the prvalue builders stamp
        // on their result slot has to be revoked (#1012); under
        // `FullExpr` the enclosing frame stays the owner, and under
        // `ElidedInto` the registration stays for the ADOPTING consumer
        // to skip (B4: the return unwind's #460 stamp).
        Variable* slot = prvalue_result_slot(*raw);
        if (slot && policy == SlotPolicy::ConsumerOwns) unregister_temp(slot);
        if (slot) slot->owned_by_funnel = true;
        return OwnedValue(std::move(raw), target, slot, OwnDecision::Elided,
                          policy, kind);
    }
    // A glvalue, or a value image of one: the slot's object is a
    // DISTINCT one, constructed from the source. `reg` is the
    // `SlotPolicy` in its pre-B7 bool form — B7 replaces both with a
    // `FullExprFrame` carrying the policy itself.
    // #1050 B6 — a class passed by address for its DESTRUCTOR only has
    // no copy/move constructor to run: `copy_or_move_into_slot` answers
    // it by parking the bitwise copy in a slot. A consumer that copies
    // the bits ITSELF (an `Assign`, a `New` init, a VarDecl's binding)
    // gains nothing from that slot and nobody would destroy it, so those
    // rows decline and the store stays the implicit copy it already was.
    // B5 moved this test BELOW the Prvalue arm: it is about the COPY
    // stage only. A dtor-only PRVALUE (`D d = c ? gd : D(9);`, where the
    // lvalue arm was materialised into a slot of its own) is still
    // elided — its slot retargeted at the consumer's, the temp's
    // registration revoked — or one declaration would make two `D`
    // objects and run `~D` twice (`conditional_prvalue_lvalue_arm_
    // ownership`, check 70).
    // #1337 — but a class whose copy/move constructor is DELETED is not
    // "trivial for the purposes of calls" in the only sense that matters
    // here: there is no implicit copy to fall back on, so the decline
    // would turn an ill-formed initialisation into a silent bitwise
    // duplicate of an owned resource. Let the copy/move stage pick and
    // report instead.
    if (!tr.materialize_bitwise && !class_has_nontrivial_copy_or_move(cls)
        && !class_has_deleted_copy_or_move_ctor(cls)) {
        return OwnedValue(std::move(raw), target, nullptr,
                          OwnDecision::Declined, policy, kind);
    }
    // The derived prvalue's temporary: a registered slot of its own
    // class, so `~D` runs for it.
    if (derived_prvalue) raw = make_materialize(std::move(raw), vt, src);
    IrNodePtr built = copy_or_move_into_slot(
        raw, target, src, static_cast<int>(shape),
        /*reg=*/policy == SlotPolicy::FullExpr, tr.what, peeled_ref_t, cat,
        into,
        shape == ArgShape::AliasImage ? report_deleted_image : report_deleted,
        copy_init, const_xvalue_cat);
    if (!built || built->kind == IrKind::Placeholder) {
        return OwnedValue(std::move(built), target, nullptr,
                          OwnDecision::Refused, policy, kind);
    }
    Variable* slot = built->var_ref;
    if (slot) slot->owned_by_funnel = true;
    if (names_temporary && built->kind == IrKind::Materialize) built->bool_value = true;
    return OwnedValue(std::move(built), target, slot,
                      OwnDecision::Constructed, policy, kind);
}

IrNodePtr OwnedValue::release() { return std::move(node_); }

IrNodePtr OwnedValue::as_address(Lowerer& lw, const Node& src) {
    switch (decision_) {
        case OwnDecision::Refused:
            return std::move(node_);
        case OwnDecision::Declined:
            return lw.to_rvalue(std::move(node_));
        default:
            break;
    }
    // `Construct` + `var_ref` → `ExprBlock{ ExprStmt(Construct);
    // &tmp }` (bind_ref's #652 carve-out): the object is built in the
    // slot and its address is what the parameter takes. A
    // `Materialize` (the dtor-only bitwise copy) binds the same way,
    // and an ELIDED prvalue is materialised into a frame slot by
    // `bind_ref` if it does not already live in one.
    TypePtr addr_t = lw.module_->types.reference_to(target_, RefKind::LValue);
    return lw.bind_ref(std::move(node_), addr_t, src, Lowerer::RefBind::Initialise,
                       /*a class object, never a bit-field*/ nullptr);
}

IrNodePtr OwnedValue::as_value(Lowerer& lw, const Node& src) {
    switch (decision_) {
        case OwnDecision::Refused:
            return std::move(node_);
        case OwnDecision::Declined:
            // #1834 #1862 — a SCALAR slot (the only kind `own_into`
            // declines on its first row besides a trivially-copied
            // class): the value is stored AS the slot's type, so an
            // implicit arithmetic conversion — between categories
            // (`R r{3}` into a `double` field, `bool b{7}`) or between
            // floating types of another width (`R r{0.1}` into a `float`
            // field) — gets its Convert here, the one tail every value
            // consumer of the funnel shares (aggregate elements at block
            // / namespace scope, `new R{…}`, global array elements).
            return lw.promote_integral_if_needed(
                target_, lw.to_rvalue(std::move(node_)), src);
        case OwnDecision::Elided:
            // `(f(), T(1))` hands over what its right operand does.
            if (slot_ && policy_ == SlotPolicy::ConsumerOwns && node_)
                if (IrNodePtr* tail = comma_prvalue_tail(*node_)) {
                    OwnedValue right(std::move(*tail), target_, slot_, decision_, policy_, kind_);
                    *tail = right.as_value(lw, src);
                    return std::move(node_);
                }
            // w61 — a constructor call building the prvalue IN its
            // result slot, unregistered under `ConsumerOwns`: the
            // consumer takes that object, so the value form is the
            // Constructed one below — build, then the ONE relocating
            // read of the slot (`Variable::relocated_by_read`) — never
            // the image `Construct` yields of it.
            if (slot_ && policy_ == SlotPolicy::ConsumerOwns
                && !slot_->is_static && !slot_->is_thread_local
                && node_ && node_->kind == IrKind::Construct
                && node_->callee && node_->var_ref == slot_)
                break;
            // #2300 T7c-2c review r2 (R2-1) — the converting-constructor
            // route's prvalue (`convert_arg_via_ctor`: `ExprBlock{ VarDecl
            // slot; slot.T(args); slot }`) is the same object handed over:
            // its tail becomes the ONE relocating read of the slot, so the
            // consumer's store is that object (a lent destination builds
            // it in place), never a bitwise image of a slot nobody owns.
            if (slot_ && policy_ == SlotPolicy::ConsumerOwns
                && !slot_->is_static && !slot_->is_thread_local
                && node_ && node_->kind == IrKind::ExprBlock
                && !node_->children.empty() && node_->children.back()
                && node_->children.back()->kind == IrKind::VarRef
                && node_->children.back()->var_ref == slot_) {
                slot_->relocated_by_read = true;
                node_->children.back() = lw.to_rvalue(std::move(node_->children.back()));
                return std::move(node_);
            }
            return lw.to_rvalue(std::move(node_));
        default:
            break;
    }
    if (node_->kind == IrKind::Materialize) {
        // `Materialize` stores into the slot and yields the value.
        return std::move(node_);
    }
    // `ExprBlock{ ExprStmt(Construct); tmp }` — build, then read the
    // slot back as the consumer's value.
    Variable* tmp = slot_;
    // w61 — under `ConsumerOwns` nobody destroys the slot and the read
    // below is its only one: the consumer takes the OBJECT (see
    // `Variable::relocated_by_read`).
    if (tmp && policy_ == SlotPolicy::ConsumerOwns && !tmp->is_static
        && !tmp->is_thread_local)
        tmp->relocated_by_read = true;
    auto stmt = lw.make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(node_));
    auto read = lw.make_node(IrKind::VarRef, src);
    read->var_ref = tmp;
    read->type = target_;
    auto eb = lw.make_node(IrKind::ExprBlock, src);
    eb->type = target_;
    eb->children.push_back(std::move(stmt));
    eb->children.push_back(lw.to_rvalue(std::move(read)));
    return eb;
}

IrNodePtr Lowerer::init_by_value_param(IrNodePtr arg, TypePtr param_t,
                                       const Node& src, InitCategory cat) {
    // [expr.call]/7 + [class.copy.elision]/1, as parameters: the
    // parameter object is a temporary of the CALLER's full-expression
    // (`FullExpr`), and the callee's slot takes its ADDRESS
    // (D2'/#1004). Which constructor runs — lvalue → copy, xvalue →
    // move, an alias image → always a copy ([expr.cond]/4) — is the
    // funnel's `ArgShape`, read off `src` exactly as before.
    // #1403 — `cat` is `AsWritten` for every callsite that HAS an
    // argument AST; a synthesized argument states its category instead.
    OwnedValue owned = own_into(std::move(arg), param_t, src,
                                ConsumerKind::ByValueParam,
                                SlotPolicy::FullExpr, cat);
    return owned.as_address(*this, src);
}

// #1370 — the probe derivation and the pick of `copy_or_move_into_slot`,
// as ONE question: which copy/move constructor of `param_t` does this
// source select? Extracted so the funnel can ask it BEFORE it takes the
// bitwise shortcut for a class it does not pass by address — a class
// whose selected copy constructor is DELETED is not trivially copyable
// ([class.prop]/1 needs at least one eligible, non-deleted copy/move
// constructor), and the shortcut would otherwise store the bits.
// The cv of the object type `t` (a computed or declared type node) spells:
// through one reference, array extents, aliases and cv wrappers to a class
// name. `Unknown` when a step is not readable.
Lowerer::RefConst Lowerer::object_type_constness(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Const) return RefConst::Const;
            if (t->keyword_id == KeywordId::Volatile) return RefConst::Unknown;
        } else if (t->kind != NodeKind::ArrayType && t->kind != NodeKind::ReferenceType) {
            const Node* leaf = t->kind == NodeKind::QualifiedName
                                       && !t->children.empty()
                                   ? t->children.back().get() : t;
            if (leaf && leaf->kind == NodeKind::TemplateId && !leaf->children.empty())
                leaf = leaf->children[0].get();
            const Declaration* d = leaf ? leaf->resolved_decl : nullptr;
            if (!d) d = t->resolved_decl;
            const Node* an = d ? d->ast_node.get() : nullptr;
            if (!an) return RefConst::Unknown;
            if (an->kind == NodeKind::UsingAliasDecl && an->children.size() >= 2) {
                t = an->children[1].get();
                continue;
            }
            if (an->kind == NodeKind::TypedefDecl && !an->children.empty()) {
                t = an->children[0].get();
                continue;
            }
            if (an->kind == NodeKind::TemplateDecl && !an->children.empty())
                an = an->children.back().get();
            return an && an->kind == NodeKind::ClassDecl ? RefConst::NonConst
                                                         : RefConst::Unknown;
        }
        if (t->children.empty()) return RefConst::Unknown;
        t = t->children[0].get();
    }
    return RefConst::Unknown;
}

// `t` through its aliases and top-level cv, and through one reference.
static const Node* peel_to_shape(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        if ((t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType)
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) break;
        const Declaration* d = t->resolved_decl;
        if (!d && !t->children.empty() && t->children.back())
            d = t->children.back()->resolved_decl;
        const Node* an = d ? d->ast_node.get() : nullptr;
        if (an && an->kind == NodeKind::UsingAliasDecl && an->children.size() >= 2)
            t = an->children[1].get();
        else if (an && an->kind == NodeKind::TypedefDecl && !an->children.empty())
            t = an->children[0].get();
        else
            break;
    }
    return t;
}

static bool node_contains(const Node& tree, const Node* n) {
    if (&tree == n) return true;
    for (const auto& c : tree.children) {
        if (c && node_contains(*c, n)) return true;
    }
    return false;
}

// Contract in lower_internal.h.
const Field* Lowerer::member_field_by_type(const Node& e, bool& is_static) {
    if (const Field* f = ast_member_field(e)) return f;
    const Node& name = *e.children[1];
    if (name.kind != NodeKind::NameRef) return nullptr;
    const NodePtr bt = infer_type(*e.children[0], st_, current_scope_, &reg_);
    const Node* k = peel_to_shape(bt.get());
    if (k && e.punct_id == PunctuatorId::Arrow) {
        if (k->kind != NodeKind::PointerType || k->children.empty()) return nullptr;
        k = peel_to_shape(k->children[0].get());
    }
    if (!k || object_type_constness(k) == RefConst::Unknown) return nullptr;
    const TypePtr t = lower_type(*k);
    if (!t || t->kind != TypeKind::Struct || !t->class_def) return nullptr;
    for (const Field& f : t->class_def->fields) {
        if (f.name == name.text) return &f;
    }
    is_static = t->class_def->bases.empty();
    // `this->m` with an `m` of a base (#3320): its slot is in that of the base.
    std::vector<std::size_t> path;
    bool ambiguous = false;
    if (is_static || !find_field(t->class_def, name.text, path, ambiguous) || ambiguous) return nullptr;
    const Class* in = t->class_def;
    const Field* f = nullptr;
    for (const std::size_t at : path) {
        // The first step is one of the complete object, the others of a base in it.
        if (!in || at >= (f ? in->nv_fields : in->fields).size()) return nullptr;
        f = &(f ? in->nv_fields : in->fields)[at];
        in = f->type && f->type->kind == TypeKind::Struct ? f->type->class_def : nullptr;
    }
    return f && f->name == name.text ? f : nullptr;
}

// Contract in lower_internal.h.
bool Lowerer::through_deduced_return(const Node& e, int depth) {
    if (depth > 16) return true;
    auto operand = [&](std::size_t i) {
        return i < e.children.size() && e.children[i]
            && through_deduced_return(*e.children[i], depth + 1);
    };
    auto deduced = [&](const Node* fn) {
        return fn && (fn->kind == NodeKind::FuncDef || fn->kind == NodeKind::FuncDecl)
            && !fn->children.empty() && fn->children[0]
            && (st_.deduced_returns.count(fn)
                || type_has_auto_placeholder(*fn->children[0]));
    };
    // Any member function `name` of the class of `obj` or of its bases: the
    // overload the call selects is not asked for.
    auto member_deduced = [&](const Node& obj, std::string_view name) {
        const NodePtr ot = infer_type(obj, st_, current_scope_, &reg_);
        const Node* k = peel_to_shape(ot.get());
        if (k && k->kind == NodeKind::PointerType && !k->children.empty())
            k = peel_to_shape(k->children[0].get());
        const TypePtr t = k ? lower_type(*k) : nullptr;
        if (!t || t->kind != TypeKind::Struct || !t->class_def) return false;
        std::vector<const Class*> todo{t->class_def};
        for (std::size_t i = 0; i < todo.size() && i < 256; ++i) {
            for (const Function* m : todo[i]->methods) {
                if (m && m->name == name && deduced(m->ast_back)) return true;
            }
            for (const Class* b : todo[i]->bases) {
                if (b) todo.push_back(b);
            }
        }
        return false;
    };
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return operand(0);
        case NodeKind::CommaExpr:
            return !e.children.empty() && operand(e.children.size() - 1);
        case NodeKind::TernaryExpr:
            return operand(1) || operand(2);
        case NodeKind::NameRef:
        case NodeKind::TemplateId:
        case NodeKind::QualifiedName: {
            const Declaration* d = e.resolved_decl;
            if (!d && !e.children.empty() && e.children.back())
                d = e.children.back()->resolved_decl;
            const Node* an = d ? d->ast_node.get() : nullptr;
            if (!an) return false;
            if (d->kind == DeclKind::Function) return deduced(an);
            if (an->kind == NodeKind::StructuredBindingDecl)
                return !an->children.empty() && an->children.back()
                    && through_deduced_return(*an->children.back(), depth + 1);
            return an->kind == NodeKind::VarDecl && an->children.size() >= 3
                && an->children[2]
                && through_deduced_return(*an->children[2], depth + 1);
        }
        case NodeKind::MemberAccess: {
            if (e.children.size() < 2 || !e.children[0] || !e.children[1]) return false;
            const Declaration* d = e.children[1]->resolved_decl;
            return operand(0) || (d && deduced(d->ast_node))
                || (e.punct_id == PunctuatorId::Arrow
                    && member_deduced(*e.children[0], "operator->"))
                || member_deduced(*e.children[0], e.children[1]->text);
        }
        case NodeKind::SubscriptExpr:
            return operand(0)
                || (!e.children.empty() && e.children[0]
                    && member_deduced(*e.children[0], "operator[]"));
        case NodeKind::UnaryOp:
            return operand(0)
                || (e.punct_id == PunctuatorId::Star && !e.children.empty()
                    && e.children[0] && member_deduced(*e.children[0], "operator*"));
        case NodeKind::BinaryOp:
            return operand(0);
        case NodeKind::CallExpr: {
            if (e.children.empty() || !e.children[0]) return false;
            return operand(0) || member_deduced(*e.children[0], "operator()");
        }
        default:
            return false;
    }
}

// Contract in lower_internal.h.
Lowerer::RefConst Lowerer::source_constness(const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1 && e.children[0])
        return source_constness(*e.children[0]);
    if (e.kind == NodeKind::CommaExpr && !e.children.empty() && e.children.back())
        return source_constness(*e.children.back());
    if (e.kind == NodeKind::TernaryExpr && e.children.size() == 3
        && e.children[1] && e.children[2]) {
        const RefConst a = source_constness(*e.children[1]);
        const RefConst b = source_constness(*e.children[2]);
        if (a == RefConst::Unknown || b == RefConst::Unknown) return RefConst::Unknown;
        return a == RefConst::Const ? a : b;
    }
    NodePtr ty = infer_type(e, st_, current_scope_, &reg_);
    RefConst typed = object_type_constness(ty.get());
    if (typed == RefConst::Unknown && ty) {
        // `element_type&`, `tuple_element_t<1, P>&`: what the alias stands for (#3320).
        reduce_inferred_operand_type(ty, st_);
        typed = object_type_constness(ty.get());
    }
    if (typed == RefConst::Const) return typed;
    if (typed == RefConst::Unknown) {
        return argument_is_const(e, {}) ? RefConst::Const : RefConst::Unknown;
    }
    if (through_deduced_return(e)) return RefConst::Unknown;
    // `infer_type` answers with the declared type of a member, not with the
    // cv its object adds ([expr.ref]/6): a type computed from an operand
    // holds only where the operand's own reading agrees.
    auto operand_read_right = [&](const Node& o) {
        const NodePtr ot = infer_type(o, st_, current_scope_, &reg_);
        const RefConst t = object_type_constness(ot.get());
        return t != RefConst::Unknown && source_constness(o) == t;
    };
    auto pointee = [&](const Node& written) {
        const Node* p = &written;
        while (p->kind == NodeKind::ParenExpr && p->children.size() == 1 && p->children[0])
            p = p->children[0].get();
        const Node& ptr = *p;
        if (ptr.kind == NodeKind::UnaryOp && ptr.punct_id == PunctuatorId::Amp
            && !ptr.children.empty() && ptr.children[0]) {
            return source_constness(*ptr.children[0]);
        }
        if (ptr.kind != NodeKind::ThisExpr) {
            const NodePtr pt = infer_type(ptr, st_, current_scope_, &reg_);
            const Node* k = peel_to_shape(pt.get());
            if (k && k->kind == NodeKind::PointerType && !k->children.empty())
                return object_type_constness(k->children[0].get());
        }
        const int c = ast_pointer_deref_const(ptr);
        return c < 0 ? RefConst::Unknown : c ? RefConst::Const : RefConst::NonConst;
    };
    const bool is_ref = ty->kind == NodeKind::ReferenceType;
    const Class* const in = current_fn_ ? current_fn_->owning_class : nullptr;
    switch (e.kind) {
        case NodeKind::NameRef: {
            const Declaration* d = e.resolved_decl;
            if (!d || d->kind != DeclKind::Variable) break;
            const bool in_closure = in && in->name.substr(0, 8) == "__lambda";
            const bool member = d->owning_scope
                && d->owning_scope->kind == ScopeKind::Class && !d->is_static_member;
            if (member) {
                if (!in || in_closure) break;
                if (!is_ref && !d->is_mutable_member && current_fn_->is_const_method)
                    return RefConst::Const;
                return typed;
            }
            if (in_closure && !is_ref) {
                // A copy captured by a non-mutable closure is const in its
                // body ([expr.prim.id.unqual]/3).
                for (const Field& f : in->fields) {
                    if (f.name != e.text) continue;
                    if (f.type && f.type->kind == TypeKind::Reference) break;
                    if (!d->ast_node || !current_fn_->ast_back) return RefConst::Unknown;
                    if (!node_contains(*current_fn_->ast_back, d->ast_node)
                        && current_fn_->is_const_method)
                        return RefConst::Const;
                    break;
                }
            }
            return argument_is_const(e, {}) ? RefConst::Unknown : typed;
        }
        case NodeKind::MemberAccess: {
            if (e.children.size() < 2 || !e.children[0] || !e.children[1]) break;
            const Declaration* fd = e.children[1]->resolved_decl;
            bool is_static = false;
            const Field* fld = fd ? nullptr : member_field_by_type(e, is_static);
            if (is_static) return typed;
            if (!fd && !fld) break;
            if (is_ref || (fd && (fd->is_mutable_member || fd->is_static_member))
                || (fld && fld->is_mutable)) {
                return typed;
            }
            return e.punct_id == PunctuatorId::Arrow ? pointee(*e.children[0])
                                                     : source_constness(*e.children[0]);
        }
        case NodeKind::SubscriptExpr:
        case NodeKind::UnaryOp: {
            if (e.children.empty() || !e.children[0]) break;
            const Node& o = *e.children[0];
            if (e.kind == NodeKind::UnaryOp) {
                if (e.punct_id != PunctuatorId::Star) break;
                if (o.kind == NodeKind::ThisExpr) return pointee(o);
            }
            const NodePtr ot = infer_type(o, st_, current_scope_, &reg_);
            const Node* const k = peel_to_shape(ot.get());
            if (k && k->kind == NodeKind::PointerType) return typed;
            if (k && k->kind == NodeKind::ArrayType) return source_constness(o);
            if (operand_read_right(o)) return typed;
            break;
        }
        case NodeKind::CallExpr: {
            if (e.children.empty() || !e.children[0]) break;
            const Node& c = *e.children[0];
            if (c.kind == NodeKind::NameRef || c.kind == NodeKind::QualifiedName || c.kind == NodeKind::TemplateId) {
                const Declaration* d = c.resolved_decl;
                if (!d && !c.children.empty() && c.children.back())
                    d = c.children.back()->resolved_decl;
                const bool member = d && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class && !d->is_static_member;
                if (d && !member) return typed;
                break;
            }
            if (c.kind != NodeKind::MemberAccess || c.children.empty() || !c.children[0])
                break;
            if (c.punct_id != PunctuatorId::Arrow && operand_read_right(*c.children[0]))
                return typed;
            break;
        }
        case NodeKind::BinaryOp: {   // `h.*pm`, `p->*pm`
            if (e.children.size() != 2 || !e.children[0] || e.resolved_decl) break;
            if (e.punct_id == PunctuatorId::DotStar) return source_constness(*e.children[0]);
            if (e.punct_id == PunctuatorId::ArrowStar) return pointee(*e.children[0]);
            break;
        }
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
        case NodeKind::QualifiedName:
            return argument_is_const(e, {}) ? RefConst::Unknown : typed;
        default:
            break;
    }
    return RefConst::Unknown;
}

// Contract in lower_internal.h.
bool Lowerer::source_provably_rvalue(const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1 && e.children[0])
        return source_provably_rvalue(*e.children[0]);
    const NodePtr t = infer_type(e, st_, current_scope_, &reg_);
    if (!t) return false;
    if (e.kind == NodeKind::MemberAccess) {   // [expr.ref]/6
        if (e.punct_id == PunctuatorId::Arrow || e.children.size() < 2
            || !e.children[0] || t->kind == NodeKind::ReferenceType) {
            return false;
        }
        bool is_static = false;
        const Field* const f = member_field_by_type(e, is_static);
        return f && f->type && f->type->kind != TypeKind::Reference
            && source_provably_rvalue(*e.children[0]);
    }
    if (t->kind == NodeKind::ReferenceType)
        return t->punct_id == PunctuatorId::LogicalAnd
            && (e.kind == NodeKind::CallExpr || e.kind == NodeKind::NamedCast
                || e.kind == NodeKind::CastExpr);
    return e.kind == NodeKind::CallExpr
        && object_type_constness(t.get()) != RefConst::Unknown;
}

// Contract in lower_internal.h.
Function* Lowerer::copy_ctor_by_source_constness(
        Class* cls, const Function* picked,
        const std::function<RefConst()>& source) {
    Function* of_const = nullptr;
    Function* of_nonconst = nullptr;
    for (Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls
            || m->is_template_instance || m->params.size() < 2
            || !m->params[1] || !callable_select::ctor_accepts_arity(*m, 1)) {
            continue;
        }
        TypePtr p = m->params[1]->type;
        if (!p || p->kind != TypeKind::Reference || p->ref_is_rvalue
            || !p->pointee || p->pointee->kind != TypeKind::Struct
            || p->pointee->class_def != cls) {
            continue;
        }
        const RefConst c =
            object_type_constness(declared_type_node(m->params[1]->ast_back));
        if (c == RefConst::Unknown) return nullptr;
        Function*& slot = c == RefConst::NonConst ? of_nonconst : of_const;
        if (slot) return nullptr;
        slot = m;
    }
    if (!of_const || !of_nonconst
        || (picked && picked != of_const && picked != of_nonconst)) {
        return nullptr;
    }
    const RefConst c = source();
    if (c == RefConst::Unknown) return nullptr;
    return c == RefConst::NonConst ? of_nonconst : of_const;
}

// Contract in lower_internal.h.
Lowerer::InitCtorPick Lowerer::constructor_for_object(Class* cls, TypePtr probe, const IrNode& arg, const Node& argument,
                                                      bool copy_init, bool as_xvalue) {
    const bool ordinary = !class_has_ctor_template_candidates(cls)
        && std::all_of(cls->methods.begin(), cls->methods.end(), [&](const Function* m) {
               if (!m || !m->is_constructor || !callable_select::ctor_accepts_arity(*m, 1)) return true;
               const TypePtr p = m->params.size() > 1 && m->params[1] ? m->params[1]->type : TypePtr{};
               return p && p->kind == TypeKind::Reference && p->pointee && p->pointee->kind == TypeKind::Struct
                   && p->pointee->class_def == cls && !m->is_explicit
                   && object_type_constness(declared_type_node(m->params[1]->ast_back))
                          != (p->ref_is_rvalue ? RefConst::Const : RefConst::NonConst);
           });
    if (ordinary) return {};
    Node given;
    given.kind = NodeKind::ArgList;
    given.start_loc = argument.start_loc;
    given.end_loc = argument.end_loc;
    const TypePtr lowered = arg.type && arg.type->kind == TypeKind::Reference ? arg.type->pointee : arg.type;
    const Scope* const scope = st_.scope_for(cls->ast_back);
    NodePtr type = infer_type(argument, st_, current_scope_, &reg_);
    const bool base_taken_out = lowered && lowered->kind == TypeKind::Struct && lowered->class_def == cls && type
        && scope && scope->owning_decl && class_decl_for_type(*type, st_, current_scope_, &reg_) != scope->owning_decl;
    const auto category = as_xvalue ? refbind::Category::XValue
                                    : argument_value_category(argument, type.get(), st_, current_scope_);
    if (!base_taken_out && type && lowered && lowered->class_def == cls && category != refbind::Category::Unknown) {
        const bool rvalue = category != refbind::Category::LValue;
        InitCtorPick exact;
        if (source_constness(argument) == (rvalue ? RefConst::NonConst : RefConst::Const))
            exact.ctor = ctor_of_exact_object(*cls, rvalue, !rvalue, copy_init);
        if (exact.ctor) return exact;
    }
    // (The types here do not say `const`: a `C(C&&)` takes no `const D`.)
    const auto moves_const_object = [&](const InitCtorPick& pick) {
        const TypePtr p = pick.ctor && pick.ctor->params.size() > 1 && pick.ctor->params[1] ? pick.ctor->params[1]->type : TypePtr{};
        return p && p->kind == TypeKind::Reference && p->ref_is_rvalue && source_constness(argument) == RefConst::Const
            && object_type_constness(declared_type_node(pick.ctor->params[1]->ast_back)) == RefConst::NonConst;
    };
    if (base_taken_out && !class_has_ctor_template_candidates(cls)) {
        // What takes no `C` has been asked before the `C` was taken out of the `D`: the argument is a `C` as `const` as it.
        NodePtr base = std::make_unique<Node>();
        base->kind = NodeKind::NameRef;
        base->text = scope->owning_decl->name;
        base->resolved_decl = scope->owning_decl;
        if (object_type_constness(type.get()) == RefConst::Const) {
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->children.push_back(std::move(base));
            base = std::move(cv);
        }
        if (category == refbind::Category::LValue) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = PunctuatorId::Amp;
            ref->children.push_back(std::move(base));
            base = std::move(ref);
        }
        given.children.push_back(declval_expression(*base));
    } else if (base_taken_out) {
        // A template takes the object that is written, a `D`, and not the `C` in it.
        const TypePtr whole = lower_type(*type);
        const TypePtr object = whole && whole->kind == TypeKind::Reference ? whole->pointee : whole;
        if (!object || object->kind != TypeKind::Struct) return {};
        if (as_xvalue) given.children.push_back(declval_expression(*type));
        else given.children.push_back(deep_copy(argument));
        const InitCtorPick chosen = select_init_ctor(
            cls, std::vector<TypePtr>{as_xvalue || category == refbind::Category::XValue
                                          ? module_->types.reference_to(object, RefKind::RValue)
                                      : probe && probe->kind == TypeKind::Reference
                                          ? module_->types.reference_to(object, probe->ref_is_rvalue ? RefKind::RValue : RefKind::LValue) : object},
            std::vector<const IrNode*>{&arg}, given, argument, copy_init ? ConvInit::Copy : ConvInit::Direct,
            /*forwarding_tiebreak=*/true, /*check_access=*/false, /*quiet=*/true);
        const TypePtr p = chosen.ctor && chosen.ctor->params.size() > 1 && chosen.ctor->params[1] ? chosen.ctor->params[1]->type : TypePtr{};
        const TypePtr taken = p && p->kind == TypeKind::Reference ? p->pointee : p;
        if (!taken || taken->kind != TypeKind::Struct || taken->class_def != cls || chosen.ctor->is_template_instance) return {};
        return moves_const_object(chosen) ? InitCtorPick{} : chosen;
    } else if (as_xvalue) {
        if (!type) return {};
        given.children.push_back(declval_expression(*type));
    } else {
        given.children.push_back(deep_copy(argument));
    }
    InitCtorPick chosen = select_init_ctor(cls, std::vector<TypePtr>{probe}, std::vector<const IrNode*>{&arg}, given, argument,
                                           copy_init ? ConvInit::Copy : ConvInit::Direct, /*forwarding_tiebreak=*/true,
                                           /*check_access=*/false, /*quiet=*/true);
    if (base_taken_out && moves_const_object(chosen)) {
        chosen = InitCtorPick{};
        chosen.ctor = ctor_of_exact_object(*cls, /*rvalue=*/true, /*is_const=*/true, copy_init);
    }
    return chosen;
}

Function* Lowerer::pick_copy_or_move_ctor(const IrNode& arg, TypePtr param_t,
                                          const Node& written, int shape_i,
                                          TypePtr peeled_ref_t,
                                          InitCategory cat, bool copy_init,
                                          bool const_xvalue_cat, bool* converts) {
    Class* cls = param_t->class_def;
    // `{x}` is an argument of its own for the constructors, but it means `x`.
    const Node& src = lone_element(written, true);
    const ArgShape shape = static_cast<ArgShape>(shape_i);
    const bool force_copy = shape == ArgShape::AliasImage;
    const value_category::MemberProof mproof = member_proof_of(&arg, src);
    TypePtr probe;
    if (force_copy) {
        probe = param_t;
    } else if (cat == InitCategory::Rvalue) {
        // #1050 B4 — [class.copy.elision]/3, decided by the consumer
        // and passed in: the first overload-resolution round treats
        // the named automatic object as an rvalue. `pick_constructor`
        // spells that with a `Reference(Struct)` probe (bare `Struct`
        // = lvalue, #592) and falls back to the copy ctor by itself
        // when the class has no move ctor — the standard's second
        // round.
        probe = module_->types.reference_to(param_t, RefKind::RValue);
    } else if (cat == InitCategory::Lvalue) {
        // #1403 — the mirror of the arm above, and the same spelling
        // convention (#592: a bare `Struct` probe is the LVALUE one,
        // which `ctor_param_score` scores `const X&` for and `X&&`
        // against). Stated by the consumer for a source with no
        // argument AST: the memberwise COPY assignment's subobject,
        // whose by-value `operator=(X)` parameter must be
        // copy-constructed even where `src` (the class declaration)
        // classifies as nothing at all.
        probe = param_t;
    } else if (peeled_ref_t && peeled_ref_t->kind == TypeKind::Reference) {
        // #1050 B3 r2 — `own_into` peeled a forwarded `&`/`&&` off
        // this node, so the CATEGORY is the type it peeled, not
        // `arg.type` (which is now the referred-to variable's own
        // declared type: `T&` for a reference parameter, which scores
        // the copy ctor above the move ctor in `ctor_param_score`).
        // Re-expressed over the SLOT's type rather than passed
        // through, because `slice_to_base_subobject` may since have
        // narrowed a DERIVED source and `cls`'s own constructors are
        // what `pick_constructor` is about to be asked for.
        probe = ctor_pick_arg_type(
            src, module_->types.reference_to(param_t,
                                             peeled_ref_t->ref_is_rvalue
                                                 ? RefKind::RValue
                                                 : RefKind::LValue),
            mproof);
    } else if (arg.type && arg.type->kind == TypeKind::Reference) {
        probe = ctor_pick_arg_type(src, arg.type, mproof);
    } else {
        // #1129 — the row `pair<K, unique_ptr<V>>::pair(const pair& p)
        // : second(p.second)` lands on, and the row `makeW(3).m` lands
        // on: both are bare-`Struct` glvalues, and only the source
        // AST's category tells the const LVALUE (which binds to
        // `const T&` only, so a DELETED copy constructor is the loud
        // refusal below) from the XVALUE member of a prvalue (which
        // moves). `mproof` is what makes `ctor_pick_arg_type` able to
        // answer the second one.
        probe = ctor_pick_arg_type(
            src, module_->types.reference_to(param_t, RefKind::RValue),
            mproof);
    }
    // wave-d10 — the source as the DERIVED class it is (`mk()` for `D
    // mk()`, a derived glvalue the slice could not narrow), category
    // kept: what the full overload resolution below is asked with.
    TypePtr derived_probe = nullptr;
    if (probe && !force_copy) {
        TypePtr pc = probe->kind == TypeKind::Reference ? probe->pointee
                                                         : probe;
        TypePtr ac = arg.type && arg.type->kind == TypeKind::Reference
                         ? arg.type->pointee
                         : arg.type;
        TypePtr dc = nullptr;
        if (pc && pc->kind == TypeKind::Struct && pc->class_def
            && pc->class_def != cls) {
            dc = pc;
        } else if (ac && ac->kind == TypeKind::Struct && ac->class_def
                   && ac->class_def != cls) {
            dc = ac;
        }
        // wave-d10 r2 — "derived" is the source's STATIC type, which the
        // IR type above is not where a cast decided it: an upcast to a
        // base reference lowers to the derived object itself
        // (`static_cast<B&>(d)` is `(VarRef d)` typed `D`), and a
        // source whose static type is `B` selects `B`'s own copy / move
        // constructor whatever object it names. An explicit cast at the
        // top of the source (`source_cast_class`) is the static type;
        // so is a forwarded reference the funnel peeled off the node.
        TypePtr cast_t = nullptr;
        if (source_cast_class(src, cast_t, 0)) {
            dc = cast_t && cast_t->class_def != cls ? cast_t : nullptr;
        } else if (dc && conditional_of_mixed_classes(arg)) {
            dc = nullptr;
        } else if (dc && peeled_ref_t
                   && peeled_ref_t->kind == TypeKind::Reference
                   && peeled_ref_t->pointee
                   && peeled_ref_t->pointee->kind == TypeKind::Struct
                   && peeled_ref_t->pointee->class_def
                   && peeled_ref_t->pointee->class_def != dc->class_def) {
            dc = peeled_ref_t->pointee->class_def != cls
                     ? peeled_ref_t->pointee
                     : nullptr;
        }
        // (`slice_to_base_subobject` has taken the `C` out of the `D` already, for a constructor that takes a `C`.)
        const bool narrowed = ac && ac->kind == TypeKind::Struct && ac->class_def == cls;
        if (dc && !narrowed && callable_select::class_is_base_of(cls, dc->class_def)) {
            derived_probe =
                probe->kind == TypeKind::Reference
                    ? module_->types.reference_to(
                          dc, probe->ref_is_rvalue ? RefKind::RValue
                                                   : RefKind::LValue)
                    : dc;
        }
    }
    // #1050 B4 (round 3) — the probe may still spell a DERIVED class
    // (a derived glvalue the slice could not narrow): re-express it
    // over the slot's own class, category kept, so `cls`'s copy/move
    // constructor is what is asked for and `pass_arg` below binds the
    // derived object to that constructor's base-reference parameter.
    if (probe) {
        TypePtr pc = probe->kind == TypeKind::Reference ? probe->pointee
                                                         : probe;
        if (pc && pc->kind == TypeKind::Struct && pc->class_def
            && pc->class_def != cls) {
            probe = probe->kind == TypeKind::Reference
                        ? module_->types.reference_to(param_t, RefKind::RValue)
                        : param_t;
        }
    }
    // The resolution that `C c(e);` asks: with the argument as it is written, for the scorer knows neither the
    // `const` of an object nor its category where a parameter is a base of the class: of `C(C&)` and `C(B)` only
    // the second takes a `const C` ([over.match.ctor]).
    const Node* argument = &src;
    while (argument->children.size() == 1 && argument->children[0]
           && (argument->kind == NodeKind::ParenExpr || argument->kind == NodeKind::InitList
               || argument->kind == NodeKind::ReturnStmt || argument->kind == NodeKind::CoReturnStmt
               || argument->kind == NodeKind::ThrowExpr))
        argument = argument->children[0].get();
    // (Of `C c{{e}}` the argument is a list, which no template takes.)
    if (!force_copy && written.kind != NodeKind::InitList && (cat != InitCategory::Lvalue || const_xvalue_cat)) {
        const InitCtorPick chosen = constructor_for_object(cls, derived_probe ? derived_probe : probe, arg, *argument,
                                                           copy_init, cat == InitCategory::Rvalue || const_xvalue_cat);
        if (chosen.ctor) {
            if (converts) *converts = chosen.needs_conversion;
            return chosen.ctor;
        }
    }
    const SemanticBindingVeto veto = force_copy ? SemanticBindingVeto{}
        : binding_veto(std::vector<const Node*>{argument}, std::vector<const IrNode*>{&arg}, cat);
    const auto pick = [&](TypePtr of, bool allow_explicit) {
        return callable_select::pick_constructor_by_types(
            module_->target.info, cls, std::vector<TypePtr>{of}, /*allow_udc=*/false, allow_explicit,
            /*arg_is_null=*/nullptr, /*arg_brace_elems=*/nullptr, /*arg_is_const=*/nullptr,
            force_copy || cat == InitCategory::Lvalue ? nullptr : &veto);
    };
    Function* ctor = pick(derived_probe ? derived_probe : probe, /*allow_explicit=*/true);
    if (!ctor) ctor = pick_constructor(cls, std::vector<TypePtr>{probe});
    // #1400 — `C(C&)` beside `C(const C&)`, one IR parameter type.
    // An rvalue binds only the second. `cat == Lvalue` is a source with no
    // argument AST, so nothing is known of its cv.
    auto source_reading = [&]() -> RefConst {
        if (init_category_is_xvalue(cat)) return RefConst::Const;
        if (cat != InitCategory::AsWritten || !probe) return RefConst::Unknown;
        if (value_category::is_lvalue_expr_shape(src, mproof))
            return source_constness(src);
        const bool rvalue = !force_copy
            && (source_provably_rvalue(src)
                || (peeled_ref_t && peeled_ref_t->kind == TypeKind::Reference
                    && peeled_ref_t->ref_is_rvalue)
                || (arg.type && arg.type->kind == TypeKind::Reference
                    && arg.type->ref_is_rvalue));
        return rvalue ? RefConst::Const : RefConst::Unknown;
    };
    if (Function* f = copy_ctor_by_source_constness(cls, ctor, source_reading))
        ctor = f;
    // #2962 — [over.match.ctor]/1 and [over.match.copy]/1: a
    // COPY-initialisation (`T t = e;`, a by-value argument, a return, a
    // throw operand) considers the CONVERTING constructors only, so an
    // `explicit T(const T&)` is no candidate there. Re-pick without the
    // explicit ones; with none left, a constructor template is the only
    // candidate (`template<class U> T(const U&)`, U = T) — taken when
    // it provably binds the source (`copy_init_ctor_template_only`),
    // otherwise the explicit pick stays (the program is ill-formed then
    // or the template is guarded; neither is decided here).
    bool explicit_excluded = false;
    if (copy_init && ctor && ctor->is_explicit && !force_copy) {
        Function* const conv = pick(derived_probe ? derived_probe : probe, /*allow_explicit=*/false);
        if (conv) {
            ctor = conv;
        } else if (!ctor_is_own_copy_or_move(ctor, cls)) {
            ctor = nullptr;   // `explicit C(const D&)`: the implicit copy, a trivial one, takes the `C` out of the `D`
        } else if (cat != InitCategory::Lvalue) {
            Node holder;
            holder.kind = NodeKind::ArgList;
            holder.start_loc = src.start_loc;
            holder.end_loc = src.end_loc;
            holder.children.push_back(deep_copy(written));
            if (Function* tf = copy_init_ctor_template_only(
                    cls, holder, &arg, src,
                    const_xvalue_cat ? InitCategory::ConstRvalue : cat)) {
                ctor = tf;
                explicit_excluded = true;
            }
        }
    }
    // #2938 — an XVALUE of `const T` binds a declared `T(const T&&)`
    // better than the copy constructor ([over.ics.rank]/3.2.3), but the
    // cv-less probe above spells it as an lvalue (#648, so `T(T&&)`
    // never binds it). Asked of the source here: the implicit-move
    // category of a const entity (`const_xvalue_cat`, which `own_into`
    // folded to `Lvalue` before this stage), or an expression that is
    // an xvalue and const (`static_cast<const T&&>(a)`, `std::move(ca)`).
    if (!force_copy && !explicit_excluded
        && (const_xvalue_cat
            || (cat == InitCategory::AsWritten
                && !value_category::is_lvalue_expr_shape(src, mproof)
                && argument_is_const(src, mproof)))) {
        ctor = prefer_const_rvalue_ctor(cls, ctor,
                                          /*allow_explicit=*/!copy_init);
    }
    // #1116 — copy-initialisation from ONE object of the class is still
    // overload resolution over ALL its constructors ([dcl.init.general]
    // /16.6.2, [over.match.ctor]), templates included: `Fwd g = f;` with
    // `template<class X> Fwd(X&&)` runs the template for a non-const
    // lvalue (X = Fwd&, /3.2.6), and `M b = static_cast<M&&>(a);` beside
    // a deleted `M(const M&)` runs `M(U&&)` (/3.2.3). An image, and a
    // synthesized source with no expression (`Lvalue`), keep the pick;
    // explicit constructors are no candidates here.
    if (!force_copy && !explicit_excluded && cat != InitCategory::Lvalue
        && callable_select::class_declares_ctor_template(cls)) {
        Node holder;
        holder.kind = NodeKind::ArgList;
        holder.start_loc = src.start_loc;
        holder.end_loc = src.end_loc;
        holder.children.push_back(deep_copy(written));
        ctor = prefer_self_ctor_template(cls, ctor, src, cat, holder, src,
                                         /*allow_explicit=*/false);
    }
    // wave-d10 — and from an object of a DERIVED class it is overload
    // resolution with that argument, not with its base subobject
    // ([dcl.init.general]/16.6.2 names both; [over.ics.rank]/4.4): a
    // constructor taking the derived class itself (`B(D&&)`, `B(const
    // D&)`) binds it by identity and beats the copy / move constructor's
    // derived-to-base Conversion, and so does a constructor template
    // deducing it (`template<class T> B(T&&)`, T = D). Only the copy /
    // move pick above was ever asked, re-expressed over `cls`, so `B b =
    // mk();` ran `B(B&&)` where `B b{mk()}` ran the better one. Taken
    // only when the answer is a constructor of a class between the two
    // (or the derived class) or a template instance: anything else
    // stays the copy / move pick.
    if (derived_probe && !explicit_excluded) {
        TypePtr dc = derived_probe->kind == TypeKind::Reference
                         ? derived_probe->pointee
                         : derived_probe;
        if (callable_select::class_declares_ctor_template(cls)) {
            Node holder;
            holder.kind = NodeKind::ArgList;
            holder.start_loc = src.start_loc;
            holder.end_loc = src.end_loc;
            holder.children.push_back(deep_copy(written));
            if (ctor) {
                ctor = prefer_better_ctor_template(
                    cls, ctor, std::vector<TypePtr>{derived_probe},
                    /*arg_is_null=*/nullptr, holder, src,
                    /*allow_explicit=*/!copy_init);
            } else {
                ctor = derived_ctor_template_over_implicit(
                    cls, dc->class_def, holder, src, cat,
                    /*allow_explicit=*/!copy_init);
            }
        }
    }
    return ctor;
}

// The D2 copy/move stage of `own_into`, and since #1050 B2 its only
// caller: construct `arg` — a glvalue or an alias image of class
// `param_t` — into a fresh slot with the constructor its value category
// selects. Returns the `Construct` (or the `Materialize` of a dtor-only
// bitwise copy), both carrying `var_ref` = the slot, or a Placeholder
// prefixed with `what` when the copy/move cannot run. `reg` is
// `SlotPolicy` in its pre-B7 bool form: `FullExpr` registers the slot
// with the enclosing full-expression frame, `ConsumerOwns` leaves it to
// the field that takes the value.
IrNodePtr Lowerer::copy_or_move_into_slot(IrNodePtr& arg, TypePtr param_t,
                                          const Node& src, int shape_i,
                                          bool reg, const char* what,
                                          TypePtr peeled_ref_t,
                                          InitCategory cat, Variable* into,
                                          bool report_deleted_pick,
                                          bool copy_init,
                                          bool const_xvalue_cat) {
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
    // #1129 — [expr.ref]/6's missing datum for the rows below: the
    // value settles what the source AST cannot (a static or a
    // reference member vs an ordinary one). See `member_proof_of`.
    const value_category::MemberProof mproof = member_proof_of(arg.get(), src);
    bool converts = false;
    Function* ctor = pick_copy_or_move_ctor(*arg, param_t, src, shape_i,
                                            peeled_ref_t, cat, copy_init,
                                            const_xvalue_cat, &converts);
    // #1050 B5 — the declared object keeps the C8 / P2573 diagnostic the
    // ctor-call route used to emit for it: a DELETED copy/move ctor is
    // reported at the declaration. The report is one-sided by
    // construction — `report_lowering_error` DEFERS it inside a
    // template-instance member body and drops it if nothing calls the
    // member, which is why `vector<unique_ptr<T>>::push_back(const T&)`
    // still compiles. Since the B8 remainder the value no longer
    // declines behind it: the loud Placeholder below is the answer, in
    // a body that may never run (#1019).
    // #1337 — either spelling of deleted (`is_deleted_function`), so a
    // class whose implicit copy ctor the synthesis DEFINED as deleted
    // (a `unique_ptr` member) reports here exactly as a user
    // `= delete`d one does.
    if (report_deleted_pick && callable_select::is_deleted_function(ctor)) {
        // At the DECLARATION (the variable's own AST), where the
        // ctor-call route reported it, not at the initializer.
        report_deleted_ctor_pick(into && into->ast_back ? *into->ast_back
                                                        : src,
                                 *ctor);
    }
    // #2940 — and an inaccessible one (`E b = a;` with a private
    // `E(const E&)`), for a declared object only: the copy its own
    // initializer selects.
    if (report_deleted_pick && into && into->ast_back && ctor) {
        report_inaccessible_ctor_pick(*into->ast_back, *ctor, cls);
    }
    if (!ctor || !callable_select::ctor_has_runtime_body(ctor)) {
        // #1337 — a DELETED best match is never a bitwise image: the
        // program is ill-formed, so the loud Placeholder below is the
        // only honest answer even for a class whose subobject graph
        // holds nothing else non-trivial.
        if (!callable_select::is_deleted_function(ctor)
            && !class_has_nontrivial_copy_or_move(cls)) {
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
            Variable* copy = into ? into
                                  : mint_temp(param_t, src,
                                              reg ? SlotPolicy::FullExpr
                                                  : SlotPolicy::ConsumerOwns);
            auto mat = make_node(IrKind::Materialize, src);
            mat->var_ref = copy;
            mat->type = param_t;
            peel_forwarded_addrof(arg);
            mat->children.push_back(to_rvalue(std::move(arg)));
            return mat;
        }
        // Loud, never a raw copy: a by-address class whose copy/move
        // cannot run has no honest value image.
        std::string reason = what;
        reason.append(cls->name);
        reason.append(force_copy
                              || cat == InitCategory::Lvalue    // #1403
                              || (cat != InitCategory::Rvalue
                                  && value_category::is_lvalue_expr_shape(
                                         src, mproof))
                          ? ": no callable copy constructor"
                          : ": no callable move constructor");
        return placeholder(src, reason);
    }
    if (force_copy) {
        // Give the image an addressable identity — an UNREGISTERED
        // slot (`make_materialize` refuses an alias a destructor) —
        // for the copy constructor's reference to bind. A DERIVED
        // image keeps its own class's layout (round 3): the bind
        // below narrows it to the base; relabelling the payload as
        // `cls` would index the base subobject as its first field
        // (#475's original bug).
        TypePtr mat_t = param_t;
        TypePtr at = arg->type;
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        if (at && at->kind == TypeKind::Struct && at->class_def
            && at->class_def != cls) {
            mat_t = at;
        }
        arg = make_materialize(std::move(arg), mat_t, src);
    }
    // #1050 B5 — a NAMED destination (`T t = u;`): the copy/move is
    // constructed straight into `t`, the shape #662's elision already
    // gives `T t = T(1);` — so a copy and an elided prvalue are one IR
    // form, and `t`'s own declaration is the object's one owner.
    Variable* tmp = into ? into
                         : mint_temp(param_t, src,
                                     reg ? SlotPolicy::FullExpr
                                         : SlotPolicy::ConsumerOwns);
    auto cn = make_node(IrKind::Construct, src);
    cn->class_ref = cls;
    cn->callee = ctor;
    cn->var_ref = tmp;
    cn->type = param_t;
    TypePtr ctor_param_t = ctor->params.size() > 1 && ctor->params[1]
                               ? ctor->params[1]->type
                               : TypePtr{};
    if (converts) convert_arg_for_udc_ctor(arg, ctor_param_t, src, &src, ctor, 1);
    cn->children.push_back(pass_arg(std::move(arg), ctor_param_t, src));
    append_ctor_default_args(*cn, *ctor, /*supplied=*/1);
    return cn;
}

// #1000 — see lower_internal.h. The conditional-arm entry to the
// funnel. [expr.cond]/4: a glvalue arm of a PRVALUE conditional is
// copy-initialised into the result object, so the arm has to become an
// object of its own — registered with the full expression, because the
// conditional as a whole is then the prvalue shape
// `elide_prvalue_into` / `classify_arg` already recognise. It takes
// the object as BUILT (`release`): the conditional's own consumer
// decides whether that becomes an address or a value.
IrNodePtr Lowerer::own_conditional_arm(IrNodePtr val, TypePtr target,
                                       const Node& src) {
    OwnedValue owned = own_into(std::move(val), target, src,
                                ConsumerKind::CondArm, SlotPolicy::FullExpr);
    return owned.release();
}

// #1004 — see lower_internal.h. The element entry to the funnel: the
// same classification a by-value parameter gets, but the object is
// built in an UNREGISTERED slot (`ConsumerOwns`) and its VALUE is what
// the aggregate stores — the field is the one owner, and nothing
// destroys the slot behind it. Takes the RAW `lower_expr` result;
// `as_value` decays every pass-through path itself.
IrNodePtr Lowerer::own_aggregate_element(IrNodePtr val, TypePtr target,
                                         const Node& src, bool direct_init) {
    OwnedValue owned = own_into(std::move(val), target, src,
                                ConsumerKind::AggregateElement,
                                SlotPolicy::ConsumerOwns,
                                InitCategory::AsWritten, /*into=*/nullptr, direct_init);
    return owned.as_value(*this, src);
}

// See lower_internal.h.
IrNodePtr Lowerer::own_constructed_element(IrNodePtr built, TypePtr elem,
                                           const Node& src) {
    if (!built || built->kind != IrKind::Construct || !built->callee || !built->var_ref)
        return built;
    Variable* slot = built->var_ref;
    return OwnedValue(std::move(built), elem, slot, OwnDecision::Constructed,
                      SlotPolicy::ConsumerOwns, ConsumerKind::AggregateElement)
        .as_value(*this, src);
}

// #1050 B3 — see lower_internal.h. The whole-object entry: the value
// IS the result object of a class prvalue, not a field of one, so the
// slot's owner is the enclosing full-expression (`FullExpr`) and the
// consumer takes the object exactly as built (`release`) — the shape
// `classify_arg` / `elide_prvalue_into` read as a prvalue, so whoever
// consumes it can still elide the copy away. A DECLINED value decays
// as it always did: the site's contract is "hand back a prvalue", and
// `release` is the one accessor that does not decay.
IrNodePtr Lowerer::own_class_prvalue(IrNodePtr val, TypePtr target,
                                     const Node& src, InitCategory cat) {
    OwnedValue owned = own_into(std::move(val), target, src,
                                ConsumerKind::AggregateElement,
                                SlotPolicy::FullExpr, cat);
    const bool declined = owned.decision() == OwnDecision::Declined;
    IrNodePtr out = owned.release();
    if (declined) {
        out = to_rvalue(std::move(out));
        // A copy of a REFERENCE-typed glvalue (`P(t)` / `P{t}` with
        // `P& t`, a class that is not `passed_by_address`): `to_rvalue`
        // keeps the operand's Reference type on its `LValueToRValue`,
        // yet the node's value is the referent's IMAGE, never an
        // address. `bind_ref` reads a Reference-typed node as an address
        // already and bound it as is, so `take(P(t))` with `take(P&&)`
        // handed the callee an object where it expects a `Value*` ("a
        // reference bound to a value that is no address"). The
        // expression's type is never a reference ([expr.type]/1): this
        // builder's result is a prvalue of the class, so it is typed as
        // the object and a reference binding materialises it.
        if (out && out->kind == IrKind::LValueToRValue && out->type
            && out->type->kind == TypeKind::Reference && out->type->pointee
            && out->type->pointee->kind == TypeKind::Struct) {
            out->type = out->type->pointee;
        }
    }
    return out;
}

// #1173 — see lower_internal.h. The discarded-value entry.
//
// [expr.context]/2: a discarded-value expression of class type is
// evaluated for its side effects and NO lvalue-to-rvalue conversion is
// applied to it; [class.temporary]/4: when it is a prvalue, a
// temporary object is materialised as its result object and destroyed
// at the end of the full-expression. Before this row `f(1);` lowered
// to a bare `ExprStmt(Call f)` — the callee built the return object,
// handed it back as a value, and nothing ever named it, so no slot and
// no cleanup entry existed and `~P` never ran (an RAII guard returned
// by value and discarded silently released nothing).
//
// Only the funnel's `Prvalue` row may fire here, which is why the
// shape is decided BEFORE `own_into` rather than left to the copy/move
// stage: a discarded GLVALUE (`x;`, `*p;`, a `T&`-returning call) gets
// no temporary at all, and a value IMAGE of one (`LValueToRValue`, a
// mixed conditional whose arms `own_conditional_arm` already
// materialised into registered slots) must not be copied into a second
// object nobody asked for. Both leave with the node they came in with.
//
// A class that is not `passed_by_address` — trivial destructor, trivial
// copy — also declines, so its IR stays byte-identical: there is
// nothing to destroy, and a temp would only add a slot no cleanup ever
// visits.
IrNodePtr Lowerer::own_discarded_value(IrNodePtr val, const Node& src) {
    if (!val || !val->type || val->type->kind != TypeKind::Struct
        || !val->type->class_def) {
        return val;
    }
    if (!class_passed_by_address(val->type->class_def)) return val;
    // [expr.ass]/3 — an assignment expression is an LVALUE designating
    // the left operand, so `*pq = Q(11);` discards a glvalue and
    // materialises nothing (materialising gave the assigned-to object a
    // SECOND destructor run, `deref_assign_from_class_temp`, check 9).
    // #1183 — `classify_arg` answers that for every consumer now (its
    // `Assign` arm); the by-name exclusion this line used to carry is gone.
    if (classify_arg(*val) != ArgShape::Prvalue) return val;
    TypePtr target = val->type;
    OwnedValue owned = own_into(std::move(val), target, src,
                                ConsumerKind::Discarded,
                                SlotPolicy::FullExpr);
    const OwnDecision decision = owned.decision();
    Variable* slot = owned.slot();
    IrNodePtr out = owned.release();
    // Only an ELISION may come back: the shape gate above admits none
    // of the rows that copy, and the untyped guard cannot fire on a
    // node whose type this function already read as a class. Anything
    // else is returned as the funnel left it rather than trusted.
    if (!out || decision != OwnDecision::Elided || slot) return out;
    // The one tail no other consumer needs: a prvalue that names no
    // result slot of its own. That is a by-value `Call` / `VirtualCall`
    // — the callee computes the return object and yields it as a value,
    // and every other consumer of such a value has a slot of its own to
    // store it in (B5's `into`, an aggregate's field, a parameter). The
    // discarded position has none, so the temporary [class.temporary]/4
    // asks for has to be minted here. `make_materialize` is the one
    // minter and registers the slot with the enclosing
    // `FullExprFrame`, which is what emits the `Cleanup` at the `;`.
    return give_prvalue_a_slot(std::move(out), src);
}

IrNodePtr Lowerer::yield_conditional_slot(IrNodePtr cond, Variable* slot, const Node& src) {
    auto blk = make_node(IrKind::ExprBlock, src);
    blk->type = slot->type;
    auto vd = make_node(IrKind::VarDecl, src);
    vd->var_ref = slot;
    vd->bare_storage = true;
    blk->children.push_back(std::move(vd));
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(cond));
    blk->children.push_back(std::move(stmt));
    auto tref = make_node(IrKind::VarRef, src);
    tref->var_ref = slot;
    tref->type = slot->type;
    blk->children.push_back(std::move(tref));
    return blk;
}

IrNodePtr Lowerer::own_assigned_value(IrNodePtr val, const Node& src) {
    if (!val || !val->type || val->type->kind != TypeKind::Struct
        || !val->type->class_def || !class_passed_by_address(val->type->class_def)
        || classify_arg(*val) != ArgShape::Prvalue || prvalue_result_slot(*val))
        return val;
    return give_prvalue_a_slot(std::move(val), src);
}

IrNodePtr Lowerer::give_prvalue_a_slot(IrNodePtr val, const Node& src) {
    const TypePtr t = val->type;
    IrNode& built_by = prvalue_behind_commas(*val);
    if (built_by.kind == IrKind::Ternary)
        if (Variable* slot = elide_conditional_into_slot(built_by, t, src, /*reg=*/true))
            return yield_conditional_slot(std::move(val), slot, src);
    return make_materialize(std::move(val), t, src);
}

// #1050 B6 — see lower_internal.h. The new-expression entry: `New`
// modes 2 and 5 COPY `children[0]`'s value into the freshly allocated
// cell, so the heap object — not the enclosing full-expression — is
// the one owner of whatever lands there (`ConsumerOwns`), and what the
// `New` child has to be is a VALUE, never an address (the same #1004
// shape an aggregate element takes).
IrNodePtr Lowerer::own_new_init(IrNodePtr val, TypePtr target,
                                const Node& src) {
    OwnedValue owned = own_into(std::move(val), target, src,
                                ConsumerKind::NewInit,
                                SlotPolicy::ConsumerOwns);
    return owned.as_value(*this, src);
}

// #1050 B8 / #1149 — see lower_internal.h. The exception-object entry.
// [except.throw]/3 copy-initialises the exception object from the
// operand; [except.throw]/4 gives its lifetime to the RUNTIME (it is
// destroyed when the last handler for it exits), so no frame of this
// function may destroy it: `ConsumerOwns` leaves an elided prvalue's
// result slot unregistered (`throw S(2);` no longer runs `~S` on the
// object the handler is about to read) and mints the copy's slot
// unregistered too. What the `Throw` node takes is the object's
// VALUE — the interpreter's unwind register holds the exception
// object itself, not a pointer to it — which is the same #1004 shape
// an aggregate element takes.
IrNodePtr Lowerer::own_throw_object(IrNodePtr val, TypePtr target,
                                    const Node& src, InitCategory cat) {
    OwnedValue owned = own_into(std::move(val), target, src,
                                ConsumerKind::ThrowObject,
                                SlotPolicy::ConsumerOwns, cat);
    return owned.as_value(*this, src);
}

// #1050 B4 — see lower_internal.h. The return-object entry: the slot
// the funnel elides into or constructs IS the function's return
// object (`ElidedInto`), so the token goes back whole — the `return`
// statement adopts `slot()` (the #460 stamp) and takes the node in
// the form its own tail expects.
OwnedValue Lowerer::own_return_object(IrNodePtr val, TypePtr ret_t,
                                      const Node& operand, InitCategory cat) {
    return own_into(std::move(val), ret_t, operand, ConsumerKind::ReturnValue,
                    SlotPolicy::ElidedInto, cat);
}

// #1050 B5 — see lower_internal.h. The declared-object entry: the
// funnel builds INTO the variable (`into = v`), so the token's node is
// the initializer the VarDecl carries — nothing to adopt, nothing to
// read back.
OwnedValue Lowerer::own_declared_object(IrNodePtr val, Variable* v,
                                        const Node& operand) {
    return own_into(std::move(val), v ? v->type : nullptr, operand,
                    ConsumerKind::VarDeclInit, SlotPolicy::ElidedInto,
                    InitCategory::AsWritten, v);
}

void Lowerer::report_deleted_handler_copy(Class* cls, const Node& site) {
    if (!cls) return;
    const Function* pick = handler_copy_pick(cls, site);
    if (pick && callable_select::is_deleted_function(pick)
        && (pick->is_template_instance || !callable_select::class_declares_ctor_template(cls))) {
        report_deleted_ctor_pick(site, *pick);
    }
}

// `static_cast<T&>(q)` for the handler `catch (T q)`, whatever cv `T` is written with: the
// lvalue that initializes `q`.
static NodePtr exception_object_expr(const Node& handler_param) {
    if (handler_param.kind != NodeKind::ParamDecl || handler_param.children.empty()) return nullptr;
    const Node* t = ast_helpers::peel_cv(handler_param.children[0].get());
    for (int hops = 0; t && hops < 16; ++hops) {
        const Node* const next = value_category::alias_hop_through_pin(t);
        if (!next) break;
        t = ast_helpers::peel_cv(next);
    }
    if (!t) return nullptr;
    const auto node = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = handler_param.start_loc;
        n->end_loc = handler_param.end_loc;
        n->tu_index = handler_param.tu_index;
        return n;
    };
    NodePtr ref = node(NodeKind::ReferenceType);
    ref->punct_id = PunctuatorId::Amp;
    ref->children.push_back(deep_copy(*t));
    NodePtr object = node(NodeKind::NameRef);
    object->text = handler_param.children.size() > 1 && handler_param.children[1]
                       ? handler_param.children[1]->text : std::string_view{};
    NodePtr cast = node(NodeKind::NamedCast);
    cast->keyword_id = KeywordId::StaticCast;
    cast->children.push_back(std::move(ref));
    cast->children.push_back(std::move(object));
    return cast;
}

Function* Lowerer::handler_copy_pick(Class* cls, const Node& site) {
    Function* nonconst_copy = nullptr;
    Function* const_copy = nullptr;
    for (Function* m : cls->methods) {
        if (!m || callable_select::copy_move_ctor(*m, cls)
                      != callable_select::CopyMoveCtor::Copy)
            continue;
        const Node* pd = m->params[1]->ast_back;
        const Node* tn = pd && pd->kind == NodeKind::ParamDecl
                                 && !pd->children.empty()
                             ? pd->children[0].get()
                             : nullptr;
        // No declaration to read: the implicit copy constructor, which
        // takes `const T&` ([class.copy.ctor]/7).
        if (tn && !value_category::is_cv_qualified_type(tn, KeywordId::Const, {}))
            nonconst_copy = m;
        else
            const_copy = m;
    }
    // A non-const lvalue binds `T&` better than `const T&`
    // ([over.ics.rank]/3.2.6), and `template <class U> T(U&)` as well.
    Function* const copy = nonconst_copy ? nonconst_copy : const_copy;
    if (!callable_select::class_declares_ctor_template(cls)) return copy;
    NodePtr object = exception_object_expr(site);
    if (!object) return copy;
    NodePtr holder = std::make_unique<Node>();
    holder->kind = NodeKind::ArgList;
    holder->start_loc = object->start_loc;
    holder->end_loc = object->end_loc;
    holder->children.push_back(std::move(object));
    const Node& args = own_synth_node(std::move(holder));
    return prefer_self_ctor_template(cls, copy, *args.children[0], InitCategory::Lvalue,
                                     args, site, /*allow_explicit=*/false);
}

Function* Lowerer::handler_copy_function(Class* cls, const Node& site) {
    Function* const ctor = handler_copy_pick(cls, site);
    if (!ctor || !callable_select::ctor_has_runtime_body(ctor)) return nullptr;
    if (ctor->params.size() < 3) return ctor;
    const auto [it, fresh] = handler_copies_.emplace(cls, nullptr);
    if (!fresh) return it->second;
    auto fn = std::make_unique<Function>();
    fn->name = "__handler_copy";
    fn->return_type = module_->types.void_t();
    fn->owning_class = cls;
    fn->start_loc = ctor->start_loc;
    fn->ast_back = cls->ast_back;
    fn->implicitly_declared = true;
    auto call = make_node(IrKind::Call, site);
    call->callee = ctor;
    call->type = module_->types.void_t();
    for (std::size_t i = 0; i < 2; ++i) {
        auto p = std::make_unique<Variable>();
        p->name = i == 0 ? st_.intern("this") : st_.intern("__other");
        p->type = i == 0 ? module_->types.pointer_to(module_->types.struct_of(cls))
                         : ctor->params[1]->type;
        p->start_loc = cls->start_loc;
        auto ref = make_node(IrKind::VarRef, site);
        ref->var_ref = p.get();
        ref->type = p->type;
        call->children.push_back(i == 0 ? to_rvalue(std::move(ref))
                                        : bind_ref(std::move(ref), p->type, site,
                                                   RefBind::Initialise, nullptr));
        fn->params.push_back(std::move(p));
    }
    auto stmt = make_node(IrKind::ExprStmt, site);
    stmt->children.push_back(std::move(call));
    fn->body = make_node(IrKind::Block, site);
    fn->body->children.push_back(complete_ctor_call_in(fn.get(), std::move(stmt), site));
    Function* const made = fn.get();
    module_->functions.push_back(std::move(fn));
    return handler_copies_[cls] = made;
}

bool Lowerer::is_registered_block_local(const Variable* v) const {
    if (!v) return false;
    for (const auto& frame : block_locals_) {
        for (const Variable* w : frame) {
            if (w == v) return true;
        }
    }
    return false;
}

// #1050 B6 — see lower_internal.h. The assignment-RHS entry: an
// (`val` unchanged when its class is `target`'s, or related to it, or has
// no such conversion function.)
IrNodePtr Lowerer::convert_class_to_class(IrNodePtr val, TypePtr target, const Node& src) {
    if (!val || val->kind == IrKind::Placeholder || !val->type || !target
        || target->kind != TypeKind::Struct || !target->class_def) return val;
    const TypePtr from = val->type->kind == TypeKind::Reference ? val->type->pointee : val->type;
    if (!from || from->kind != TypeKind::Struct || !from->class_def || from->class_def == target->class_def
        || callable_select::class_is_base_of(target->class_def, from->class_def)) return val;
    return apply_user_conversion(std::move(val), target, src);
}

// #1042 — see lower_internal.h. Convert FIRST, then own: the funnel's
// [class.copy.elision]/1 arm is what revokes the registration the
// converting route stamps on the prvalue it builds, so the tail has to
// run on the way IN, not after.
IrNodePtr Lowerer::own_converted_aggregate_element(IrNodePtr val,
                                                   TypePtr target,
                                                   const Node& src, const Node* decl) {
    // The #1062 explicit report fires here too (through
    // `convert_arg_via_ctor`). It was withdrawn for a day because this
    // entry also served the positional field assignments the aggregate
    // route made for a class whose ctor is DECLARED-ONLY in the TU
    // (`Preprocessor p(…, cpp_standard_)` in src/compiler.cpp was refused
    // naming `vector<std::size_t>`'s explicit ctor); #1095 closed that
    // route, so a class-typed target here is one the program really
    // initialises element-wise.
    if (val && val->kind != IrKind::Placeholder && target
        && target->kind == TypeKind::Struct && target->class_def) {
        // One-sided: declines when no viable converting constructor
        // exists. `bind_reference=false` — an element is a VALUE,
        // never an address (#1004).
        //
        // #1057 — `allow_class_arg` opens the class → class leg the
        // four tail sites this funnel replaced did not have. A source
        // that is an lvalue/prvalue of ANOTHER class (`T a[2] =
        // {u1, u2}` with `T(const U&)`, and the member route
        // `S s{u1, u2}`) used to be declined outright by
        // `maybe_convert_arg_via_ctor`'s Struct gate, so no converting
        // ctor was ever selected and the element slot took a bitwise
        // image of the `U` (`a[0].v == 1` instead of `101`, or a
        // "FieldAccess parent is not a struct value" trap when the
        // layouts disagree). `convert_arg_via_ctor` already carries
        // the three exclusions this leg needs and they stay in force:
        // a source of the SAME class is a copy/move and belongs to the
        // funnel below, a base/derived-related source is #1013's
        // slice, and a ctor that does not actually name the source's
        // class is refused (the #516 exactness gate). Copy-init
        // context ([dcl.init.aggr]/4), so `ConvInit::Copy` keeps
        // `explicit` ctors out of the candidate set and #1062's
        // diagnostics fire for the deleted / explicit-only shapes.
        //
        // A source class may convert itself (`P a[1] = {A{1}}` with
        // `A::operator P()`, [over.match.copy]/1.2): tried first, as a
        // declared object and a returned one do.
        val = convert_class_to_class(std::move(val), target, src);
        maybe_convert_arg_via_ctor(val, target, src,
                                   /*bind_reference=*/false,
                                   /*allow_class_arg=*/true);
    } else if (val && val->kind != IrKind::Placeholder && val->type
               && is_scalar_kind(target)) {
        // #2160 / #1550 — the mirror direction: a CLASS element at a
        // SCALAR slot (`long arr[2] = {s, s}`, `Agg{s}` with a `long`
        // member) is copy-initialised ([dcl.init.aggr]/4.2) through the
        // class's conversion function — the one copy-init emitter, as a
        // scalar parameter (`pass_arg`) and a scalar variable are. The
        // raw object used to be stored in the scalar slot.
        TypePtr at = val->type;
        if (at->kind == TypeKind::Reference && at->pointee) at = at->pointee;
        if (at->kind == TypeKind::Struct && at->class_def) {
            val = apply_user_conversion(std::move(val), target, src,
                                        ConvInit::Copy, nullptr, declared_element_type(decl));
        }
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

// `ConsumerKind` itself now lives in lower_internal.h — it is the
// funnel's vocabulary as much as the census's (#1050 B2). The two
// funnel-side kinds (`ByValueParam`, `CondArm`) never appear below:
// this walk sees the four node positions a parameter address can
// reach, which are the census's refinement of `ByValueParam`, and a
// conditional arm has no slot of its own to check.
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
        case ConsumerKind::Discarded:        return "Discarded";
        case ConsumerKind::ThrowObject:      return "ThrowObject";
        case ConsumerKind::ByValueParam:     return "ByValueParam";
        case ConsumerKind::CondArm:          return "CondArm";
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
    // #1050 B2 — does this child name a slot the OWNERSHIP FUNNEL
    // issued (`Variable::owned_by_funnel`)? `owned_slot` above accepts
    // any temp, which is all the census could ask before there was one
    // funnel; this asks the stronger question the target design states,
    // "a funnel-minted slot or a registered OwnedValue". Additive: it
    // never changes `checked` / `bad`, so a kind's numbers stay
    // comparable across the whole B wave.
    std::function<bool(const IrNode&)> funnel_slot;
    // #1050 B8 (d) — does this class have a copy/move constructor to
    // run at all? A class passed by address for its DESTRUCTOR ONLY
    // has none, and `own_into`'s `materialize_bitwise` arm parks the
    // bitwise copy in a slot ON PURPOSE (D5 in
    // docs/design/by-value-param-ownership.md). That `Materialize` is
    // the funnel's own decision, not a bypass of it.
    std::function<bool(Class*)> nontrivial_copy;
    const Function* fn = nullptr;
    std::size_t bad = 0;
    std::size_t checked = 0;
    std::size_t skipped_untyped_params = 0;   // the lower_byval.cpp:542 skip
    std::size_t skipped_untyped_slots = 0;    // value slots with no IR type
    std::size_t per_checked[kConsumerCount] = {};
    std::size_t per_bad[kConsumerCount] = {};
    std::size_t per_funnel[kConsumerCount] = {};
    // #1050 B8 step 3 — the ONE named exemption. See
    // `is_memberwise_seed` below: this is a MECHANISM, not a bypass,
    // so it is published on its own row instead of inflating `bad`.
    std::size_t exempt_memberwise_seed = 0;
    // #1050 B8 (d) — the second named exemption: a `Materialize` the
    // FUNNEL issued for a dtor-only class. Its child is a bitwise
    // image because there is no constructor to call; counting it as a
    // bypass double-counts a decision the funnel already published.
    // BY DESIGN, not an open issue: docs/design/consolidation/
    // ownership.md's D5 `materialize_bitwise` paragraph is where the
    // rule is stated (the same mechanism the `VarDeclInit` residual is
    // exempted for), so the row carries its reason instead of a bug id.
    std::size_t exempt_dtor_only_bitwise = 0;
    // #1050 — the assignment leg's `Trivial` verdict: an `Assign` the
    // leg stamped (`IrNodePayload::trivial_bitwise`) whose class the ONE
    // predicate `class_assign_op` still answers `Trivial` for, in the
    // stamped category. That bitwise store IS C++'s trivial copy / move
    // assignment ([class.copy.assign]/12), not an image of a live
    // object. Re-asked here, never trusted from the stamp alone: a
    // stamp the predicate disagrees with gets the ordinary value-slot
    // check, as an unstamped `Assign` does.
    std::function<bool(Class*, bool)> trivial_assign;
    std::size_t exempt_trivial_assign = 0;
    // #1050 — the leg's `Deleted` verdict with its report DEFERRED
    // (ir.h `trivial_bitwise == 4`): a store kept in an eagerly
    // materialised body the flushed diagnostic forbids from running.
    // Re-asked: exempt only while `class_assign_op` answers `Deleted`
    // for the LHS class in EITHER category.
    std::function<bool(Class*)> deleted_assign;
    std::size_t exempt_deferred_deleted_assign = 0;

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
        if (funnel_slot && funnel_slot(*child)) {
            ++per_funnel[static_cast<std::size_t>(kind)];
        }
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

    // #1050 B8 step 3 — the memberwise constructor body's whole-object
    // bitwise SEED, `Assign(Deref(this), LToR(__other))`, built by
    // `build_body` in lower_collect.cpp for a synthesized copy/move
    // constructor. It is what the synthesized special member IS — the
    // bits are copied first and every subobject with a callable
    // copy/move constructor is then overwritten by a real `Construct`
    // — so it can never be an `own_into` consumer: routing it through
    // the funnel would call the very constructor being synthesized.
    //
    // Matched on the SHAPE the synthesizer emits, not on the function's
    // name or on a flag. Be precise about what actually separates it
    // from a hand-written `*this = other;` in a user copy constructor
    // (which IS a real assignment and IS debt). The two shapes, verified
    // (B8 review round 2, probes t_seed2 / t_seed3):
    //     synthesized: Assign(Deref(VarRef this),        LToR(VarRef __other))
    //     user-written: Assign(Deref(LToR(VarRef this)), LToR(VarRef o))
    // The RIGHT sides are identical — the reference parameter auto-
    // derefs, so both are a bare `LToR` over the second parameter's
    // `VarRef` — and the ONE discriminator is on the LEFT: `build_body`
    // puts `Deref` DIRECTLY over `VarRef this`, while a source-level
    // `*this` reaches the `Deref` through `lower_var_ref`, which loads
    // `this` first (`LToR` under the `Deref`). The LHS test below —
    // `Deref` whose child IS the first parameter's `VarRef` — is what
    // rejects the user form; the RHS test only confirms the seed's
    // source.
    //
    // The cost of keying on a shape: NORMALISING how `*this` is lowered
    // — giving the synthesized seed the `LToR`-under-`Deref` form a
    // user-written `*this = o;` gets, or dropping that load from the
    // user form — would widen this exemption SILENTLY, hiding real
    // assignment debt behind it; any change to either lowering must
    // re-check this predicate against both shapes.
    //
    // 1267 of the 1489 `AssignRhs bad` rows before this step were the
    // synthesized shape; what is left on that row is the real debt
    // (`build_assign_body`'s memberwise field fallback and
    // lower_operators.cpp's class arm, both named in ownership.md
    // migration step 6).
    bool is_memberwise_seed(const IrNode& n) const {
        if (!fn || !fn->is_constructor || fn->params.size() < 2) return false;
        if (n.kind != IrKind::Assign || n.children.size() < 2) return false;
        const IrNode* lhs = n.children[0].get();
        const IrNode* rhs = n.children[1].get();
        if (!lhs || !rhs) return false;
        if (lhs->kind != IrKind::UnaryOp || lhs->un_op != UnOp::Deref
            || lhs->children.empty() || !lhs->children[0]
            || lhs->children[0]->kind != IrKind::VarRef
            || lhs->children[0]->var_ref != fn->params[0].get()) {
            return false;
        }
        return rhs->kind == IrKind::LValueToRValue
               && !rhs->children.empty() && rhs->children[0]
               && rhs->children[0]->kind == IrKind::VarRef
               && rhs->children[0]->var_ref == fn->params[1].get();
    }

    // #1050 — see `trivial_assign`. The LHS type is the class the
    // stamp was issued for; a reference-typed LHS assigns its referent.
    static TypePtr unref(TypePtr t) {
        while (t && t->kind == TypeKind::Reference && t->pointee) {
            t = t->pointee;
        }
        return t;
    }

    bool is_trivial_assign(const IrNode& n) {
        // Only a class the census CHECKS (by address) is exempted: a
        // trivially-copyable one is not a value-slot question at all.
        Class* cls = by_addr_class(unref(n.children[0]->type));
        if (!cls) return false;
        return trivial_assign(cls, n.trivial_bitwise == 2);
    }

    bool is_deferred_deleted_assign(const IrNode& n) {
        Class* cls = by_addr_class(unref(n.children[0]->type));
        return cls && deleted_assign(cls);
    }

    // #1050 — placement `::new (p) T(x)` CONSTRUCTS `*p` with a store
    // (ir.h `trivial_bitwise == 3`). For a class whose copy / move
    // constructor is trivial — passed by address for its DESTRUCTOR
    // only — `own_new_init` declines by design (`materialize_bitwise ==
    // false`) and the bitwise store IS the trivial copy construction:
    // the same D5 decision the `exempt dtor-only bitwise copy` row
    // already publishes for the funnel's `Materialize`. A funnel-built
    // RHS is not exempted (it passes the ordinary check), and a class
    // with a real copy constructor still fails.
    bool is_trivial_placement_copy(const IrNode& n) {
        const IrNode* rhs = n.children[1].get();
        if (!rhs || !nontrivial_copy) return false;
        Class* cls = by_addr_class(n.children[0]->type);
        if (!cls || nontrivial_copy(cls)) return false;
        if (rhs->kind == IrKind::Placeholder) return false;
        if (owned_slot && owned_slot(*rhs)) return false;
        return classify_arg(*rhs) != ArgShape::Prvalue;
    }

    // #1050 B8 (d) — a CONDITIONAL of owned slots. `prvalue_result_slot`
    // answers null for a `Ternary` (the conditional as a whole names no
    // single slot), which is exactly why `own_into`'s `elide_conditional`
    // arm exists — but when EVERY value arm is itself an object this
    // lowering constructed, the conditional's value is one of those
    // objects and no image of a live object is involved. The census
    // used to read such a node as "a glvalue at a value slot"; it is
    // the same shape `elide_conditional_into_slot` retargets. One arm
    // that is NOT owned (`c ? a : T(9)`, [expr.cond]/4) still fails, so
    // this narrows nothing the check was catching.
    bool conditional_of_owned_slots(const IrNode& n) const {
        if (n.kind != IrKind::Ternary || n.children.size() < 3) return false;
        for (std::size_t i = 1; i < 3; ++i) {
            const IrNode* arm = n.children[i].get();
            while (arm && arm->kind == IrKind::LValueToRValue
                   && arm->children.size() == 1 && arm->children[0]) {
                arm = arm->children[0].get();
            }
            if (!arm) return false;
            if (arm->kind == IrKind::Ternary) {
                if (!conditional_of_owned_slots(*arm)) return false;
                continue;
            }
            if (!owned_slot || !owned_slot(*arm)) return false;
        }
        return true;
    }

    // #1050 B4 — does this `Return` read out the local it stamped?
    static bool returns_adopted_local(const IrNode& ret) {
        const IrNode* c = ret.children[0].get();
        while (c && c->kind == IrKind::LValueToRValue
               && c->children.size() == 1 && c->children[0]) {
            c = c->children[0].get();
        }
        return c && c->kind == IrKind::VarRef && c->var_ref == ret.var_ref;
    }

    // #2095 — a coroutine's spilled local (lower_operators.cpp
    // `lower_init_store`): `ExprBlock{ <the declaration of x>; x }`, the
    // block DECLARING the object its relocating read hands to the frame
    // member (`Variable::relocated_by_read`) — an object this lowering
    // built by the declaration's own route, never an image of a live one.
    static bool declares_relocated_slot(const IrNode& n) {
        if (n.kind != IrKind::ExprBlock || n.children.size() < 2) return false;
        const IrNode* tail = n.children.back().get();
        if (tail && tail->kind == IrKind::LValueToRValue && tail->children.size() == 1)
            tail = tail->children[0].get();
        if (!tail || tail->kind != IrKind::VarRef || !tail->var_ref
            || !tail->var_ref->relocated_by_read)
            return false;
        const Variable* v = tail->var_ref;
        for (std::size_t k = 0; k + 1 < n.children.size(); ++k) {
            const IrNode* c = n.children[k].get();
            if (c && c->kind == IrKind::Block)
                for (const auto& g : c->children)
                    if (g && g->kind == IrKind::VarDecl && g->var_ref == v) return true;
            if (c && c->kind == IrKind::VarDecl && c->var_ref == v) return true;
        }
        return false;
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
        if (funnel_slot && funnel_slot(*child)) {
            ++per_funnel[static_cast<std::size_t>(kind)];
        }
        if (child->kind == IrKind::Placeholder) return;
        // The funnel's own output: `ExprBlock{ ExprStmt(Construct); read }`
        // and the bare `Construct` / `Materialize` both name a temp
        // `prvalue_result_slot` recognises as this lowering's object.
        if (owned_slot && owned_slot(*child)) return;
        if (conditional_of_owned_slots(*child)) return;
        if (declares_relocated_slot(*child)) return;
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
                    if (is_memberwise_seed(n)) {
                        ++exempt_memberwise_seed;
                    } else if ((n.trivial_bitwise == 1
                                || n.trivial_bitwise == 2)
                               && trivial_assign && is_trivial_assign(n)) {
                        ++exempt_trivial_assign;
                    } else if (n.trivial_bitwise == 3
                               && is_trivial_placement_copy(n)) {
                        ++exempt_dtor_only_bitwise;
                    } else if (n.trivial_bitwise == 4 && deleted_assign
                               && is_deferred_deleted_assign(n)) {
                        ++exempt_deferred_deleted_assign;
                    } else if (n.trivial_bitwise == 5
                               && by_addr_class(unref(n.children[0]->type))) {
                        // An ASSIGNMENT the leg could not route (ir.h):
                        // bad whatever the RHS's shape.
                        Class* cls = by_addr_class(unref(n.children[0]->type));
                        ++per_checked[static_cast<std::size_t>(
                            ConsumerKind::AssignRhs)];
                        ++per_bad[static_cast<std::size_t>(
                            ConsumerKind::AssignRhs)];
                        std::fprintf(stderr,
                                     "[ownership] %.*s @%u:%u: AssignRhs: "
                                     "`%.*s` assignment is a bitwise store "
                                     "but its operator= is not trivial\n",
                                     static_cast<int>(fn ? fn->name.size() : 1),
                                     fn ? fn->name.data() : "?",
                                     static_cast<unsigned>(n.start_loc.line),
                                     static_cast<unsigned>(n.start_loc.column),
                                     static_cast<int>(cls->name.size()),
                                     cls->name.data());
                    } else {
                        check_slot(n, n.children[1].get(),
                                   n.children[0]->type,
                                   ConsumerKind::AssignRhs, "assignment RHS");
                    }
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
                    // #1050 B4 — an NRVO return: the child reads the
                    // block-local the statement ADOPTED (`var_ref`, the
                    // #460 stamp the return unwind skips). The funnel
                    // elided it (`owned_by_funnel`), so the read is the
                    // return object itself, not an image of a live
                    // object; `prvalue_result_slot` cannot say so
                    // because the local is not a temp.
                    if (n.var_ref && n.var_ref->owned_by_funnel
                        && returns_adopted_local(n)) {
                        if (by_addr_class(fn->return_type)) {
                            ++per_checked[static_cast<std::size_t>(
                                ConsumerKind::ReturnValue)];
                            ++per_funnel[static_cast<std::size_t>(
                                ConsumerKind::ReturnValue)];
                        }
                        break;
                    }
                    check_slot(n, n.children[0].get(), fn->return_type,
                               ConsumerKind::ReturnValue, "return object");
                }
                break;
            case IrKind::Materialize:
                if (!n.children.empty()) {
                    TypePtr slot_t = n.var_ref ? n.var_ref->type : n.type;
                    Class* cls = by_addr_class(slot_t);
                    // #1050 B8 (d) — the funnel's OWN dtor-only park
                    // (`materialize_bitwise`): it minted this slot and
                    // stamped `owned_by_funnel`, and a class with no
                    // callable copy/move ctor has no constructor to
                    // run into it. A named exemption, not a bypass.
                    if (cls && n.var_ref && n.var_ref->owned_by_funnel
                        && nontrivial_copy && !nontrivial_copy(cls)) {
                        ++per_checked[static_cast<std::size_t>(
                            ConsumerKind::MaterializeInit)];
                        ++exempt_dtor_only_bitwise;
                        break;
                    }
                    check_slot(n, n.children[0].get(), slot_t,
                               ConsumerKind::MaterializeInit, "temp");
                }
                break;
            case IrKind::Throw:
                // #1149 — the EXCEPTION object. `Throw`'s own type is
                // the object's type ([except.throw]/3: the operand's
                // type with the top-level reference and cv stripped),
                // which is exactly the slot type this child fills.
                if (!n.children.empty()) {
                    check_slot(n, n.children[0].get(), n.type,
                               ConsumerKind::ThrowObject,
                               "exception object");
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

// #2300 T7d-2a — CPPLET_DBG_DYNIMAGE=1: the census of what T7d-2b's Q8
// rule forbids. Every object of a DYNAMIC class must be built by a
// constructor call (its vptr stores are the constructor's) and assigned
// by an `operator=` call, so a node that stores a whole dynamic-class
// object as an IMAGE is a site that would write — or miss — a vptr:
// an `Assign` of such an object, a `VarDecl` / `Materialize` / `Return`
// initialised from an lvalue image or a ctor-less `Construct`, a `New`
// without a constructor, a ctor-less `Construct`. A `VarDecl` with no
// initializer must be followed by the ctor call that builds it. Prints a
// count per shape and the first sites; read-only, measurement only.
namespace {
struct DynImageCensus {
    std::size_t per[9] = {};
    std::vector<std::string> sites;
    const Function* fn = nullptr;
    // A DYNAMIC class itself (an aggregate never is one).
    static bool dyn_class(TypePtr t) {
        return t && t->kind == TypeKind::Struct && t->class_def
            && class_declares_dynamic(t->class_def);
    }
    // A type whose image carries vptrs.
    static bool dyn(TypePtr t) {
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        return t && t->kind == TypeKind::Struct && t->class_def
            && class_holds_vptr(t->class_def);
    }
    void hit(int k, const IrNode& n, const char* what) {
        ++per[k];
        if (sites.size() < 40) {
            std::string s = what;
            s += " in ";
            s += fn ? std::string(fn->name) : std::string("?");
            if (fn && fn->owning_class) {
                s += " (owner ";
                s += std::string(fn->owning_class->name);
                s += ")";
            }
            s += " line ";
            s += std::to_string(n.start_loc.line);
            if (n.type && n.type->kind == TypeKind::Struct && n.type->class_def) {
                s += " type ";
                s += std::string(n.type->class_def->name);
            }
            sites.push_back(s);
        }
    }
    static bool image_init(const IrNode* c) {
        if (!c) return false;
        if (c->kind == IrKind::LValueToRValue) return true;
        if (c->kind == IrKind::Construct && !c->callee) return true;
        return false;
    }
    static bool ctor_call_on(const IrNode* st, const Variable* v) {
        if (!st || st->kind != IrKind::ExprStmt || st->children.empty()) return false;
        const IrNode* c = st->children[0].get();
        if (!c || c->kind != IrKind::Call || !c->callee || !c->callee->is_constructor
            || c->children.empty() || !c->children[0])
            return false;
        const IrNode* a = c->children[0].get();
        return a->kind == IrKind::UnaryOp && a->un_op == UnOp::AddrOf
            && !a->children.empty() && a->children[0]
            && a->children[0]->kind == IrKind::VarRef && a->children[0]->var_ref == v;
    }
    // #2300 T7d-2b review r1 B1 — the static twin of the executor's
    // `vptr_parts_in_place` (cps_interp.cpp, `store_class`'s Q8 rule).
    // `has_producer` answers "does the executor LEND this initializer a
    // destination" and is true for an aggregate when ANY element has a
    // producer; storing the aggregate is a construction only when EVERY
    // part that carries a vptr was built at its own slot. A dynamic class
    // part: a constructor call (never an image), or a producer's result.
    // A holder (an aggregate, a closure, an array) built by a ctor-less
    // `Construct`: each vptr-holding element recursively, a member the
    // list leaves to its default member initializer through that
    // initializer, and one with neither is an UNCONSTRUCTED part (`S1
    // a[2] = {};`'s a[1], filed). Any other holder value is a copy and
    // must be a producer's result. Returns the first offending node.
    const IrNode* part_not_in_place(const IrNode* e, TypePtr dt, int depth = 0) {
        if (!e || !dyn(dt) || depth > 64) return nullptr;
        if (dyn_class(dt))
            return (!image_init(e) || result_lend::has_producer(e, dt)) ? nullptr : e;
        const IrNode* b = e;
        while ((b->kind == IrKind::ExprBlock || b->kind == IrKind::Block)
               && !b->children.empty() && b->children.back())
            b = b->children.back().get();
        if (b->kind != IrKind::Construct || b->callee || b->type != dt)
            return (!image_init(b) || result_lend::has_producer(b, dt)) ? nullptr : b;
        const std::vector<int> slots = result_lend::aggregate_child_slots(*b);
        if (dt->kind == TypeKind::Array) {
            const std::size_t n = result_lend::construct_arg_count(*b);
            for (std::size_t k = 0; k < n; ++k)
                if (const IrNode* bad = part_not_in_place(result_lend::construct_arg(*b, k),
                                                          dt->array.elem, depth + 1))
                    return bad;
            if (dt->array.size > 0 && n < static_cast<std::size_t>(dt->array.size)
                && dyn(dt->array.elem))
                return b;  // trailing elements nobody constructs
            return nullptr;
        }
        const Class* c = b->class_ref;
        if (!c) return nullptr;
        std::vector<bool> taken(c->fields.size(), false);
        for (std::size_t k = 0; k < slots.size(); ++k) {
            if (slots[k] < 0 || static_cast<std::size_t>(slots[k]) >= c->fields.size())
                continue;
            const std::size_t i = static_cast<std::size_t>(slots[k]);
            taken[i] = true;
            if (const IrNode* bad = part_not_in_place(result_lend::construct_arg(*b, k),
                                                      c->fields[i].type, depth + 1))
                return bad;
        }
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (taken[i] || !dyn(c->fields[i].type)) continue;
            if (i >= c->field_origin.size() || c->field_origin[i] != c) continue;
            if (c->is_element_gap(i)) continue;
            const IrNode* init = i < c->field_init_ir.size() ? c->field_init_ir[i].get()
                                                             : nullptr;
            if (!init) return b;
            if (const IrNode* bad = part_not_in_place(init, c->fields[i].type, depth + 1))
                return bad;
        }
        return nullptr;
    }
    // A whole-object store of a HOLDER (not itself dynamic) the census's
    // dynamic-class rules cannot see: counted once, at the store.
    void holder_store(const IrNode& n, const IrNode* init, TypePtr dt) {
        if (!init || !dyn(dt) || dyn_class(dt)) return;
        if (const IrNode* bad = part_not_in_place(init, dt)) {
            (void)bad;
            hit(7, n, "Aggregate-part");
        }
    }
    void walk(const IrNode& n) {
        switch (n.kind) {
            case IrKind::VarDecl:
                if (n.var_ref && !n.children.empty())
                    holder_store(n, n.children[0].get(), n.var_ref->type);
                break;
            case IrKind::Materialize:
            case IrKind::Return:
                if (!n.children.empty() && n.children[0]
                    && !(n.kind == IrKind::Return && n.var_ref))
                    holder_store(n, n.children[0].get(),
                                 n.kind == IrKind::Return ? n.children[0]->type : n.type);
                break;
            case IrKind::Assign:
                if (n.children.size() >= 2 && n.children[1]
                    && result_lend::assign_builds_in_place(n)) {
                    TypePtr dt = n.children[0] ? n.children[0]->type : nullptr;
                    while (dt && dt->kind == TypeKind::Reference) dt = dt->pointee;
                    holder_store(n, n.children[1].get(), dt);
                }
                break;
            default:
                break;
        }
        switch (n.kind) {
            case IrKind::Assign:
                // A constructing store whose initializer has a PRODUCER
                // (an elided prvalue, a by-value call, an aggregate's
                // element producers) is built IN PLACE: the executor lends
                // the destination to the producer (result_lend.h, the one
                // predicate both ask).
                if (!n.children.empty() && n.children[0] && dyn(n.children[0]->type)
                    && !result_lend::assign_builds_in_place(n))
                    hit(0, n, "Assign");
                break;
            case IrKind::VarDecl:
                if (n.var_ref && dyn(n.var_ref->type) && !n.children.empty()
                    && dyn_class(n.var_ref->type)
                    && image_init(n.children[0].get())
                    && !result_lend::has_producer(n.children[0].get(), n.var_ref->type))
                    hit(1, n, "VarDecl-image");
                break;
            case IrKind::Materialize:
                if (dyn_class(n.type) && !n.children.empty()
                    && image_init(n.children[0].get())
                    && !result_lend::has_producer(n.children[0].get(), n.type))
                    hit(2, n, "Materialize-image");
                break;
            case IrKind::Return:
                // NRVO (`Return::var_ref`, #460): the local IS the result
                // object, handed out — no copy is made.
                if (!n.var_ref && !n.children.empty() && n.children[0]
                    && dyn_class(n.children[0]->type)
                    && image_init(n.children[0].get())
                    && !result_lend::has_producer(n.children[0].get(),
                                                  n.children[0]->type))
                    hit(3, n, "Return-image");
                break;
            case IrKind::New: {
                // Mode 5 from an initializer with a producer allocates
                // first and lends the allocation (`prealloc_new_result`).
                // A refused initializer (a deferred deleted-copy
                // Placeholder, #1337) constructs nothing at all.
                // #2300 T7d-2b review r2 — an array new whose braced list
                // covers a constant count (`new N[2]{N(1), N(2)}`) carries
                // no element constructor: the element stores that follow
                // construct every element.
                const bool covered_array = n.new_array_init_count > 0 && !n.children.empty()
                    && n.children[0] && n.children[0]->kind == IrKind::IntConst
                    && n.children[0]->int_value >= 0
                    && static_cast<std::uint64_t>(n.children[0]->int_value)
                           <= n.new_array_init_count;
                if (n.class_ref && class_declares_dynamic(n.class_ref) && !covered_array
                    && (!n.callee || n.int_value == 5)
                    && !(n.int_value == 5 && !n.children.empty() && n.children[0]
                         && n.children[0]->kind == IrKind::Placeholder)
                    && !(n.int_value == 5 && !n.children.empty() && n.type
                         && result_lend::has_producer(n.children[0].get(),
                                                      n.type->pointee)))
                    hit(4, n, "New-no-ctor");
                break;
            }
            case IrKind::Construct:
                // A dynamic class is never an aggregate: built only by a
                // constructor. An aggregate (or array) HOLDING one is
                // built element-wise: each element of a vptr-holding type
                // must then be a producer's result object, not an image.
                if (!n.callee && dyn_class(n.type)) hit(5, n, "Construct-no-ctor");
                else if (!n.callee) {
                    for (std::size_t k = 0; k < result_lend::construct_arg_count(n); ++k) {
                        const IrNode* ch = result_lend::construct_arg(n, k);
                        if (ch && dyn(ch->type) && image_init(ch)
                            && !result_lend::has_producer(ch, ch->type))
                            hit(5, *ch, "Construct-element-image");
                    }
                }
                break;
            default:
                break;
        }
        if (n.kind == IrKind::Block || n.kind == IrKind::ExprBlock) {
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                const IrNode* c = n.children[i].get();
                if (c && c->kind == IrKind::VarDecl && c->children.empty() && c->var_ref
                    && dyn_class(c->var_ref->type) && !c->var_ref->is_static
                    && !(i + 1 < n.children.size()
                         && ctor_call_on(n.children[i + 1].get(), c->var_ref))
                    // value-initialisation: `ZeroFill`, then the ctor
                    && !(i + 2 < n.children.size() && n.children[i + 1]
                         && n.children[i + 1]->kind == IrKind::ZeroFill
                         && ctor_call_on(n.children[i + 2].get(), c->var_ref)))
                    hit(6, *c, "VarDecl-no-ctor");
            }
        }
        for (const auto& c : n.children) if (c) walk(*c);
        for (const auto& c : n.cleanup) if (c) walk(*c);
    }
};
}  // namespace

// #2300 T7d-2a review r2 — `: P{o}` took the aggregate member route and
// stored the whole `o` into `P::a` (`Assign(FieldAccess P.a, o)`); a byte
// `long` happened to trap on the size, a reference member bound itself
// to `o` and the program ran on. No C++ initialisation or assignment
// stores a class object into a non-class slot — a conversion function
// or a constructor yields the slot's own type first — so the shape is
// ALWAYS a lowering bug. One-sided: it fires only when both types are
// known and the value's (references peeled) is a class while the
// destination's (references peeled) is a scalar or a pointer, and the
// value's class has NO conversion function at all (own, inherited, or a
// template, to any type). A class that has one can make the program
// valid, and the conversion missing at an aggregate element is a known,
// pinned gap
// (`tree_ir/aggregate_base_slot_conversion_fn_kept`, #1245's one-sided
// rule): a rejection there would refuse a program clang accepts.
// Bodies of uninstantiated primaries are exempt, as in the untyped
// census: they are lowered speculatively and never run.
// See lower_internal.h (#2283: shared with `no_ctor_provably_viable`).
bool class_converts_somehow(const Class* c) {
    return !callable_select::conversion_functions_in_hierarchy(c).empty()
        || callable_select::class_declares_conversion_template(c);
}

bool class_is_lambda_closure(const Class* c) {
    return c && c->ast_back
        && c->ast_back->lambda_pointer_conversion
               != LambdaPointerConversion::NotClosure;
}

bool ir_value_type_is_certain(const IrNode* v) {
    for (int depth = 0; v && depth < 16; ++depth) {
        switch (v->kind) {
            case IrKind::Construct:
            case IrKind::VarRef:
            case IrKind::GlobalRef:
            case IrKind::FieldAccess:
            case IrKind::Subscript:
                return true;
            case IrKind::LValueToRValue:
                v = v->children.empty() ? nullptr : v->children[0].get();
                break;
            case IrKind::ExprBlock:
                v = v->children.empty() ? nullptr : v->children.back().get();
                break;
            default:
                return false;
        }
    }
    return false;
}

namespace {
struct ClassIntoScalarCheck {
    std::vector<Module::UntypedSite>* out = nullptr;
    const Function* fn = nullptr;
    // ANY conversion function, to any type: `D d{q, 5}` with only
    // `C::operator Base()` brace-elides `q` into `Base::a` today (the
    // pinned gap), and that program is valid C++.
    static bool converts_somehow(const Class* c) {
        return class_converts_somehow(c);
    }
    // A CLOSURE's one conversion ([expr.prim.lambda.closure]/8, a generic
    // one through a template, /9) is to a pointer to FUNCTION, and on to
    // `bool` by a boolean conversion — not a declared member of the
    // lowered class, so the walk above cannot see it. Review r4: those two
    // destinations are exempt (the store sites convert, and a generic
    // closure is declined, #1419); every other scalar destination — an
    // `int`, a `long`, a pointer to member function — is ILL-FORMED, so
    // it is reported as the program's error, not as a lowering bug.
    static bool is_closure(const Class* c) {
        return class_is_lambda_closure(c);
    }
    // Review r5 — a value's type is CERTAIN only when its node's own
    // shape fixes it: a construction of the class, or a read of a
    // variable / global / member / element DECLARED with it (through an
    // rvalue read or an `ExprBlock`'s result). A call's type is its
    // callee's DECLARED return type, which semantics may mis-deduce while
    // the run-time value is right — `transform_view::iterator::operator*`
    // is lowered returning the CLOSURE (#2462), and `v = *it` was
    // rejected as "no viable conversion from a lambda". So a call result
    // (or any other shape) is never judged: one-sided.
    static bool type_is_certain(const IrNode* v) {
        return ir_value_type_is_certain(v);
    }
    static bool closure_destination(TypePtr dt) {
        return dt->kind == TypeKind::Bool
            || (dt->kind == TypeKind::Pointer && !dt->member_of && dt->pointee
                && dt->pointee->kind == TypeKind::Function);
    }
    static TypePtr peel(TypePtr t) {
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t;
    }
    // #2300 T7d-2b review r1 B3 — a CLASS object stored whole into a slot
    // of an UNRELATED class: `P<A> pa = pc;` with `pc` a `P<C>` and no
    // `P<A>` constructor taking one lowered to `VarDecl pa (pc)`, a copy
    // of the `P<C>` bits — `shared_ptr<B> s = shared_ptr<M>(…)` ran on
    // with `M`'s pointer bits as a `B*`. Initialisation and assignment
    // of a class reach another class's object only through a constructor,
    // an `operator=` or a conversion function, each a call; so the shape
    // is the program's error (no viable conversion), found where the
    // lowering failed to report it. One-sided: both types certain, the
    // classes unrelated by derivation either way (slicing and its
    // mistakes are other shapes), the value's class with no conversion
    // function, and the destination's with no constructor template (it
    // might accept the value through an instantiation the lowering did
    // not make — not judged).
    bool unrelated_class_store(TypePtr dt, const IrNode* value) const {
        TypePtr vt = value ? peel(value->type) : nullptr;
        if (!dt || !vt || dt->kind != TypeKind::Struct || vt->kind != TypeKind::Struct)
            return false;
        const Class* d = dt->class_def;
        const Class* v = vt->class_def;
        if (!d || !v || d == v) return false;
        if (callable_select::class_is_base_of(d, v)) return false;
        if (converts_somehow(v) || is_closure(v) || is_closure(d)) return false;
        if (callable_select::class_declares_ctor_template(d)) return false;
        return type_is_certain(value);
    }
    void report_unrelated(const IrNode& n, TypePtr dt, const IrNode* value) {
        Module::UntypedSite s;
        s.line = n.start_loc.line;
        s.column = n.start_loc.column;
        s.tu_index = n.tu_index;
        s.fn = fn;
        s.text = "no viable conversion from '" + std::string(peel(value->type)->class_def->name)
                 + "' to '" + std::string(dt->class_def->name)
                 + "' (no constructor of the destination takes it, and it has no "
                   "conversion function)";
        out->push_back(std::move(s));
    }
    void walk(const IrNode& n) {
        if (n.kind == IrKind::VarDecl && n.var_ref && n.var_ref->type
            && n.var_ref->type->kind == TypeKind::Struct && !n.children.empty()
            && n.children[0] && unrelated_class_store(n.var_ref->type, n.children[0].get()))
            report_unrelated(n, n.var_ref->type, n.children[0].get());
        if (n.kind == IrKind::Assign && n.children.size() == 2 && n.children[0]
            && n.children[1]) {
            TypePtr dt = peel(n.children[0]->type);
            if (dt && dt->kind == TypeKind::Struct
                && unrelated_class_store(dt, n.children[1].get()))
                report_unrelated(n, dt, n.children[1].get());
        }
        // `Assign` only. Review r5 tried a `VarDecl` initializer too
        // (`void* p = lambda;`, null on the base) and found it NOT
        // one-sided: a range-for variable over a `transform_view` is
        // initialised from `operator*`, whose return type is mis-deduced
        // as the closure class (#2462) while the value is right — a
        // valid program would be rejected. Filed instead.
        if (n.kind == IrKind::Assign && n.children.size() == 2 && n.children[0]
            && n.children[1])
            scalar_store(n, peel(n.children[0]->type), n.children[1].get());
        // #2431 gap 3 — an AGGREGATE `Construct` (no callee) stores each
        // child into its element the same way an `Assign` does (the
        // declaration's block route spells it as one): a closure reaching
        // a `long` member through `A{[] { return 1; }}` is the same
        // ill-formed conversion. Reported at the element. A union group's
        // element is skipped: its child is typed as the member it NAMES,
        // which need not be the representative slot's (#675).
        if (n.kind == IrKind::Construct && !n.callee && n.class_ref) {
            const Class* c = n.class_ref;
            const std::vector<int> slots = result_lend::aggregate_child_slots(n);
            for (std::size_t k = 0; k < slots.size(); ++k) {
                if (slots[k] < 0 || static_cast<std::size_t>(slots[k]) >= c->fields.size())
                    continue;
                const std::size_t i = static_cast<std::size_t>(slots[k]);
                if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0) continue;
                if (const IrNode* e = result_lend::construct_arg(n, k))
                    scalar_store(*e, c->fields[i].type, e);
            }
        }
        for (const auto& c : n.children) if (c) walk(*c);
        for (const auto& c : n.cleanup) if (c) walk(*c);
    }
    // A CLASS value stored into a SCALAR slot of type `dt` (an `Assign`'s
    // destination, an aggregate element), reported at `at`.
    void scalar_store(const IrNode& at, TypePtr dt, const IrNode* value) {
        TypePtr vt = value ? peel(value->type) : nullptr;
        if (!dt || !vt || vt->kind != TypeKind::Struct || !vt->class_def
            || !(dt->kind == TypeKind::Int || dt->kind == TypeKind::Bool
                 || dt->kind == TypeKind::Float || dt->kind == TypeKind::Pointer)
            || converts_somehow(vt->class_def)
            || (is_closure(vt->class_def) && closure_destination(dt))
            || !type_is_certain(value))
            return;
        Module::UntypedSite s;
        s.line = at.start_loc.line;
        s.column = at.start_loc.column;
        s.tu_index = at.tu_index;
        s.fn = fn;
        if (is_closure(vt->class_def)) {
            s.text = "no viable conversion from a lambda to '"
                     + spell_ir_type_for_reason(dt)
                     + "' (a closure converts only to a pointer to "
                       "function, or to bool)";
        } else {
            s.text = "internal: a class object stored into a "
                     "non-class slot in '";
            if (fn) s.text.append(fn->name.data(), fn->name.size());
            s.text += "' (#2300 T7d-2a: a lowering bug, not your "
                      "program)";
        }
        out->push_back(std::move(s));
    }
};
}  // namespace

void Lowerer::verify_class_into_scalar_stores() {
    if (!module_) return;
    module_->class_into_scalar_sites.clear();
    ClassIntoScalarCheck v;
    v.out = &module_->class_into_scalar_sites;
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->body) continue;
        if (fn->ast_back && tree_has_dependent_name_ref(*fn->ast_back)) continue;
        v.fn = fn.get();
        v.walk(*fn->body);
    }
}

void Lowerer::verify_dynamic_constructions() {
    // #2300 T7d-2b review r2 — reported by the driver after
    // `drop_unreferenced_instance_bodies` (`report_dynamic_constructions`):
    // a body [temp.inst]/3 never instantiates (`construct<N>()` of a class
    // without a default constructor, std::vector never calling it) is not
    // a construction the program makes.
}

void report_dynamic_constructions_impl(const Module& m) {
    static const bool on = std::getenv("CPPLET_DBG_DYNIMAGE") != nullptr;
    if (!on) return;
    DynImageCensus v;
    for (const auto& fn : m.functions) {
        if (!fn || !fn->body) continue;
        v.fn = fn.get();
        v.walk(*fn->body);
    }
    static const char* names[] = {"Assign", "VarDecl-image", "Materialize-image",
                                  "Return-image", "New-no-ctor", "Construct-no-ctor",
                                  "VarDecl-no-ctor", "Aggregate-part", "-"};
    std::size_t total = 0;
    for (std::size_t i = 0; i < 8; ++i) total += v.per[i];
    std::fprintf(stderr, "[dynimage] total=%zu", total);
    for (std::size_t i = 0; i < 8; ++i)
        std::fprintf(stderr, " %s=%zu", names[i], v.per[i]);
    std::fprintf(stderr, "\n");
    for (const std::string& s : v.sites)
        std::fprintf(stderr, "[dynimage] %s\n", s.c_str());
}

void Lowerer::verify_by_value_args() {
    static const bool on = std::getenv("CPPLET_DBG_OWNERSHIP") != nullptr;
    if (!on || !module_) return;
    ByValVerifier v;
    v.by_address = [this](Class* c) { return class_passed_by_address(c); };
    v.deleted_assign = [this](Class* c) {
        return class_assign_op(c, AssignRhsCategory::Lvalue)
                   == AssignVerdict::Deleted
            || class_assign_op(c, AssignRhsCategory::Rvalue)
                   == AssignVerdict::Deleted;
    };
    v.trivial_assign = [this](Class* c, bool rhs_is_rvalue) {
        return class_assign_op(c, rhs_is_rvalue ? AssignRhsCategory::Rvalue
                                                : AssignRhsCategory::Lvalue)
            == AssignVerdict::Trivial;
    };
    v.nontrivial_copy = [this](Class* c) {
        return class_has_nontrivial_copy_or_move(c);
    };
    v.owned_slot = [this](const IrNode& n) { return prvalue_result_slot(n) != nullptr; };
    // The same bool-returning shape as `by_address` and `owned_slot`
    // (a `std::function` with a POINTER return is mis-lowered by
    // cpplet itself, #1056, and this file is self-interpreted). Peels
    // the two wrappers a funnel result reaches a slot through: an
    // `ExprBlock` tail, and the `&tmp` an address consumer takes.
    v.funnel_slot = [this](const IrNode& n) {
        const IrNode* p = &n;
        if ((p->kind == IrKind::ExprBlock || p->kind == IrKind::Block)
            && !p->children.empty() && p->children.back()) {
            p = p->children.back().get();
        }
        if (p->kind == IrKind::UnaryOp && p->un_op == UnOp::AddrOf
            && !p->children.empty() && p->children[0]) {
            p = p->children[0].get();
        }
        Variable* slot = prvalue_result_slot(*p);
        return slot != nullptr && slot->owned_by_funnel;
    };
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
    // #1050 B2 — the invariant the census could not state before there
    // was one funnel: of the class-typed slots checked above, how many
    // hold an object whose ownership `own_into` decided. Printed on its
    // own lines so the `checked=`/`bad=` rows stay byte-comparable with
    // the B1 baseline. A kind the funnel does not serve yet reads 0;
    // driving each of them up to `checked` is what steps B3-B7 do.
    for (std::size_t i = 0; i < kConsumerCount; ++i) {
        if (!v.per_funnel[i]) continue;
        std::fprintf(stderr, "[ownership] %-16s funnel-issued=%zu\n",
                     consumer_name(static_cast<ConsumerKind>(i)),
                     v.per_funnel[i]);
    }
    // #1050 C0 disclosure: the parameter arm gives up on a parameter
    // with no IR type at all (the `!param->type` skip above), so an
    // untyped by-value class parameter — the #1018/#1023 shape — has
    // never been counted here. Removing the skip is step B8/D4; until
    // then the number is published.
    std::fprintf(stderr, "[ownership] skipped untyped params = %zu, "
                 "skipped untyped value slots = %zu\n",
                 v.skipped_untyped_params, v.skipped_untyped_slots);
    // #1050 B8 step 3 — published, never folded into `AssignRhs bad`.
    std::fprintf(stderr,
                 "[ownership] exempt dtor-only bitwise copy "
                 "(ownership.md D5, by design) = %zu\n",
                 v.exempt_dtor_only_bitwise);
    std::fprintf(stderr, "[ownership] exempt memberwise-ctor seed = %zu\n",
                 v.exempt_memberwise_seed);
    std::fprintf(stderr,
                 "[ownership] assignment leg: Call verdict routed = %zu\n",
                 assign_leg_calls_);
    std::fprintf(stderr,
                 "[ownership] exempt trivial assignment "
                 "([class.copy.assign]/12) = %zu\n",
                 v.exempt_trivial_assign);
    std::fprintf(stderr,
                 "[ownership] exempt deleted assignment, report deferred "
                 "(#493) = %zu\n",
                 v.exempt_deferred_deleted_assign);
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

// `TypePos` and `pos_name` are SHARED with the untyped-operand
// funnel (require_typed.h, C1 of #1051): the census's row names and
// the funnels' positions have to be one vocabulary, or C6's
// "non-exempt = 0" would be a claim about a different set than the
// one the funnels guard. The funnel-only positions
// (`ByValueParam`, `AggregateElement`, `ConditionalArm`) are never
// assigned by the walk below — they are reported from
// `require_typed_counts()` instead — and a zero row is not printed.
constexpr std::size_t kPosCount = static_cast<std::size_t>(TypePos::Count);

// Why an untyped operand is not (yet) a defect. Mirrors the
// `pos_exempt` list of docs/design/consolidation/untyped.md.
//
// `AfterError`: the site's TU already ENDS IN AN ERROR — the one
// Diagnostics sink holds an Error/Fatal at census time (a lowering-time
// diagnostic such as #666's pack-length mismatch; the fold wave's
// consteval errors before `lower_to_ir#2`). The C6 rule is "a VALID
// program has no untyped operand": a rejected program legitimately has
// them, and the first error is the real one, so an armed knob must not
// stack a second error on it. It is the LAST reason tried — a site
// another reason already exempts stays in that bucket — so it only ever
// takes sites from the NON-EXEMPT count. The strict knob's own sites
// are NOT in the sink at census time (they live on the Module until the
// driver reports the final one), so a TU whose only error would be the
// knob's is unchanged.
//
// `DeferredError` (c8 r3, #1735): the site's body carries a lowering-time
// diagnostic that is still PENDING after `flush_deferred_deleted_diags` —
// `report_lowering_error` filed it under the on-use unit the site belongs
// to (docs/design/on-use-units.md: the body, or the closure / NSDMI /
// default argument it reaches by use edges), and the flush found that
// unit unused. [temp.inst]/3: such a member is
// never instantiated, so the program is well-formed and its body's
// untyped operands are the diagnosed ones of a body that does not
// exist — ONLY A DIAGNOSED BODY IS EXEMPT, so a dead body with NO
// pending diagnostic stays NON-EXEMPT (an untyped operand there is still
// a compiler gap). Tried after `AfterError`, so it only ever takes sites
// from the NON-EXEMPT count.
enum class Exempt {
    No, PrimaryBody, UnderPlaceholder, Discarded, AfterError, DeferredError,
    Count
};

const char* exempt_name(Exempt e) {
    switch (e) {
        case Exempt::PrimaryBody:      return "uninstantiated-primary body";
        case Exempt::UnderPlaceholder: return "under a Placeholder";
        case Exempt::Discarded:        return "discarded value";
        case Exempt::AfterError:       return "after-error";
        case Exempt::DeferredError:    return "deferred-error";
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
    // c8 r3: `fn`'s body (or its owner's) holds a deferred diagnostic
    // still pending after the flush — the `deferred-error` bucket.
    bool fn_deferred = false;
    // CPPLET_UNTYPED_STRICT=1 (C6 arming knob): when set, every
    // NON-EXEMPT site this walk finds is ALSO an error in the one
    // Diagnostics sink (through `Module::strict_untyped_sites`, which
    // the driver reports from the FINAL module), so the lowering gate
    // exits 1 and the program never runs. The same `check` decides it
    // — there is no second classifier to drift from the census.
    std::vector<Module::UntypedSite>* strict = nullptr;
    bool print_sites = true;        // CPPLET_DBG_UNTYPED's site listing
    // The `after-error` question, answered once from the sink before the
    // walk: `error_any_tu` when an error with no TU (a single-TU run,
    // or an emitter that does not know its TU) is pending — then every
    // site qualifies; otherwise only a site whose own `tu_index` is in
    // `error_tus` (`--program`: an error in TU 1 never exempts TU 2).
    bool error_any_tu = false;
    std::vector<std::uint32_t> error_tus;

    bool after_error(const IrNode& n) const {
        if (error_any_tu) return true;
        for (std::uint32_t t : error_tus) if (t == n.tu_index) return true;
        return false;
    }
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
        if (why == Exempt::No && after_error(child)) why = Exempt::AfterError;
        if (why == Exempt::No && fn_deferred) why = Exempt::DeferredError;
        if (why != Exempt::No) {
            ++exempt_ct[static_cast<std::size_t>(why)];
            return;
        }
        ++bad_ct[p];
        if (strict) {
            // Uncapped: a verdict, not a listing.
            strict->push_back(Module::UntypedSite{
                static_cast<std::uint32_t>(child.start_loc.line),
                static_cast<std::uint32_t>(child.start_loc.column),
                "untyped operand (CPPLET_UNTYPED_STRICT) in "
                    + site_text(child, pos, u)});
        }
        // Cap the per-site listing: a whole-program run has thousands
        // and the totals are the measurement.
        if (!print_sites || ++reported > 200) return;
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

    // The strict-mode error's text: the census site line above minus
    // its `@line:col` (the Diagnostic carries the location itself).
    std::string site_text(const IrNode& child, TypePos pos, Untyped u) const {
        std::string out;
        if (fn) out.append(fn->name); else out.push_back('?');
        out.append(": ");
        out.append(pos_name(pos));
        out.append(": `");
        out.append(spell(child));
        out.append("` has ");
        out.append(u == Untyped::Null ? "no type" : "a half type");
        out.append(" (node kind ");
        out.append(std::to_string(static_cast<int>(child.kind)));
        out.push_back(')');
        return out;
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
        const IrNode* const element_ctor = new_array_element_ctor(n);
        switch (n.kind) {
            case IrKind::Call:
            case IrKind::VirtualCall:
            case IrKind::Construct:
            case IrKind::New:
                for (std::size_t i = 0; i < n.children.size(); ++i) {
                    if (n.children[i].get() == element_ctor) continue;   // a statement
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
                if (discarded_value_operand(n, 0)) {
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
                // (`discarded_value_operand`, ir.h — the executor's too.)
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

// #2984 — a member of a lambda's closure written in an uninstantiated
// template primary is that primary's body too: `lower_lambdas` hoists the
// closure to namespace scope, so its `operator()` names no dependent
// type itself (`[t] { return t + 1; }` reads a field typed `T`, which
// nothing resolves), yet it is lowered speculatively and never runs — an
// instance gets a closure of its own (`synthesize_pack_capture_closures`).
// The closure's class scope keeps the scope the lambda was written in
// (`Scope::lambda_enclosing`); the primary is the enclosing function
// whose tree holds a dependent name, reached through every enclosing
// closure of a nested lambda.
bool Lowerer::member_of_primary(const Node& fd) const {
    const Scope* s = st_.scope_for(&fd);
    for (int hops = 0; s && hops < 256; ++hops) {
        if (s->kind == ScopeKind::Class) {
            // A member template called in the primary's own body with
            // arguments that depend on nothing (`take([] {…})`) is
            // instantiated for the primary; `this` has no type there.
            if (s->owning_decl && s->owning_decl->is_template) return true;
            if (!s->lambda_enclosing) return false;
            s = s->lambda_enclosing;
            continue;
        }
        // A closure in the atom of a constraint whose expression is none for these arguments: `[](typename T::item v) { return v; }`.
        if (s->kind == ScopeKind::Function && s->ast_node && semantics::is_function_of_an_atom(*s->ast_node)) return true;
        if (s->kind == ScopeKind::Function && s->ast_node && s->ast_node != &fd
            && (tree_has_dependent_name_ref(*s->ast_node) || member_function_is_deferred(*s->ast_node))) {
            return true;
        }
        s = s->parent;
    }
    return false;
}

void Lowerer::verify_typed_operands() {
    static const bool on = std::getenv("CPPLET_DBG_UNTYPED") != nullptr;
    // C6 arming knob (docs/design/consolidation.md §5): an ENV knob next
    // to the measurement knobs, never an argv flag (#901 — the driver
    // gets no switch that changes whether the program runs). Set and
    // not "0" arms it; unset, every run is byte-identical to before.
    static const bool strict = [] {
        const char* e = std::getenv("CPPLET_UNTYPED_STRICT");
        return e && *e && std::string_view(e) != "0";
    }();
    if ((!on && !strict) || !module_) return;
    TypedVerifier v;
    if (strict) v.strict = &module_->strict_untyped_sites;
    v.print_sites = on;
    for (const Diagnostic& d : diag_.entries()) {
        if (d.severity != DiagnosticSeverity::Error
            && d.severity != DiagnosticSeverity::Fatal) {
            continue;
        }
        if (d.location.tu_index == 0) v.error_any_tu = true;
        else v.error_tus.push_back(d.location.tu_index);
    }
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->body) continue;
        v.fn = fn.get();
        // A body that is not a concrete instance's is lowered
        // speculatively and is never what runs, so its untyped
        // operands are noise. #1179 split that into two grounds — a
        // still-dependent KEY (read from a stored stamp) and an
        // uninstantiated PRIMARY (a body scan). #1201 retired the
        // stamp: with the #854 gate armed as an assertion, no FILED
        // instance can have a dependent key, so the first ground is
        // empty by construction and only the primary scan is left.
        v.fn_dependent = fn->ast_back
                         && (tree_has_dependent_name_ref(*fn->ast_back)
                             || member_function_is_deferred(*fn->ast_back)
                             || member_of_primary(*fn->ast_back));
        v.fn_deferred = has_pending_deferred_diag(fn.get());
        v.walk(*fn->body, v.fn_dependent ? Exempt::PrimaryBody : Exempt::No);
    }
    if (!on) return;   // strict alone: the sites are on the Module, no census rows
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
    // The other side of the same measurement: operands the funnels
    // ALREADY refused. They are not in the counts above (a Placeholder
    // is skipped by `check`), so without this row a funnel doing its
    // job would look like a shrinking census with nothing to show for
    // it (C1 of #1051).
    const std::size_t* rq = require_typed_counts();
    for (std::size_t i = 0; i < kPosCount; ++i) {
        if (!rq[i]) continue;
        std::fprintf(stderr, "[untyped] require_typed refused %-18s = %zu\n",
                     pos_name(static_cast<TypePos>(i)), rq[i]);
    }
    // C2 (b): declarations the REFERENCE route refused — the other half
    // of the same trade. Every one of these used to be a `(Reference ?)`
    // half-type that silently became a by-value COPY, so this row and
    // the `arena half-types minted` row below move together: what leaves
    // one arrives in the other.
    if (std::size_t ur = unlowered_reference_refusals()) {
        std::fprintf(stderr,
                     "[untyped] unlowered-reference declarations refused"
                     " = %zu\n", ur);
    }
    // C2: half-types the arena still mints for callers OTHER than
    // `lower_type`'s Pointer / Reference arms (those return an honest
    // null now). Non-zero rows name the producers left to retire.
    std::fprintf(stderr,
                 "[untyped] arena half-types minted: pointer=%zu "
                 "reference=%zu array=%zu\n",
                 module_->types.half_pointer_minted,
                 module_->types.half_reference_minted,
                 module_->types.half_array_minted);
    std::fprintf(stderr,
                 "[untyped] %zu untyped operands (%zu null, %zu half), "
                 "%zu exempt, %zu NON-EXEMPT\n",
                 null_total + half_total, null_total, half_total, ex_total,
                 bad_total);
}

}  // namespace detail

void report_dynamic_constructions(const Module& m) {
    detail::report_dynamic_constructions_impl(m);
}

}  // namespace ir
