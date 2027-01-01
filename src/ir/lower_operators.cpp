#include "semantics/validate_member_access.h"
#include "ir/lower_internal.h"
#include "parser/rule_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/operand_validity.h"
#include "semantics/validate_const_correctness.h"

#include "ir/arith_conv.h"
#include "ir/callable_select.h"
#include "ir/exception_rules.h"

#include <algorithm>

// Operator + member-access lowering and the shared receiver / class
// helpers that route AST shapes into IR `Call` / `FieldAccess` nodes.
//
// Operator entry points:
//   lower_binary_op       — overloadable BinaryOps; consults
//                            `callsite_target_` first.
//   lower_unary_op        — overloadable UnaryOps / PostfixUnaryOps.
//   lower_subscript_expr  — `obj[i]` → operator[] dispatch when the
//                            receiver is class-typed, else array /
//                            pointer indexing.
//   lower_member_access   — `obj.field` / `obj->field` /
//                            static-data-member-as-constant fold.
//   lower_overloaded_bin_op — common Call-shape emitter shared
//                              between path 1 / path 2 of
//                              `lower_binary_op`.
//
// Shared helpers (used by lower_call_expr too):
//   find_field, find_field_collect, path_to_subobject family —
//     flatten / navigate class field layouts.
//   find_method                — name-and-arity lookup with
//                                 const-vs-non tie-break; delegate
//                                 into callable_select (#471).
//   (class_of                  — moved to `class_of_operand` in
//                                 ir/require_typed.h, C1 of #1051:
//                                 three-valued, so "no usable type"
//                                 stops reading as "not a class".)
//   ast_*_is_const             — source-level const detection on
//                                 receivers for `find_method`'s
//                                 receiver-const filter.
//   build_field_chain,         — emit nested FieldAccess sequences.
//   synthesize_this_field_access — `this->field` short-cut for
//                                  implicit-this method-body uses.
//   emit_ambiguous_member      — diagnose diamond-ambiguous member.
//   is_vbase_slot              — vbase-vs-nv-base discriminator.
//   decl_ast_type_is_const     — read const from a decl's AST.

namespace ir {
namespace detail {

namespace {

// C5 of #1051 — the one gate this file's class-deciding consumers ask.
// `require_typed` (ir/require_typed.h) is the shared funnel and owns
// both the predicate and the reason spelling; this wrapper only adds
// the two exemptions a LOWERING-TIME caller can see for itself and the
// census applies structurally:
//
//   * there is no operand at all — the consumer's own "child didn't
//     lower" exit already owns that shape and names it better;
//   * the operand IS a Placeholder — item 5 of the `pos_exempt` list in
//     docs/design/consolidation/untyped.md ("a node already under a
//     Placeholder"). The defect is reported one level down; a second
//     report would double-count it and bury the real reason.
//
// The other exemptions the design names are not this wrapper's to
// apply: a dependent-key body is a whole-function property the census
// reads off `Function::ast_back`, a discarded value is a position not
// an operand, and an all-literal pair cannot reach here at all — a
// literal always carries its own type, so `type_unusable` is false on
// every one of them.

IrNodePtr require_typed_operand(Lowerer& lo, const IrNodePtr& operand,
                                TypePos pos, std::string_view what,
                                const Node& src) {
    if (!operand || operand->kind == IrKind::Placeholder) return nullptr;
    return require_typed(lo, *operand, pos, what, nullptr, src);
}

}  // namespace

// Build a FieldAccess chain `Deref(this)`.f[path[0]].f[path[1]]…
// navigating nested base subobjects to reach the targeted field.
IrNodePtr Lowerer::synthesize_this_field_access(const Node& src,
                                       const std::vector<std::size_t>& path) {
    auto this_ref = make_node(IrKind::VarRef, src);
    this_ref->var_ref = this_var_;
    this_ref->type = this_var_->type;

    auto deref = make_node(IrKind::UnaryOp, src);
    deref->un_op = UnOp::Deref;
    deref->type = module_->types.struct_of(current_class_);
    deref->children.push_back(std::move(this_ref));

    return build_field_chain(std::move(deref), current_class_,
                             path, /*subobj_mode_after_first=*/true, src);
}

// Walk `path` from `obj` (a struct lvalue of class `cls`), wrapping
// each step in a FieldAccess. `subobj_after_first` flips the layout
// we index into after the first step — the entry-level uses
// complete layout (vbases + nv); subsequent steps use the nested
// subobject's nv_fields, matching the storage shape that the
// subobject Values were built with.
IrNodePtr Lowerer::build_field_chain(IrNodePtr obj, Class* cls,
                            const std::vector<std::size_t>& path,
                            bool /*unused*/,
                            const Node& src) {
    for (std::size_t step = 0; step < path.size(); ++step) {
        if (!cls) break;
        const std::size_t idx = path[step];
        if (idx >= cls->fields.size()) break;
        TypePtr step_type = cls->fields[idx].type;
        auto fa = make_node(IrKind::FieldAccess, src);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(idx);
        fa->type = step_type;
        fa->children.push_back(std::move(obj));
        obj = std::move(fa);
        cls = (step_type
                && step_type->kind == TypeKind::Struct)
                   ? step_type->class_def
                   : nullptr;
    }
    return obj;
}

// #475 — derived → base by-value binding sliced nothing: `f(B b)`
// called with a `D` handed the callee the whole `D` Value, and
// `enter_function` then stamped the parameter's declared type onto
// it. A base is a NESTED subobject slot in this IR, so `FieldAccess
// B.x` (field index 0 in B's layout) then indexed slot 0 of the `D`
// value — the base subobject itself — and every base field read as
// 0. The by-ref path escapes this because the parent Value keeps its
// `D` type and the interpreter remaps static→dynamic; a by-value
// copy has no derived type left to remap against.
//
// Narrow the expression to its base subobject up front, so what the
// copy copies is a real `Base`. FieldAccess needs a place to index
// into, so a class prvalue of a DERIVED type is narrowed only when the
// caller asks (`materialize_prvalue`, see the declaration), through its
// materialised temporary.
bool Lowerer::slice_to_base_subobject(IrNodePtr& expr, TypePtr target_t,
                                      const Node& src,
                                      bool materialize_prvalue) {
    if (!expr || !expr->type || !target_t) return false;
    if (target_t->kind != TypeKind::Struct || !target_t->class_def)
        return false;
    // #1050 B4 (review finding) — a REFERENCE-typed glvalue designates
    // the derived object exactly as a bare lvalue does: a `D&` / `D&&`
    // parameter named in a `return`, a `D&`-returning call, the
    // `static_cast<D&&>(d)` the funnel peels to a reference-typed
    // `VarRef`. Before the funnel, `lower_return`'s #469 leg bound such
    // an operand with `bind_ref(expr, const B&)` and the derived→base
    // step happened at the bind; the funnel slices FIRST and then asks
    // "is this an object of `cls`?", so a reference-typed `D` that is
    // not sliced here is DECLINED as some other class and read out as a
    // bitwise image of the live `D` (run/local/b4rv-05b: clang 21 /
    // prefix 21 / unsliced 121). The FieldAccess chain built below is a
    // place either way: the interpreter's place path auto-derefs a
    // reference-typed `VarRef` and a reference-returning `Call`.
    TypePtr et = expr->type;
    if (et->kind == TypeKind::Reference && et->pointee) et = et->pointee;
    if (et->kind != TypeKind::Struct || !et->class_def)
        return false;
    Class* from = et->class_def;
    Class* to = target_t->class_def;
    if (from == to) return false;
    bool prvalue = false;
    switch (expr->kind) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
        case IrKind::MemberPtrAccess:
        case IrKind::Subscript:
        case IrKind::Materialize:
            break;
        case IrKind::UnaryOp:
            if (expr->un_op != UnOp::Deref) return false;
            break;
        case IrKind::Call:
        case IrKind::VirtualCall:
            // Only a reference-returning call names a place. A by-value
            // class-returning call is a prvalue: sliced only for a
            // caller that has proved it may be
            // (`derived_prvalue_slices_to_base`).
            if (expr->type->kind != TypeKind::Reference) {
                if (!materialize_prvalue) return false;
                prvalue = true;
            }
            break;
        case IrKind::Construct:
            // `TB tb = TD();` / `ttake(TD{})`: the same prvalue, built
            // by a constructor or as an aggregate.
            if (!materialize_prvalue) return false;
            prvalue = true;
            break;
        default:
            return false;
    }
    // Virtual bases opt out. A class with a virtual ancestor is stored
    // as a nested subobject WITHOUT the shared vbase part (that copy
    // lives once, at the most-derived level), so there is no
    // self-contained `to` to slice to; and `build_field_chain` indexes
    // `fields` at every step while nested subobjects carry the
    // `nv_fields` shape — the two coincide only when the class has no
    // virtual ancestry. Slicing TO a plain vbase (`takeV(x)`) is fine
    // and stays enabled: that reads the most-derived vbase slot.
    if (!to->virtual_subobjects.empty()) return false;
    std::vector<std::size_t> path;
    bool ambiguous = false;
    // An ambiguous base is ill-formed in C++; leaving the expression
    // alone keeps today's behaviour rather than picking a path.
    if (!path_to_subobject(from, to, path, ambiguous)
        || ambiguous || path.empty()) {
        return false;
    }
    // Every class the chain steps THROUGH is indexed as a nested
    // subobject too, so it needs the same no-virtual-ancestry property.
    Class* walk = from;
    for (std::size_t step = 0; step + 1 < path.size(); ++step) {
        if (path[step] >= walk->fields.size()) return false;
        TypePtr step_t = walk->fields[path[step]].type;
        walk = (step_t && step_t->kind == TypeKind::Struct)
                   ? step_t->class_def : nullptr;
        if (!walk || !walk->virtual_subobjects.empty()) return false;
    }
    // The derived prvalue's temporary: `TB tb = tmk();` / `ttake(tmk())`
    // with `TD tmk()` and `struct TD : TB { ~TD(); }` copied the base's
    // bytes straight out of the call's value, so no `TD` object existed
    // and `~TD` never ran.
    if (prvalue) {
        TypePtr derived_t = expr->type;
        expr = make_materialize(std::move(expr), derived_t, src);
    }
    IrNodePtr sliced = build_field_chain(std::move(expr), from, path,
                                         /*subobj_after_first=*/true, src);
    if (!sliced || !sliced->type
        || sliced->type->kind != TypeKind::Struct
        || sliced->type->class_def != to) {
        // `build_field_chain` bails mid-walk on an out-of-range slot;
        // don't hand a half-navigated chain downstream.
        expr = std::move(sliced);
        return false;
    }
    expr = std::move(sliced);
    return true;
}

void Lowerer::report_invalid_base_conversion(const Node& site, TypePtr from, TypePtr to, bool object, bool down) {
    for (TypePtr* const t : {&from, &to})
        if (*t && (*t)->kind == TypeKind::Reference) *t = (*t)->pointee;
    if (!from || !to || from->kind != to->kind) return;
    if (from->kind == TypeKind::Pointer) {
        from = from->pointee;
        to = to->pointee;
    }
    if (!from || !to || from->kind != TypeKind::Struct || to->kind != TypeKind::Struct || !from->class_def
        || !to->class_def || from->class_def == to->class_def) return;
    if (callable_select::class_is_base_of(to->class_def, from->class_def))
        report_invalid_base_conversion(site, *from->class_def, *to->class_def, object);
    else if (down && callable_select::class_is_base_of(from->class_def, to->class_def))
        report_invalid_base_conversion(site, *to->class_def, *from->class_def);
}

void Lowerer::report_invalid_composite_pointer(const Node& site, TypePtr one, TypePtr other) {
    report_invalid_base_conversion(site, one, other);
    report_invalid_base_conversion(site, other, one);
}

void Lowerer::report_invalid_base_conversion(const Node& site, const Class& from, const Class& to, bool object) {
    if (constexpr_if_depth_ != 0 || !from.ast_back || !to.ast_back || deleted_call_reported_.count(NodeKey{&site}))
        return;
    const Scope* const derived = st_.scope_for(from.ast_back);
    const Scope* const base = st_.scope_for(to.ast_back);
    if (!derived || !base || !access_scope() || !base_access_provably_invalid(derived->owning_decl, base->owning_decl, access_scope())
        || (object && constructor_may_take_derived(*base->owning_decl, *derived->owning_decl, st_)))
        return;
    deleted_call_reported_.insert(NodeKey{&site});
    report_lowering_error(diag_loc(site), "cannot convert '" + std::string(from.name) + "' to its base class '"
        + std::string(to.name) + "', which is inaccessible here or ambiguous");
}

bool Lowerer::report_tied_builtin_operand(const Class& cls, const TypePtr& other, BinOp op, const Node& operand,
                                          const Node& at) {
    if (constexpr_if_depth_ != 0 || !other || source_is_volatile(operand)) return false;
    if (other->kind == TypeKind::Pointer || other->kind == TypeKind::Array) {
        // `p - a` of a class that converts to a number and to a pointer. Where all functions are explicit, that is the error.
        const std::vector<Function*> functions = callable_select::conversion_functions_in_hierarchy(&cls);
        if (std::none_of(functions.begin(), functions.end(), [](const Function* f) { return f && !f->is_explicit; }))
            return false;
        bool waits = false;
        if (!operands_provably_refused(at, st_, current_scope_, nullptr, nullptr, waits) || waits) return false;
        if (deleted_call_reported_.insert(NodeKey{&at}).second)
            report_lowering_error(diag_loc(at), "use of a built-in operator with a pointer and '" + std::string(cls.name)
                + "' is ambiguous, or no candidate takes the two");
        return true;
    }
    if (!is_arithmetic_kind(other)) return false;
    const bool integral = op == BinOp::Mod || op == BinOp::BitShl || op == BinOp::BitShr || op == BinOp::BitAnd
        || op == BinOp::BitOr || op == BinOp::BitXor;
    const bool is_const = ast_receiver_is_const(operand);
    std::vector<const Function*> found;   // the first two whose results are different promoted arithmetic types
    std::optional<bool> found_const;
    for (Function* const f : callable_select::conversion_functions_in_hierarchy(&cls)) {
        if (!f || !is_conversion_op(f) || f->is_explicit || !viable_on_object(f, is_const)) continue;
        // One that is not const is better for an object that is not, as the hosts have it.
        if (f->ref_qualifier != Function::RefQualifier::None || (!is_const && f->is_const_method != found_const.value_or(f->is_const_method)))
            return false;
        found_const = f->is_const_method;
        const TypePtr to = builtin_operand_target(f->return_type);
        if (!to || !is_arithmetic_kind(to) || to->enum_of || to->member_of || (integral && to->kind == TypeKind::Float)) continue;
        // g++ takes `operator int` beside `operator char`, clang++ refuses the two.
        const auto promoted = to->kind == TypeKind::Float ? std::nullopt : promoted_int_kind_of(module_->target.info, to);
        if (to->kind != TypeKind::Float && (to->kind != TypeKind::Int || promoted != to->int_.kind)) continue;
        if (found.empty() || !same_scalar_type(builtin_operand_target(found[0]->return_type), to)) found.push_back(f);
        if (found.size() == 2) break;
    }
    if (found.size() < 2) return false;
    if (deleted_call_reported_.count(NodeKey{&operand}) || !deleted_call_reported_.insert(NodeKey{&at}).second) return true;
    report_lowering_error(diag_loc(at), "use of a built-in operator is ambiguous: '" + std::string(cls.name) + "' has '"
        + std::string(found[0]->name) + "' and '" + std::string(found[1]->name) + "'");
    return true;
}

void Lowerer::report_inaccessible_operator(const Node& op, const Function& target) {
    const Declaration* const member = op.resolved_decl;
    if (constexpr_if_depth_ != 0 || !target.owning_class || !member || member->kind != DeclKind::Function
        || member->name != target.name || !member->owning_scope || op.children.empty()) return;
    const NodePtr& object = op.is_reversed_operands ? op.children.back() : op.children.front();
    const NodePtr type = object ? infer_operand_type(*object, st_, current_scope_, &reg_) : nullptr;
    const Declaration* const cls = type ? class_decl_for_type(*type, st_, current_scope_, &reg_) : nullptr;
    if (!cls || !member_provably_inaccessible(*cls, *cls, *member, access_scope(), /*through_object=*/true)) return;
    report_lowering_error(diag_loc(op), "call to inaccessible member '" + std::string(member->name) + "'");
}

// [over.match.general]/3: `M m = s;`, `s + 39` through a private `operator M()` of `S` (#2735).
void Lowerer::report_inaccessible_conversion(const Function& fn, const Class* cls, const Node& at) {
    if (constexpr_if_depth_ != 0 || !fn.ast_back || !cls || !cls->ast_back || deleted_call_reported_.count(NodeKey{&at}))
        return;
    const Scope* const from = initializer_access_scope();
    const Scope* const body = st_.scope_for(cls->ast_back);
    const Declaration* const naming = body ? body->owning_decl : nullptr;
    const Scope* const owner = fn.owning_class && fn.owning_class->ast_back ? st_.scope_for(fn.owning_class->ast_back)
                                                                            : nullptr;
    if (!from || !naming || !owner || imports_an_unread_conversion_function(*naming)) return;
    const Declaration* member = instance_decl_of(*fn.ast_back);
    for (const auto& [name, declared] : owner->by_name) {
        if (member || name.substr(0, 9) != "operator ") continue;
        for (const Declaration* const d : declared) if (d && d->ast_node == fn.ast_back) member = d;
    }
    if (!member || using_declaration_makes_public(*naming, *member)
        || (!member_provably_inaccessible(*naming, *naming, *member, from, /*through_object=*/true)
                    && !(owner != body && base_access_provably_invalid(naming, owner->owning_decl, from)))) return;
    deleted_call_reported_.insert(NodeKey{&at});
    std::string text = "the conversion function '" + std::string(cls->name) + "::" + std::string(fn.name) + "' is inaccessible here";
    TypePtr made = fn.return_type;
    if (made && made->kind == TypeKind::Reference) made = made->pointee;
    if ((made && made->kind == TypeKind::Struct) || lowering_template_instance_body() || origin_unproven(current_fn_))
        return report_lowering_error(diag_loc(at), std::move(text));
    // `long n = s;` is judged by `validate_scalar_conversions`, which looks where nothing was refused before.
    Module::UntypedSite site;
    const DiagnosticLocation loc = diag_loc(at);
    site.line = loc.line;
    site.column = loc.column;
    site.tu_index = loc.tu_index;
    site.fn = unit_override_.is_none() ? current_fn_ : nullptr;
    site.unless_reported = true;
    site.text = std::move(text);
    module_->deferred_error_sites.push_back(std::move(site));
}

// Build a `Call` to `target` for the operator-overload form of a
// BinaryOp. Member operators consume LHS as `this` and RHS as the
// single parameter; free operators take both sides as call args.
// Each arg is bound according to the param's static type — by
// value via `to_rvalue` for non-reference params, or via
// `bind_ref` for `T&` / `const T&` params.
void Lowerer::mark_virtual_operator_call(IrNode& call, Class* static_recv) {
    Function* target = call.callee;
    if (!target || !target->is_virtual) return;
    call.kind = IrKind::VirtualCall;
    // Same slot search as the named member-call path: prefer the
    // receiver's static-class vtable (an override may sit at a
    // different index than in the class that first declared it), and
    // fall back to the target's own slot.
    Class* cls = static_recv ? static_recv : target->owning_class;
    int slot = -1;
    if (cls) {
        for (std::size_t i = 0; i < cls->vtable.size(); ++i) {
            if (matches_override(cls->vtable[i], target)) {
                slot = static_cast<int>(i);
                break;
            }
        }
    }
    if (slot < 0) slot = target->vtable_slot;
    if (slot >= 0) call.field_index = static_cast<std::uint32_t>(slot);
}

IrNodePtr Lowerer::lower_overloaded_bin_op(const Node& n, Function* target) {
    if (!target) return nullptr;
    // C++20 [over.match.oper]/3.4 — a synthesised REVERSED `==`
    // candidate consumes the operands in the other order: the RIGHT
    // AST operand is the function's left / receiver argument. Resolve
    // the two roles once here so every emitter below is order-agnostic.
    // #404.
    const Node& lhs_n = *n.children[n.is_reversed_operands ? 1 : 0];
    const Node& rhs_n = *n.children[n.is_reversed_operands ? 0 : 1];
    // (A static one has an explicit object parameter: both operands are its arguments.)
    if (target->owning_class && !target->is_static) {
        IrNodePtr obj_ir = lower_expr(lhs_n);
        if (!obj_ir) return nullptr;
        obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
        // C5 of #1051 — armed. Until now `Unknown` folded into "no
        // receiver class" here, exactly as the pre-C1 `class_of` did,
        // and `mark_virtual_operator_call` reads a null class as "not a
        // virtual dispatch": a VIRTUAL `operator@` on a receiver whose
        // type never resolved was static-dispatched, silently. The
        // `AddrOf` below also stamps `this_t` from the TARGET's owning
        // class whatever the receiver is, and
        // `materialize_if_class_prvalue` is a no-op on an untyped
        // prvalue, so the address taken need not even be of an object.
        // Zero firings over the 13-TU probe corpus (a resolved `target`
        // implies a typed receiver today) — this is a guard against the
        // shape, not a reduction of it.
        if (IrNodePtr ph = require_typed_operand(
                *this, obj_ir, TypePos::MemberBase,
                "receiver of member operator", lhs_n)) {
            return ph;
        }
        Class* recv_cls =
            class_of_operand(*obj_ir).class_or_null_folding_unknown();
        TypePtr this_t = module_->types.pointer_to(
            module_->types.struct_of(target->owning_class));
        auto addr = make_node(IrKind::UnaryOp, n);
        addr->un_op = UnOp::AddrOf;
        addr->type = this_t;
        addr->children.push_back(std::move(obj_ir));

        auto call = make_node(IrKind::Call, n);
        call->callee = target;
        call->type = target->return_type;
        mark_virtual_operator_call(*call, recv_cls);
        call->children.push_back(std::move(addr));

        // The synth `operator<` style takes one explicit parameter
        // (the RHS). The implicit `this` already sits at param 0,
        // so the explicit RHS binds to param index 1.
        //
        // #1290 — a BRACED RHS (`v = {1, 2, 3};`, `w += {1, 2};`).
        // [expr.ass]/9 makes `x = {…}` on a class type `x = T{…}`, and
        // when the class declares `operator=` the assignment is a CALL,
        // so this braced-init-list is an ordinary ARGUMENT at the
        // picked operator's parameter — the very shape
        // `lower_call_args` has routed since #112. It never asked:
        // `lower_expr` alone has no target type, so `{a, b}` came back
        // as `Placeholder "multi-element brace-init not yet supported"`
        // (the trap `std::vector<int> v; v = {1, 2, 3};` died on) and
        // `{x}` collapsed to the bare element. Ask the shared route,
        // which reads the target off the PARAMETER: an
        // `initializer_list<T>` parameter takes the list as an il
        // ([sequence.reqmts] — `v = il` is vector's il assignment, size
        // 3, not construct-then-move), a class parameter gets `T{…}`
        // through the one [over.match.list] selector, and an aggregate
        // parameter its positional decomposition. Declining leaves the
        // generic `lower_expr` below untouched, so the #751 empty-list
        // rescue further down still owns every shape it owned before.
        IrNodePtr rhs_ir;
        if (rhs_n.kind == NodeKind::InitList
            && target->params.size() >= 2 && target->params[1]) {
            rhs_ir = build_brace_list_for_param(rhs_n,
                                                target->params[1]->type);
            refuse_explicit_list_ctor(rhs_ir.get(), rhs_n);
        }
        if (!rhs_ir) rhs_ir = lower_expr(rhs_n);
        // #751 — an EMPTY braced RHS (`v = {};`, `s = {};`) has no
        // type of its own, so `lower_expr` answers null and every
        // binder below would hand that null to `bind_ref`; the callee
        // then died on "use of uninitialised reference" at its first
        // read of the parameter. The picked operator's parameter IS
        // the target type: value-initialise it ([dcl.init.list]/3.4)
        // exactly as the plain-Assign arm and `lower_call_args` do.
        // Only the class LHS reaches here — a class with no user
        // `operator=` has no `target` at all and takes the plain
        // arm's own rescue.
        if (!rhs_ir && rhs_n.kind == NodeKind::InitList
            && rhs_n.children.empty() && target->params.size() >= 2) {
            TypePtr vt = target->params[1]->type;
            if (vt && vt->kind == TypeKind::Reference && vt->pointee) {
                vt = vt->pointee;
            }
            if (vt && vt->kind == TypeKind::Struct && vt->class_def) {
                rhs_ir = build_class_init_prvalue(rhs_n, rhs_n, vt);
            } else if (vt && (vt->kind == TypeKind::Int
                              || vt->kind == TypeKind::Pointer
                              || vt->kind == TypeKind::Bool
                              || vt->kind == TypeKind::Float)) {
                auto z = make_node(vt->kind == TypeKind::Float
                                       ? IrKind::FloatConst
                                   : vt->kind == TypeKind::Bool
                                       ? IrKind::BoolConst
                                       : IrKind::IntConst,
                                   rhs_n);
                z->int_value = 0;
                z->float_value = 0.0;
                z->bool_value = false;
                z->type = vt;
                rhs_ir = std::move(z);
            }
            if (!rhs_ir) return nullptr;
        }
        TypePtr rhs_pt = target->params.size() >= 2
                             ? target->params[1]->type
                             : TypePtr{};
        const bool rhs_by_ref =
            rhs_pt && rhs_pt->kind == TypeKind::Reference;
        if (!rhs_by_ref && rhs_pt) {
            // CB-112 / CB-159 — user-defined conversion on the RHS of
            // an overloaded member operator, the same rule
            // `lower_call_args` applies at an ordinary by-value
            // argument site. `v[i] = flag` on a proxy container picks
            // `reference::operator=(bool)` with a class-typed RHS; the
            // RHS class's `operator bool()` has to run or the struct is
            // passed raw and the callee reads its first field.
            rhs_ir = apply_user_conversion(
                std::move(rhs_ir), rhs_pt, rhs_n, ConvInit::Copy, nullptr,
                target->params[1] ? target->params[1]->ast_back : nullptr);
        }
        // #266 — the mirror direction, and the same one `lower_call_args`
        // already covers at an ordinary argument site (#267 / #516): an
        // RHS that needs a CONVERTING CTOR to reach the parameter's class
        // must materialise that temporary here. `optional<P> o; o = p;`
        // picks an `operator=(const optional&)` / `operator=(optional&&)`
        // overload, and without this the raw `&p` was bound as the
        // `optional&` argument — the body then read `optional`'s fields
        // off a `P` and the interp aborted with "FieldAccess parent is
        // not a struct value" (silently wrong values whenever the two
        // layouts happened to agree). A constructor template (a closure
        // assigned to a `std::function`) is one of its candidates, an
        // explicit one is none, and an object of a class derived from the
        // parameter's binds as it is.
        // `maybe_convert_arg_via_ctor` yields an ExprBlock already typed
        // as the parameter (reference-bound when the param is a
        // reference), so it must not be re-bound / re-decayed below.
        maybe_convert_arg_via_ctor(rhs_ir, rhs_pt, rhs_n,
                                   /*bind_reference=*/true,
                                   /*allow_class_arg=*/true,
                                   ConvInit::Copy, nullptr,
                                   InitCategory::AsWritten, target, 1);
        // D3 (lower_byval.cpp) — one funnel. The `bind_ref` /
        // `slice_to_base_subobject` + `copy_construct_by_value_arg` +
        // `to_rvalue` fork (#643/#469/#475) is `pass_arg`; a by-value
        // class parameter of a member operator (`Buf& operator=(Buf
        // o)`, copy-and-swap) now gets the D2 caller-owned temp
        // passed by address, so the callee may move out of it.
        call->children.push_back(pass_arg(std::move(rhs_ir), rhs_pt, rhs_n,
                        InitCategory::AsWritten, target, 1));
        return call;
    }
    // Free operator: both operands as call args.
    auto call = make_node(IrKind::Call, n);
    call->callee = target;
    call->type = target->return_type;
    for (std::size_t i = 0; i < 2; ++i) {
        const Node& arg_n = (i == 0) ? lhs_n : rhs_n;
        TypePtr pt = i < target->params.size() ? target->params[i]->type
                                               : TypePtr{};
        // #1290 — the same braced-argument route as the member arm
        // above; a FREE `operator+=(W&, const W&)` takes `w += {1, 2}`
        // at its second parameter exactly as an ordinary call would.
        IrNodePtr arg;
        if (arg_n.kind == NodeKind::InitList && pt) {
            arg = build_brace_list_for_param(arg_n, pt);
        }
        if (!arg) arg = lower_expr(arg_n);
        const bool by_ref = pt && pt->kind == TypeKind::Reference;
        if (!by_ref && pt) {
            // Same conversion for a free operator's by-value
            // parameters — `q + n` with `operator+(Q, int)` and an
            // `n` whose class has `operator int()`.
            arg = apply_user_conversion(
                std::move(arg), pt, arg_n, ConvInit::Copy, nullptr,
                target->params[i] ? target->params[i]->ast_back : nullptr);
        }
        // #266 — converting-ctor materialisation, as in the member
        // branch above.
        maybe_convert_arg_via_ctor(arg, pt, arg_n,
                                   /*bind_reference=*/true,
                                   /*allow_class_arg=*/true,
                                   ConvInit::Copy, nullptr,
                                   InitCategory::AsWritten, target, i);
        // D3 (lower_byval.cpp) — one funnel; the `bind_ref` /
        // slice + `copy_construct_by_value_arg` + `to_rvalue` fork
        // (#643) lives inside it, and a free operator's by-value
        // class parameter (`Q operator+(Q a, Q b)`) gets its D2 temp.
        call->children.push_back(pass_arg(std::move(arg), pt, arg_n,
                        InitCategory::AsWritten, target, i));
    }
    return call;
}

// #828 gap 2 — one alias hop for a type-name NameRef: `using PM =
// int (S::*)();` / `typedef int (S::*PM)();`. Returns the alias's
// target type node, or null when `name` isn't a type alias. The
// NameRef reaching us is usually a COPY made by `infer_type` off the
// variable's type slot, and a copy deliberately drops `resolved_decl`
// (#472), so the pin is only a fast path and ordinary name lookup is
// the one that actually fires. Returned node is owned by the AST,
// which outlives lowering.
static const Node* member_ptr_alias_target(const Node& name,
                                           SymbolTable& st,
                                           const Scope* scope) {
    const Declaration* d = name.resolved_decl;
    if (!d) {
        LookupRequest req;
        req.path = {name.text};
        req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup_declared_before(st, req, name.tu_order);   // #2612
        if (!res.found_any() || res.is_ambiguous) return nullptr;
        for (const Declaration* c : res.candidates) {
            if (c) { d = c; break; }
        }
    }
    if (!d || !d->ast_node) return nullptr;
    const Node& decl = *d->ast_node;
    // `using X = Y;` keeps the target in children[1] (after the
    // name); `typedef Y X;` in children[0] — same split
    // `unwrap_alias_step` (deduce_types.cpp) uses.
    if (decl.kind == NodeKind::UsingAliasDecl && decl.children.size() >= 2) {
        return decl.children[1].get();
    }
    if (decl.kind == NodeKind::TypedefDecl && !decl.children.empty()) {
        return decl.children[0].get();
    }
    return nullptr;
}

// #611 — the type of a pointer-to-member expression, as an AST
// `MemberPointerType` node. The returned `NodePtr` OWNS the inferred
// tree; `out_mpt` borrows into it — or, when the type was reached
// through a `using` / `typedef` alias, into the alias declaration's
// own subtree in the AST (which outlives lowering either way). Null
// when `expr` isn't a pointer to member.
NodePtr Lowerer::member_pointer_type_of(const Node& expr,
                                        const Node*& out_mpt) {
    out_mpt = nullptr;
    NodePtr owner = infer_type(expr, st_, current_scope_);
    const Node* cur = owner.get();
    // Peel reference / cv wrappers AND any alias chain: without the
    // alias hop `PM pm = &S::get; (s.*pm)()` sees a bare NameRef and
    // every `.*` / `->*` reading below falls through to a Placeholder
    // (#828 gap 2). Bounded like every other alias chase in the tree.
    for (int hop = 0; cur && hop < 8; ++hop) {
        if (cur->kind == NodeKind::QualifiedType
            || cur->kind == NodeKind::ReferenceType) {
            cur = cur->children.empty() ? nullptr : cur->children[0].get();
            continue;
        }
        if (cur->kind == NodeKind::DecltypeExpr) {
            NodePtr denoted = infer_decltype_type(*cur, st_, current_scope_, &reg_);
            if (!denoted || denoted->kind == NodeKind::DecltypeExpr) break;
            owner = std::move(denoted);
            cur = owner.get();
            continue;
        }
        // `H::t r`, `Bx<int C::*>::t r`: an alias of a class is one too.
        const Node* target = cur->kind == NodeKind::NameRef
            ? member_ptr_alias_target(*cur, st_, current_scope_)
            : cur->kind == NodeKind::QualifiedName ? peel_type_alias_chain(cur, st_, current_scope_, &reg_) : nullptr;
        if (!target || target == cur) break;
        cur = target;
    }
    if (cur && cur->kind == NodeKind::MemberPointerType
        && cur->children.size() >= 2) {
        out_mpt = cur;
    }
    return owner;
}

// #2178/#2219: .* requires an object, and layout compatibility does not
// make an unrelated object a valid receiver. Prove these invalid cases here;
// access and ambiguity along an existing base path have separate rules.
// A missing class/base definition leaves the relationship unknown.
bool Lowerer::reject_invalid_member_pointer_receiver(const Node& application,
                                                    const IrNode& receiver,
                                                    const Class& owner) {
    TypePtr type = receiver.type;
    while (type && type->kind == TypeKind::Reference) type = type->pointee;
    if (application.punct_id == PunctuatorId::DotStar
        && type && type->kind == TypeKind::Pointer) {
        report_lowering_error(diag_loc(application),
            "left operand of '.*' must be a class object, not a pointer");
        return true;
    }
    if (application.punct_id == PunctuatorId::ArrowStar) {
        if (!type || type->kind != TypeKind::Pointer) return false;
        type = type->pointee;
    }
    if (!type || type->kind != TypeKind::Struct || !type->class_def) return false;
    const Class* object = type->class_def;
    const Scope* object_scope = object->ast_back ? st_.scope_for(object->ast_back) : nullptr;
    const Scope* owner_scope = owner.ast_back ? st_.scope_for(owner.ast_back) : nullptr;
    if (constexpr_if_depth_ == 0 && object_scope && owner_scope
        && base_access_provably_invalid(object_scope->owning_decl,
            owner_scope->owning_decl, current_scope_)) {
        report_lowering_error(diag_loc(application),
            "member pointer receiver has an inaccessible or ambiguous base");
        return true;
    }

    std::vector<const Class*> work{object};
    std::vector<const Class*> seen;
    while (!work.empty()) {
        const Class* cls = work.back();
        work.pop_back();
        if (cls == &owner) return false;
        if (!cls || !cls->ast_back || cls->ast_back->is_dependent) return false;
        if (std::find(seen.begin(), seen.end(), cls) != seen.end()) continue;
        seen.push_back(cls);
        if (seen.size() > 256) return false;
        bool complete = false;
        for (const auto& child : cls->ast_back->children) {
            if (child && child->kind == NodeKind::ClassBody) complete = true;
        }
        if (!complete) return false;
        for (const Class* base : cls->bases) work.push_back(base);
    }
    report_lowering_error(diag_loc(application),
        "member pointer of '" + std::string(owner.name)
        + "' cannot be applied to unrelated class '" + std::string(object->name) + "'");
    return true;
}

// #611 — `obj .* mp` / `ptr ->* mp` where `mp` points to a DATA
// member. Returns null when the operands don't have that shape (a
// member-FUNCTION pointer included: `p .* pf` is only ever the callee
// of a call, and `lower_call_expr` owns that shape), leaving the
// caller's Placeholder to name the failure.
IrNodePtr Lowerer::lower_member_ptr_access(const Node& n) {
    const Node* mpt = nullptr;
    NodePtr mpt_owner = member_pointer_type_of(*n.children[1], mpt);
    if (!mpt) return nullptr;
    if (mpt->children[0]->kind == NodeKind::FunctionType) return nullptr;
    Class* cls = class_for_qualifier(*mpt->children[1]);
    TypePtr member_t = lower_type(*mpt->children[0]);
    if (!cls || !member_t) return nullptr;
    // #3015 — a member FUNCTION pointer spelled through a typedef of a
    // function type (`Fn S::* pm`) is the call arm's too.
    if (member_t->kind == TypeKind::Function) return nullptr;

    IrNodePtr obj = lower_expr(*n.children[0]);
    if (!obj) return nullptr;
    if (reject_invalid_member_pointer_receiver(n, *obj, *cls))
        return placeholder(n, "invalid member-pointer receiver");
    if (n.punct_id == PunctuatorId::ArrowStar) {
        auto deref = make_node(IrKind::UnaryOp, n);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(cls);
        deref->children.push_back(to_rvalue(std::move(obj)));
        obj = std::move(deref);
    } else {
        // `f() .* mp` — a class prvalue needs storage before a
        // subobject of it can be named.
        obj = materialize_if_class_prvalue(std::move(obj), n);
    }
    auto out = make_node(IrKind::MemberPtrAccess, n);
    out->class_ref = cls;
    out->type = member_t;
    out->children.push_back(std::move(obj));
    out->children.push_back(to_rvalue(lower_expr(*n.children[1])));
    return out;
}

// #1337 — the class's OWN copy / move assignment operator, the one the
// RHS's value category selects, is `Lowerer::class_assign_op`
// (lower_collect.cpp) since #1050: the one predicate every assignment
// emitter and the ownership census ask. Both are in `Class::methods`
// since the synthesis records a DELETED implicit operator instead of
// discarding it, so it is a lookup, not a second walk over the members.

// #1337 — a USE of a DELETED assignment operator, in either spelling:
// the user's `= delete`, or the deletion [class.copy.assign]/7 forces
// on the implicit / `= default`ed one when a subobject's own copy or
// move assignment is deleted. BOTH routes to an assignment ask: the
// operator-call route (a resolved `operator=` target, which would
// otherwise emit a `Call` to a body-less function) and the plain
// `Assign` arm, which is what a class with no callable `operator=`
// falls to and which would otherwise write a bitwise IMAGE of one
// object over another — two owners of one cell for a `unique_ptr`
// member, the silent `b = a` of the issue. Loud once per site, and the
// expression becomes a Placeholder so nothing runs.
IrNodePtr Lowerer::refuse_deleted_assign(const Node& site,
                                         const Function& op,
                                         bool always_placeholder) {
    std::string msg = "use of deleted assignment operator";
    if (op.owning_class) {
        msg += " of '";
        msg.append(op.owning_class->name.data(),
                   op.owning_class->name.size());
        msg += "'";
    }
    if (op.ast_back && op.ast_back->is_deleted
        && !op.ast_back->deleted_reason.empty()) {
        msg += ": ";
        msg.append(op.ast_back->deleted_reason.data(),
                   op.ast_back->deleted_reason.size());
    } else if (!op.implicit_deleted_reason.empty()) {
        msg += " (implicitly deleted: ";
        msg += op.implicit_deleted_reason;
        msg += ")";
    }
    return refuse_deleted_assign(site, msg, always_placeholder);
}

// #1050 — the assignment leg's `Deleted` verdict for the one deletion
// that has NO Function to name: [class.copy.assign]/2's copy assignment
// operator a user-declared move constructor / move assignment deletes
// (#1392 records it on the CLASS, `implicit_copy_assign_deleted`). The
// plain `=` arm used to store a bitwise IMAGE there — `struct T {
// T(T&&); ~T(); }; b = a;` ran with two owners of one cell, where clang
// rejects the program. Same report / deferral policy as the Function
// spelling above.
IrNodePtr Lowerer::refuse_deleted_assign(const Node& site, const Class& cls,
                                         bool rhs_selects_move,
                                         bool always_placeholder) {
    // #2906 — the operator THIS assignment selects (the same choice as
    // `class_assign_op`'s Function-less arm) is a user-declared one whose
    // requires-clause is not satisfied ([over.match.viable]/3): not a
    // deletion, but no viable operator, and no implicit one. A
    // constrained-out MOVE operator met by an lvalue is not this case:
    // the lvalue selects the copy operator, which that user-declared move
    // operator deletes — the message below.
    const bool move_out =
        rhs_selects_move && cls.move_assign_constrained_out;
    if (move_out || cls.copy_assign_constrained_out) {
        std::string msg = "no viable assignment operator of '";
        msg.append(cls.name.data(), cls.name.size());
        msg += move_out
            ? "' (the associated constraints of its user-declared move "
              "assignment operator are not satisfied)"
            : "' (the associated constraints of its user-declared copy "
              "assignment operator are not satisfied, and no implicit "
              "one is declared)";
        // A PROVEN-discarded `if constexpr` arm of a templated entity
        // ([stmt.if]/2: its condition folded, and not to this arm) is
        // never instantiated,
        // so its assignment does not make the program ill-formed. cpplet
        // still lowers that arm (`discarded_arm_depth_`); the site stays
        // unreported and becomes a Placeholder, never an image store.
        // Only this refusal, which #2906 introduced, is muted: the
        // pre-existing deletion reports below keep their behaviour.
        if (discarded_arm_depth_ > 0) return hard_placeholder(site, msg);
        return refuse_deleted_assign(site, msg, always_placeholder);
    }
    std::string msg = "use of deleted assignment operator of '";
    msg.append(cls.name.data(), cls.name.size());
    msg += "' (implicitly deleted: a user-declared move constructor or "
           "move assignment operator deletes the implicit copy "
           "assignment operator)";
    return refuse_deleted_assign(site, msg, always_placeholder);
}

IrNodePtr Lowerer::refuse_deleted_assign(const Node& site,
                                         const std::string& msg,
                                         bool always_placeholder) {
    const bool deferred = lowering_error_defers();
    if (!deleted_call_reported_.count(NodeKey{&site})) {
        deleted_call_reported_.insert(NodeKey{&site});
        DiagnosticLocation loc;
        loc.line = site.start_loc.line;
        loc.column = site.start_loc.column;
        report_lowering_error(loc, msg);
    }
    // #493's rule, applied to this refusal: cpplet materialises EVERY
    // member body of a class-template instance, so a body a conforming
    // compiler never instantiates still reaches the lowerer —
    // `vector<T>::insert(const_iterator, const T&)`'s `_data[idx] =
    // tmp;` for a move-only `T` is the shape. There the report is
    // DEFERRED and re-checked once the module exists, and replacing the
    // statement with a Placeholder as well would only bloat a body that
    // is never entered; if the member IS called, the flushed error
    // rejects the program before it runs. Null = "keep today's
    // lowering"; the caller falls through. A resolved-callee site asks
    // for the Placeholder unconditionally — there the alternative is a
    // `Call` to a body-less function.
    if (deferred && !always_placeholder) return nullptr;
    return hard_placeholder(site, msg);
}

// L6 — the proof behind `diagnose_operands_without_operator`.
// Every helper answers ONE-SIDED: `true` only for a shape it can decide.
namespace {

bool is_comparison_operator_name(std::string_view t) {
    return t == "operator==" || t == "operator!=" || t == "operator<"
        || t == "operator>" || t == "operator<=" || t == "operator>="
        || t == "operator<=>";
}

// Any comparison operator / conversion function named anywhere in the
// subtree: an `OperatorName` with a comparison spelling, or the bare
// `operator` of a conversion function (`operator long`, `operator T`).
// Nested classes are walked too (over-approximation: blocks the proof).
// An AST `OperatorName` keeps its identity in `punct_id` (the dump's
// `operator==` spelling is synthesised, `text` is empty).
bool is_comparison_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Equal: case PunctuatorId::NotEqual:
        case PunctuatorId::Less: case PunctuatorId::LessEqual:
        case PunctuatorId::Greater: case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship:
            return true;
        default:
            return false;
    }
}

// A conversion function's name: no operator punctuator, no `new` /
// `delete` keyword, no literal suffix (`conv_target_of_operator_name`'s
// own test, minus its target-shape filter — any such name counts).
bool is_conversion_operator_name(const Node& op) {
    return op.kind == NodeKind::OperatorName
        && op.punct_id == PunctuatorId::Invalid
        && op.keyword_id == KeywordId::Invalid && op.ud_suffix.empty();
}

bool subtree_names_comparison_or_conversion(const Node& n) {
    if (n.kind == NodeKind::OperatorName
        && (is_comparison_punct(n.punct_id)
            || is_conversion_operator_name(n))) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && subtree_names_comparison_or_conversion(*c)) return true;
    }
    return false;
}

const Node* peel_ref_cv(const Node* t) {
    while (t && (t->kind == NodeKind::ReferenceType
                 || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t;
}

const Declaration* type_decl_of(const Node& t) {
    if (t.resolved_decl) return t.resolved_decl;
    if (t.kind == NodeKind::QualifiedName && !t.children.empty()
        && t.children.back()) {
        return t.children.back()->resolved_decl;
    }
    return nullptr;
}

bool subtree_has_template_param(const Node& n) {
    if (n.kind == NodeKind::NameRef
        && (n.is_dependent
            || (n.resolved_decl
                && n.resolved_decl->kind == DeclKind::TemplateParam))) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && subtree_has_template_param(*c)) return true;
    }
    return false;
}

// `ns::Outer<int>::In<char>` -> `In`: the LAST `::` component outside
// any template argument list, then that component's own head. (Round 1
// cut at the first `<` first and read `Outer<int>::In` as `Outer`.)
std::string_view leaf_head(std::string_view s) {
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char ch = s[i];
        if (ch == '<') {
            ++depth;
        } else if (ch == '>') {
            if (depth > 0) --depth;
        } else if (depth == 0 && ch == ':' && i + 1 < s.size()
                   && s[i + 1] == ':') {
            start = i + 2;
            ++i;
        }
    }
    s = s.substr(start);
    const auto lt = s.find('<');
    if (lt != std::string_view::npos) s = s.substr(0, lt);
    return s;
}

// A class `X` (its ClassDecl) that can only be initialised from an
// unrelated class through a converting constructor: true when its body
// declares no constructor other than the copy / move constructor and
// inherits none (`using B::B`). A ctor TEMPLATE or any other parameter
// list keeps the question open.
bool class_has_no_converting_ctor(const Node& class_decl,
        const std::vector<std::string_view>& operand_names) {
    const Node* body = nullptr;
    for (const auto& c : class_decl.children) {
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return false;   // incomplete here: unknown
    for (const auto& m : body->children) {
        if (!m) continue;
        const Node* d = m.get();
        if (d->kind == NodeKind::UsingDecl) return false;
        if (d->kind == NodeKind::DeclModifierList && !d->children.empty()) {
            // A plain `explicit` ctor never converts implicitly
            // ([class.conv.ctor]/1). Only the bare keyword: every other
            // child must be a keyword too (an `explicit(expr)` is not
            // decided here).
            bool is_explicit = false, plain = true;
            for (std::size_t i = 0; i + 1 < d->children.size(); ++i) {
                const Node* k = d->children[i].get();
                if (!k || k->kind != NodeKind::TokenKw) {
                    plain = false;
                } else if (k->keyword_id == KeywordId::Explicit) {
                    is_explicit = true;
                }
            }
            d = d->children.back().get();
            if (!d) continue;
            if (is_explicit && plain
                && (d->kind == NodeKind::CtorDecl
                    || d->kind == NodeKind::CtorDef)) {
                continue;
            }
        }
        if (d->kind == NodeKind::TemplateDecl) {
            for (const auto& tc : d->children) {
                if (tc && (tc->kind == NodeKind::CtorDecl
                           || tc->kind == NodeKind::CtorDef)) {
                    return false;
                }
            }
            continue;
        }
        if (d->kind != NodeKind::CtorDecl && d->kind != NodeKind::CtorDef) {
            continue;
        }
        const Node* pl = nullptr;
        for (const auto& cc : d->children) {
            if (cc && cc->kind == NodeKind::ParamList) pl = cc.get();
        }
        if (!pl) return false;
        std::size_t nparams = 0;
        const Node* first = nullptr;
        for (const auto& p : pl->children) {
            if (!p) continue;
            if (p->kind != NodeKind::ParamDecl) return false;   // `...`
            if (!first) first = p.get();
            ++nparams;
        }
        if (nparams == 0) continue;            // default ctor
        if (first->children.empty()) return false;
        // Can the operand reach the FIRST parameter in ONE standard
        // conversion sequence ([over.best.ics]/4: a second user-defined
        // conversion is never allowed here)? The operand has no
        // conversion function, so only a parameter naming the operand's
        // class or one of its bases can; a fundamental / pointer / enum
        // / `nullptr_t` parameter, or another class, cannot. Anything
        // else (a template parameter, an alias, an unresolved name) is
        // unknown — the ctor counts as converting.
        const Node* pt = peel_ref_cv(first->children[0].get());
        if (!pt) return false;
        if (subtree_has_template_param(*pt)) return false;
        if (pt->kind == NodeKind::BuiltinType
            || pt->kind == NodeKind::PointerType
            || pt->kind == NodeKind::MemberPointerType) {
            continue;
        }
        if (pt->kind != NodeKind::NameRef
            && pt->kind != NodeKind::QualifiedName) {
            return false;
        }
        const Node* last = pt->kind == NodeKind::QualifiedName
                               && !pt->children.empty()
                           ? pt->children.back().get() : pt;
        if (last && last->kind == NodeKind::NameRef
            && last->text == "nullptr_t") {
            continue;
        }
        const Declaration* pd = type_decl_of(*pt);
        if (!pd || pd->kind != DeclKind::Type || !pd->ast_node) return false;
        if (pd->ast_node->kind == NodeKind::EnumDecl) continue;
        if (pd->ast_node->kind != NodeKind::ClassDecl) return false;
        for (auto nm : operand_names) {
            if (nm == pd->name) return false;   // binds the operand
        }
    }
    return true;
}

// Every namespace-scope or friend comparison operator under `n`.
// `friend_of` = the innermost enclosing class's head name; a friend
// declared there is a HIDDEN friend, visible only through ADL when that
// class is associated with an operand ([basic.lookup.argdep]/4.3,
// [namespace.memdef]/3). Empty when the class head is not a plain name —
// then it is treated like a namespace-scope candidate (never skipped).
// A plain recursive function, not a self-referencing `std::function`
// lambda: cpplet's own self-interpretation must compile this TU.
void gather_comparison_candidates(const Node& n, bool member_ctx,
                                  std::string_view friend_of,
                                  std::vector<const Node*>& out,
                                  std::vector<std::string_view>& out_friend_of,
                                  std::vector<std::string_view>& nested_names,
                                  bool& unknown) {
    const bool is_fn = n.kind == NodeKind::FuncDecl
        || n.kind == NodeKind::FuncDef;
    if (is_fn) {
        for (const auto& c : n.children) {
            if (c && c->kind == NodeKind::OperatorName
                && is_comparison_punct(c->punct_id) && !member_ctx) {
                out.push_back(&n);
                out_friend_of.push_back(friend_of);
            }
        }
        return;   // a body cannot declare an operator
    }
    if (n.kind == NodeKind::UsingDecl
        && subtree_names_comparison_or_conversion(n)) {
        unknown = true;   // `using N::operator==;`
        return;
    }
    // A comparison `OperatorName`, or a raw `operator` keyword token, met
    // OUTSIDE a folded FuncDecl / FuncDef head: a declaration the parser
    // did not fold (e.g. a `typename id<T>::type` parameter left in a
    // ParenGroup) — its candidate cannot be read, so nothing is proven.
    if ((n.kind == NodeKind::OperatorName && is_comparison_punct(n.punct_id))
        || (n.kind == NodeKind::TokenKw
            && n.keyword_id == KeywordId::Operator)) {
        unknown = true;
        return;
    }
    std::string_view inner = friend_of;
    // A class defined inside another class: its IR name does not carry
    // the enclosing class, which is an ASSOCIATED class for ADL
    // ([basic.lookup.argdep]/3.2) — remember its name so the hidden-friend
    // skip below is never taken for it.
    if (n.kind == NodeKind::ClassBody) {
        for (const auto& c : n.children) {
            const Node* d = c.get();
            if (d && d->kind == NodeKind::TemplateDecl && d->children.size() >= 2) {
                d = d->children.back().get();
            }
            if (d && d->kind == NodeKind::ClassDecl && !d->children.empty()
                && d->children[0]) {
                nested_names.push_back(d->children[0]->kind == NodeKind::NameRef
                                           ? d->children[0]->text
                                           : std::string_view{"<?>"});
            }
        }
    }
    if (n.kind == NodeKind::ClassDecl) {
        inner = (!n.children.empty() && n.children[0]
                 && n.children[0]->kind == NodeKind::NameRef)
                    ? n.children[0]->text : std::string_view{};
    } else if (n.kind == NodeKind::NamespaceBody
               || n.kind == NodeKind::Root) {
        inner = {};
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        bool m = false;
        if (n.kind == NodeKind::ClassBody) {
            m = true;
        } else if (n.kind == NodeKind::TemplateDecl
                   || n.kind == NodeKind::DeclModifierList) {
            m = member_ctx;
        }
        if (n.kind == NodeKind::DeclModifierList) {
            for (const auto& k : n.children) {
                if (k && k->kind == NodeKind::TokenKw
                    && k->keyword_id == KeywordId::Friend) {
                    m = false;
                }
            }
        }
        gather_comparison_candidates(*c, m, inner, out, out_friend_of,
                                     nested_names, unknown);
    }
}

// Part (1) of the proof for one operand class `c` and, transitively,
// its bases: nothing comparison-shaped may be declared. `names` collects
// the class-name heads an argument of that operand can bind (itself and
// every base, derived-to-base), `quals` every walked class's qualified
// name (for the enclosing-class ADL association).
bool walk_operand_class(const Class* c, std::vector<std::string_view>& names,
                        std::vector<std::string_view>& quals, int depth) {
    if (!c || depth > 64) return false;
    if (c->name.find("__lambda") != std::string_view::npos) return false;
    if (!c->ast_back || c->ast_back->kind != NodeKind::ClassDecl) {
        return false;
    }
    if (subtree_names_comparison_or_conversion(*c->ast_back)) return false;
    for (const Function* m : c->methods) {
        if (!m) continue;
        if (is_comparison_operator_name(m->name)) return false;
        if (m->name.rfind("operator ", 0) == 0
            && m->name.rfind("operator new", 0) != 0
            && m->name.rfind("operator delete", 0) != 0) {
            return false;                  // a conversion function
        }
    }
    std::size_t ast_bases = 0;
    for (const auto& ch : c->ast_back->children) {
        if (ch && ch->kind == NodeKind::BaseSpec) ++ast_bases;
    }
    if (ast_bases != c->bases.size()) return false;
    for (std::size_t i = 0; i < c->base_is_dependent.size(); ++i) {
        if (c->base_is_dependent[i]) return false;
    }
    names.push_back(leaf_head(c->leaf.empty() ? c->name : c->leaf));
    names.push_back(leaf_head(c->name));
    quals.push_back(c->name);
    for (const Class* b : c->bases) {
        if (!walk_operand_class(b, names, quals, depth + 1)) return false;
    }
    return true;
}

}  // namespace

bool Lowerer::class_comparison_provably_has_no_candidate(const Class* lhs,
                                                         const Class* rhs) {
    // (1) the member / hidden-friend / conversion half, per operand class
    //     and every base (transitively): nothing comparison-shaped may be
    //     declared at all. `names` collects the class-name heads an
    //     argument of that operand can bind by derived-to-base.
    std::vector<std::string_view> quals;   // every walked class, qualified
    std::vector<std::string_view> lnames, rnames;
    if (!walk_operand_class(lhs, lnames, quals, 0)) return false;
    if (!walk_operand_class(rhs, rnames, quals, 0)) return false;

    // (2) the non-member half: every namespace-scope or friend comparison
    //     operator in the TU, gathered once.
    if (!cmp_candidates_built_) {
        cmp_candidates_built_ = true;
        if (lower_root_) {
            gather_comparison_candidates(*lower_root_, false, {},
                                         cmp_nonmember_candidates_,
                                         cmp_candidate_friend_of_,
                                         cmp_nested_class_names_,
                                         cmp_candidates_unknown_);
        }
        else {
            cmp_candidates_unknown_ = true;
        }
    }
    if (cmp_candidates_unknown_) return false;

    // A parameter the operand of class `names` can provably never reach:
    // a non-class type (the class has no conversion function — (1)), an
    // enum, a class it is not / does not derive from and that has no
    // converting constructor, or a DEDUCED class-template-id of a
    // template it is not an instance of ([temp.deduct.call]/4).
    auto param_excludes = [&](const Node* ptype,
                              const std::vector<std::string_view>& names,
                              bool is_template) -> bool {
        const Node* t = peel_ref_cv(ptype);
        if (!t) return false;
        auto named = [&](std::string_view s) {
            for (auto nm : names) {
                if (nm == s) return true;
            }
            return false;
        };
        switch (t->kind) {
            case NodeKind::BuiltinType:
            case NodeKind::PointerType:
            case NodeKind::MemberPointerType:
                return !subtree_has_template_param(*t);
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                if (subtree_has_template_param(*t)) return false;
                const Declaration* d = type_decl_of(*t);
                if (!d || d->kind != DeclKind::Type || !d->ast_node) {
                    return false;
                }
                if (d->ast_node->kind == NodeKind::EnumDecl) return true;
                if (d->ast_node->kind != NodeKind::ClassDecl) return false;
                if (named(d->name)) return false;
                return class_has_no_converting_ctor(*d->ast_node, names);
            }
            case NodeKind::TemplateId: {
                if (!is_template || t->children.empty() || !t->children[0]) {
                    return false;
                }
                if (!subtree_has_template_param(*t)) return false;
                const Node& head = *t->children[0];
                const Declaration* d = type_decl_of(head);
                if (!d || d->kind != DeclKind::Type || !d->ast_node
                    || d->ast_node->kind != NodeKind::ClassDecl) {
                    return false;
                }
                return !named(d->name);
            }
            default:
                return false;
        }
    };
    // Hidden friends are skipped only when every associated class is
    // known: no operand class (or base) is a template instance, whose
    // template ARGUMENTS' classes are associated too.
    bool assoc_closed = true;
    for (auto nm : quals) {
        if (nm.find('<') != std::string_view::npos) assoc_closed = false;
    }
    // Plain loops over named vectors (no braced lists of pointers): this
    // TU is compiled by cpplet itself (self-interp), keep it to shapes it
    // types.
    std::vector<std::string_view> all_names(lnames);
    all_names.insert(all_names.end(), rnames.begin(), rnames.end());
    for (std::size_t i = 0; i < all_names.size(); ++i) {
        if (all_names[i].empty()) assoc_closed = false;
        for (std::size_t k = 0; k < cmp_nested_class_names_.size(); ++k) {
            if (cmp_nested_class_names_[k] == all_names[i]
                || cmp_nested_class_names_[k] == "<?>") {
                assoc_closed = false;   // a nested class: enclosing unknown
            }
        }
    }
    for (std::size_t ci = 0; ci < cmp_nonmember_candidates_.size(); ++ci) {
        const Node* fn = cmp_nonmember_candidates_[ci];
        const std::string_view friend_of = cmp_candidate_friend_of_[ci];
        if (assoc_closed && !friend_of.empty()) {
            // The class of which an operand class (or base) is a MEMBER
            // is associated too ([basic.lookup.argdep]/3.2): every
            // `::`-component of the qualified names counts (a namespace
            // component only over-approximates).
            bool associated = false;
            for (std::size_t i = 0; i < all_names.size(); ++i) {
                if (all_names[i] == friend_of) associated = true;
            }
            for (std::size_t qi = 0; qi < quals.size(); ++qi) {
                const std::string_view q = quals[qi];
                std::size_t pos = 0;
                while (pos <= q.size()) {
                    std::size_t e = q.find("::", pos);
                    if (e == std::string_view::npos) e = q.size();
                    if (q.substr(pos, e - pos) == friend_of) {
                        associated = true;
                    }
                    pos = e + 2;
                }
            }
            if (!associated) continue;   // invisible hidden friend
        }
        const Node* pl = nullptr;
        for (const auto& c : fn->children) {
            if (c && c->kind == NodeKind::ParamList) pl = c.get();
        }
        if (!pl) return false;
        std::vector<const Node*> params;
        for (const auto& p : pl->children) {
            if (!p) continue;
            if (p->kind != NodeKind::ParamDecl || p->children.empty()) {
                return false;
            }
            params.push_back(p->children[0].get());
        }
        if (params.size() != 2) {
            if (params.size() == 1) continue;   // a unary operator
            return false;
        }
        // Is `fn` a function template? Its parent chain is not kept, so
        // ask the parameter types: a template parameter in either makes
        // it one (a non-template friend of a class template names the
        // template's own parameters too — treated alike, both deduce
        // nothing from a non-instance).
        const bool is_template = subtree_has_template_param(*params[0])
            || subtree_has_template_param(*params[1]);
        // Normal order (lhs, rhs) and the C++20 reversed / rewritten
        // order (rhs, lhs) must BOTH be excluded.
        const bool normal = param_excludes(params[0], lnames, is_template)
            || param_excludes(params[1], rnames, is_template);
        const bool reversed = param_excludes(params[0], rnames, is_template)
            || param_excludes(params[1], lnames, is_template);
        if (!normal || !reversed) return false;
    }
    return true;
}

// Is one of the two a pointer, and both of a type that is no class and that is known?
static bool takes_a_pointer_operand(const IrNode& lhs, const IrNode& rhs) {
    bool pointer = false;
    for (const IrNode* const e : {&lhs, &rhs}) {
        TypePtr t = e->type;
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t) return false;
        if (t->kind == TypeKind::Pointer || t->kind == TypeKind::Array) {
            if (!t->pointee) return false;
            pointer = true;
        } else if (t->kind != TypeKind::Int && t->kind != TypeKind::Float && t->kind != TypeKind::Bool) {
            return false;
        }
    }
    return pointer;
}

bool Lowerer::diagnose_operands_without_operator(
        const IrNodePtr& lhs, const IrNodePtr& rhs, const Node& n) {
    if (n.resolved_decl || n.is_reversed_operands) return false;
    // Inside either arm of an `if constexpr` (cpplet lowers both as a
    // runtime `If`; the discarded one is never instantiated, [stmt.if]/2,
    // and which one that is is not decided here).
    if (constexpr_if_depth_ > 0) return false;
    const Class* cls[2] = {nullptr, nullptr};
    std::string types[2];
    const IrNodePtr* sides[2] = {&lhs, &rhs};
    for (int i = 0; i < 2; ++i) {
        const IrNodePtr& e = *sides[i];
        if (!e || e->kind == IrKind::Placeholder || !e->type) return false;
        TypePtr t = e->type;
        if (t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
        types[i] = type_name(t);
        if (t->kind != TypeKind::Struct || !t->class_def) continue;
        const ClassOf co = class_of_operand(*e);
        if (co.answer != ClassAnswer::Yes || co.cls != t->class_def) {
            return false;
        }
        cls[i] = t->class_def;
    }
    // `p + q`, `p * 2`: no built-in operator takes the pointer ([expr.add]/1, [expr.mul]/2, [expr.rel]/3).
    const bool pointers = !cls[0] && !cls[1];
    // (`<=>` says more, and so does a base class that is private.)
    if (pointers && (n.punct_id == PunctuatorId::Spaceship || !takes_a_pointer_operand(*lhs, *rhs))) return false;
    // The types that the operands have in the source, and every operator
    // function that takes them (#1108: `o + 1` with an explicit constructor).
    bool waits = false;
    if (!(cls[0] && cls[1] && class_comparison_provably_has_no_candidate(cls[0], cls[1]))
        && (!operands_provably_refused(n, st_, current_scope_, nullptr, nullptr, waits) || waits)) {
        return false;
    }
    if (deleted_call_reported_.count(NodeKey{&n})) return false;
    if (pointers) {
        report_invalid_composite_pointer(n, lhs->type, rhs->type);
        if (deleted_call_reported_.count(NodeKey{&n})) return false;
        for (int i = 0; i < 2; ++i) {
            const NodePtr of = n.children[i] ? probed_operand_type(*n.children[i], st_, current_scope_) : nullptr;
            const ::Node* const type = of && of->kind == NodeKind::ReferenceType ? of->children[0].get() : of.get();
            std::string text;
            if (type && canonical::spell(*type, text, st_.target_info())) types[i] = std::move(text);
        }
    }
    std::string msg = "invalid operands to binary expression ('" + types[0] + "' and '" + types[1]
        + (pointers ? "'): no built-in operator takes them"
                    : "'): no viable operator and no conversion to a type "
                      "with a built-in one ([over.match.oper]/3)");
    return report_refused_operator(n, std::move(msg));
}

bool Lowerer::diagnose_class_operand(const Node& n, const TypePtr& operand) {
    TypePtr t = operand;
    if (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
    if (!t || t->kind != TypeKind::Struct || !t->class_def || n.resolved_decl || constexpr_if_depth_ > 0) return false;
    bool waits = false;
    if (!operands_provably_refused(n, st_, current_scope_, nullptr, nullptr, waits) || waits) return false;
    const std::string op(n.kind == NodeKind::SubscriptExpr ? "[]" : punct_spelling(n.punct_id));
    return report_refused_operator(n, "no viable operator '" + op + "' for an operand of the class '" + type_name(t)
        + "', and no conversion to a type with a built-in one ([over.match.oper]/3)");
}

bool Lowerer::report_refused_operator(const Node& n, std::string msg) {
    // Filed under the unit the site belongs to (docs/design/on-use-units.md):
    // a body, an NSDMI, a static member's initialiser, a closure. Instance
    // code — a member nothing calls, a hidden friend of an instance, the
    // synthesised body of a defaulted comparison [class.compare.default]/2
    // may make deleted — is checked only when USED: the report is deferred
    // and the IR keeps today's lowering (#1337's rule — no Placeholder in
    // code a conforming compiler may never instantiate). Code that is
    // always instantiated is diagnosed at once.
    deleted_call_reported_.insert(NodeKey{&n});
    const UnitKey u = current_unit();
    if (u.is_none()) return false;   // no context: unknown, silent (one-sided)
    const DiagnosticLocation at = diag_loc(n);
    // The conversion of an operand says more: "'operator int' is explicit".
    const auto filed = unit_diags_.find(u);
    if (diag_.has_error_at(at)
        || (filed != unit_diags_.end()
            && std::any_of(filed->second.begin(), filed->second.end(), [&](const DeferredDiag& d) {
                   return d.loc.line == at.line && d.loc.column == at.column; }))) return false;
    if (!unit_on_use(u)) {
        diag_.error(at, std::move(msg));
        return true;
    }
    file_deferred(u, at, std::move(msg));
    return false;
}



IrNodePtr Lowerer::refuse_this_as_lvalue(const Node& op, const Node& operand) {
    const Node* o = &operand;
    while (o->kind == NodeKind::ParenExpr && o->children.size() == 1 && o->children[0])
        o = o->children[0].get();
    if (o->kind != NodeKind::ThisExpr) return nullptr;
    const std::string message =
        "`this` is a prvalue, not an lvalue ([expr.prim.this]/2): it cannot be"
        " assigned, incremented or decremented, or have its address taken";
    if (constexpr_if_depth_ == 0 && deleted_call_reported_.insert(NodeKey{&op}).second)
        report_lowering_error(diag_loc(op), message);
    return placeholder(op, message);
}

IrNodePtr Lowerer::lower_init_store(const Node& n) {
    if (!n.is_init_assign || n.punct_id != PunctuatorId::Assign
        || n.children.size() < 2 || !n.children[0] || !n.children[1])
        return nullptr;
    const Node& place_n = *n.children[0];
    const Node& init_n = *n.children[1];
    const bool spilled_decl = init_n.kind == NodeKind::VarDecl;
    IrNodePtr place = lower_expr(place_n);
    if (!place || !place->type)
        return placeholder(n, "frame initialization: the member did not lower");
    TypePtr dt = place->type;
    const bool ref_member = dt->kind == TypeKind::Reference;
    const bool class_member = dt->kind == TypeKind::Struct && dt->class_def;
    // A scalar member initialised from an expression: the store IS its
    // initialization, and the ordinary lowering (with its conversions)
    // emits it.
    if (!spilled_decl && !ref_member && !class_member) return nullptr;

    IrNodePtr rhs;
    // A bare `T x;` of a non-class type: default-initialisation constructs
    // nothing ([dcl.init]/7), and reading its indeterminate value back
    // for the store would trap — the member is left as the frame made it.
    // An array of a class type is not that: its elements are default-
    // constructed by the declaration, in the member (#2614 — the frame no
    // longer builds them, `Field::constructed_by_owner`).
    TypePtr innermost = dt;
    while (innermost && innermost->kind == TypeKind::Array) innermost = innermost->array.elem;
    const bool class_elements = dt->kind == TypeKind::Array && innermost
        && innermost->kind == TypeKind::Struct;
    if (spilled_decl && (init_n.children.size() < 3 || !init_n.children[2])
        && !class_member && !class_elements) {
        auto noop = make_node(IrKind::IntConst, n);
        noop->int_value = 0;
        noop->type = module_->types.void_t();
        return noop;
    }
    if (spilled_decl) {
        // A spilled local `T x = e;` (any initializer form):
        // the declaration's own lowering builds `x`, and the frame
        // member takes it. The member is the object's one owner, so
        // `x` is not destroyed at scope exit; for a class `x` is the
        // relocating read's slot (`Variable::relocated_by_read`), which
        // the constructing store lends the member's address — `x` is
        // BUILT in the member ([dcl.init]/17.6.1), never imaged into it.
        const std::size_t locals_before = current_fn_ ? current_fn_->locals.size() : 0;
        IrNodePtr decl = lower_var_decl(init_n);
        Variable* x = nullptr;
        if (current_fn_)
            for (auto it = current_fn_->locals.rbegin();
                 it != current_fn_->locals.rend(); ++it)
                if (*it && (*it)->ast_back == &init_n && !(*it)->is_temp) {
                    x = it->get();
                    break;
                }
        if (!decl)
            return placeholder(n, "frame initialization: the spilled local did not lower");
        if (decl->kind == IrKind::Placeholder) return decl;
        if (!x || !x->type)
            return placeholder(n, "frame initialization: the spilled local did not lower");
        unregister_temp(x);
        if (place_n.kind == NodeKind::MemberAccess && place_n.children.size() > 1
            && place_n.children[1])
            take_extended_temps(*decl, init_n, place_n.children[1]->text, locals_before);
        auto vr = make_node(IrKind::VarRef, init_n);
        vr->var_ref = x;
        vr->type = x->type;
        IrNodePtr val;
        if (ref_member) {
            // `T& r = e;` — the member is bound to what `r` is bound to.
            val = bind_ref(std::move(vr), dt, init_n, RefBind::SameObject,
                           /*a reference member of a synthesized frame: no spelled bit-field*/ nullptr);
        } else if (dt->kind == TypeKind::Array) {
            // An array local is BUILT in the member like a class one: the
            // slot is the relocating read's (`relocated_by_read`), which
            // the constructing store lends the member (cps_interp
            // `KAssignLend`) — so a constructor-established
            // `this` of an element names the member (#2095 review F2).
            x->relocated_by_read = true;
            // An array local: its value, read whole — never decayed to a
            // pointer to its first element.
            auto rd = make_node(IrKind::LValueToRValue, init_n);
            rd->type = x->type;
            rd->children.push_back(std::move(vr));
            val = std::move(rd);
        } else {
            if (class_member && x->type == dt) x->relocated_by_read = true;
            val = to_rvalue(std::move(vr));
        }
        if (!val) return placeholder(n, "frame initialization: the spilled local did not lower");
        // [except.ctor]/3 — an array local built in the member: when an
        // element's constructor exits by an exception, the elements
        // already constructed are destroyed, in reverse order, before the
        // exception leaves the declaration. `x` has no scope-exit
        // destructor (the member owns it), so the declaration is guarded:
        // a landing-pad cleanup (ir.h, `Catch`) running <x's element dtors> —
        // the element dtors carry the declaration's construction progress
        // (#696), so only the built elements run theirs.
        if (class_elements) {
            auto handler_body = make_node(IrKind::Block, init_n);
            // The temporaries of the initializer end first, as for a local
            // outside a coroutine; `split_suspended_stmt` places those of a
            // full-expression with a suspension.
            if (suspend_group_.empty() && extended_temps_.group.empty()) {
                if (array_element_needs_dtor_call(dt)) {
                    emit_array_dtor_calls(*handler_body, *place, dt, init_n, x, 0);
                    built_array_ends_ = std::move(handler_body);
                }
            } else if (IrNodePtr dtors = emit_local_dtor_call(x, init_n)) {
                handler_body->children.push_back(std::move(dtors));
                decl = guard_with_unwind_cleanup(std::move(decl), std::move(handler_body),
                                                 init_n);
            }
        }
        auto eb = make_node(IrKind::ExprBlock, n);
        eb->type = val->type;
        eb->children.push_back(std::move(decl));
        eb->children.push_back(std::move(val));
        rhs = std::move(eb);
    } else if (ref_member) {
        // [dcl.fct.def.coroutine]/13 — the copy of a reference parameter
        // is a reference to the same object: bind it, never store through.
        rhs = bind_ref(lower_expr(init_n), dt, init_n, RefBind::Initialise,
                       /*a reference member of a synthesized frame: no spelled bit-field*/ nullptr);
    } else {
        // A class member initialised from an expression (a parameter's
        // copy, a spilled awaiter): constructed from it, as an
        // aggregate's element is — the funnel builds the object in an
        // unregistered slot the store relocates in place.
        rhs = own_into(lower_expr(init_n), dt, init_n, ConsumerKind::AssignRhs,
                       SlotPolicy::ConsumerOwns)
                  .as_value(*this, init_n);
    }
    if (!rhs) return placeholder(n, "frame initialization: the initializer did not lower");
    if (rhs->kind == IrKind::Placeholder) return rhs;
    auto out = make_node(IrKind::Assign, n);
    out->type = dt;
    out->children.push_back(std::move(place));
    out->children.push_back(std::move(rhs));
    // A CONSTRUCTING store (ir.h `trivial_bitwise` 0, #2070).
    return out;
}

static bool ir_may_have_side_effects(const IrNode& n);

IrNodePtr Lowerer::lower_binary_op(const Node& n) {
    if (!rules::is_assign_punct(n.punct_id) || n.is_init_assign)
        return lower_binary_operands(n);
    IrNodePtr e = lower_binary_operands(n);
    if (e && n.is_named_assign) return store_into_held_object(std::move(e), n);
    if (e) sequence_right_operand_first(*e, n);
    return e;
}

IrNodePtr Lowerer::store_into_held_object(IrNodePtr e, const Node& n) {
    if (e->kind != IrKind::Assign || e->ast_back != &n || !ir::evaluates_right_first(*e)
        || e->children.size() != 2 || !e->children[0] || !e->children[1]) return e;
    const IrNode* named = e->children[0].get();
    while (named->kind == IrKind::FieldAccess && named->children.size() == 1 && named->children[0])
        named = named->children[0].get();
    const bool variable = named->kind == IrKind::VarRef || named->kind == IrKind::GlobalRef;
    if (variable || (!ir_may_have_side_effects(*e->children[0]) && !ir_may_have_side_effects(*e->children[1])))
        return e;
    auto block = make_node(IrKind::ExprBlock, n);
    block->type = e->type && e->type->kind == TypeKind::Reference ? e->type->pointee : e->type;
    std::function<IrNodePtr()> object;
    auto held = make_node(IrKind::ExprStmt, n);
    held->children.push_back(hold_selected_place(std::move(e->children[0]), *block, object, n));
    e->children[0] = object();
    block->children.push_back(std::move(held));
    block->children.push_back(std::move(e));
    return block;
}

void Lowerer::sequence_right_operand_first(IrNode& e, const Node& n) {
    IrNode* at = &e;
    while (at->children.size() == 1 && at->children[0] && at->kind != IrKind::Call
           && at->kind != IrKind::VirtualCall)
        at = at->children[0].get();
    if ((at->kind == IrKind::Call || at->kind == IrKind::VirtualCall) && at->children.size() == 2
        && at->ast_back == &n)
        at->right_operand_first = at->callee && at->callee->name.find("operator") != std::string_view::npos;
}

IrNodePtr Lowerer::lower_binary_operands(const Node& n) {
    if (n.is_init_assign)
        if (IrNodePtr r = lower_init_store(n)) return r;
    if (rules::is_assign_punct(n.punct_id) && !n.children.empty() && n.children[0])
        if (IrNodePtr r = refuse_this_as_lvalue(n, *n.children[0])) return r;
    if (n.call_proven_unviable && constexpr_if_depth_ == 0) {
        const std::string message = "no eligible operator for these operands";
        if (deleted_call_reported_.insert(NodeKey{&n}).second)
            report_body_error(n, message, n.unviable_needs_use_proof);
        return placeholder(n, message);
    }
    if (n.operator_proven_ambiguous && constexpr_if_depth_ == 0) {
        const std::string message = "call to overloaded operator is ambiguous";
        if (deleted_call_reported_.insert(NodeKey{&n}).second)
            report_lowering_error(diag_loc(n), message);
        return placeholder(n, message);
    }
    if (n.children.size() < 2) return placeholder(n, "binary-op missing parts");
    if (NodePtr rewritten = rewrite_reversed_builtin_spaceship(n, st_, current_scope_, st_.instance_registry()))
        return lower_binary_op(own_synth_node(std::move(rewritten)));
    // Overload-resolved class operator (e.g. defaulted `<=>` derives
    // `<` / `==` / …): route through a regular `Call` to the picked
    // function. Member operators take `this` from the LHS; free
    // operators consume both sides as call args.
    //
    // Two-pass refactor (slice 1): the binding pass
    // (`bind_callsites_in_body`) pre-computes targets into
    // `callsite_target_` before this walk runs. Consult the side
    // table first; fall back to the inline
    // `resolve_binary_op_target` chain on a miss so binding-
    // pass gaps don't regress working sites.
    Function* target = nullptr;
    if (auto it = callsite_target_.find(NodeKey{&n}); it != callsite_target_.end()) {
        target = it->second;
    } else {
        target = resolve_binary_op_target(n);
    }
    // #647 — runs HERE, not in the binding pass: the receiver's class
    // is read back with `infer_type`, and at binding time
    // `current_scope_` is still the function scope, so a local
    // declared inside the body block isn't visible yet and every
    // lookup comes back empty.
    target = redirect_to_own_assign(n, target);
    // #1370 round 3 / #1393 — [class.copy.assign]/9: a DEFAULTED move
    // assignment operator that is defined as deleted is IGNORED by
    // overload resolution in all contexts. The synthesis discards the
    // implicit one and erases an explicitly `= default`ed one from
    // `Class::methods`, but the resolver bound THIS call to the
    // class-body declaration before either happened, so the erased
    // Function can still arrive here as `target`. Re-select the way
    // every other route now does: the copy assignment (which may be
    // deleted in its own right — the refusal below then names IT, as
    // clang does — or absent, the bitwise default).
    if (target && target->implicitly_deleted && target->name == "operator="
        && target->params.size() == 2 && target->params[1]
        && target->params[1]->type
        && target->params[1]->type->kind == TypeKind::Reference
        && target->params[1]->type->ref_is_rvalue) {
        Function* copy_op = nullptr;
        class_assign_op(target->owning_class, AssignRhsCategory::Lvalue,
                        &copy_op);
        target = copy_op;
    }
    // #1337 — the picked operator is DELETED (user `= delete`, or the
    // implicit / `= default`ed one [class.copy.assign]/7 deletes because
    // a subobject's is). Ahead of every emitter: `lower_overloaded_bin_op`
    // would emit a `Call` to a body-less Function. #2185: a USER
    // `= delete` too ([dcl.fct.def.delete]/2: a program that refers to a
    // deleted function is ill-formed) — the report defers in instance
    // code (docs/design/on-use-units.md), so an unused instance member
    // assigning such a type is not rejected.
    if (target && callable_select::is_deleted_function(target)
        && n.punct_id == PunctuatorId::Assign) {
        if (IrNodePtr ref = refuse_deleted_assign(
                n, *target, /*always_placeholder=*/false)) {
            return ref;
        }
        // Deferred (an eagerly materialised instance member): keep the
        // pre-#1337 lowering — the `Call` to the deleted operator the
        // emitter below already built — so a member a conforming
        // compiler never instantiates keeps the IR it always had. The
        // flushed diagnostic rejects the program if it IS called.
    }
    if (target) report_inaccessible_operator(n, *target);
    // `obj .* mp` / `ptr ->* mp` on a pointer to DATA member (#611).
    // `.*` is not overloadable at all and `->*` only is for class
    // operands, so this sits behind the target lookup: a pinned
    // `operator->*` still wins.
    if (!target && (n.punct_id == PunctuatorId::DotStar
                    || n.punct_id == PunctuatorId::ArrowStar)) {
        if (auto mp = lower_member_ptr_access(n)) return mp;
    }
    if (target) {
        if (auto call = lower_overloaded_bin_op(n, target)) {
            // C++20 [over.match.oper]/9 rewritten candidate:
            // `a != b` with no viable `operator!=` but a
            // viable `operator==` lowers as `!(a == b)`. The
            // resolver pinned the `==` function and set
            // `is_rewritten_eq`; we wrap the call here.
            if (n.is_rewritten_eq) {
                auto not_node = make_node(IrKind::UnaryOp, n);
                not_node->un_op = UnOp::LogicalNot;
                not_node->type = module_->types.bool_t();
                not_node->children.push_back(std::move(call));
                return not_node;
            }
            // C++20 [over.match.oper]/3 rewritten relational candidate:
            // `a < b` with no viable `operator<` but a viable
            // `operator<=>` lowers as `(a <=> b) <op> 0`. The resolver
            // pinned the spaceship and set `is_rewritten_spaceship`;
            // `call` is the spaceship's result.
            //
            // #2026 — the synthesised REVERSED candidate of
            // [over.match.oper]/3.4: `x @ y` is `0 @ (y <=> x)`
            // (`call` already took `y` as its left operand), so the
            // zero is the LEFT operand of the relational.
            //
            // `r @ 0` / `0 @ r` is itself an ordinary operator
            // expression ([over.match.oper]/8 re-resolves it): for a
            // comparison-category result it is the category's own
            // `operator@(C, int)` / `operator@(int, C)` ([cmp.categories]
            // — for `partial_ordering::unordered` every one of them is
            // FALSE, which a bare `value @ 0` read answered TRUE for
            // `<=` / `>=`), for a scalar result the built-in relational.
            if (n.is_rewritten_spaceship && call->type) {
                const bool rev = n.is_reversed_operands;
                BinOp bop = BinOp::Lt;
                std::string_view op_name = "operator<";
                switch (n.punct_id) {
                    case PunctuatorId::Less:
                        bop = BinOp::Lt; op_name = "operator<"; break;
                    case PunctuatorId::Greater:
                        bop = BinOp::Gt; op_name = "operator>"; break;
                    case PunctuatorId::LessEqual:
                        bop = BinOp::Le; op_name = "operator<="; break;
                    case PunctuatorId::GreaterEqual:
                        bop = BinOp::Ge; op_name = "operator>="; break;
                    default: break;
                }
                auto make_zero = [&]() {
                    auto zero = make_node(IrKind::IntConst, n);
                    zero->type = module_->types.int_t(::target::IntKind::Int);
                    zero->int_value = 0;
                    return zero;
                };
                auto make_cmp = [&](IrNodePtr res) {
                    auto cmp = make_node(IrKind::BinaryOp, n);
                    cmp->bin_op = bop;
                    cmp->type = module_->types.bool_t();
                    if (rev) {
                        cmp->children.push_back(make_zero());
                        cmp->children.push_back(std::move(res));
                    } else {
                        cmp->children.push_back(std::move(res));
                        cmp->children.push_back(make_zero());
                    }
                    return cmp;
                };
                // A `<=>` may return the category BY REFERENCE
                // (`const strong_ordering&`): `r @ 0` then takes the
                // referenced object (w93rv-l / l3).
                const bool by_ref = call->type->kind == TypeKind::Reference
                    && call->type->pointee
                    && call->type->pointee->kind == TypeKind::Struct;
                TypePtr res_t = by_ref ? call->type->pointee : call->type;
                Class* ord = res_t->kind == TypeKind::Struct
                                 ? res_t->class_def : nullptr;
                if (ord) {
                    // The category's `operator@` against a literal 0,
                    // as the RESOLVER chose it ([over.match.oper]/8,
                    // `resolve_operator`'s `find_zero_compare`) and
                    // recorded on the node -- no second lookup here.
                    const std::size_t ci = rev ? 1 : 0;
                    Function* zero_cmp = nullptr;
                    if (const Declaration* zd = n.rewritten_zero_cmp;
                        zd && zd->ast_node) {
                        auto it = fn_ast_to_ir_.find(NodeKey{zd->ast_node});
                        if (it != fn_ast_to_ir_.end()) zero_cmp = it->second;
                    }
                    if (zero_cmp && (zero_cmp->params.size() != 2
                                     || !zero_cmp->params[0]
                                     || !zero_cmp->params[1])) {
                        zero_cmp = nullptr;
                    }
                    if (zero_cmp) {
                        auto zc = make_node(IrKind::Call, n);
                        zc->callee = zero_cmp;
                        zc->type = zero_cmp->return_type;
                        IrNodePtr res_arg = pass_arg(
                            std::move(call), zero_cmp->params[ci]->type,
                            n, InitCategory::Rvalue);
                        // The literal 0 of the rewritten expression, for a
                        // parameter of class type too ([cmp.categories.pre]/3).
                        auto lit = std::make_unique<Node>();
                        lit->kind = NodeKind::IntegerLit;
                        lit->text = "0";
                        lit->start_loc = n.start_loc;
                        lit->end_loc = n.end_loc;
                        lit->tu_index = n.tu_index;
                        const Node& zero_ast = own_synth_node(std::move(lit));
                        const TypePtr zero_t = zero_cmp->params[1 - ci]->type;
                        IrNodePtr zero_arg = lower_expr(zero_ast);
                        maybe_convert_arg_via_ctor(zero_arg, zero_t, zero_ast, /*bind_reference=*/true,
                                                   /*allow_class_arg=*/true, ConvInit::Copy, nullptr,
                                                   InitCategory::AsWritten, zero_cmp, 1 - ci);
                        zero_arg = pass_arg(std::move(zero_arg), zero_t, zero_ast,
                                            InitCategory::AsWritten, zero_cmp, 1 - ci);
                        if (rev) {
                            zc->children.push_back(std::move(zero_arg));
                            zc->children.push_back(std::move(res_arg));
                        } else {
                            zc->children.push_back(std::move(res_arg));
                            zc->children.push_back(std::move(zero_arg));
                        }
                        return zc;
                    }
                    if (n.punct_id == PunctuatorId::Spaceship)
                        return placeholder(n, "reversed spaceship zero comparison did not lower");
                    // No such operator recorded: read the category's
                    // single `value` field (strong / weak orderings:
                    // exactly what their friends do). A prvalue only.
                    // #2997 — never for a category with more state than
                    // that one field: `partial_ordering`'s friends also
                    // test `is_ordered`, and `value @ 0` alone answered
                    // an unordered `<=` / `>=` TRUE — refused loudly
                    // rather than read wrong.
                    if (ord->fields.size() > 1) {
                        return placeholder(n,
                            "rewritten relational over a comparison category "
                            "with no recorded zero comparison");
                    }
                    if (!by_ref && !ord->fields.empty()) {
                        auto mat =
                            materialize_if_class_prvalue(std::move(call), n);
                        auto fa = make_node(IrKind::FieldAccess, n);
                        fa->class_ref = ord;
                        fa->field_index = 0;
                        fa->type = ord->fields[0].type;
                        fa->children.push_back(std::move(mat));
                        return make_cmp(to_rvalue(std::move(fa)));
                    }
                } else if (call->type->kind == TypeKind::Int) {
                    // A user `operator<=>` returning an integer:
                    // `(x <=> y) @ 0` is the built-in relational.
                    return make_cmp(to_rvalue(std::move(call)));
                }
            }
            return call;
        }
    }
    if (n.punct_id == PunctuatorId::Assign) {
        // NOTE (#434): `*p = T(args...)` used to be rewritten here
        // into an in-place constructor call `T::T(p, args...)` (added
        // for `allocator_traits::construct`, whose body was once
        // exactly that shape). The rewrite is unsound as a general
        // rule: the assignment's RHS temporary is never materialised,
        // so its destructor never runs, and for a class whose
        // copy-assignment does more than a field-wise copy (e.g. a
        // member with a user-declared `operator=`) the assignment is
        // skipped altogether. std/ no longer needs it —
        // `allocator_traits::construct` and `construct_at` both spell
        // placement-new, and `vector`/`deque` deliberately use direct
        // assignment — so the shape now lowers like every other
        // assignment: construct the temporary, assign it, destroy it.
        auto out = make_node(IrKind::Assign, n);
        // w31 — [class.temporary]/2 + [over.match.oper]: a class PRVALUE
        // left operand (`f() = s`, the implicit copy assignment on a
        // by-value return) is the object expression of the class's own
        // `operator=`, so it is materialised like every other member
        // call's prvalue receiver — the store then lands in (and dies
        // with) that temporary instead of trapping on a value-returning
        // call used as a place. A scalar prvalue is left alone.
        out->children.push_back(
            materialize_if_class_prvalue(lower_expr(*n.children[0]),
                                         *n.children[0]));
        // A desugared INITIALIZATION spelled `=` (`is_init_assign`, see
        // the tail) modifies nothing: the coroutine's copy of a `const int
        // k` parameter is a `const int` member initialised from it
        // ([dcl.fct.def.coroutine]/13).
        if (!n.is_init_assign) check_constexpr_mutation(out->children.back().get(), n);
        // #1050 — the class this assignment assigns to, and the RHS's
        // value category, for the funnel's assignment leg at the tail.
        Class* assign_cls = nullptr;
        AssignRhsCategory assign_rhs = AssignRhsCategory::Lvalue;
        const Node* rhs_ast = n.children[1].get();   // of `u = {w}` the object `w`
        // The leg's `Deleted` verdict with the report DEFERRED (#493: an
        // eagerly materialised member body nothing may call) — the store
        // below is kept, and never runs unreported.
        bool assign_deferred_refusal = false;
        // The leg's `Call` verdict: the class's own selected operator —
        // a synthesized memberwise one the AST resolver never saw, or a
        // user one no binding route pinned for THIS RHS spelling.
        Function* assign_call_op = nullptr;
        // #1337 — a class LHS asks the ONE predicate before it images.
        // This arm is where a class with no CALLABLE `operator=` lands,
        // and a DELETED copy/move assignment looks exactly like an
        // absent one from here: `struct Q { unique_ptr<int> u; }; b = a;`
        // wrote the payload bitwise and left two owners on one cell.
        // The class's own operator set now CARRIES the deletion
        // (`synthesize_implicit_constructors` records it instead of
        // discarding the function), so one lookup answers it.
        if (out->children[0] && out->children[0]->type) {
            TypePtr lt = out->children[0]->type;
            while (lt && lt->kind == TypeKind::Reference && lt->pointee) {
                lt = lt->pointee;
            }
            if (lt && lt->kind == TypeKind::Struct && lt->class_def
                && n.children[1]) {
                // #1050 r2 — the category AND the const: a const rvalue
                // selects the copy operator (`AssignRhsCategory`).
                rhs_ast = &object_in_list(*rhs_ast, lt->class_def);
                const AssignRhsCategory rhs_cat = assign_rhs_category(*rhs_ast);
                Function* op = nullptr;
                const AssignVerdict v =
                    class_assign_op(lt->class_def, rhs_cat, &op);
                if (op && op->implicitly_deleted) {   // see lower_binary_op
                    if (IrNodePtr ref = refuse_deleted_assign(
                            n, *op, /*always_placeholder=*/false)) {
                        return ref;
                    }
                    assign_deferred_refusal = true;
                } else if (v == AssignVerdict::Deleted && !op) {
                    // #1050 — the class-level deletion (no Function).
                    if (IrNodePtr ref = refuse_deleted_assign(
                            n, *lt->class_def,
                            rhs_cat == AssignRhsCategory::Rvalue,
                            /*always_placeholder=*/false)) {
                        return ref;
                    }
                    assign_deferred_refusal = true;
                }
                if (v == AssignVerdict::Call) assign_call_op = op;
                assign_cls = lt->class_def;
                assign_rhs = rhs_cat;
            }
        }
        // #690 — the LHS type is the [over.over] target for the RHS,
        // so `p = f;` on a fn-pointer lvalue selects one overload.
        IrNodePtr rhs;
        // #1278 — `u = {3, 4};` on a class LHS. [expr.ass]/9: the RHS
        // is a braced-init-list, so the source is a temporary of the
        // LHS's type LIST-INITIALISED from it, and when that class has
        // a user-declared constructor the list is [over.match.list]
        // selection ([dcl.init.list]/3.6), never a member-wise write.
        // Nobody asked: the RHS went to the generic `lower_expr`
        // InitList arm, which has no target type at all — it collapses
        // `{x}` to `x` (the raw element dropped into the class slot,
        // rescued only when #823's single-argument `convert_arg_via_
        // ctor` below happened to fit) and answers `Placeholder
        // "multi-element brace-init not yet supported"` for `{a, b}`.
        // Build the temporary with the SAME selector the argument and
        // return spellings run, then let the existing tail copy-assign
        // it, exactly as the explicit `u = U{3, 4};` already does. A
        // class with a user-declared `operator=` never reaches here (it
        // is a call, handled above), and the EMPTY list keeps the #751
        // value-initialisation arm below.
        //
        // #1285 — the AGGREGATE LHS is the same statement:
        // `struct Agg { int a, b; }; Agg g{1, 2}; g = {7, 8};` is
        // `g = Agg{7, 8}` by the identical [expr.ass]/9 sentence, and
        // an aggregate has no user-declared constructor, so the #1278
        // gate `brace_list_is_ctor_selection` answered false and the
        // list fell to the same generic `lower_expr` arm and the same
        // `Placeholder "multi-element brace-init"`. The target type is
        // all this route ever needed: `build_class_init_prvalue` runs
        // [over.match.list] when the class HAS constructors and falls
        // to the aggregate `lower_class_construct` (nested lists,
        // base-class elements, a member that needs a real ctor call)
        // when it has none — the very fallback the argument route
        // `f({7, 8})` and the named `Agg{7, 8}` have always taken. So
        // the gate is now simply "the LHS is a class", one selection
        // for every LHS shape (#1052).
        if (rhs_ast && rhs_ast->kind == NodeKind::InitList && !rhs_ast->children.empty()) {
            TypePtr lhs_t = out->children[0] ? out->children[0]->type
                                             : nullptr;
            while (lhs_t && lhs_t->kind == TypeKind::Reference
                   && lhs_t->pointee) {
                lhs_t = lhs_t->pointee;
            }
            if (lhs_t && lhs_t->kind == TypeKind::Struct
                && lhs_t->class_def) {
                rhs = build_class_init_prvalue(*n.children[1],
                                               *n.children[1], lhs_t);
                refuse_explicit_list_ctor(rhs.get(), *n.children[1]);
            }
        }
        if (!rhs) {
            TargetTypeScope tts(*this, out->children[0]
                                           ? out->children[0]->type
                                           : nullptr);
            rhs = lower_expr(*rhs_ast);
        }
        // #1050 — the ASSIGNMENT slot, and the funnel's assignment leg
        // (ownership.md migration step 9). `own_into` can only
        // CONSTRUCT, and `b = a` must ASSIGN: routing the RHS through it
        // deep-copied a member C++ copies bitwise and trapped 12 unit
        // tests (step 6). The leg asks the ONE predicate
        // `class_assign_op` instead, and each verdict has one emitter:
        //   Deleted — refused above (or kept with the report DEFERRED);
        //   Call    — HERE: a class reaches this arm with a non-trivial
        //             selected operator only when no resolver / binding
        //             route pinned it for this spelling (the AST
        //             resolver sees user-WRITTEN operators only, the
        //             memberwise ones are synthesized later). The store
        //             below would skip that operator, so the site becomes
        //             the call [class.copy.assign] names, with the RHS
        //             bound to its parameter through the ownership funnel
        //             exactly as a call argument is (a prvalue
        //             materialises into a full-expression temporary; a
        //             by-value `operator=(X)` gets its parameter object).
        //             Only an RHS of the operator's own class is routed:
        //             any other RHS is either converted to it (#1278
        //             builds the class prvalue, #823 below converts a
        //             scalar) or not this operator's argument at all, and
        //             stays a stamped bypass (5) the census counts;
        //   Trivial — the store below IS the assignment
        //             ([class.copy.assign]/12), stamped at the tail.
        // #2655 — an operand of a class that has X as a VIRTUAL base: the X is
        // not at the front of the object, so it is named here, and what
        // follows assigns from an X of the same value category.
        if (assign_cls && !assign_deferred_refusal && rhs && rhs->type) {
            TypePtr rt = rhs->type;
            if (rt->kind == TypeKind::Reference && rt->pointee) rt = rt->pointee;
            const Class* from = rt->kind == TypeKind::Struct ? rt->class_def : nullptr;
            const TypePtr x = module_->types.struct_of(assign_cls);
            if (from && std::find(from->virtual_subobjects.begin(), from->virtual_subobjects.end(),
                                  assign_cls) != from->virtual_subobjects.end()) {
                // A reference cast (`static_cast<D&&>(d)`) is the address of its operand.
                if (rhs->kind == IrKind::UnaryOp && rhs->un_op == UnOp::AddrOf)
                    rhs = std::move(rhs->children[0]);
                if (slice_to_base_subobject(rhs, x, *n.children[1], /*materialize_prvalue=*/true)
                    && assign_rhs == AssignRhsCategory::Rvalue) {
                    auto xvalue = make_node(IrKind::UnaryOp, n);
                    xvalue->un_op = UnOp::AddrOf;
                    xvalue->type = module_->types.reference_to(x, RefKind::RValue);
                    xvalue->children.push_back(std::move(rhs));
                    rhs = std::move(xvalue);
                }
            }
        }
        // #1050 r2 (O1) — [over.match.oper]/3 + [over.best.ics]: the
        // class's own `operator=` takes `const X&` / `X&&`, so an RHS of
        // an UNRELATED class reaches it only through a user-defined
        // conversion — a converting constructor of X or a conversion
        // function of the source (`struct Src { operator C() const; };
        // c = s;`) — which binds the parameter to a TEMPORARY of X.
        // Build that temporary here, BEFORE the Call / Trivial decision,
        // with the funnel the constructor legs use (`convert_arg_via_
        // ctor`: [over.match.copy]'s candidate set incl. #1500's
        // conversion-function offer; it declines the same class and a
        // derived one, which bind without a conversion, and takes a
        // BASE class source through X's converting constructor, #2930).
        // Before, the source object itself was stored (or passed) where
        // an X belongs and the first member read trapped "runtime class
        // is Src". The temporary is a PRVALUE, so the selection is
        // re-asked for that category — the ONE predicate again, not a
        // local rule.
        if (assign_cls && !assign_deferred_refusal && rhs && rhs->type) {
            TypePtr rt = rhs->type;
            while (rt && rt->kind == TypeKind::Reference && rt->pointee) {
                rt = rt->pointee;
            }
            bool converted = false;
            if (rt && rt->kind == TypeKind::Struct && rt->class_def
                && rt->class_def != assign_cls) {
                TypePtr cls_t = module_->types.struct_of(assign_cls);
                // The parameter of a copy assignment is a reference ([class.copy.assign]/2): it names the object that
                // `operator const X&()` returns, or the X in one of a derived class, before a constructor makes another
                // ([dcl.init.ref]/5.1.2). With a move assignment beside it a constructor competes.
                // (A function for a base of its own class is never used, [class.conv.fct]/4.)
                Class* const source = rt->class_def;
                const bool derived = callable_select::class_is_base_of(assign_cls, source);
                const TypePtr made =
                    derived ? cls_t : class_reference_conversion_target(source, assign_cls, /*allow_explicit=*/false);
                Function* const fn = derived ? nullptr : conversion_to_reference(
                    source, module_->types.reference_to(made, RefKind::LValue), const_reference_decl(),
                    *n.children[1], ConvInit::Copy, rhs.get());
                const auto name_the_object = [&] {
                    rhs = call_conversion_to_reference(std::move(rhs), fn, source, *n.children[1]);
                    converted = true;
                    const bool is_const = (callable_select::declared_cv_levels(fn->ret_type_ast).front() & 1u) != 0;
                    assign_rhs = fn->return_type->ref_is_rvalue && !is_const ? AssignRhsCategory::Rvalue
                                                                             : AssignRhsCategory::Lvalue;
                };
                if (fn && !fn->return_type->ref_is_rvalue && !may_be_move_assigned(*assign_cls)) {
                    name_the_object();
                } else if ((converted = maybe_convert_arg_via_ctor(
                                rhs, cls_t, n, /*bind_reference=*/false,
                                /*allow_class_arg=*/true, ConvInit::Copy,
                                n.children[1].get()))) {
                    assign_rhs = AssignRhsCategory::Rvalue;
                } else if (fn) {
                    name_the_object();
                } else {
                    rhs = apply_user_conversion(std::move(rhs), made, *n.children[1], ConvInit::Copy);
                    converted = rhs && rhs->kind == IrKind::Call && rhs->callee && rhs->type
                        && rhs->type->kind == TypeKind::Struct && rhs->type->class_def == made->class_def;
                    if (converted) assign_rhs = AssignRhsCategory::Rvalue;
                }
                if (converted && made->class_def != assign_cls)
                    slice_to_base_subobject(rhs, cls_t, *n.children[1], /*materialize_prvalue=*/true);
            }
            if (converted) {
                Function* op = nullptr;
                const AssignVerdict v =
                    class_assign_op(assign_cls, assign_rhs, &op);
                assign_call_op = v == AssignVerdict::Call ? op : nullptr;
                if (v == AssignVerdict::Deleted) {
                    IrNodePtr ref =
                        op ? refuse_deleted_assign(
                                 n, *op, /*always_placeholder=*/false)
                           : refuse_deleted_assign(
                                 n, *assign_cls,
                                 assign_rhs == AssignRhsCategory::Rvalue,
                                 /*always_placeholder=*/false);
                    if (ref) return ref;
                    assign_deferred_refusal = true;
                }
            }
        }
        if (assign_call_op && rhs && out->children[0]
            && assign_call_op->params.size() == 2
            && assign_call_op->params[1] && assign_call_op->params[1]->type) {
            TypePtr rt = rhs->type;
            while (rt && rt->kind == TypeKind::Reference && rt->pointee) {
                rt = rt->pointee;
            }
            // The operator was selected by the AST's value category and
            // cv (`assign_rhs_category` — a CONST rvalue selected the
            // copy operator there, #1050 r2, so no cv rule is repeated
            // here); the lowered RHS says the CATEGORY again, and
            // the two must agree before a MOVE operator is allowed to
            // steal from it (or a copy one to copy an xvalue): a named
            // object / member / subscript / `*p` is an lvalue whatever
            // its type, a reference-typed value is what its `&` / `&&`
            // says, anything else is a prvalue. A disagreement keeps the
            // stamped bypass (5) rather than guessing.
            const IrNode& r = *rhs;
            const bool ir_lvalue =
                r.kind == IrKind::VarRef || r.kind == IrKind::GlobalRef
                || r.kind == IrKind::FieldAccess || r.kind == IrKind::Subscript
                || (r.kind == IrKind::UnaryOp && r.un_op == UnOp::Deref)
                || (r.type && r.type->kind == TypeKind::Reference
                    && !r.type->ref_is_rvalue);
            if (rt && rt->kind == TypeKind::Struct
                && rt->class_def == assign_cls
                && ir_lvalue == (assign_rhs == AssignRhsCategory::Lvalue)) {
                auto addr = make_node(IrKind::UnaryOp, n);
                addr->un_op = UnOp::AddrOf;
                addr->type = module_->types.pointer_to(
                    module_->types.struct_of(assign_cls));
                addr->children.push_back(std::move(out->children[0]));
                auto call = make_node(IrKind::Call, n);
                call->callee = assign_call_op;
                call->type = assign_call_op->return_type;
                call->children.push_back(std::move(addr));
                call->children.push_back(pass_arg(
                    std::move(rhs), assign_call_op->params[1]->type,
                    *rhs_ast, InitCategory::AsWritten, assign_call_op, 1));
                ++assign_leg_calls_;
                return call;
            }
        }
        // H5 r1 — a SCALAR left operand with a class right operand:
        // [over.match.oper]/3.3 leaves the built-in `L& operator=(L&,
        // R)` candidates, which the class reaches only through its
        // conversion function — the one pick every scalar destination
        // asks (`int x; x = s;` stored the raw `S`: 0). Asked against
        // the LHS type (one-sided: [over.built]/19 ranks every
        // arithmetic R, which only an ill-formed tie can tell apart).
        if (!assign_cls && rhs && rhs->type && out->children[0]
            && out->children[0]->type) {
            TypePtr lt = out->children[0]->type;
            while (lt && lt->kind == TypeKind::Reference && lt->pointee) {
                lt = lt->pointee;
            }
            TypePtr rt = rhs->type;
            if (rt->kind == TypeKind::Reference && rt->pointee) {
                rt = rt->pointee;
            }
            if (lt && is_scalar_kind(lt) && rt->kind == TypeKind::Struct
                && rt->class_def && n.children[1]) {
                // H5 r2 — the DECLARED type of the left operand is the
                // destination's identity (`long long` vs `long`, an
                // enum vs `int`), as copy-init / return / argument
                // pass theirs; the IR type alone ties them.
                rhs = apply_user_conversion(std::move(rhs), lt,
                                            *n.children[1], ConvInit::Copy,
                                            n.children[1].get(),
                                            declared_operand_type(
                                                *n.children[0]));
            }
        }
        if (!n.is_init_assign && assign_cls)
            rhs = own_assigned_value(std::move(rhs), *rhs_ast);
        // #823 — an operand of another type for a class without an `operator=` that
        // the user declared: `x = C(k)`, the copy of a temporary that a converting
        // constructor makes. The constructor is chosen for the operand before it is
        // read: `k` is an lvalue for `C(const int&)` and `C(int&&)`. A base or an
        // unrelated class too (#2930); the class itself and one derived from it
        // are declined there.
        if (rhs && rhs->type && n.children[1] && out->children[0] && out->children[0]->type) {
            TypePtr cls = out->children[0]->type;
            while (cls->kind == TypeKind::Reference && cls->pointee) cls = cls->pointee;
            maybe_convert_arg_via_ctor(rhs, cls, n, /*bind_reference=*/false,
                                       /*allow_class_arg=*/true, ConvInit::Copy, n.children[1].get());
        }
        IrNodePtr rhs_rv = to_rvalue(std::move(rhs));
        // The trivial copy this arm emits for a class left operand the
        // leg above did not route a call for reads its right operand as
        // an OBJECT ([class.copy.assign]/12; `s.t = o` stores
        // `LValueToRValue(o)`). A class REFERENCE CAST (`static_cast<T&>
        // (o)`, `static_cast<T&&>(o)`, `(T&)o` — `bind_ref`'s `AddrOf`,
        // whose payload is the bound ADDRESS) is the one glvalue
        // `to_rvalue` hands back as that address (it reads only a scalar
        // referent, #2523), and the executor takes an address stored into
        // a reference MEMBER as the member's BINDING — the mem-initializer's
        // store has exactly that shape — so `s.t = static_cast<T&>(o)`
        // re-seated `s.t` onto `o` instead of copying `o` into the object
        // `s.t` refers to ([expr.ass]/2). Read the referent here, as the
        // scalar ones are read, so only an initialization ever hands the
        // store an address.
        if (rhs_rv && rhs_rv->kind == IrKind::UnaryOp
            && rhs_rv->un_op == UnOp::AddrOf && rhs_rv->type
            && rhs_rv->type->kind == TypeKind::Reference
            && rhs_rv->type->pointee
            && rhs_rv->type->pointee->kind == TypeKind::Struct)
            rhs_rv = referent_value(std::move(rhs_rv));
        // Empty brace-init RHS (`n = {};`) lowered to nullptr by the
        // InitList handler. Replace with a value-init equivalent of
        // the LHS type so the Assign carries a real operand —
        // otherwise the interpreter's rvalue() dereferences the
        // missing child and SIGSEGVs. CB-206 (P0/cpplet-crash on
        // `tests/cpp/language/operator_assignment/000.cpp`).
        if (!rhs_rv && n.children[1]
            && n.children[1]->kind == NodeKind::InitList
            && n.children[1]->children.empty()) {
            TypePtr target = out->children[0] ? out->children[0]->type
                                              : nullptr;
            // #2414 — the left operand is a REFERENCE (`void f(int& i) { i
            // = {}; }`): the value-initialised operand is of the type it
            // refers to. Matching only the bare kinds left the child null,
            // and the executor dereferenced it (exit 139).
            while (target && target->kind == TypeKind::Reference)
                target = target->pointee;
            if (target && target->kind == TypeKind::Float) {
                auto z = make_node(IrKind::FloatConst, n);
                z->float_value = 0.0;
                z->type = target;
                rhs_rv = std::move(z);
            } else if (target && target->kind == TypeKind::Bool) {
                auto z = make_node(IrKind::BoolConst, n);
                z->bool_value = false;
                z->type = target;
                rhs_rv = std::move(z);
            } else if (target && target->member_of) {
                // #2300 T7c-2a — a pointer to member's zero: its null value.
                auto z = make_node(IrKind::NullPtrConst, n);
                z->type = target;
                rhs_rv = std::move(z);
            } else if (target && (target->kind == TypeKind::Int
                                   || target->kind == TypeKind::Pointer)) {
                auto z = make_node(IrKind::IntConst, n);
                z->int_value = 0;
                z->type = target;
                rhs_rv = std::move(z);
            } else if (target && target->kind == TypeKind::Struct
                       && target->class_def) {
                // #751 — the CLASS arm of the same hole. `s = {};` is
                // `s = S{}` ([dcl.init.list]/3.4 value-initialises the
                // RHS temporary), so the class's default constructor
                // must run. Only the four scalar kinds above were
                // covered, so a class LHS kept the null child and
                // SIGSEGV'd exactly as CB-206 describes — the crash
                // just needed a struct instead of an int to reach.
                // Same builder the named spelling `s = S{};` uses.
                rhs_rv = to_rvalue(build_class_init_prvalue(
                    *n.children[1], *n.children[1], target));
            }
            // Any other left operand: loud, never a null child.
            if (!rhs_rv)
                return placeholder(n, "assignment of `{}` to an operand of a "
                                      "type with no value-initialisation here");
        }
        // Bool ↔ Int integral promotion at the assign site
        // ([conv.prom]/6). CB-37: without the wrap, `int x; bool
        // b = true; x = b;` would shove the Bool payload into
        // x's Int slot and `return x;` would read 0.
        //
        // A reference-typed LHS (`int& r = x; r = b;`) assigns to the
        // REFERENT, so the conversion target is the referent type —
        // peel the Reference first, otherwise the guard sees
        // `Reference` (neither Int, Bool nor Float), skips the
        // Convert, and CB-37 comes back through the reference (#438).
        if (out->children[0] && out->children[0]->type) {
            TypePtr target_t = out->children[0]->type;
            while (target_t && target_t->kind == TypeKind::Reference
                   && target_t->pointee) {
                target_t = target_t->pointee;
            }
            rhs_rv = promote_integral_if_needed(
                std::move(target_t), std::move(rhs_rv), n);
        }
        out->children.push_back(std::move(rhs_rv));
        if (out->children[0]) out->type = out->children[0]->type;
        // #1050 — the assignment leg: this arm is where a class with no
        // CALLABLE `operator=` lands, so the bitwise store is the
        // class's TRIVIAL assignment ([class.copy.assign]/12) — stamped
        // only when the ONE predicate agrees, so a class whose selected
        // operator is a real call (or deleted) and still reached here
        // stays visible to the census as the bypass it is.
        //
        // #2070 — a desugared INITIALIZATION spelled `=` (ast.h
        // `is_init_assign`: lower_coroutines.cpp's spilled local, awaiter
        // and parameter-copy stores) is NOT an assignment: no stamp, so
        // it stays a CONSTRUCTING `Assign` (ir.h `trivial_bitwise` 0) —
        // the interpreter adopts the source object (a relocated by-value
        // return keeps its self-pointers, w61 / #1941) and the census
        // checks it as a constructing value slot.
        if (n.is_init_assign) {
            // constructing store: leave `trivial_bitwise` 0
        } else if (assign_deferred_refusal) {
            out->trivial_bitwise = 4;
        } else if (assign_cls) {
            own_assign_trivial(*out, assign_cls, assign_rhs);
            // Not trivial and not routed above: a store the leg could
            // not turn into the assignment C++ performs. Stamped so the
            // census counts it whatever the RHS's shape — a PRVALUE RHS
            // passes the constructing slots' check, and that is exactly
            // how the `m = {…}` bypass above read clean.
            if (!out->trivial_bitwise) out->trivial_bitwise = 5;
        }
        return out;
    }
    // Compound assignment: `a OP= b` lowers as `a = a OP b`. The
    // `a` subexpression is evaluated twice in the IR — fine for
    // V1 since cpplet's tree-interp re-walks lvalue chains
    // cheaply and there's no observable side-effect duplication
    // for the canonical NameRef / VarRef / FieldAccess shapes.
    // A future Phase could introduce a dedicated CompoundAssign
    // IR node that evaluates the lvalue once.
    BinOp compound_op = BinOp::Add;
    bool is_compound = false;
    switch (n.punct_id) {
        case PunctuatorId::PlusAssign:        compound_op = BinOp::Add;     is_compound = true; break;
        case PunctuatorId::MinusAssign:       compound_op = BinOp::Sub;     is_compound = true; break;
        case PunctuatorId::StarAssign:        compound_op = BinOp::Mul;     is_compound = true; break;
        case PunctuatorId::SlashAssign:       compound_op = BinOp::Div;     is_compound = true; break;
        case PunctuatorId::PercentAssign:     compound_op = BinOp::Mod;     is_compound = true; break;
        case PunctuatorId::AmpAssign:         compound_op = BinOp::BitAnd;  is_compound = true; break;
        case PunctuatorId::PipeAssign:        compound_op = BinOp::BitOr;   is_compound = true; break;
        case PunctuatorId::CaretAssign:       compound_op = BinOp::BitXor;  is_compound = true; break;
        case PunctuatorId::LeftShiftAssign:   compound_op = BinOp::BitShl;  is_compound = true; break;
        case PunctuatorId::RightShiftAssign:  compound_op = BinOp::BitShr;  is_compound = true; break;
        default: break;
    }
    if (is_compound) {
        // `E1 OP= E2` evaluates E1 exactly once ([expr.ass]/7) — NOT the
        // naive `E1 = E1 OP E2`, which re-runs E1 and so doubles any
        // side effect in it (`f() += x` with `f` returning a reference,
        // `a[i++] += x`, …). Lower E1 once to an lvalue, materialise its
        // ADDRESS in a hidden pointer temp, then read-modify-write
        // through `*__ca` so the lvalue computation happens a single time.
        auto lhs_lv = lower_expr(*n.children[0]);
        check_constexpr_mutation(lhs_lv.get(), n);
        if (lhs_lv && lhs_lv->type) {   // #2764 — `x += 1` with `operator int&()`
            const TypePtr t = lhs_lv->type->kind == TypeKind::Reference ? lhs_lv->type->pointee : lhs_lv->type;
            if (t && t->kind == TypeKind::Struct && t->class_def && class_operands_convert_for_builtin(n)) {
                AstScalarCat category;
                bool unknown = false;
                lhs_lv = class_operand_for_builtin(std::move(lhs_lv), *n.children[0], n, [](TypePtr to) {
                    return to && !to->member_of && (to->kind == TypeKind::Pointer || to->kind == TypeKind::Int
                                                    || to->kind == TypeKind::Float); }, category, unknown, true);
                if (lhs_lv && lhs_lv->kind == IrKind::Placeholder) return lhs_lv;
            }
        }
        auto rhs    = to_rvalue(lower_expr(*n.children[1]));
        if (!lhs_lv || !lhs_lv->type || !rhs) {
            return placeholder(n, "compound-assign: child didn't lower");
        }
        if (takes_a_pointer_operand(*lhs_lv, *rhs) && diagnose_operands_without_operator(lhs_lv, rhs, n))
            return placeholder(n, "a pointer in a compound assignment that takes none");
        // H5 r1 — [over.built]/20: `VQ L& operator@=(VQ L&, R)` over
        // promoted arithmetic R; a CLASS right operand reaches R only
        // through its conversion function, picked by the rule every
        // built-in operator's class operand uses (#619's
        // `pick_builtin_operand_conversion`, the class and its bases),
        // and run by the one emitter. `x += s` read the raw `S`.
        if (rhs->type && n.children[1]) {
            TypePtr rt = rhs->type;
            if (rt->kind == TypeKind::Reference && rt->pointee) {
                rt = rt->pointee;
            }
            TypePtr lt = lhs_lv->type;
            if (lt->kind == TypeKind::Reference && lt->pointee) {
                lt = lt->pointee;
            }
            // `p += n` of a pointer takes a `std::ptrdiff_t` ([over.built]/21).
            const bool moves_pointer = lt->kind == TypeKind::Pointer
                && (compound_op == BinOp::Add || compound_op == BinOp::Sub);
            if (rt->kind == TypeKind::Struct && rt->class_def
                && (is_arithmetic_kind(lt) || moves_pointer)) {
                const TypePtr wanted = moves_pointer
                    ? module_->types.int_t(module_->target.info.ptrdiff_type) : lt;
                std::array<TypePtr, 2> chosen{};
                class_operands_convert_for_builtin(n, &chosen);
                TypePtr via = chosen[1] ? chosen[1] : !moves_pointer
                        && report_tied_builtin_operand(*rt->class_def, lt, compound_op, *n.children[1], n)
                    ? TypePtr{} : pick_builtin_operand_conversion(
                    rt->class_def, wanted, /*allow_explicit=*/false, nullptr,
                    ast_receiver_is_const(*n.children[1]));
                if (via && (is_arithmetic_kind(lt) || is_arithmetic_kind(via))) {
                    rhs = to_rvalue(apply_user_conversion(
                        peel_lvalue_to_rvalue(std::move(rhs)), via,
                        *n.children[1], ConvInit::Copy,
                        n.children[1].get(),
                        declared_operand_type(*n.children[0])));
                }
            }
        }
        // C5 of #1051 — the same rule as the built-in binary operator
        // below, one shape over. Reaching here means no `operator@=`
        // and no `operator@` was picked, so `a @= b` is lowered as the
        // BUILT-IN `a = a @ b` and every arm from `is_arith` down reads
        // only `->kind`. A CLASS operand has no built-in candidate:
        // `Buf b; b += other;` with no `operator+=` is ill-formed, and
        // what it lowered to was a payload-wise `Add` over two struct
        // Values written back into the LHS slot. Reference-peeled, and
        // pointer-typed operands are left alone — `p += n` is the
        // built-in the pointer arm below exists for.
        //
        // The UNTYPED half of this guard stays unarmed: the line above
        // demands a typed LHS but only the existence of an RHS, so a
        // null `rhs_t` still reads as "not arithmetic". Arming it
        // (`require_typed_operand` at `TypePos::AssignOperand`) trapped
        // `tree_interp/template_for_tuple`, whose `template for (auto x
        // : p)` loop variable never gets a type and whose `total += x`
        // is CORRECT today — a producer defect, listed in
        // run/local/1051-c5-ops-appendix.md.
        for (const IrNodePtr* side : {&lhs_lv, &rhs}) {
            const IrNodePtr& e = *side;
            if (!e || e->kind == IrKind::Placeholder) continue;
            TypePtr peeled = e->type;
            if (peeled && peeled->kind == TypeKind::Reference
                && peeled->pointee) {
                peeled = peeled->pointee;
            }
            if (!peeled || peeled->kind != TypeKind::Struct) continue;
            const ClassOf co = class_of_operand(*e);
            if (co.answer != ClassAnswer::Yes) continue;
            (void)diagnose_class_operand(n, peeled);
            return placeholder(n, std::string("builtin compound assignment "
                                              "on a class operand: ")
                                      + std::string(co.cls->name));
        }
        // #2103 — E1's type as an EXPRESSION ([expr.type]/1): an lvalue
        // reached through a reference (`v[0]` with `int*& operator[]`,
        // a named `int*& r`) is an lvalue of the referent type. Read
        // raw, `p += n` built a `Pointer (Reference (Pointer int))`
        // scratch and typed its `Add` as the reference, so the pointer
        // never stepped in `int` units and the stored value was wrong.
        TypePtr elem_t = lhs_lv->type;
        if (elem_t && elem_t->kind == TypeKind::Reference && elem_t->pointee)
            elem_t = elem_t->pointee;
        TypePtr rhs_t = rhs->type;
        if (rhs_t && rhs_t->kind == TypeKind::Reference && rhs_t->pointee)
            rhs_t = rhs_t->pointee;

        // Arithmetic operands take the conforming path below: the RHS
        // is sequenced BEFORE the LHS ([expr.ass]/1) and the operation
        // runs in the usual-arithmetic-conversions type, with the
        // result converted back to the LHS type ([expr.ass]/7 — `E1
        // OP= E2` behaves as `E1 = E1 OP E2` *cast back to E1's type*).
        // Without the cast-back an `int i; i += 0.5;` left a raw double
        // payload in an int slot (the interp stores payloads verbatim).
        // Non-arithmetic LHS (pointer `p += n`, reference, class) keeps
        // the original shape — no conversion applies there.
        auto is_arith = [](const TypePtr& t) {
            return t && (t->kind == TypeKind::Int
                         || t->kind == TypeKind::Bool
                         || t->kind == TypeKind::Float);
        };
        const bool arith_operands = is_arith(elem_t) && is_arith(rhs_t);
        // `p += n` keeps its shape where the order of the operands does not show.
        const bool holds_rhs = arith_operands
            || (elem_t && elem_t->kind == TypeKind::Pointer && is_arith(rhs_t)
                && !(ir::result_lend::pure_place(*lhs_lv) && ir::result_lend::pure_place(*rhs)));
        // [expr.ass]/7 + [expr.arith.conv]: `E1 op= E2` is `E1 = E1 op
        // E2`, so the operation runs in the operands' COMMON type (the
        // floating one, the wider of two floating types, the usual
        // arithmetic conversions of two integers) and only the result is
        // converted back to E1's type at the store below. Typing it with
        // E1's own type converted E2 FIRST: `float op= double` rounded
        // the RHS, and (#2300 T5, #2315) `b &= 2` on a `bool` made the 2
        // `true` and kept `b`, `uc /= 300` on an `unsigned char` divided
        // by 44 and `uc %= 256` by zero. A shift is the exception
        // ([expr.shift]/1): its operands are promoted SEPARATELY and the
        // result has the promoted left operand's type.
        TypePtr op_t = elem_t;
        if (arith_operands) {
            if (compound_op == BinOp::BitShl || compound_op == BinOp::BitShr)
                op_t = promoted_int_type(module_->types, module_->target.info,
                                         elem_t);
            else
                op_t = usual_arith_type(module_->types, module_->target.info,
                                        elem_t, rhs_t);
        }

        // #2300 T7c — a BIT-FIELD has no address ([expr.unary.op]/5): the
        // once-evaluated part of `obj.bf OP= E2` is the OBJECT, so the
        // scratch pointer holds `&obj` and `*__ca` is `(*__ca).bf` — a
        // member place that keeps the bit range. A pointer to the bit-field
        // itself named its allocation unit's first byte, and the store
        // through it rewrote the whole unit (`bf.a += 1` zeroed `b`).
        const IrNode* bf_field = lhs_lv.get();
        const bool bit_field_lhs =
            bf_field && bf_field->kind == IrKind::FieldAccess && bf_field->class_ref
            && bf_field->field_index < bf_field->class_ref->fields.size()
            && bf_field->class_ref->fields[bf_field->field_index].bit_width > 0
            && !bf_field->children.empty() && bf_field->children[0]
            && bf_field->children[0]->type;
        Class* bf_class = bit_field_lhs ? bf_field->class_ref : nullptr;
        const std::uint32_t bf_index = bit_field_lhs ? bf_field->field_index : 0;
        TypePtr bf_type = bit_field_lhs ? bf_field->type : nullptr;
        TypePtr addr_t = elem_t;
        if (bit_field_lhs) {
            addr_t = bf_field->children[0]->type;
            if (addr_t->kind == TypeKind::Reference && addr_t->pointee)
                addr_t = addr_t->pointee;
            hoist_child(lhs_lv, 0);
        }
        // A scratch POINTER holding the compound assignment's
        // once-evaluated left operand: no object of its own, so
        // `is_temp` stays false and nothing registers it (#1050 B8).
        const bool selection = selects_bit_field(*lhs_lv, false);
        std::function<IrNodePtr()> selected;
        Variable* ptr_var = selection ? nullptr : mint_temp(
            module_->types.pointer_to(addr_t), n, SlotPolicy::ConsumerOwns,
            TempSpec{"__ca_", /*numbered=*/true, /*is_temp=*/false});

        auto ptr_ref = [&]() {
            auto vr = make_node(IrKind::VarRef, n);
            vr->var_ref = ptr_var;
            vr->type = ptr_var->type;
            return vr;
        };
        auto deref = [&]() -> IrNodePtr {    // `*__ca` — an lvalue of elem_t
            if (selection) return selected();
            auto d = make_node(IrKind::UnaryOp, n);
            d->un_op = UnOp::Deref;
            d->type = addr_t;
            d->children.push_back(ptr_ref());
            if (!bit_field_lhs) return d;
            auto fa = make_node(IrKind::FieldAccess, n);   // `(*__ca).bf`
            fa->class_ref = bf_class;
            fa->field_index = bf_index;
            fa->type = bf_type;
            fa->children.push_back(std::move(d));
            return fa;
        };

        auto eb = make_node(IrKind::ExprBlock, n);
        eb->type = elem_t;
        // `T* __ca;`
        if (selection) {
            lhs_lv = hold_selected_place(std::move(lhs_lv), *eb, selected, n);
        } else {
            auto vd = make_node(IrKind::VarDecl, n);
            vd->var_ref = ptr_var;
            eb->children.push_back(std::move(vd));
        }
        // `T2 __cr = E2;`  (E2 sequenced before E1 — [expr.ass]/1 makes
        // the right operand sequenced before the left, so a side effect
        // in E2 must land before E1's lvalue is computed).
        Variable* rhs_var = nullptr;
        if (holds_rhs) {
            // The once-evaluated right operand of a compound
            // assignment: a scalar scratch slot, not an owned
            // object (#1050 B8).
            rhs_var = mint_temp(
                rhs_t, n, SlotPolicy::ConsumerOwns,
                TempSpec{"__cr_", /*numbered=*/true, /*is_temp=*/false});

            auto vd = make_node(IrKind::VarDecl, n);
            vd->var_ref = rhs_var;
            eb->children.push_back(std::move(vd));

            auto vr = make_node(IrKind::VarRef, n);
            vr->var_ref = rhs_var;
            vr->type = rhs_t;
            auto set = make_node(IrKind::Assign, n);
            set->type = rhs_t;
            set->children.push_back(std::move(vr));
            set->children.push_back(std::move(rhs));
            auto stmt = make_node(IrKind::ExprStmt, n);
            stmt->children.push_back(std::move(set));
            eb->children.push_back(std::move(stmt));
        }
        // `__ca = &E1;`  (E1 evaluated exactly once)
        if (selection) {
            auto stmt = make_node(IrKind::ExprStmt, n);
            stmt->children.push_back(std::move(lhs_lv));
            eb->children.push_back(std::move(stmt));
        } else {
            auto addr = make_node(IrKind::UnaryOp, n);
            addr->un_op = UnOp::AddrOf;
            addr->type = ptr_var->type;
            addr->children.push_back(std::move(lhs_lv));
            auto set = make_node(IrKind::Assign, n);
            set->type = ptr_var->type;
            set->children.push_back(ptr_ref());
            set->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, n);
            stmt->children.push_back(std::move(set));
            eb->children.push_back(std::move(stmt));
        }
        // `*__ca = (T)((*__ca) OP __cr);`  (final expr — yields the new value)
        {
            IrNodePtr rhs_operand;
            if (rhs_var) {
                auto vr = make_node(IrKind::VarRef, n);
                vr->var_ref = rhs_var;
                vr->type = rhs_t;
                rhs_operand = std::move(vr);
            } else {
                rhs_operand = std::move(rhs);
            }
            auto op = make_node(IrKind::BinaryOp, n);
            op->bin_op = compound_op;
            op->type = op_t;
            op->children.push_back(
                promote_integral_if_needed(op_t, to_rvalue(deref()), n));
            op->children.push_back(
                promote_integral_if_needed(op_t, std::move(rhs_operand), n));
            // [expr.ass]/7 converts the result back to E1's type. For a
            // sub-`int` E1 the operation itself ran promoted (every integer
            // op wraps at 32 bits or wider), so the narrowing back to E1's
            // 8/16 bits needs an explicit Convert: `unsigned char uc = 200;
            // uc <<= 1;` leaves 144, not 400. Results already the width of
            // E1 need no conversion; a floating-point result is narrowed by
            // the cross-category Convert below.
            IrNodePtr result = std::move(op);
            // "Narrower than its promotion" is a representation
            // question of the ONE promotion rule on the target (#2300
            // T3), never "below 32 bits".
            if (elem_t->kind == TypeKind::Int && op_t
                && (op_t->kind == TypeKind::Int
                    || op_t->kind == TypeKind::Bool)
                && !same_int_rep(module_->target.info, elem_t,
                                 promoted_int_type(module_->types,
                                                   module_->target.info,
                                                   elem_t))) {
                auto cv = make_node(IrKind::Convert, n);
                cv->type = elem_t;
                cv->children.push_back(std::move(result));
                result = std::move(cv);
            }
            auto assign = make_node(IrKind::Assign, n);
            assign->type = elem_t;
            assign->children.push_back(deref());
            assign->children.push_back(
                promote_integral_if_needed(elem_t, std::move(result), n));
            eb->children.push_back(std::move(assign));
        }
        return eb;
    }
    // Peel `static_cast<T&&>(t)` synthetic AddrOf wrap when used in
    // a value-operand position. The cast lowering marks its AddrOf
    // with `int_value = 1` (see lower_expr.cpp's NamedCast /
    // CastExpr branch). User-written `&x` produces an unmarked
    // AddrOf and is left alone — its address-of-referent semantics
    // are correct as-is, also when `x` is a reference ([expr.unary.op]
    // /3: `&r` is the address of the object `r` denotes, so `&r1 <=>
    // &r2` is a pointer comparison). Without this peel every
    // `<void>`-transparent functor's `static_cast<T&&>(t) op
    // static_cast<U&&>(u)` body collapses to a parameter-slot
    // address compare / pointer add. CB-207 for the binary operators
    // below, CB-96 for `<=>` (the canonical `compare_three_way`
    // body), which shares this one predicate: it used to peel ANY
    // AddrOf over a Reference-typed operand, the user's `&r`
    // included, and so compared the referents' values.
    // A cast to a reference to a BASE stays: `static_cast<B&>(d) + 1` asks the
    // conversion functions of `B`.
    auto peel_cast_addrof = [](IrNodePtr e) -> IrNodePtr {
        if (e && e->kind == IrKind::UnaryOp
            && e->un_op == UnOp::AddrOf
            && e->int_value == 1
            && e->children.size() == 1 && e->children[0]
            && rvalue_type(e->type) == rvalue_type(e->children[0]->type)) {
            return std::move(e->children[0]);
        }
        return e;
    };
    // Built-in three-way comparison `<=>` on primitive operands.
    // #1635 — [expr.spaceship]/4-8: the result is a VALUE of the
    // comparison-category class — `std::strong_ordering` for integral
    // / enumeration / pointer operands, `std::partial_ordering` when
    // the converted operands are floating — which the program's own
    // <compare> declares. It lowers as a Ternary chain over that
    // class's named constants (`less` / `greater` / `equal`, and for
    // `partial_ordering` `equivalent` / `unordered`: a NaN operand is
    // neither less, greater nor equal), each read as a class prvalue.
    // The class is the one `std_comparison_category_type` (deduce.h)
    // names, the SAME answer `infer_type` gives the expression's TYPE,
    // so `r == std::strong_ordering::less`, `r < 0` (the class's own
    // friend operators), `decltype(a <=> b)` and overload resolution
    // on the result all see one type. Without <compare> the program
    // is ill-formed (/8) and the node is a loud Placeholder — never
    // the int -1 / 0 / 1 image this used to be. Class-typed `<=>`
    // operands take the overloaded-operator path above and aren't
    // affected.
    if (n.punct_id == PunctuatorId::Spaceship) {
        // Peel the cast's AddrOf back to the lvalue, which `to_rvalue`
        // then reads through: here the cast is a VALUE operand, and
        // its value is the referent. Without this the comparison saw
        // `&t` (the reference slot's address) and compared parameter
        // addresses → layout-dependent (flaky) result. Move/forwarding
        // contexts keep the AddrOf (they bind, not read). CB-96.
        auto lhs_lo = peel_cast_addrof(lower_expr(*n.children[0]));
        auto rhs_lo = peel_cast_addrof(lower_expr(*n.children[1]));
        if (!lhs_lo || !rhs_lo
            || !lhs_lo->type || !rhs_lo->type) {
            return placeholder(n, "spaceship: operand didn't lower");
        }
        // #1685 — [over.match.oper]/3 + [over.built]/19: no user
        // `operator<=>` was pinned, so what is left are the built-in
        // candidates, which a class operand reaches only through its
        // conversion function — the SAME #619 funnel every other
        // built-in binary operator runs (`<=>` takes the relational
        // operators' non-contextual policy). Before `to_rvalue`, which
        // would hide the struct lvalue from the conversion.
        convert_class_operands_for_builtin(lhs_lo, rhs_lo, n, BinOp::Lt);
        // L6 — the same proof as the other comparisons, below.
        if (diagnose_operands_without_operator(lhs_lo, rhs_lo, n)) {
            return placeholder(n, "class operand with no viable operator");
        }
        // #1684 — [expr.spaceship]/3: the lvalue-to-rvalue, array-to-
        // pointer and function-to-pointer conversions apply to the
        // operands BEFORE they are classified, so `arr <=> arr + 1` is
        // a pointer comparison. `to_rvalue` is where that decay lives;
        // the classification below reads its result.
        auto lhs_rv = to_rvalue(std::move(lhs_lo));
        auto rhs_rv = to_rvalue(std::move(rhs_lo));
        if (!lhs_rv || !rhs_rv || !lhs_rv->type || !rhs_rv->type) {
            return placeholder(n, "spaceship: operand didn't lower");
        }
        // Peel Reference for the arith / pointer kind check. A
        // forwarding-reference template body (`T&& <=> U&&` with
        // `T = U = int`) carries Reference(int) on each operand;
        // the comparison itself reads the referent's value once
        // `to_rvalue` wraps the operand below. Without peeling
        // here the canonical `compare_three_way::operator()` body
        // tripped "spaceship: non-arith operands." CB-96.
        auto peeled_kind = [](TypePtr t) {
            if (t && t->kind == TypeKind::Reference && t->pointee) {
                return t->pointee->kind;
            }
            return t ? t->kind : TypeKind::Reference;
        };
        const TypeKind lk = peeled_kind(lhs_rv->type);
        const TypeKind rk = peeled_kind(rhs_rv->type);
        const bool both_arith =
            (lk == TypeKind::Int || lk == TypeKind::Bool
             || lk == TypeKind::Float)
            && (rk == TypeKind::Int || rk == TypeKind::Bool
                || rk == TypeKind::Float);
        const bool both_ptr =
            lk == TypeKind::Pointer && rk == TypeKind::Pointer;
        // #2191 — nullptr_t uses Pointer(Void) as its IR carrier, but
        // [expr.spaceship] does not permit nullptr operands. Ask the
        // semantic type before treating two pointer carriers as a builtin
        // pointer comparison. A literal-only check misses variables,
        // aliases, reference parameters and calls returning nullptr_t.
        auto is_nullptr_operand = [&](const Node& operand) {
            NodePtr inferred = infer_type(operand, st_, current_scope_, &reg_);
            const Node* t = inferred.get();
            std::vector<NodePtr> denoted;
            for (int hop = 0; t && hop < 16; ++hop) {
                t = peel_type_alias_chain(t, st_, current_scope_, &reg_);
                if (!t) return false;
                if ((t->kind == NodeKind::ReferenceType
                     || t->kind == NodeKind::QualifiedType)
                    && !t->children.empty()) {
                    t = t->children[0].get();
                    continue;
                }
                if (t->kind == NodeKind::DecltypeExpr) {
                    NodePtr next = infer_decltype_type(*t, st_, current_scope_, &reg_);
                    if (!next) return false;
                    t = next.get();
                    denoted.push_back(std::move(next));
                    continue;
                }
                return t->kind == NodeKind::BuiltinType
                    && t->keyword_id == KeywordId::Nullptr;
            }
            return false;
        };
        if (both_ptr && (is_nullptr_operand(*n.children[0])
                         || is_nullptr_operand(*n.children[1]))) {
            if (deleted_call_reported_.insert(NodeKey{&n}).second) {
                report_lowering_error(diag_loc(n),
                    "invalid operands to built-in operator<=>: nullptr_t is not a pointer operand");
            }
            return placeholder(n, "spaceship: invalid nullptr_t operand");
        }
        // #2514 — [expr.spaceship]/8: two pointer operands are compared
        // only when their composite pointer type is an OBJECT pointer
        // type, so a pointer to function (whose relational order the
        // `<`/`>` family does define, [expr.rel]/4-5) is no operand of
        // the built-in `<=>`. Refused here, from the operand types, so
        // the program never runs instead of computing an order.
        auto is_function_pointer = [](TypePtr t) {
            const Type* p = t;
            if (p && p->kind == TypeKind::Reference) p = p->pointee;
            return p && p->kind == TypeKind::Pointer && p->pointee
                && p->pointee->kind == TypeKind::Function;
        };
        if (both_ptr && (is_function_pointer(lhs_rv->type)
                         || is_function_pointer(rhs_rv->type))) {
            if (deleted_call_reported_.insert(NodeKey{&n}).second) {
                report_lowering_error(diag_loc(n),
                    "invalid operands to built-in operator<=>: a pointer to function is not an object pointer");
            }
            return placeholder(n, "spaceship: pointer-to-function operand");
        }
        if (both_ptr) report_invalid_composite_pointer(n, lhs_rv->type, rhs_rv->type);
        if (both_arith || both_ptr) {
            // [expr.spaceship]/4: floating after the usual arithmetic
            // conversions iff either operand is floating.
            const bool floating =
                both_arith
                && (lk == TypeKind::Float || rk == TypeKind::Float);
            const std::string_view cat_name =
                floating ? std::string_view("partial_ordering")
                         : std::string_view("strong_ordering");
            NodePtr cat_ast =
                std_comparison_category_type(st_, floating, n);
            TypePtr ord_t = cat_ast ? lower_type(*cat_ast) : nullptr;
            if (!ord_t || ord_t->kind != TypeKind::Struct
                || !ord_t->class_def) {
                // #1680 — this IS the built-in candidate (arithmetic /
                // enumeration / pointer operands, no user operator
                // pinned), so the missing class makes the program
                // ill-formed ([expr.spaceship]/8): a compile-time
                // error in the one sink, not only a run-time trap.
                // Only when the class is NOT DECLARED at all (`cat_ast`
                // null) — a declared class that failed to lower is a
                // compiler gap, not the program's fault, and stays the
                // Placeholder alone. `report_lowering_error` defers it
                // inside an uncalled instance member ([temp.inst]/3);
                // the Placeholder below stays as the backstop.
                if (!cat_ast
                    && deleted_call_reported_.insert(NodeKey{&n}).second) {
                    std::string msg =
                        "built-in operator<=> requires the <compare> "
                        "header (std::";
                    msg.append(cat_name.data(), cat_name.size());
                    msg += " is not declared)";
                    report_lowering_error(diag_loc(n), std::move(msg));
                }
                return placeholder(
                    n, "spaceship: the comparison category class is "
                       "not declared (<compare> not included, "
                       "[expr.spaceship]/8)");
            }
            // #1685 finding 2 — the category value this arm builds is
            // the TYPE `infer_type` gives the node, and every consumer
            // of the result (`r < 0` pinning the category's friend
            // `operator<`, `decltype`, overload resolution) was decided
            // on that type before lowering. Where the type side left
            // the node UNTYPED, those consumers saw nothing — `(c <=> x)
            // < 0` became a raw scalar compare of the category struct
            // with 0 — so a category value here would be a silent wrong
            // answer. Loud instead: the two sides must agree. (After the
            // missing-<compare> check: there the class is what is absent.)
            if (!infer_type(n, st_, current_scope_)) {
                return placeholder(
                    n, "spaceship: the built-in candidate's operands "
                       "have no type on the type side (infer_type), so "
                       "the result's consumers were resolved without "
                       "one");
            }
            // The category's named constant `std::<cat>::<name>` as a
            // class prvalue — the GlobalVar its out-of-line definition
            // lowered to, found by the same qualified lookup the
            // program's own `std::strong_ordering::less` performs.
            auto constant = [&](std::string_view nm) -> IrNodePtr {
                LookupRequest req;
                req.path = {std::string_view("std"), cat_name, nm};
                req.from_scope = &st_.root();
                req.kind = LookupKind::Ordinary;
                for (const Declaration* d : lookup(st_, req).candidates) {
                    auto it = global_var_map_.find(d);
                    if (it == global_var_map_.end()) continue;
                    auto g = make_node(IrKind::GlobalRef, n);
                    g->global_ref = it->second;
                    g->type = it->second->type;
                    auto rd = make_node(IrKind::LValueToRValue, n);
                    rd->type = ord_t;
                    rd->children.push_back(std::move(g));
                    return rd;
                }
                return nullptr;
            };
            IrNodePtr c_less = constant("less");
            IrNodePtr c_greater = constant("greater");
            IrNodePtr c_equal =
                constant(floating ? "equivalent" : "equal");
            IrNodePtr c_unordered =
                floating ? constant("unordered") : nullptr;
            if (!c_less || !c_greater || !c_equal
                || (floating && !c_unordered)) {
                return placeholder(
                    n, "spaceship: the comparison category's named "
                       "constants are not defined");
            }
            // The Ternary chain below reads each operand from up to
            // two comparison arms, so the operand subtree must NOT be
            // duplicated — `f() <=> g()` would call `f`/`g` once per
            // arm reached. Materialise each side into a temp once and
            // have every arm read that temp. The Materialize nodes run
            // as ExprBlock statements ahead of the chain, preserving
            // left-to-right evaluation of the two operands.
            // `to_rvalue` keeps the operand's declared type, so a
            // forwarding-reference operand still reads `Reference(int)`
            // even though the value it yields is the referent. Peel it
            // for the temp's type — a Reference-typed local would make
            // the interpreter treat the temp slot as an unbound
            // reference (CB-96 shape).
            TypePtr lhs_vt = rvalue_type(lhs_rv ? lhs_rv->type : nullptr);
            TypePtr rhs_vt = rvalue_type(rhs_rv ? rhs_rv->type : nullptr);
            auto lhs_e = make_materialize(std::move(lhs_rv), lhs_vt,
                                          *n.children[0]);
            auto rhs_e = make_materialize(std::move(rhs_rv), rhs_vt,
                                          *n.children[1]);
            Variable* lhs_tmp = lhs_e->kind == IrKind::Materialize
                ? lhs_e->var_ref : nullptr;
            Variable* rhs_tmp = rhs_e->kind == IrKind::Materialize
                ? rhs_e->var_ref : nullptr;
            const bool sequenced = lhs_tmp && rhs_tmp;
            // Fallback for the no-enclosing-function case (a namespace-
            // scope initializer), where `make_materialize` is a no-op:
            // clone the operand subtree per arm as before. `text` and
            // `placeholder_reason` are part of the copied field set —
            // dropping `text` turned a cloned StringConst into "".
            std::function<IrNodePtr(const IrNode&)> mk_clone =
                [&](const IrNode& src) -> IrNodePtr {
                auto c = make_node(src.kind, n);
                c->type = src.type;
                c->text = src.text;
                c->placeholder_reason = src.placeholder_reason;
                c->int_value = src.int_value;
                c->bool_value = src.bool_value;
                c->float_value = src.float_value;
                c->callee = src.callee;
                c->class_ref = src.class_ref;
                c->var_ref = src.var_ref;
                c->global_ref = src.global_ref;
                c->bin_op = src.bin_op;
                c->un_op = src.un_op;
                c->field_index = src.field_index;
                for (const auto& ch : src.children) {
                    c->children.push_back(
                        ch ? mk_clone(*ch) : IrNodePtr{});
                }
                return c;
            };
            auto operand = [&](Variable* tmp, const IrNode& fallback) {
                if (!tmp) return mk_clone(fallback);
                auto vr = make_node(IrKind::VarRef, n);
                vr->var_ref = tmp;
                vr->type = tmp->type;
                auto rd = make_node(IrKind::LValueToRValue, n);
                rd->type = tmp->type;
                rd->children.push_back(std::move(vr));
                return rd;
            };
            auto cmp = [&](BinOp opb) {
                auto cmp_n = make_node(IrKind::BinaryOp, n);
                cmp_n->bin_op = opb;
                cmp_n->type = module_->types.bool_t();
                cmp_n->children.push_back(operand(lhs_tmp, *lhs_e));
                cmp_n->children.push_back(operand(rhs_tmp, *rhs_e));
                return cmp_n;
            };
            auto ternary = [&](IrNodePtr cond, IrNodePtr yes,
                               IrNodePtr no) {
                auto t = make_node(IrKind::Ternary, n);
                t->type = ord_t;
                t->children.push_back(std::move(cond));
                t->children.push_back(std::move(yes));
                t->children.push_back(std::move(no));
                return t;
            };
            // `a < b ? less : a > b ? greater : equal` — and for a
            // floating comparison the last arm is `a == b ? equivalent
            // : unordered` ([expr.spaceship]/4.2: a NaN is unordered).
            IrNodePtr last = floating
                ? ternary(cmp(BinOp::Eq), std::move(c_equal),
                          std::move(c_unordered))
                : std::move(c_equal);
            auto inner = ternary(cmp(BinOp::Gt), std::move(c_greater),
                                 std::move(last));
            auto outer = ternary(cmp(BinOp::Lt), std::move(c_less),
                                 std::move(inner));
            if (!sequenced) return outer;
            auto eb = make_node(IrKind::ExprBlock, n);
            eb->type = ord_t;
            for (auto* side : {&lhs_e, &rhs_e}) {
                auto stmt = make_node(IrKind::ExprStmt, n);
                stmt->children.push_back(std::move(*side));
                eb->children.push_back(std::move(stmt));
            }
            eb->children.push_back(std::move(outer));
            return eb;
        }
        return placeholder(n, "spaceship: non-arith operands");
    }
    BinOp op;
    if (!map_bin_op(n.punct_id, op)) {
        return placeholder(n, "binary-op operator not yet lowered");
    }
    auto out = make_node(IrKind::BinaryOp, n);
    out->bin_op = op;
    // The cast AddrOf peel (`peel_cast_addrof`, CB-207) — above.
    auto lhs_lo = peel_cast_addrof(lower_expr(*n.children[0]));
    auto rhs_lo = peel_cast_addrof(lower_expr(*n.children[1]));
    // #619 — no user-declared `operator@` matched, so the built-in
    // candidates are what's left; a class operand reaches them through
    // its conversion function. Must run before `to_rvalue`, which would
    // otherwise wrap the struct lvalue and hide it from the conversion.
    convert_class_operands_for_builtin(lhs_lo, rhs_lo, n, op);
    // L6 — a class operand still here: loud when no candidate can exist;
    // otherwise the Placeholder below.
    if (diagnose_operands_without_operator(lhs_lo, rhs_lo, n)) {
        return placeholder(n, "class operand with no viable operator");
    }
    out->children.push_back(to_rvalue(std::move(lhs_lo)));
    out->children.push_back(to_rvalue(std::move(rhs_lo)));
    // C5 of #1051, and the whole of #1008. `target` was null, so what
    // is left are the BUILT-IN candidates and #619's
    // `convert_class_operands_for_builtin` has already had its go at a
    // class operand's conversion function. An operand that is STILL a
    // class here has no built-in candidate at all — `x == y` on a
    // `struct P { int a, b; }` with no `operator==` is ill-formed — and
    // every arm below reads only `->kind`, so the operand fell through
    // to a payload-wise `Eq` over two struct Values and answered
    // `true`. None of the 19 operators `map_bin_op` yields takes a
    // class operand (the comma operator, the one that would, is not
    // among them; `&&` / `||` reach `bool` through the #619 conversion
    // above or not at all), so the rejection is unconditional.
    //
    // The DIRECT class shape only. A POINTER to a class is a perfectly
    // good built-in operand (`p == q`, `p - q`), which is why the probe
    // peels a Reference and not a Pointer before asking
    // `class_of_operand` — that answers `Yes` through a pointer too.
    //
    // `ClassAnswer::Unknown` deliberately stays folded into "carry on"
    // here, i.e. an operand with NO type is still guessed at. Arming it
    // as well (`require_typed_operand` at `TypePos::BinaryOperand`)
    // turns 16 unit tests that run CORRECTLY today into traps, every
    // one of them a producer defect one phase up — a lambda /
    // template call whose return type never resolved (`lam(...)`,
    // `probe(...)`, `f3(...)`) or a variable whose own type did not
    // (`it`, `hole`, `pr_first`). The list and the repro are in
    // run/local/1051-c5-ops-appendix.md; the fix is upstream, and this
    // site cannot be armed on `Unknown` before it lands.
    for (std::size_t side = 0; side < 2; ++side) {
        const IrNodePtr& e = out->children[side];
        if (!e || e->kind == IrKind::Placeholder) continue;
        TypePtr peeled = e->type;
        if (peeled && peeled->kind == TypeKind::Reference && peeled->pointee) {
            peeled = peeled->pointee;
        }
        if (!peeled || peeled->kind != TypeKind::Struct) continue;
        const ClassOf co = class_of_operand(*e);
        if (co.answer != ClassAnswer::Yes) continue;
        const Node& arg_ast = n.children[side] ? *n.children[side] : n;
        return placeholder(n, std::string("builtin binary operator on a "
                                          "class operand: ")
                                  + std::string(co.cls->name) + " "
                                  + spell_ast_expr(arg_ast));
    }
    // #2103 — the OPERANDS' types, i.e. [expr.type]/1's: an expression
    // never has reference type, so `T&` is `T`. `to_rvalue` keeps the
    // operand's own type on its LValueToRValue wrap, and a call
    // returning a reference (`v[0]` with `int*& operator[]`) is
    // `(Reference (Pointer int))` there. Read raw, that missed the
    // `l_ptr` arm below and `usual_arith_type` handed the reference
    // back, so `v[0] + 4` was typed `int*&`: the interpreter stamps a
    // BinaryOp's value with the node's type, and a reference-typed
    // value bound to the `int*` variable was DEREFERENCED as the
    // address of an `int*` object — a host read one past `loc`'s cells
    // (a wrong pointer, a trap or a SIGSEGV). An arithmetic operand
    // read through a reference had the same hole: `r() + 1LL` was
    // typed `int&`, not `long long`.
    const auto operand_type = [](const IrNodePtr& e) -> TypePtr {
        TypePtr t = e ? e->type : nullptr;
        if (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
        return t;
    };
    const TypePtr lt = operand_type(out->children[0]);
    const TypePtr rt = operand_type(out->children[1]);
    const bool l_ptr = lt && lt->kind == TypeKind::Pointer;
    const bool r_ptr = rt && rt->kind == TypeKind::Pointer;
    if (l_ptr && r_ptr && op != BinOp::Sub) report_invalid_composite_pointer(n, lt, rt);
    switch (op) {
        case BinOp::Lt: case BinOp::Le: case BinOp::Gt: case BinOp::Ge:
        case BinOp::Eq: case BinOp::Ne:
        case BinOp::LogicalAnd: case BinOp::LogicalOr:
            out->type = module_->types.bool_t();
            break;
        case BinOp::Add:
            // `p + i` or `i + p` → pointer; otherwise the common type.
            out->type = l_ptr ? lt : (r_ptr ? rt
                                            : usual_arith_type(module_->types, module_->target.info,
                                                               lt, rt));
            break;
        case BinOp::Sub:
            // `p - i` → pointer; `p - q` → std::ptrdiff_t
            // ([expr.add]/5), the target's `ptrdiff_type` (#2290: it
            // was a 32-bit `int`).
            if (l_ptr && r_ptr) {
                out->type = module_->types.int_t(module_->target.info.ptrdiff_type);
            } else if (l_ptr) {
                out->type = lt;
            } else {
                out->type = usual_arith_type(module_->types, module_->target.info, lt, rt);
            }
            break;
        case BinOp::BitShl:
        case BinOp::BitShr: {
            // [expr.shift]: the operands are promoted and the result has the
            // type of the *promoted* left operand. Handing `lt` through
            // unpromoted would leave every consumer of the shift — an
            // enclosing arithmetic op wrapping to this type, a signed/
            // unsigned comparison reading it — seeing a narrower and
            // possibly unsigned type than the expression really has.
            // The promotion is the ONE rule (arith_conv.h → semantics'
            // [conv.prom]); a bit-field and an unfixed enumeration
            // promote by their own width / range (#2321, #2314).
            out->type = promoted_int_type(module_->types,
                                          module_->target.info, lt);
            break;
        }
        default:
            // `*`, `/`, `%` and the bitwise ops: [expr.arith.conv] converts
            // BOTH operands to their common type, and that — not the LEFT
            // operand's type — is the type of the expression. Handing `lt`
            // through made `int(90000) + 4049955000LL` an `int` expression,
            // which the interpreter then wrapped to 32 bits (#637).
            out->type = usual_arith_type(module_->types, module_->target.info, lt, rt);
            break;
    }
    return out;
}

// The operand `source` of a built-in operator, `operand` of a class, through the one conversion function to a
// type that `fits` ([over.match.oper]/3.3, /7); as it is, where there is none. `lvalue`: the operand of `++`.
IrNodePtr Lowerer::class_operand_for_builtin(IrNodePtr operand, const Node& source, const Node& at,
                                             const std::function<bool(TypePtr)>& fits, AstScalarCat& converted_category,
                                             bool& conversion_unknown, bool lvalue) {
    const TypePtr t = operand->type->kind == TypeKind::Reference ? operand->type->pointee : operand->type;
    Class* cls = t->class_def;
    const bool src_const = ast_receiver_is_const(source);
    const int src_category = conversion_source_category(operand.get(), source);
    auto result_type = [](Function* fn) {
        TypePtr result = fn ? fn->return_type : TypePtr{};
        if (result && result->kind == TypeKind::Reference) result = result->pointee;
        return result;
    };
    auto scalar_pick = [&](TypePtr type) {
        return pick_class_scalar_conversion(cls, type, false, src_const,
            src_category, nullptr, source);
    };
    auto target_of = [&](Function* fn) -> TypePtr {
        TypePtr result = result_type(fn);
        if (!fn || !fits(result)) return nullptr;
        const AstScalarCat category = ast_type_scalar_category(fn->ret_type_ast, result);
        if (category.kind == AstScalarCat::Enum && (category.scoped || lvalue)) return nullptr;
        // `++x` changes an object: a reference to one that is not const.
        if (lvalue && (fn->return_type->kind != TypeKind::Reference || fn->return_type->ref_is_rvalue
                       || !fn->ret_type_ast || value_category::is_const_qualified_type(fn->ret_type_ast))) return nullptr;
        // Object cv/ref viability and competing functions come from
        // the ordinary scalar picker, not a second object rule.
        const auto selected = scalar_pick(result);
        conversion_unknown = conversion_unknown || selected.unproven;
        if (!selected.fn || !same_scalar_type(result_type(selected.fn), result))
            return nullptr;
        return result;
    };
    const auto visible = callable_select::conversion_functions_in_hierarchy(cls);
    const auto choice = builtin_operand_conversion::pick<TypePtr, Function*>(
        visible, TypePtr{}, false, target_of,
        [](Function* fn) { return fn->is_explicit; },
        [](TypePtr a, TypePtr b) { return same_scalar_type(a, b); });
    if (choice.target) {
        const auto selected = scalar_pick(choice.target);
        if (selected.fn) {
            if (selected.fn->ast_back && selected.fn->ast_back->is_deleted) {
                report_lowering_error(diag_loc(at), "deleted conversion for built-in unary operator");
                return placeholder(at, "deleted unary conversion");
            }
            const Node* function_ast = selected.fn->ast_back;
            const Declaration* declaration = function_ast ? instance_decl_of(*function_ast) : nullptr;
            if (function_ast && !declaration)
                for (const auto& d : st_.all_decls())
                    if (d->ast_node == function_ast) { declaration = d.get(); break; }
            if (declaration && access_scope() && selected_conversion_provably_inaccessible(*declaration, access_scope())) {
                report_lowering_error(diag_loc(at), "inaccessible conversion for built-in unary operator");
                return placeholder(at, "inaccessible unary conversion");
            }
            converted_category = ast_type_scalar_category(
                selected.fn->ret_type_ast, selected.fn->return_type);
            operand = peel_lvalue_to_rvalue(std::move(operand));
            operand = materialize_if_class_prvalue(std::move(operand), source);
            auto address = make_node(IrKind::UnaryOp, source);
            address->un_op = UnOp::AddrOf;
            address->type = module_->types.pointer_to(module_->types.struct_of(cls));
            address->children.push_back(std::move(operand));
            operand = make_conversion_call(selected.fn, cls, std::move(address), source);
            if (!lvalue) operand = to_rvalue(std::move(operand));
        }
    }
    return operand;
}

// Is a built-in operator meant by `n`, whose class operands their conversion functions convert? `to`: the scalar
// type that each operand of a class becomes, null for another operand.
bool Lowerer::class_operands_convert_for_builtin(const Node& n, std::array<TypePtr, 2>* to) {
    if (n.resolved_decl) return false;
    std::vector<NodePtr> types;
    std::vector<NodePtr*> at;
    for (const NodePtr& c : n.children) types.push_back(c ? infer_type(*c, st_, current_scope_, &reg_) : nullptr);
    for (NodePtr& t : types) at.push_back(&t);
    std::array<bool, 2> of_class{};
    for (std::size_t i = 0; to && i < 2 && i < types.size(); ++i)
        of_class[i] = types[i] && class_decl_for_type(*types[i], st_, current_scope_, &reg_);
    if (!converted_for_built_in_operator(n, at, st_, current_scope_)) return false;
    for (std::size_t i = 0; i < 2; ++i)
        if (of_class[i]) (*to)[i] = builtin_operand_target(lower_type(*types[i]));
    return true;
}

IrNodePtr Lowerer::lower_unary_op(const Node& n) {
    if (n.children.empty()) return placeholder(n, "unary-op missing operand");
    if ((n.punct_id == PunctuatorId::PlusPlus || n.punct_id == PunctuatorId::MinusMinus
         || (n.punct_id == PunctuatorId::Amp && n.kind == NodeKind::UnaryOp
             && !n.resolved_decl))
        && n.children[0])
        if (IrNodePtr r = refuse_this_as_lvalue(n, *n.children[0])) return r;
    // `&C::m` where `m` is a non-static DATA member — a pointer-to-data
    // -member literal, not an address ([expr.unary.op]/4). This has to run
    // BEFORE the operand is lowered: `C::m` on its own is not an
    // expression, and lowering it yields a Placeholder. The member-
    // FUNCTION spelling needs nothing here — `C::f` already lowers to a
    // `FuncAddr`, which the `AddrOf`-of-`FuncAddr` fold below returns
    // unchanged.
    //
    // #2300 T7c-2a — its value is the member's BYTE OFFSET in the class
    // that DECLARES it (the target's layout, `field_byte_offset`), and its
    // type a pointer to member of that class: [expr.unary.op]/3 makes
    // `&D::x` of an `x` inherited from `B` an `int B::*` (it lowered to a
    // Placeholder). The conversion to `int D::*` where one is wanted is
    // base_adjust's ([conv.mem]/2). The executor's carrier is the
    // ABI-neutral `MemberPtr` the IntConst evaluates to.
    if (n.kind == NodeKind::UnaryOp && n.punct_id == PunctuatorId::Amp
        && n.children[0]
        && n.children[0]->kind == NodeKind::QualifiedName
        && n.children[0]->children.size() >= 2) {
        const Node& qn = *n.children[0];
        const Node& member = *qn.children.back();
        Class* cls = nullptr;
        if (qn.children.size() > 2) {
            // `&N::I::x`: the class is the whole qualifier's.
            auto qualifier = std::make_unique<Node>();
            qualifier->kind = NodeKind::QualifiedName;
            qualifier->start_loc = qn.start_loc;
            qualifier->end_loc = qn.end_loc;
            for (std::size_t i = 0; i + 1 < qn.children.size(); ++i)
                qualifier->children.push_back(deep_copy(*qn.children[i]));
            const TypePtr t = lower_type(*qualifier);
            if (t && t->kind == TypeKind::Struct) cls = t->class_def;
        }
        if (!cls) cls = class_for_qualifier(*qn.children[qn.children.size() - 2]);
        std::vector<std::size_t> path;
        bool ambiguous = false;
        if (cls && find_field(cls, member.text, path, ambiguous)
            && !ambiguous && !path.empty()) {
            // Walk down to the declaring class: every step but the last is
            // a base subobject slot.
            Class* decl = cls;
            for (std::size_t k = 0; decl && k + 1 < path.size(); ++k) {
                TypePtr bt = path[k] < decl->fields.size()
                                 ? decl->fields[path[k]].type : nullptr;
                decl = bt && bt->kind == TypeKind::Struct ? bt->class_def : nullptr;
            }
            const std::size_t idx = path.back();
            if (decl && idx < decl->fields.size()) {
                TypePtr mt = decl->fields[idx].type;
                const std::int64_t off =
                    field_byte_offset(module_->target, decl, idx);
                if (!mt || off < 0)
                    return placeholder(n, "pointer to data member of a class "
                                          "with no layout");
                if (decl->fields[idx].bit_width >= 0) {
                    // [expr.unary.op]/4 (a bit-field has no address, nor
                    // a pointer to member): a diagnostic, not a run-time
                    // Placeholder.
                    report_lowering_error(diag_loc(n),
                        "cannot form a pointer to bit-field member '"
                        + std::string(member.text) + "'");
                    return placeholder(n, "pointer to a bit-field member "
                                          "([expr.unary.op]/4: ill-formed)");
                }
                auto out = make_node(IrKind::MemberOffsetConst, n);
                out->int_value = off;
                // Its type is the pointer to member `T B::*` (#2291): the
                // carrier kind decorated with the class and the member's
                // type (lower_type.cpp's MemberPointerType arm).
                out->type = module_->types.data_member_pointer_t(
                    module_->target.info.ptrdiff_type, decl, mt);
                return out;
            }
        }
    }
    // Overload-resolved class operator (e.g. iterator's
    // `operator*` / `operator++` / `operator++(int)`): route
    // through a regular `Call` to the picked function. For a
    // member operator: take `this` from the operand. For a free
    // operator: pass the operand as the call's first arg.
    //
    // Two-pass refactor (slice 3): consult the binding-pass
    // side-table first; on miss fall back to live
    // `resolve_unary_op_target`.
    Function* target = nullptr;
    if (auto it = callsite_target_.find(NodeKey{&n});
        it != callsite_target_.end()) {
        target = it->second;
    } else {
        target = resolve_unary_op_target(n);
    }
    if (target) report_inaccessible_operator(n, *target);
    // Lazy operand lowering (CB-205): when a class-operator target
    // is pinned but its owning class doesn't actually match the
    // operand's IR type, fall back to the built-in lowering path
    // below. To avoid lowering the operand twice (which can re-emit
    // any side-effect like a Materialize), lower once and reuse.
    IrNodePtr operand_cached;
    auto get_operand = [&]() -> IrNodePtr {
        if (!operand_cached) {
            operand_cached = lower_expr(*n.children[0]);
            if (!target && (n.punct_id == PunctuatorId::Plus
                || n.punct_id == PunctuatorId::Star
                || n.punct_id == PunctuatorId::LogicalNot)) {
                if (IrNodePtr fp = closure_to_fn_ptr_arg(
                        operand_cached, nullptr, *n.children[0])) {
                    operand_cached = std::move(fp);
                }
            }
        }
        return std::move(operand_cached);
    };
    if (target) {
        if (target->owning_class && !target->is_static) {
            IrNodePtr obj_ir = get_operand();
            Class* obj_cls = nullptr;
            if (obj_ir && obj_ir->type) {
                TypePtr pt = obj_ir->type;
                if (pt->kind == TypeKind::Reference && pt->pointee) {
                    pt = pt->pointee;
                }
                if (pt->kind == TypeKind::Struct) {
                    obj_cls = pt->class_def;
                }
            }
            // #2176 — a member operator INHERITED from a base
            // (`struct D : B {}; *d` with `B::operator*`) is found by
            // [over.match.oper]/3.1's member lookup in D and binds its
            // implicit object parameter to D's B subobject
            // ([over.match.funcs]/5) — the very receiver the named
            // spelling `d.operator*()` / `d.get()` and the binary
            // member path build with no explicit adjustment. Only a
            // receiver whose class neither IS nor DERIVES FROM the
            // operator's class is the CB-205 mis-pin this falls back
            // from; treating a derived receiver as one lowered `*d` as
            // the BUILT-IN deref of a class object (a null-pointer
            // trap), `!d` as a built-in `!` (silently wrong).
            if (obj_cls != target->owning_class
                && !(obj_cls
                     && callable_select::class_is_base_of(
                         target->owning_class, obj_cls))) {
                target = nullptr;
                operand_cached = std::move(obj_ir);
            } else {
                obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
                auto addr = make_node(IrKind::UnaryOp, n);
                addr->un_op = UnOp::AddrOf;
                addr->type = module_->types.pointer_to(
                    module_->types.struct_of(target->owning_class));
                addr->children.push_back(std::move(obj_ir));
                auto call = make_node(IrKind::Call, n);
                call->callee = target;
                call->type = target->return_type;
                mark_virtual_operator_call(*call, obj_cls);
                call->children.push_back(std::move(addr));
                // PostfixUnaryOp's dummy `int` param doesn't get
                // emitted — the call site supplies just `this`.
                return call;
            }
        }
        if (target) {
            // Free operator: pass operand as the first arg. When the
            // parameter is a reference (`T& operator++(T&)`,
            // `bool operator!(const T&)`) the operand must be bound by
            // address, exactly like the member path's `this` AddrOf and
            // like `lower_call_args`' ref-binding — reading its value
            // would hand the callee a detached copy (#433).
            auto call = make_node(IrKind::Call, n);
            call->callee = target;
            call->type = target->return_type;
            TypePtr param_t = nullptr;
            if (!target->params.empty() && target->params[0]) {
                param_t = target->params[0]->type;
            }
            // D3 (lower_byval.cpp) — one funnel: the `bind_ref` /
            // `to_rvalue` fork is inside `pass_arg`, which also gives
            // a by-value class operand (`T operator++(T)`) its D2
            // caller-owned temp instead of an aliasing value copy.
            call->children.push_back(
                pass_arg(get_operand(), param_t, *n.children[0]));
            return call;
        }
    }
    // One operand gate for builtin +, - and ~, after overloaded
    // operators have had their opportunity. IR references denote their
    // referents here; enum category still comes from semantic type data.
    auto arithmetic_operand = [&](IrNodePtr operand) -> IrNodePtr {
        if (!operand || !operand->type) return operand;
        TypePtr t = operand->type;
        if (t->kind == TypeKind::Reference) t = t->pointee;
        if (!t) return operand;
        auto fits = [&](TypePtr type) {
            if (!type) return false;
            if (type->kind == TypeKind::Reference) type = type->pointee;
            if (!type || type->member_of) return false;
            return type->kind == TypeKind::Int || type->kind == TypeKind::Bool
                || (type->kind == TypeKind::Float && n.punct_id != PunctuatorId::Tilde)
                || (type->kind == TypeKind::Pointer && n.punct_id == PunctuatorId::Plus);
        };
        bool conversion_unknown = false;
        AstScalarCat converted_category;
        if (t->kind == TypeKind::Struct && t->class_def) {
            operand = class_operand_for_builtin(std::move(operand), *n.children[0], n, fits,
                                                converted_category, conversion_unknown);
            if (operand && operand->kind == IrKind::Placeholder) return operand;
            t = operand ? operand->type : nullptr;
            if (t && t->kind == TypeKind::Reference) t = t->pointee;
        }
        if (!operand || !t) return operand;
        AstScalarCat category = converted_category.kind != AstScalarCat::Unknown
            ? converted_category : ast_operand_scalar_category(*n.children[0], *operand);
        // Deduced aliases and reference-returning calls may carry the enum
        // identity only in the inferred AST type, never in its integer IR carrier.
        if (category.kind == AstScalarCat::Unknown) {
            NodePtr type = infer_type(*n.children[0], st_, current_scope_, &reg_);
            if (type) category = ast_type_scalar_category(type.get(), t);
        }
        const bool invalid = !fits(t)
            || category.kind == AstScalarCat::NullPtr
            || (category.kind == AstScalarCat::Enum && category.scoped);
        if (invalid) {
            const std::string reason = "invalid operand to built-in unary '"
                + std::string(punct_spelling(n.punct_id)) + "'";
            if (!conversion_unknown) report_lowering_error(diag_loc(n), reason);
            return placeholder(n, reason);
        }
        return operand;
    };
    // Unary `+` ([expr.unary.op]/7). It is the IDENTITY on an
    // arithmetic / unscoped-enum / pointer operand: the result is the
    // operand's VALUE after the lvalue-to-rvalue conversion and the
    // integer promotions. There is no IR operator to emit, so none is
    // added — the promoted operand IS the expression.
    //
    // Reached only after the class-operator path above declined, so a
    // user-defined unary `operator+` still wins. A class-typed operand
    // with no such operator is ill-formed C++; it keeps falling through
    // to the Placeholder below rather than silently answering "itself".
    //
    // Missing entirely before #817: every `+x` — including the one the
    // empty `__VA_OPT__` branch leaves behind in
    // `return COUNT() + 0 + 7;` — lowered to a Placeholder and the
    // interpreter refused the program.
    if (n.kind == NodeKind::UnaryOp && n.punct_id == PunctuatorId::Plus) {
        IrNodePtr operand = arithmetic_operand(to_rvalue(get_operand()));
        if (operand && operand->kind == IrKind::Placeholder) return operand;
        // #2234 — the operand's VALUE ([expr.type]/1, [conv.lval]): a
        // reference-typed operand (`+r` over `unsigned char& r`, a call
        // returning `T&`, `static_cast<T&&>(x)`) is read down to its
        // scalar referent by the one reader the scalar casts use, so
        // the promotion below sees `unsigned char`, not a Reference,
        // and `sizeof(+r)` is `sizeof(int)`.
        operand = read_scalar_referent(std::move(operand), n);
        if (operand && operand->type
            && operand->type->kind != TypeKind::Struct) {
            // [conv.prom]: `+e` is the PROMOTED operand — `+c` on a
            // `char` is an `int`, `+b` of an `unsigned : 3` bit-field an
            // `int`, `+a` of an `enum { a = 1 }` an `int` (its range,
            // #2314) — by the ONE rule (arith_conv.h). Floats, pointers
            // and an already-promoted integer keep their own type.
            const TypePtr promoted = promoted_int_type(
                module_->types, module_->target.info, operand->type);
            if (promoted != operand->type) {
                auto cv = make_node(IrKind::Convert, n);
                cv->type = promoted;
                cv->children.push_back(std::move(operand));
                return cv;
            }
            return operand;
        }
        // No type to reason about (or a class operand with no
        // `operator+`): drop the lowered operand and fall through to
        // the Placeholder rather than guessing.
    }
    UnOp op;
    if (!map_un_op(n.punct_id, n.kind == NodeKind::PostfixUnaryOp, op)) {
        return placeholder(n, "unary-op operator not yet lowered");
    }
    auto out = make_node(IrKind::UnaryOp, n);
    out->un_op = op;
    const bool needs_lvalue = (op == UnOp::PreInc || op == UnOp::PreDec
                                || op == UnOp::PostInc || op == UnOp::PostDec
                                || op == UnOp::AddrOf);
    IrNodePtr operand = get_operand();
    if (needs_lvalue && op != UnOp::AddrOf)
        check_constexpr_mutation(operand.get(), n);
    // `&"abc"`: a string literal is an lvalue of type `const char[4]` ([lex.string]/10), not
    // the pointer that its lowered form is elsewhere (#2517).
    if (op == UnOp::AddrOf && operand && operand->kind == IrKind::StringConst) {
        const Node* written = n.children[0].get();
        while (written && written->kind == NodeKind::ParenExpr && written->children.size() == 1)
            written = written->children[0].get();
        const TypePtr array = written && written->kind == NodeKind::StringLit
            ? string_literal_array_type(operand.get()) : nullptr;
        if (array) operand->type = array;
    }
    // #2764 — `*x` with `operator int*()`, `++x` with `operator int&()`.
    if (op != UnOp::AddrOf && (needs_lvalue || op == UnOp::Deref) && operand && operand->type) {
        const TypePtr t = operand->type->kind == TypeKind::Reference ? operand->type->pointee : operand->type;
        if (t && t->kind == TypeKind::Struct && t->class_def && class_operands_convert_for_builtin(n)) {
            AstScalarCat category;
            bool unknown = false;
            operand = class_operand_for_builtin(std::move(operand), *n.children[0], n, [&](TypePtr to) {
                return to && !to->member_of && (to->kind == TypeKind::Pointer
                    || (needs_lvalue && (to->kind == TypeKind::Int || to->kind == TypeKind::Float)));
            }, category, unknown, needs_lvalue);
            if (operand && operand->kind == IrKind::Placeholder) return operand;
        }
        if (operand && diagnose_class_operand(n, operand->type))
            return placeholder(n, "class operand with no viable operator");
    }
    // The address of an overloaded name is selected where it is converted.
    if (op == UnOp::AddrOf && operand && operand->kind == IrKind::Placeholder
        && operand->overload_set != 0) return operand;
    // `&f` where `f` is a free function: lower_name_ref already
    // emitted a FuncAddr (function-to-pointer decay). The
    // FuncAddr IS the pointer — no real address-of needed.
    if (op == UnOp::AddrOf && operand && operand->kind == IrKind::FuncAddr) {
        // [expr.unary.op]/3 — `&C::f` for a non-static member function
        // `f` is a POINTER TO MEMBER of the class that declares `f` (the
        // class its `this` parameter names), a type of its own whose size
        // is the ABI's (#2291) — not the decayed function pointer the
        // FuncAddr carries. The carrier stays the executor's.
        const Node* opnd = n.children[0].get();
        while (opnd && opnd->kind == NodeKind::ParenExpr
               && opnd->children.size() == 1)
            opnd = opnd->children[0].get();
        const Function* fn = operand->callee;
        TypePtr ft = operand->type && operand->type->kind == TypeKind::Pointer
                             && !operand->type->member_of
                         ? operand->type->pointee : nullptr;
        if (opnd && opnd->kind == NodeKind::QualifiedName && fn
            && fn->owning_class && !fn->is_static && ft
            && ft->kind == TypeKind::Function && !ft->param_types.empty()
            && ft->param_types[0] && ft->param_types[0]->kind == TypeKind::Pointer
            && ft->param_types[0]->pointee
            && ft->param_types[0]->pointee->kind == TypeKind::Struct
            && ft->param_types[0]->pointee->class_def) {
            operand->type = module_->types.member_function_pointer_to(
                ft, ft->param_types[0]->pointee->class_def);
        }
        return operand;
    }
    if (op == UnOp::AddrOf && operand && operand->type
        && operand->type->kind == TypeKind::Function) {
        TypePtr function = operand->type;
        operand = to_rvalue(std::move(operand));
        operand->type = module_->types.pointer_to(function);
        return operand;
    }
    // #2220: a function reference's slot stores the function pointer value
    // through the usual reference binding. Its address is that function,
    // not the address of the slot used to carry the binding.
    if (op == UnOp::AddrOf && operand && operand->type
        && operand->type->kind == TypeKind::Reference
        && operand->type->pointee
        && operand->type->pointee->kind == TypeKind::Function) {
        TypePtr function = operand->type->pointee;
        operand = to_rvalue(std::move(operand));
        operand->type = module_->types.pointer_to(function);
        return operand;
    }
    // `&` applied to a Reference-typed value: a reference value
    // already carries a pointer to its referent (bind_ref's
    // AddrOf shape with `type == Reference`). The address-of
    // operator's semantics are "take address of the referent",
    // which is exactly what the reference value holds — no
    // double-AddrOf needed. Without this, `&static_cast<T&>(x)`
    // would produce `& & x` (double indirection). CB-72 —
    // `__builtin_addressof(static_cast<T&>(u))`.
    if (op == UnOp::AddrOf && operand && operand->type
        && operand->type->kind == TypeKind::Reference
        && operand->type->pointee) {
        // Re-type the inner AddrOf from Reference(T) to
        // Pointer(T) so consumers (Assign / FieldAccess) read
        // the right type slot.
        //
        // #2510 — and drop the cast's `int_value = 1` marker: the node
        // is now the `&` expression, a pointer PRVALUE, no longer the
        // reference cast it was built for. Kept, the binary operators'
        // `peel_cast_addrof` took `&static_cast<D&>(r) == &d` for the
        // cast itself and peeled the address-of away, comparing the
        // VALUE of `r` — the B2 subobject's address read before the
        // explicit derived <-> base pass could convert it to `D*`
        // ([expr.static.cast]/2: the result is the enclosing `D`).
        if (operand->kind == IrKind::UnaryOp
            && operand->un_op == UnOp::AddrOf) {
            operand->type = module_->types.pointer_to(
                operand->type->pointee);
            operand->int_value = 0;
            return operand;
        }
    }
    if (!needs_lvalue) operand = to_rvalue(std::move(operand));
    if (op == UnOp::Deref) operand = pointer_operand_value(std::move(operand));   // #1895
    // `!q` where `q` is a class with `operator bool() const`: the
    // outer `contextual_to_bool` in `lower_if` runs on the whole
    // `!q` expression (already Bool-typed) and so never reaches the
    // class-typed operand. Wrap the operand here so the conversion
    // operator actually dispatches. CB-113.
    if (op == UnOp::LogicalNot && operand) {
        // #2159 — the one contextual conversion ([expr.unary.op]/9),
        // so `!s` with `operator long()` runs it too.
        operand = contextual_convert(std::move(operand),
                                     BuiltinOperand::Bool, "operand of `!`",
                                     *n.children[0]);
    }
    if (op == UnOp::Neg || op == UnOp::BitNot) {
        operand = arithmetic_operand(std::move(operand));
        if (operand && operand->kind == IrKind::Placeholder) return operand;
        // #2234 — as for unary `+` above: the result is a PRVALUE of the
        // promoted referent type, read through a bound address (an
        // xvalue `static_cast<unsigned&&>(u)`) where the operand
        // carries one.
        operand = read_scalar_referent(std::move(operand), n);
    }
    // [expr.unary.op]/8, /10: the operand of unary `-` / `~` undergoes
    // integral promotion and the result has the PROMOTED type — `-c`
    // of a `char`, `~e` of an `enum : unsigned char` enumerator, `-b`
    // of a `bool` are `int` (sizeof 4, no 8-bit wrap). The operand kept
    // its own narrow type here, so `sizeof(-c)` read 1 (n1).
    //
    // #2103 — the operand's type as an EXPRESSION ([expr.type]/1): a
    // reference-returning call or a named reference is `T`, not `T&`.
    // Read raw, `-c` over a `char&` missed the promotion and every
    // PRVALUE result below was typed as the reference — `v[0]++` over
    // `int*& operator[]` yielded an `int*&`-typed old value, which the
    // variable it initialised then dereferenced as an object address.
    // The pre-increment / pre-decrement result is the operand lvalue
    // itself, so it keeps the operand's type unchanged.
    TypePtr operand_t = operand ? operand->type : nullptr;
    if (operand_t && operand_t->kind == TypeKind::Reference
        && operand_t->pointee)
        operand_t = operand_t->pointee;
    // A function designator has no object storage to dereference. Its
    // carrier is the function pointer itself (also used by FuncAddr).
    if (op == UnOp::Deref && operand_t
        && operand_t->kind == TypeKind::Pointer && operand_t->pointee
        && operand_t->pointee->kind == TypeKind::Function) {
        operand = to_rvalue(std::move(operand));
        operand->type = operand_t->pointee;
        return operand;
    }
    // #3131 — `**fp`, `***fp`: the operand is already a function
    // designator (the arm above, or a function name), which converts to
    // its pointer ([conv.func]) and dereferences back to the same
    // function ([expr.unary.op]/1). Its carrier IS that pointer value,
    // so another `*` changes nothing; a generic Deref read through the
    // function's address as if it were an object.
    if (op == UnOp::Deref && operand_t
        && operand_t->kind == TypeKind::Function) {
        operand = to_rvalue(std::move(operand));
        operand->type = operand_t;
        return operand;
    }
    if ((op == UnOp::Neg || op == UnOp::BitNot) && operand_t
        && promoted_int_type(module_->types, module_->target.info, operand_t)
               != operand_t) {
        auto cv = make_node(IrKind::Convert, n);
        cv->type = promoted_int_type(module_->types, module_->target.info,
                                     operand_t);
        cv->children.push_back(std::move(operand));
        operand = std::move(cv);
        operand_t = operand->type;
    }
    if (operand) {
        // AddrOf: result is `pointer-to-operand`. Deref: result
        // is the pointee. Inc/dec keep the operand's type
        // (a pointer stays a pointer; an int stays an int).
        // #1140 — `*` takes a POINTER: the lvalue-to-rvalue peel
        // first, the pointer deref second (require_typed.h). Null
        // when the operand is not a pointer after that peel.
        const TypePtr deref_ty = (op == UnOp::Deref)
            ? deref_result_type(operand->type) : nullptr;
        if (op == UnOp::AddrOf && operand->type) {
            // #2395 — [expr.unary.op]/3 over [expr.type]/1: the operand
            // of `&` is an lvalue of type `T` even when it is spelled
            // through a reference (`&v[i]` over `T& operator[]`, `&f()`,
            // `&r` for a named `T& r`), so the result is a `T*` — never a
            // pointer to a reference. Typed `Pointer(Reference T)`, the
            // operand missed every conversion to a class parameter (a
            // `std::variant` converting ctor at `payload = &f[i]`) and
            // reached it as a raw pointer.
            out->type = module_->types.pointer_to(operand_t);
        } else if (deref_ty) {
            out->type = deref_ty;
        } else if (op == UnOp::LogicalNot) {
            // #2509 — [expr.unary.op]/9: the operand is contextually
            // converted to `bool` and the result is a `bool` prvalue,
            // whatever the operand was (an `int`, a pointer, an array,
            // an enumerator, a class through its conversion function).
            // Typed as the operand, `sizeof(!i)` read 4 and `-!p` was
            // "an invalid operand to built-in unary '-'".
            out->type = module_->types.bool_t();
        } else if (op == UnOp::Neg || op == UnOp::BitNot
                   || op == UnOp::PostInc || op == UnOp::PostDec) {
            out->type = operand_t;          // a prvalue (#2103)
        } else {
            out->type = operand->type;
        }
    }
    out->children.push_back(std::move(operand));
    return out;
}

// Of the fields `name` that the layout of `cls` has, `hits`, only those of the class whose member a
// lookup in `cls` finds. A lookup that finds one, unambiguously ([class.member.lookup]/3), names one
// member by construction; a using-declaration re-registers its target in the class. A pin, `want`,
// that reached a base member some other way is not trusted to pick among the subobjects: in a body
// instantiated for the wrong owner it names one of two equally-found members (#2127's `_deeper`
// shape must stay loud).
void Lowerer::keep_member_of_lookup(Class* cls, std::string_view name, const Declaration* want,
                                    std::vector<std::vector<std::size_t>>& hits,
                                    const std::vector<Class*>& hit_classes) {
    const Scope* const scope = hits.size() > 1 && cls->ast_back ? st_.scope_for(cls->ast_back) : nullptr;
    if (!scope) return;
    // The denoted set, as semantic lookup reads it: a using entry in the raw bucket may still be the
    // primary's declaration. This also serves explicit object access, which has no pin.
    std::vector<Declaration*> found;
    bool ambiguous = false;
    class_own_member_set(scope, name, found);
    // `struct H : G {}` with the using-declaration in `G`: `G` is where the lookup stops.
    // A pinned name is an unqualified one: the dependent bases of `cls` are not examined ([temp.dep]/3).
    if (found.empty() && scope->owning_decl)
        collect_class_base_members(scope->owning_decl, name, found, ambiguous, nullptr, false, want ? &st_ : nullptr);
    if (ambiguous || found.size() != 1 || (want && want != found.front())) return;
    const Scope* const holder = found.front()->owning_scope;
    if (!holder || holder == scope || !holder->owning_decl) return;
    std::vector<std::vector<std::size_t>> kept;
    for (std::size_t h = 0; h < hits.size(); ++h)
        if (hit_classes[h] && hit_classes[h]->ast_back == holder->owning_decl->ast_node) kept.push_back(hits[h]);
    if (!kept.empty()) hits = std::move(kept);
}

// Looks up a field in `cls`'s flattened list.
//
// The flat field list has one entry per physical subobject's
// field, so:
//   - A derived class that *shadows* a base field has two indices
//     for the same name — one in a base subobject (origin != cls),
//     one in cls itself. Own wins; bases shadowed.
//   - A diamond non-virtual inheritance gives two indices for the
//     same inherited name, both with origin == the shared
//     ancestor. Two physical subobjects → access ambiguous.
//   - Linear inheritance has exactly one slot per inherited name.
//
// Strategy: if `cls` itself declares the name, take it. Otherwise
// count inherited slots with that name; >1 → ambiguous.
// Path through nested base subobjects to reach a named field.
// The first index keys into `cls->fields` (the complete layout —
// vbase slots + non-virtual base slots + own fields). Subsequent
// indices key into the base/vbase slot's own nv_fields layout
// (subobj mode — vbases of the recursive class are skipped, so
// diamonds resolve to the single most-derived vbase copy).
//
// [class.member.lookup]/6 on the layout (H6): a hit inside a VIRTUAL
// base subobject V (complete mode keeps every vbase at the top level,
// so that is a hit whose first slot is a vbase slot) is DOMINATED by a
// hit in a class that has V as a virtual base — `D : L, R` over `L :
// virtual V { int x; }`, `R : virtual V`, `V { int x; }` names L::x
// (#1790). And when name lookup already pinned the member (`want`, a
// using-declaration's target among them — `using B1::x;` over `B1, B2`
// both declaring `x`, #1849), only the subobjects of the class that
// declares it are the member's: the walk here is by NAME and would
// otherwise also find the hidden twin. Two hits left are two
// subobjects of one member ([expr.ref]): ambiguous, as before.
bool Lowerer::find_field(Class* cls, std::string_view name,
                std::vector<std::size_t>& out_path,
                bool& out_ambiguous, const Declaration* want) {
    out_ambiguous = false;
    out_path.clear();
    std::vector<std::vector<std::size_t>> hits;
    std::vector<Class*> hit_classes;
    find_field_collect(cls, name, /*mode=*/Mode::Complete, {}, hits,
                       &hit_classes);
    if (hits.empty()) return false;
    if (hits.size() > 1 && hit_classes.size() == hits.size()) {
        auto anchor_of = [&](std::size_t h) -> Class* {
            if (hits[h].empty() || !is_vbase_slot(cls, hits[h][0])) {
                return nullptr;
            }
            return cls->field_origin[hits[h][0]];
        };
        std::vector<bool> drop(hits.size(), false);
        for (std::size_t h = 0; h < hits.size(); ++h) {
            Class* v = anchor_of(h);
            if (!v) continue;
            for (std::size_t g = 0; g < hits.size(); ++g) {
                if (g == h || !hit_classes[g] || anchor_of(g) == v) continue;
                const auto& vs = hit_classes[g]->virtual_subobjects;
                if (std::find(vs.begin(), vs.end(), v) != vs.end()) {
                    drop[h] = true;
                    break;
                }
            }
        }
        std::vector<std::vector<std::size_t>> kept;
        std::vector<Class*> kept_classes;
        for (std::size_t h = 0; h < hits.size(); ++h) {
            if (drop[h]) continue;
            kept.push_back(std::move(hits[h]));
            kept_classes.push_back(hit_classes[h]);
        }
        hits = std::move(kept);
        keep_member_of_lookup(cls, name, want, hits, kept_classes);
    }
    if (hits.size() > 1) { out_ambiguous = true; return false; }
    out_path = std::move(hits.front());
    return true;
}

// Compute the path from `start` to its `target` base subobject
// (direct, transitive, or virtual). Returns false if `target`
// isn't reachable; sets `ambig` if multiple distinct paths reach
// it (legal-but-rejected per C++ ambiguity rules). `start == target`
// yields an empty path.
bool Lowerer::path_to_subobject(Class* start, Class* target,
                       std::vector<std::size_t>& out_path,
                       bool& ambig) {
    ambig = false;
    out_path.clear();
    if (!start || !target) return false;
    if (start == target) return true;
    std::vector<std::vector<std::size_t>> hits;
    path_to_subobject_collect(start, target, Mode::Complete, {}, hits);
    if (hits.empty()) return false;
    if (hits.size() > 1) { ambig = true; return false; }
    out_path = std::move(hits.front());
    return true;
}

void Lowerer::path_to_subobject_collect(Class* cls, Class* target, Lowerer::Mode mode,
                               std::vector<std::size_t> path_so_far,
                               std::vector<std::vector<std::size_t>>& hits) {
    if (!cls) return;
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (cls->field_origin[i] == cls) continue;
        if (mode == Mode::Subobj && is_vbase_slot(cls, i)) continue;
        Class* sub = cls->field_origin[i];
        auto p = path_so_far;
        p.push_back(i);
        if (sub == target) {
            hits.push_back(std::move(p));
        } else {
            path_to_subobject_collect(sub, target, Mode::Subobj,
                                      std::move(p), hits);
        }
    }
}

void Lowerer::find_field_collect(Class* cls, std::string_view name,
                        Lowerer::Mode mode,
                        std::vector<std::size_t> path_so_far,
                        std::vector<std::vector<std::size_t>>& hits,
                        std::vector<Class*>* hit_classes) {
    if (!cls) return;
    // We always traverse `cls->fields` (complete layout) — that's
    // also the storage shape `default_subobject_value` builds, so
    // path indices stay valid whether the runtime Value is
    // freestanding or embedded as a subobject. Subobj mode just
    // skips vbase slots: the most-derived enclosing class owns
    // the canonical vbase copy, and recursing through duplicated
    // vbase slots inside a subobject would create spurious
    // ambiguity in diamond patterns.
    const std::size_t hits_at_entry = hits.size();
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (cls->field_origin[i] == cls
            && cls->fields[i].name == name) {
            auto p = path_so_far;
            p.push_back(i);
            hits.push_back(std::move(p));
            if (hit_classes) hit_classes->push_back(cls);
        }
    }
    if (hits.size() > hits_at_entry) return;
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (cls->field_origin[i] == cls) continue;     // own
        if (mode == Mode::Subobj
            && is_vbase_slot(cls, i)) continue;
        Class* sub = nullptr;
        if (cls->fields[i].type
            && cls->fields[i].type->kind == TypeKind::Struct) {
            sub = cls->fields[i].type->class_def;
        }
        if (!sub) continue;
        auto p = path_so_far;
        p.push_back(i);
        find_field_collect(sub, name, Mode::Subobj, std::move(p), hits,
                           hit_classes);
    }
}

bool Lowerer::qualified_member_path(Class* recv_cls, const Node& qualifier,
                                    std::string_view name,
                                    std::vector<std::size_t>& out_path,
                                    bool& out_ambiguous,
                                    bool member_qualified) {
    out_ambiguous = false;
    out_path.clear();
    if (!recv_cls) return false;
    Class* qual_cls = member_qualified
        ? member_qualifier_class(recv_cls, qualifier)
        : class_for_qualifier(qualifier);
    if (!qual_cls) return false;
    std::vector<std::size_t> base_path;
    if (qual_cls != recv_cls
        && !path_to_subobject(recv_cls, qual_cls, base_path, out_ambiguous)) {
        return false;
    }
    // The two halves compose into one path because `path_to_subobject`
    // and `find_field_collect` index the same layout at each level.
    // `Subobj` mode for the second half skips the vbase slots
    // duplicated inside a nested subobject; when the qualifier names
    // the receiver's own class there is no descent yet, so the
    // complete layout still applies.
    std::vector<std::vector<std::size_t>> hits;
    std::vector<Class*> hit_classes;
    find_field_collect(qual_cls, name,
                       base_path.empty() ? Mode::Complete : Mode::Subobj,
                       base_path, hits, &hit_classes);
    if (hits.empty()) return false;
    keep_member_of_lookup(qual_cls, name, nullptr, hits, hit_classes);
    if (hits.size() > 1) { out_ambiguous = true; return false; }
    out_path = std::move(hits.front());
    return true;
}

bool Lowerer::is_vbase_slot(Class* cls, std::size_t slot_idx) {
    if (!cls || slot_idx >= cls->field_origin.size()) return false;
    Class* origin = cls->field_origin[slot_idx];
    if (!origin || origin == cls) return false;
    for (Class* v : cls->virtual_subobjects) {
        if (v == origin) return true;
    }
    return false;
}

// Does the source-level type carried by `decl_ast` (a ParamDecl /
// VarDecl / FieldDecl) start with a top-level `const`? Peels one
// ReferenceType layer because `const T&` stores const on the
// pointee, but the receiver bound through such a reference is
// const-qualified for overload-resolution purposes.
// #1239 review (REJECT r1 / r2) — a REFERENCE or POINTER data member does
// not become a const receiver inside a const member function: `this` is
// `const T*`, so the MEMBER is const, but a reference is still a reference
// to a non-const referent and a const pointer (`Mid* const`) still points
// at a non-const pointee ([dcl.ref], [dcl.ptr]); only an OBJECT (or array)
// member is itself const there. Decided on the member's LOWERED IR type,
// which is alias-free by construction — the r1 gate read the SYNTACTIC
// declared type and let `using BR = Box&; BR r;` through (r2 REJECT); a
// substituted template parameter (`T r`, `T = Box&`) and cv wrappers
// (`Box* const p`) fall out the same way.
bool Lowerer::member_decl_is_ref_or_pointer(const Declaration& d) {
    if (!d.ast_node || d.ast_node->children.empty() || !d.ast_node->children[0]) {
        return false;
    }
    TypePtr t = lower_type(*d.ast_node->children[0]);
    return t && (t->kind == TypeKind::Reference || t->kind == TypeKind::Pointer);
}

bool Lowerer::is_const_type(const Node* t) {
    return value_category::is_const_qualified_type(t, [this](const Node& tid) -> NodePtr {
        return try_reduce_alias_template_id(tid, st_);
    });
}

bool Lowerer::decl_ast_type_is_const(const Node& decl_ast) {
    if (decl_ast.children.empty() || !decl_ast.children[0]) return false;
    const Node* ty = decl_ast.children[0].get();
    if (ty->kind == NodeKind::ReferenceType
        || ty->kind == NodeKind::ArrayType) {
        // `const T& r` / `const T a[N]` — the const sits on the
        // element type, and an element of an array of const objects
        // is itself const, so peel one level and read it there.
        if (ty->children.empty() || !ty->children[0]) return false;
        ty = ty->children[0].get();
    }
    // #2534 — the const may sit behind a pinned type alias (`using CS =
    // const S; CS s;`, `typedef const S CS;`) or under another cv
    // (`volatile const S`): the one cv predicate walks both. Read
    // syntactically, `CS s` was a NON-const object and a non-const
    // conversion function / member overload ran on a const one.
    return is_const_type(ty);
}

// #2586 — a variable DECLARED with a `decltype` type (`decltype(c) y`,
// `decltype((cs))& r`): the syntactic `decl_ast_type_is_const` cannot see
// the const the operand's type carries, so `decltype(cs) y; y.f()` (cs a
// `const S`) picked the non-const half of an `f() / f() const` pair. Ask
// the one decltype answerer (`infer_decltype_type`) in the declaration's
// own scope — the operand's names are looked up there — and read the
// const through one reference layer, as `decl_ast_type_is_const` does.
bool Lowerer::decltype_declared_type_is_const(const Declaration& d) {
    if (d.kind != DeclKind::Variable || !d.ast_node
        || (d.ast_node->kind != NodeKind::VarDecl
            && d.ast_node->kind != NodeKind::ParamDecl)
        || d.ast_node->children.empty() || !d.ast_node->children[0]) {
        return false;
    }
    return decltype_is_const(*d.ast_node->children[0], d.owning_scope ? d.owning_scope : current_scope_);
}

bool Lowerer::decltype_is_const(const Node& type, const Scope* scope) {
    const Node* ty = &type;
    if (ty->kind == NodeKind::ReferenceType && !ty->children.empty()
        && ty->children[0]) {
        ty = ty->children[0].get();
    }
    if (ty->kind != NodeKind::DecltypeExpr) return false;
    NodePtr denoted = infer_decltype_type(*ty, st_, scope, &reg_);
    if (!denoted) return false;
    const Node* t = denoted.get();
    if (t->kind == NodeKind::ReferenceType && !t->children.empty()
        && t->children[0]) {
        t = t->children[0].get();
    }
    return value_category::is_const_qualified_type(t);
}

// #1887 / #1542 — the DECLARED type node of an expression that names an
// entity: a variable (NameRef), a data member (the member NameRef of a
// MemberAccess) or a call (its callee's declared return type). Null
// when the expression names nothing with a declared type in the AST.
static const Node* declared_type_ast_of(const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return declared_type_ast_of(*e.children[0]);
    }
    const Declaration* d = nullptr;
    if (e.kind == NodeKind::NameRef) {
        d = e.resolved_decl;
    } else if (e.kind == NodeKind::MemberAccess && e.children.size() >= 2
               && e.children[1] && e.children[1]->kind == NodeKind::NameRef) {
        d = e.children[1]->resolved_decl;
    } else if (e.kind == NodeKind::CallExpr && !e.children.empty()
               && e.children[0]) {
        const Node& callee = *e.children[0];
        if (callee.kind == NodeKind::NameRef) {
            d = callee.resolved_decl;
        } else if (callee.kind == NodeKind::MemberAccess
                   && callee.children.size() >= 2 && callee.children[1]) {
            d = callee.children[1]->resolved_decl;
        }
    }
    if (!d || !d->ast_node || d->ast_node->children.empty()) return nullptr;
    return d->ast_node->children[0].get();
}

// #1887 — through a type alias spelled in the AST (`using P = const T*;`
// / `typedef T* P;`), to the aliased type node; any other node as is.
static const Node* peel_ast_type_alias(const Node* ty) {
    for (int hop = 0; ty && hop < 8; ++hop) {
        if (ty->kind != NodeKind::NameRef || !ty->resolved_decl
            || !ty->resolved_decl->ast_node) {
            return ty;
        }
        const Node& a = *ty->resolved_decl->ast_node;
        if (a.kind == NodeKind::UsingAliasDecl && a.children.size() >= 2) {
            ty = a.children[1].get();
        } else if (a.kind == NodeKind::TypedefDecl && !a.children.empty()) {
            ty = a.children[0].get();
        } else {
            return ty;
        }
    }
    return ty;
}

// A conditional lvalue with a bit-field among its operands has no address
// (`(c ? x.a : y.b) += 2`, #3208). `hold_selected_place`: an expression that
// evaluates it once and notes which operand it is and where that is, in
// variables declared in `decls`; `again` builds the selected place from them, as
// often as it is needed.
bool Lowerer::selects_bit_field(const IrNode& lv, bool selected) {
    if (lv.kind == IrKind::ExprBlock)
        return !lv.children.empty() && lv.children.back() && selects_bit_field(*lv.children.back(), selected);
    if (lv.kind != IrKind::Ternary || lv.children.size() != 3) return selected && designates_bit_field(lv);
    return (lv.children[1] && selects_bit_field(*lv.children[1], true))
           || (lv.children[2] && selects_bit_field(*lv.children[2], true));
}

IrNodePtr Lowerer::hold_selected_place(IrNodePtr lv, IrNode& decls, std::function<IrNodePtr()>& again,
                                       const Node& src) {
    const TypePtr yes = module_->types.bool_t();
    const auto note = [&](TypePtr t, IrNodePtr value) {   // `v = value`, and `v` for its reader
        Variable* v = mint_temp(t, src, SlotPolicy::ConsumerOwns,
                                TempSpec{"__ca_", /*numbered=*/true, /*is_temp=*/false});
        auto vd = make_node(IrKind::VarDecl, src);
        vd->var_ref = v;
        decls.children.push_back(std::move(vd));
        auto to = make_node(IrKind::VarRef, src);
        to->var_ref = v;
        to->type = t;
        auto set = make_node(IrKind::Assign, src);
        set->type = t;
        set->children.push_back(std::move(to));
        set->children.push_back(std::move(value));
        return std::pair<Variable*, IrNodePtr>(v, std::move(set));
    };
    const auto then_bool = [&](IrNodePtr first, bool value) {   // `(first, value)`
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(first));
        auto last = make_node(IrKind::BoolConst, src);
        last->bool_value = value;
        last->type = yes;
        auto both = make_node(IrKind::ExprBlock, src);
        both->type = yes;
        both->children.push_back(std::move(stmt));
        both->children.push_back(std::move(last));
        return both;
    };
    // A place that is no selection: its object, or that of the bit-field.
    const auto leaf = [&](IrNodePtr place, std::function<IrNodePtr()>& read) -> IrNodePtr {
        const bool bits = place->kind == IrKind::FieldAccess && designates_bit_field(*place);
        IrNodePtr object = bits ? std::move(place->children[0]) : std::move(place);
        TypePtr t = object->type;
        if (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
        auto addr = make_node(IrKind::UnaryOp, src);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(t);
        addr->children.push_back(std::move(object));
        const TypePtr pt = addr->type;
        auto [at, set] = note(pt, std::move(addr));
        Class* cls = bits ? place->class_ref : nullptr;
        const TypePtr ft = bits ? place->type : nullptr;
        const std::uint32_t index = bits ? static_cast<std::uint32_t>(place->field_index) : 0;
        read = [this, at = at, pt, t, cls, ft, index, &src]() -> IrNodePtr {
            auto p = make_node(IrKind::VarRef, src);
            p->var_ref = at;
            p->type = pt;
            auto d = make_node(IrKind::UnaryOp, src);
            d->un_op = UnOp::Deref;
            d->type = t;
            d->children.push_back(std::move(p));
            if (!cls) return d;
            auto fa = make_node(IrKind::FieldAccess, src);
            fa->class_ref = cls;
            fa->field_index = index;
            fa->type = ft;
            fa->children.push_back(std::move(d));
            return fa;
        };
        return std::move(set);
    };
    std::function<IrNodePtr(IrNodePtr, std::function<IrNodePtr()>&)> hold;
    hold = [&](IrNodePtr e, std::function<IrNodePtr()>& read) -> IrNodePtr {
        if (e->kind == IrKind::ExprBlock && !e->children.empty() && e->children.back()) {   // `(f(), lv)`
            e->children.back() = hold(std::move(e->children.back()), read);
            e->type = e->children.back()->type;
            return e;
        }
        if (e->kind != IrKind::Ternary || e->children.size() != 3) return leaf(std::move(e), read);
        const TypePtr t = e->type;
        std::function<IrNodePtr()> first, second;
        const auto arm = [&](std::size_t at, std::function<IrNodePtr()>& place) {
            IrNodePtr& a = e->children[at];
            if (a && a->kind != IrKind::Throw) a = then_bool(hold(std::move(a), place), at == 1);
        };
        arm(1, first);
        arm(2, second);
        e->type = yes;
        auto [which, set] = note(yes, std::move(e));
        if (!first || !second) {   // (`c ? x.a : throw 1`)
            read = first ? std::move(first) : std::move(second);
            return std::move(set);
        }
        read = [this, which = which, yes, t, first = std::move(first), second = std::move(second),
                &src]() -> IrNodePtr {
            auto w = make_node(IrKind::VarRef, src);
            w->var_ref = which;
            w->type = yes;
            auto sel = make_node(IrKind::Ternary, src);
            sel->type = t;
            sel->children.push_back(to_rvalue(std::move(w)));
            sel->children.push_back(first());
            sel->children.push_back(second());
            return sel;
        };
        return std::move(set);
    };
    return hold(std::move(lv), again);
}

// #2201: giving a constexpr scalar its required object storage must not
// make that object writable. Keep the diagnostic in the usual deferred
// funnel so an unused template member body is not instantiated by this check.
void Lowerer::check_constexpr_mutation(const IrNode* target, const Node& src) {
    if (!target) return;
    if (const Node* name = const_builtin_mutation_target(src, st_, current_scope_, true)) {
        report_lowering_error(diag_loc(*name), "cannot modify "
            + const_mutation_subject(*name));
        return;
    }
    // `get() = 1` with `const int& get();`.
    if ((target->kind == IrKind::Call || target->kind == IrKind::VirtualCall) && target->callee && target->type
        && target->type->kind == TypeKind::Reference && target->callee->ast_back
        && returns_const_builtin_lvalue(*target->callee->ast_back, st_)) {
        report_lowering_error(diag_loc(src), "cannot modify a const lvalue returned by '"
            + std::string(target->callee->name) + "'");
        return;
    }
    if (target->kind == IrKind::GlobalRef && target->global_ref
        && target->global_ref->is_constexpr && target->type) {
        if (target->type->kind == TypeKind::Reference) {
            const Node* decl = target->global_ref->ast_back;
            const Node* type = decl && !decl->children.empty()
                ? decl->children[0].get() : nullptr;
            if (!value_category::is_const_qualified_type(type)) return;
        }
        report_lowering_error(diag_loc(src), "cannot modify constexpr variable '"
            + std::string(target->global_ref->name) + "'");
    } else if (target->kind == IrKind::ExprBlock && !target->children.empty()) {
        check_constexpr_mutation(target->children.back().get(), src);
    } else if (target->kind == IrKind::Ternary && target->children.size() == 3) {
        check_constexpr_mutation(target->children[1].get(), src);
        check_constexpr_mutation(target->children[2].get(), src);
    }
}

// #1887 — `const U*` (at any top-level cv of the pointer itself, and
// through a reference to a pointer): the pointee cv of a pointer TYPE.
// Tri-state: 1 = const pointee, 0 = non-const pointee, -1 = not a
// pointer type.
static int pointer_type_pointee_const(const Node* ty) {
    ty = peel_ast_type_alias(ty);
    if (ty && ty->kind == NodeKind::ReferenceType && !ty->children.empty()) {
        ty = peel_ast_type_alias(ty->children[0].get());
    }
    if (ty && ty->kind == NodeKind::QualifiedType && !ty->children.empty()) {
        ty = peel_ast_type_alias(ty->children[0].get());
    }
    if (!ty || ty->kind != NodeKind::PointerType || ty->children.empty()
        || !ty->children[0]) {
        return -1;
    }
    // The pointee may be a name of `const U` (`using B = const A; B* p;`).
    return value_category::is_const_qualified_type(ty->children[0].get());
}

// #1887 — the lowered (cv-free) type of an AST expression that names a
// variable or a data member, or null. A local's slot type first (`const
// auto& x` has no class in its spelling), then the declared type.
TypePtr Lowerer::ast_named_expr_type(const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return ast_named_expr_type(*e.children[0]);
    }
    if (e.kind == NodeKind::NameRef && e.resolved_decl) {
        if (auto bf = bitfield_binding_map_.find(e.resolved_decl);
            bf != bitfield_binding_map_.end())
            return bf->second.type;
        auto it = var_map_.find(e.resolved_decl);
        if (it != var_map_.end() && it->second && it->second->type) {
            return it->second->type;
        }
    }
    if (e.kind == NodeKind::MemberAccess) {
        if (const Field* f = ast_member_field(e)) return f->type;
    }
    const Node* ty = declared_type_ast_of(e);
    return ty ? lower_type(*ty) : nullptr;
}

// #1887 — the collected Field a `x.m` / `p->m` names, when `m` is a
// DIRECT member of the base's class (a one-step layout path), or null.
const Field* Lowerer::ast_member_field(const Node& e) {
    if (e.kind != NodeKind::MemberAccess || e.children.size() < 2
        || !e.children[0] || !e.children[1]
        || e.children[1]->kind != NodeKind::NameRef) {
        return nullptr;
    }
    // `this->m` (r2): the class `this` points at is the current member
    // function's own — the same Field lookup as the unqualified `m`.
    Class* cls = nullptr;
    if (e.children[0]->kind == NodeKind::ThisExpr
        && e.children[0]->children.empty()) {   // (a lambda's `this` has its capture)
        if (e.punct_id == PunctuatorId::Arrow && current_fn_) {
            cls = current_fn_->owning_class;
        }
    } else {
        TypePtr t = ast_named_expr_type(*e.children[0]);
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (t && e.punct_id == PunctuatorId::Arrow) {
            t = t->kind == TypeKind::Pointer ? t->pointee : nullptr;
        }
        if (t && t->kind == TypeKind::Struct) cls = t->class_def;
    }
    if (!cls) return nullptr;
    std::vector<std::size_t> path;
    bool ambig = false;
    if (!find_field(cls, e.children[1]->text, path, ambig)
        || ambig || path.size() != 1
        || path[0] >= cls->fields.size()) {
        return nullptr;
    }
    return &cls->fields[path[0]];
}

// See lower_internal.h.
const Field* Lowerer::member_field_of_object(const Node& e) {
    if (e.kind != NodeKind::MemberAccess || e.children.size() < 2 || !e.children[0] || !e.children[1]
        || e.children[1]->kind != NodeKind::NameRef) return nullptr;
    const NodePtr inferred = infer_operand_type(*e.children[0], st_, current_scope_, &reg_);
    TypePtr t = inferred ? lower_type(*inferred) : nullptr;
    if (t && t->kind == TypeKind::Reference) t = t->pointee;
    if (t && e.punct_id == PunctuatorId::Arrow) t = t->kind == TypeKind::Pointer ? t->pointee : nullptr;
    Class* cls = t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
    std::vector<std::size_t> path;
    bool ambiguous = false;
    if (!cls || !find_field(cls, e.children[1]->text, path, ambiguous) || ambiguous) return nullptr;
    const Field* field = nullptr;
    for (const std::size_t slot : path) {
        if (!cls || slot >= cls->fields.size()) return nullptr;
        field = &cls->fields[slot];
        cls = field->type && field->type->kind == TypeKind::Struct ? field->type->class_def : nullptr;
    }
    return field;
}

// Pointee-const probe for an AST pointer expression: true only when
// the tri-state `ast_pointer_deref_const` below KNOWS the pointee is
// const (an UNKNOWN reads non-const here — callers that had a better
// reading for it call the tri-state form).
bool Lowerer::ast_pointer_deref_is_const(const Node& ptr_expr) {
    return ast_pointer_deref_const(ptr_expr) == 1;
}

// #1887 r2 — the pointee node of a pointer TYPE node (through an alias,
// one reference layer and the pointer's own cv), or null when `ty` is
// not a pointer type.
static const Node* pointer_type_pointee_node(const Node* ty) {
    ty = peel_ast_type_alias(ty);
    if (ty && ty->kind == NodeKind::ReferenceType && !ty->children.empty()) {
        ty = peel_ast_type_alias(ty->children[0].get());
    }
    if (ty && ty->kind == NodeKind::QualifiedType && !ty->children.empty()) {
        ty = peel_ast_type_alias(ty->children[0].get());
    }
    if (!ty || ty->kind != NodeKind::PointerType || ty->children.empty()) {
        return nullptr;
    }
    return ty->children[0].get();
}

// #1887 r2 — the AST type node of an expression, when the source spells
// it: a named entity (variable, data member, a call's declared return
// type), a cast's target type, `*p` (the pointee of p's type), `p[i]`
// (the element of a pointer / array, or the return type of the
// `operator[]` [over.match.oper] selects for the base's cv). Null =
// UNKNOWN; never a guess.
const Node* Lowerer::ast_expr_type_node(const Node& e) {
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return e.children.size() == 1 && e.children[0]
                ? ast_expr_type_node(*e.children[0]) : nullptr;
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
            return e.children.size() == 2 && e.children[0]
                ? e.children[0].get() : nullptr;
        case NodeKind::UnaryOp:
            if (e.punct_id != PunctuatorId::Star || e.children.size() != 1
                || !e.children[0]) {
                return nullptr;
            }
            return pointer_type_pointee_node(ast_expr_type_node(*e.children[0]));
        case NodeKind::SubscriptExpr: {
            if (e.children.size() < 2 || !e.children[0]) return nullptr;
            const Node& b = *e.children[0];
            const Node* bt = ast_expr_type_node(b);
            if (const Node* pe = pointer_type_pointee_node(bt)) return pe;
            const Node* at = peel_ast_type_alias(bt);
            if (at && at->kind == NodeKind::ReferenceType && !at->children.empty()) {
                at = peel_ast_type_alias(at->children[0].get());
            }
            if (at && at->kind == NodeKind::QualifiedType && !at->children.empty()) {
                at = peel_ast_type_alias(at->children[0].get());
            }
            if (at && at->kind == NodeKind::ArrayType && !at->children.empty()) {
                return at->children[0].get();
            }
            TypePtr t = ast_named_expr_type(b);
            if (t && t->kind == TypeKind::Reference) t = t->pointee;
            if (!t || t->kind != TypeKind::Struct || !t->class_def) return nullptr;
            bool ambig = false;
            Function* op = find_method(t->class_def, "operator[]", ambig,
                                       ast_receiver_is_const(b), 1);
            return op && !ambig ? op->ret_type_ast : nullptr;
        }
        default:
            break;
    }
    if (const Node* ty = declared_type_ast_of(e)) return ty;
    if (const Field* f = ast_member_field(e)) return f->type_ast;
    return nullptr;
}

// w21 r5 — the EnumDecl a type-name node names (the pin lower_type.cpp's
// CB-132 arm reads: the NameRef itself, or a QualifiedName's leaf).
static const Node* ast_enum_decl_of_type_name(const Node& t) {
    auto enum_of = [](const Node* n) -> const Node* {
        return n && n->resolved_decl && n->resolved_decl->ast_node
                && n->resolved_decl->ast_node->kind == NodeKind::EnumDecl
            ? n->resolved_decl->ast_node.get() : nullptr;
    };
    if (const Node* d = enum_of(&t)) return d;
    if (t.kind == NodeKind::QualifiedName && !t.children.empty()) {
        return enum_of(t.children.back().get());
    }
    return nullptr;
}

Lowerer::AstScalarCat Lowerer::enum_category(const Node* enum_decl) {
    Lowerer::AstScalarCat c;
    c.kind = Lowerer::AstScalarCat::Enum;
    c.enum_decl = enum_decl;
    c.scoped = enum_decl->keyword_id == KeywordId::Class;
    return c;
}

// The category of a TYPE: the spelled type node first (through aliases,
// a reference and top-level cv), the lowered kind only where the IR
// kind alone proves it. Unknown otherwise — never a guess.
Lowerer::AstScalarCat Lowerer::ast_type_scalar_category(const Node* ty,
                                                        TypePtr ir) {
    AstScalarCat c;
    if (ir && ir->kind == TypeKind::Reference) ir = ir->pointee;
    for (int hop = 0; ty && hop < 4; ++hop) {
        ty = peel_ast_type_alias(ty);
        if (ty && (ty->kind == NodeKind::ReferenceType
                   || ty->kind == NodeKind::QualifiedType)
            && !ty->children.empty()) {
            ty = ty->children[0].get();
            continue;
        }
        break;
    }
    if (ty) {
        if (const Node* ed = ast_enum_decl_of_type_name(*ty)) {
            return enum_category(ed);
        }
        if (ty->kind == NodeKind::BuiltinType && ir
            && (ir->kind == TypeKind::Int || ir->kind == TypeKind::Bool
                || ir->kind == TypeKind::Float)) {
            c.kind = AstScalarCat::Arith;
            return c;
        }
        if (ty->kind == NodeKind::PointerType) {
            c.kind = AstScalarCat::Pointer;
            return c;
        }
    }
    if (ir && (ir->kind == TypeKind::Bool || ir->kind == TypeKind::Float)) {
        c.kind = AstScalarCat::Arith;
    } else if (ir && ir->kind == TypeKind::Pointer) {
        c.kind = AstScalarCat::Pointer;
    }
    return c;
}

// The category of an OPERAND expression: a literal's own, an
// enumerator's enum, the type the source spells for it
// (`ast_expr_type_node`), and a BUILT-IN arithmetic operator's result —
// which is never an enum ([expr.arith.conv]: the operands are promoted).
Lowerer::AstScalarCat Lowerer::ast_operand_scalar_category(const Node& e0,
                                                           const IrNode& ir) {
    AstScalarCat c;
    const Node* e = &e0;
    while (e->kind == NodeKind::ParenExpr && e->children.size() == 1
           && e->children[0]) {
        e = e->children[0].get();
    }
    TypePtr it = ir.type;
    if (it && it->kind == TypeKind::Reference) it = it->pointee;
    switch (e->kind) {
        case NodeKind::IntegerLit: case NodeKind::FloatLit:
        case NodeKind::CharLit: case NodeKind::BoolLit:
            c.kind = AstScalarCat::Arith;
            return c;
        case NodeKind::NullPtrLit:
            c.kind = AstScalarCat::NullPtr;
            return c;
        default:
            break;
    }
    const Node* leaf = e;
    if (e->kind == NodeKind::QualifiedName && !e->children.empty()
        && e->children.back()) {
        leaf = e->children.back().get();
    }
    const Declaration* d = leaf->resolved_decl ? leaf->resolved_decl
                                               : e->resolved_decl;
    if ((e->kind == NodeKind::NameRef || e->kind == NodeKind::QualifiedName)
        && d && d->kind == DeclKind::Enumerator) {
        if (d->enum_decl_node) return enum_category(d->enum_decl_node);
        return c;
    }
    if (const Node* ty = ast_expr_type_node(*e)) {
        c = ast_type_scalar_category(ty, it);
        if (c.kind != AstScalarCat::Unknown) return c;
    }
    if ((ir.kind == IrKind::BinaryOp || ir.kind == IrKind::UnaryOp) && it
        && (it->kind == TypeKind::Int || it->kind == TypeKind::Bool
            || it->kind == TypeKind::Float)) {
        c.kind = AstScalarCat::Arith;
        return c;
    }
    return ast_type_scalar_category(nullptr, it);
}

// [conv] for a copy-initialisation `to t = from-expression;` between two
// scalar categories: [conv.prom] / [conv.integral] / [conv.double] /
// [conv.fpint] / [conv.bool] run arithmetic and UNSCOPED enum to
// arithmetic, never anything to an enum but the same enum, never a
// scoped enum anywhere else; a pointer converts to bool and to its own
// type (anything else — base, void*, qualification — is Unknown here);
// `nullptr_t` converts to a pointer (to bool only under direct-init).
Lowerer::StdConv Lowerer::standard_conversion_between(
        const AstScalarCat& from, TypePtr from_ir, const AstScalarCat& to,
        TypePtr to_ir) {
    using K = AstScalarCat;
    if (from.kind == K::Unknown || to.kind == K::Unknown) {
        return StdConv::Unknown;
    }
    if (to_ir && to_ir->kind == TypeKind::Reference) to_ir = to_ir->pointee;
    if (from_ir && from_ir->kind == TypeKind::Reference) {
        from_ir = from_ir->pointee;
    }
    switch (to.kind) {
        case K::Enum:
            return from.kind == K::Enum && from.enum_decl == to.enum_decl
                ? StdConv::Yes : StdConv::No;
        case K::Arith:
            if (from.kind == K::Arith) return StdConv::Yes;
            if (from.kind == K::Enum) {
                return from.scoped ? StdConv::No : StdConv::Yes;
            }
            if (from.kind == K::Pointer) {
                return to_ir && to_ir->kind == TypeKind::Bool
                    ? StdConv::Yes : StdConv::No;
            }
            return StdConv::No;  // nullptr_t -> bool: direct-init only
        case K::Pointer:
            if (from.kind == K::NullPtr) return StdConv::Yes;
            if (from.kind == K::Pointer) {
                return from_ir && to_ir && same_scalar_type(from_ir, to_ir)
                    ? StdConv::Yes : StdConv::Unknown;
            }
            return StdConv::No;
        case K::NullPtr:
            return from.kind == K::NullPtr ? StdConv::Yes : StdConv::No;
        case K::Unknown:
            break;
    }
    return StdConv::Unknown;
}

// #1887 — ONE rule, [expr.unary.op]/1 + [over.ref]: the object reached
// through a pointer has the POINTEE's cv, never the pointer's own (a
// `T* const` / a pointer member of a const object points at a non-const
// T), and through a class with `operator->` it is whatever that
// operator RETURNS (`const unique_ptr<T>&` → `T*`, a const
// `optional<T>` → `const T*`). TRI-STATE (r2): 1 const, 0 non-const,
// -1 UNKNOWN — the expression's type is not spelled anywhere the AST
// can see. An UNKNOWN never decides an overload pick: each caller keeps
// its own pre-existing reading for it.
int Lowerer::ast_pointer_deref_const(const Node& ptr_expr) {
    if (ptr_expr.kind == NodeKind::ParenExpr
        && ptr_expr.children.size() == 1
        && ptr_expr.children[0]) {
        return ast_pointer_deref_const(*ptr_expr.children[0]);
    }
    if (ptr_expr.kind == NodeKind::ThisExpr) {
        // A lambda's `this` (bind_capture_types): the captured pointer's
        // pointee — or the captured copy (`[*this]`), whose cv is the
        // member access `this->__this`'s: const in a non-mutable lambda,
        // and in any lambda when the copy was taken in a const member
        // function (the field is `const T`, star_this_capture_type).
        if (!ptr_expr.children.empty() && ptr_expr.children[0]) {
            if (ptr_expr.int_value == 1)
                return ast_receiver_is_const(*ptr_expr.children[0]) ? 1 : 0;
            return ast_pointer_deref_const(*ptr_expr.children[0]);
        }
        // `this` is `const T*` in a const member function.
        return current_fn_ && current_fn_->is_const_method ? 1 : 0;
    }
    if (const Node* ty = ast_expr_type_node(ptr_expr)) {
        const int pc = pointer_type_pointee_const(ty);
        if (pc >= 0) return pc;
    }
    // Not a pointer type: a class whose `operator->` is the one [over.ref]
    // selects for this object's own cv. The class comes from the lowered
    // type (a local's slot type first — `const auto& up` has no class in
    // its AST spelling).
    TypePtr t = ast_named_expr_type(ptr_expr);
    if (t && t->kind == TypeKind::Reference) t = t->pointee;
    // A type the declarations do not spell (`using pointer = typename traits<I>::pointer;` as the
    // result of `operator->`): the resolver's reading, where it is sure.
    const auto inferred_const = [&] {
        Node access;
        access.kind = NodeKind::MemberAccess;
        access.punct_id = PunctuatorId::Arrow;
        access.children.push_back(deep_copy(ptr_expr));
        return member_object_is_const(access, current_scope_, st_) ? 1 : -1;
    };
    if (!t || t->kind != TypeKind::Struct || !t->class_def) return inferred_const();
    bool ambig = false;
    Function* op = find_method(t->class_def, "operator->", ambig,
                               ast_receiver_is_const(ptr_expr), 0);
    const int written = op && !ambig && op->ret_type_ast ? pointer_type_pointee_const(op->ret_type_ast) : -1;
    return written >= 0 ? written : inferred_const();
}

// #3035 — [dcl.constexpr]/10: a constexpr object is const, a `const` its
// declared type slot does not carry (#3031). Read off the INFERRED type
// of the expression `e` naming the constexpr variable `d`: `infer_type`
// applies #3031's one predicate, `qualify_constexpr_object`, to the type
// the slot denotes, so a constexpr REFERENCE — spelled `V&`, through an
// alias or as `decltype((gv))`, whose slot is no reference until it is
// computed — is not an object and its referent keeps its own cv; an
// array's elements are const.
static bool constexpr_object_is_const(const Declaration& d, const Node& e,
                                      SymbolTable& st, const Scope* scope,
                                      const InstanceRegistry* reg) {
    if (d.kind != DeclKind::Variable || !d.is_constexpr) return false;
    NodePtr ty = infer_type(e, st, scope, reg);
    const Node* t = ty.get();
    while (t && t->kind == NodeKind::ArrayType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return value_category::is_const_qualified_type(t);
}

// Receiver-const probe for the AST-side. The IR strips cv-
// qualifiers, so we walk the source-level shape to ask "is this
// expression's static type top-level const?" before picking
// between the `T foo()` / `T foo() const` overload pair.
// Conservative: anything we don't recognise yields non-const,
// which keeps existing call sites picking the same non-const
// overload they did before this helper landed.
bool Lowerer::ast_receiver_is_const(const Node& expr) {
    // What the declaration of an operand does not write: `std::move(c)`, `*it`, `b ? c : d`.
    const auto type_is_const = [&] {
        const NodePtr type = infer_operand_type(expr, st_, current_scope_, &reg_);
        const Node* t = type.get();
        while (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
        return t && value_category::is_const_qualified_type(t);
    };
    switch (expr.kind) {
        case NodeKind::ParenExpr:
            return expr.children.size() == 1
                && expr.children[0]
                && ast_receiver_is_const(*expr.children[0]);
        case NodeKind::ThisExpr:
            if (!expr.children.empty() && expr.children[0])   // a lambda's
                return ast_pointer_deref_const(expr) == 1;
            return current_fn_ && current_fn_->is_const_method;
        case NodeKind::NameRef:
            // #1239 — an UNQUALIFIED name that resolves to a non-static
            // data member is `(*this).m`: inside a const member function
            // the implicit object is `const T`, so the member is const
            // too ([expr.ref]/6 over [class.this]). Without this leg the
            // shape the explicit `this->m` spelling gets right (the
            // ThisExpr arm above) silently picked the NON-const half of
            // a `T f() / T f() const` pair. `mutable` members are
            // exempt ([dcl.stc]/9), and so is a REFERENCE or POINTER
            // member: the const reaches the member, not its referent /
            // pointee (`Box& r; *r` and `Mid* p; p->in` in a const
            // method are NON-const receivers — the r1 review's A / B).
            if (expr.resolved_decl
                && expr.resolved_decl->owning_scope
                && expr.resolved_decl->owning_scope->kind == ScopeKind::Class
                && expr.resolved_decl->kind == DeclKind::Variable
                && !expr.resolved_decl->is_static_member
                && !expr.resolved_decl->is_mutable_member
                && current_fn_ && current_fn_->is_const_method
                && !member_decl_is_ref_or_pointer(*expr.resolved_decl)) {
                return true;
            }
            // #2534 — a declaration whose type is not its ast_node's
            // first child (a structured binding — the SBD's `auto&`
            // slot says nothing of the SOURCE's const — or a requires-
            // expression parameter) owns it as `synthesized_type`, the
            // one `type_slot_of` / `infer_type` read.
            if (expr.resolved_decl && expr.resolved_decl->synthesized_type) {
                return value_category::is_const_qualified_type(
                    expr.resolved_decl->synthesized_type.get());
            }
            if (expr.resolved_decl && expr.resolved_decl->ast_node) {
                if (decl_ast_type_is_const(*expr.resolved_decl->ast_node)) {
                    return true;
                }
                // #3035 — `constexpr V cv{}; cv.get()`.
                if (constexpr_object_is_const(*expr.resolved_decl, expr, st_,
                                              current_scope_, &reg_)) {
                    return true;
                }
                return decltype_declared_type_is_const(*expr.resolved_decl);
            }
            return false;
        case NodeKind::QualifiedName: {
            // #3035 — `ns::nv.get()` / `H::sv.get()`: a qualified name of a
            // variable or a static data member is const as its declaration
            // says — a written `const` or `constexpr` — exactly as the
            // unqualified spelling above reads it (a qualified name has no
            // implicit `this` leg). Unpinned: the historical non-const.
            const Declaration* d = expr.resolved_decl;
            if (!d && !expr.children.empty() && expr.children.back()) {
                d = expr.children.back()->resolved_decl;
            }
            if (!d || d->kind != DeclKind::Variable || !d->ast_node) return false;
            if (decl_ast_type_is_const(*d->ast_node)) return true;
            return constexpr_object_is_const(*d, expr, st_, current_scope_,
                                             &reg_);
        }
        case NodeKind::UnaryOp:
            // `*p` — pointee const-ness comes from the pointer's
            // own declared type (`const T*` → const pointee).
            // #1239: delegate to `ast_pointer_deref_is_const`, the one
            // pointee-const probe — it already covers the `const T*`
            // NameRef this arm hand-rolled AND the `(*this)` spelling
            // (const inside a const member function) it missed.
            if (expr.punct_id == PunctuatorId::Star
                && expr.children.size() == 1
                && expr.children[0]) {
                return ast_pointer_deref_is_const(*expr.children[0]) || type_is_const();
            }
            return false;
        case NodeKind::MemberAccess:
            // #1887 — ONE rule, [expr.ref]/6: `x.m` is const when `x`
            // is, unless `m` is `mutable` ([dcl.stc]/9) or a reference
            // (the const reaches the member, not its referent); `p->m`
            // takes the POINTEE's cv (`ast_pointer_deref_is_const`),
            // never the pointer object's. Unioned with the member's own
            // declared const (#1542 — `const S cs; h.cs`).
            if (expr.children.size() >= 2
                && expr.children[0] && expr.children[1]) {
                const Node& f = *expr.children[1];
                const Declaration* fd =
                    f.kind == NodeKind::NameRef ? f.resolved_decl : nullptr;
                if (fd && fd->ast_node && decl_ast_type_is_const(*fd->ast_node)) {
                    return true;
                }
                // #3035 — a `static constexpr` member (`h.sv.get()`).
                if (fd && constexpr_object_is_const(*fd, expr, st_,
                                                    current_scope_, &reg_)) {
                    return true;
                }
                // No declaration on a data-member NameRef: the member's
                // declared const / `mutable` / reference-ness come from
                // the base class's collected Field instead.
                const Field* fld = fd ? nullptr : ast_member_field(expr);
                if (!fd && !fld) fld = member_field_of_object(expr);
                if (fld && fld->is_const) return true;
                // An UNKNOWN pointee (r2) keeps the pre-existing reading:
                // the base object's own const.
                int pointee = expr.punct_id == PunctuatorId::Arrow
                    ? ast_pointer_deref_const(*expr.children[0]) : -1;
                const bool base_const = pointee >= 0
                    ? pointee == 1
                    : ast_receiver_is_const(*expr.children[0]);
                if (!base_const) return false;
                if (fld && (fld->is_mutable
                            || (fld->type
                                && fld->type->kind == TypeKind::Reference))) {
                    return false;
                }
                if (fd && fd->kind == DeclKind::Variable) {
                    if (fd->is_mutable_member) return false;
                    if (fd->ast_node && !fd->ast_node->children.empty()
                        && fd->ast_node->children[0]) {
                        TypePtr mt = lower_type(*fd->ast_node->children[0]);
                        if (mt && mt->kind == TypeKind::Reference) return false;
                    }
                }
                return true;
            }
            return false;
        case NodeKind::SubscriptExpr:
            // `a[i]` — the element is const when what is indexed is:
            // an array of const objects (the NameRef leg sees it once
            // `decl_ast_type_is_const` peels the ArrayType) or a
            // pointer to const. Needed by #623's `cs[0](2)`, where
            // the element is the `operator()` receiver.
            if (!expr.children.empty() && expr.children[0]) {
                return ast_receiver_is_const(*expr.children[0])
                    || ast_pointer_deref_is_const(*expr.children[0]) || type_is_const();
            }
            return false;
        case NodeKind::CallExpr: {
            // A call's result is const iff the callee's return type is
            // `const`-qualified. Lets a `const T f()` prvalue receiver
            // pick the `const&&` ref-qualified overload. CB-162 edge.
            if (expr.children.empty() || !expr.children[0]) return false;
            const Node& callee = *expr.children[0];
            const Declaration* fd = nullptr;
            if (callee.kind == NodeKind::NameRef) {
                fd = callee.resolved_decl;
            } else if (callee.kind == NodeKind::MemberAccess
                       && callee.children.size() >= 2 && callee.children[1]) {
                fd = callee.children[1]->resolved_decl;
            }
            // #1542 — and a `const S&` return: the referent is const
            // (`decl_ast_type_is_const` peels the one reference layer).
            if (fd && fd->ast_node && fd->kind == DeclKind::Function
                && decl_ast_type_is_const(*fd->ast_node)) return true;
            return type_is_const();
        }
        case NodeKind::TernaryExpr:
        case NodeKind::BinaryOp:
            return type_is_const();
        case NodeKind::CommaExpr:
            return !expr.children.empty() && expr.children.back() && ast_receiver_is_const(*expr.children.back());
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            // #3077 — `static_cast<const Q&>(q)` / `(const Q&)q` is an
            // lvalue of type `const Q` ([expr.static.cast]/4,
            // [expr.cast]/4), whatever `q` is: the cast's written type
            // (children[0], through one reference layer) decides, as a
            // declaration's does. `long d = static_cast<const Q&>(q);`
            // ran the non-const `operator int()` beside `operator
            // long() const`. `static_cast<decltype(a)>(a)` has the type
            // that the `decltype` denotes.
            return decl_ast_type_is_const(expr)
                || (!expr.children.empty() && expr.children[0]
                    && decltype_is_const(*expr.children[0], current_scope_));
        default:
            return false;
    }
}

// Const-ness of the receiver of a member-operator node written
// with the receiver as its FIRST child — `a[i]`, `a + b`, `*a`,
// `a++`. Null-safe wrapper around `ast_receiver_is_const`.
// The operator-dispatch sites used to hardcode `false` here, so
// a const receiver picked the non-const half of a
// `T f() / T f() const` overload pair (#443).
bool Lowerer::operand_receiver_is_const(const Node& n) {
    if (n.children.empty() || !n.children[0]) return false;
    return ast_receiver_is_const(*n.children[0]);
}

// #1239 — see the contract note on the declaration in
// lower_internal.h. One re-pick, shared by every operator binder
// that can inherit a pinned target from the semantic resolver.
Function* Lowerer::narrow_op_target_to_const_receiver(Function* target,
                                                      const Node& n,
                                                      int call_arg_count) {
    if (!target || target->is_const_method || !target->owning_class) {
        return target;
    }
    if (!operand_receiver_is_const(n)) return target;
    bool ambig = false;
    Function* c = find_method(target->owning_class, target->name, ambig,
                              /*receiver_is_const=*/true, call_arg_count);
    // Only a genuinely const-qualified sibling replaces the pin; when
    // the class declares no const overload the call is ill-formed in
    // C++ and cpplet has no validate pass for it yet, so the target
    // is left exactly as it was (silence, not a wrong-overload move).
    return (c && c->is_const_method) ? c : target;
}

bool Lowerer::ast_receiver_is_rvalue(const Node& expr) {
    switch (expr.kind) {
        case NodeKind::ParenExpr:
            return expr.children.size() == 1 && expr.children[0]
                && ast_receiver_is_rvalue(*expr.children[0]);
        case NodeKind::MemberAccess:
            // `p->m` is always an lvalue. `obj.m` is an lvalue iff
            // `obj` is — a member of an rvalue is an xvalue (rvalue).
            if (expr.punct_id == PunctuatorId::Arrow) return false;
            return !expr.children.empty() && expr.children[0]
                && ast_receiver_is_rvalue(*expr.children[0]);
        case NodeKind::CallExpr:
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
            // #2260 — a reference-returning call / cast can be an
            // lvalue. Reuse the shared category proof before the
            // historical rvalue fallback for unreadable result types.
            if (value_category::is_lvalue_expr_shape(expr)) return false;
            // The target type may be an alias template no pin leads through:
            // `static_cast<Ref<T>>(x)` with `Ref<T> = T&`.
            if (expr.kind != NodeKind::CallExpr && !expr.children.empty() && expr.children[0]) {
                const TypePtr target = lower_type(*expr.children[0]);
                if (target && target->kind == TypeKind::Reference && !target->ref_is_rvalue) return false;
            }
            return true;
        default:
            // NameRef (named variable / param / global), ThisExpr,
            // `*p` deref, subscript, etc. are lvalues.
            return false;
    }
}

// Delegate to the shared selection engine (#471, site 1). Policies
// [P1] KEEP / [P2] / [P3] / [P4] / [P5] are documented in
// callable_select.h.
Function* Lowerer::find_method(Class* cls, std::string_view name,
                      bool& out_ambiguous,
                      bool receiver_is_const,
                      int call_arg_count,
                      bool receiver_is_rvalue) {
    return callable_select::find_method(cls, name, out_ambiguous,
                                        receiver_is_const,
                                        call_arg_count,
                                        receiver_is_rvalue);
}


// Conservative purity probe for `sequence_discarded`. Returns
// `false` only for shapes that provably do nothing when evaluated
// for their value alone: constants, naming a variable / global,
// and the field / conversion / address / deref chains layered over
// them. (Reading through a pointer is not an *effect* — an invalid
// pointer is UB either way.) Everything else — calls, assignments,
// new/delete, ++/--, ExprBlock, Materialize's temp registration —
// counts as effectful, so the default is to keep it.
static bool ir_may_have_side_effects(const IrNode& n) {
    switch (n.kind) {
        case IrKind::IntConst:
        case IrKind::MemberOffsetConst:
        case IrKind::FloatConst:
        case IrKind::BoolConst:
        case IrKind::NullPtrConst:
        case IrKind::StringConst:
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FuncAddr:
            return false;
        case IrKind::FieldAccess:
        case IrKind::MemberPtrAccess:
        case IrKind::LValueToRValue:
        case IrKind::Convert:
        case IrKind::Subscript:
            break;  // pure iff every operand is
        case IrKind::UnaryOp:
            if (n.un_op != UnOp::Neg && n.un_op != UnOp::BitNot
                && n.un_op != UnOp::LogicalNot && n.un_op != UnOp::AddrOf
                && n.un_op != UnOp::Deref) {
                return true;
            }
            break;
        default:
            return true;
    }
    for (const auto& c : n.children) {
        if (c && ir_may_have_side_effects(*c)) return true;
    }
    return false;
}

IrNodePtr Lowerer::sequence_discarded(IrNodePtr discarded, IrNodePtr value,
                                       const Node& n) {
    if (!value) return value;
    if (!discarded || !ir_may_have_side_effects(*discarded)) {
        return value;
    }
    auto stmt = make_node(IrKind::ExprStmt, n);
    stmt->children.push_back(std::move(discarded));
    auto eb = make_node(IrKind::ExprBlock, n);
    eb->type = value->type;
    eb->children.push_back(std::move(stmt));
    eb->children.push_back(std::move(value));
    return eb;
}

IrNodePtr Lowerer::lower_member_access(const Node& n) {
    // MemberAccess shape: punct_id carries `.` or `->`;
    // children are (object, NameRef field).
    if (n.children.size() < 2) {
        return placeholder(n, "member-access missing parts");
    }
    const Node& obj_ast = *n.children[0];
    const Node& field_ast = *n.children[1];
    // #627 — `d.B1::x`: the member slot is a `QualifiedName` naming
    // the base subobject the member belongs to. This is the only way
    // to reach a member two bases declare under the same name (the
    // unqualified `d.x` correctly reports an ambiguity), and it also
    // reads/writes a specific base's copy in a diamond. The qualifier
    // names a base; the leaf names the member inside it.
    const Node* qualifier = nullptr;
    const Node* leaf = &field_ast;
    if (field_ast.kind == NodeKind::QualifiedName) {
        if (field_ast.children.size() < 2) {
            return placeholder(n, "member-access qualified name malformed");
        }
        qualifier = field_ast.children[field_ast.children.size() - 2].get();
        leaf = field_ast.children.back().get();
        if (!qualifier || !leaf || leaf->kind != NodeKind::NameRef) {
            return placeholder(n, "member-access qualified name malformed");
        }
    } else if (field_ast.kind != NodeKind::NameRef) {
        return placeholder(n, "member-access name not NameRef");
    }
    IrNodePtr obj_ir = lower_expr(obj_ast);
    if (!obj_ir) return placeholder(n, "member-access obj didn't lower");
    // `->` arrow access. Per [expr.ref]/2, if `obj` is a class type
    // with a user-defined `operator->`, the expression `obj->member`
    // is rewritten as `(obj.operator->())->member`. Apply
    // recursively until we hit a pointer / reference. Without this,
    // `it->m` on a struct iterator with `operator->` faults
    // "member-access on non-class type". CB-123.
    if (n.punct_id == PunctuatorId::Arrow) {
        while (obj_ir && obj_ir->type) {
            TypePtr t = obj_ir->type;
            if (t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
            if (t->kind != TypeKind::Struct || !t->class_def) break;
            Class* cls = t->class_def;
            bool ambiguous = false;
            Function* op_arrow = find_method(cls, "operator->", ambiguous,
                                              /*receiver_is_const=*/true, 0);
            if (!op_arrow || ambiguous) break;
            obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
            auto this_addr = make_node(IrKind::UnaryOp, n);
            this_addr->un_op = UnOp::AddrOf;
            this_addr->type = module_->types.pointer_to(
                module_->types.struct_of(cls));
            this_addr->children.push_back(std::move(obj_ir));
            auto call = make_node(IrKind::Call, n);
            call->callee = op_arrow;
            call->type = op_arrow->return_type;
            mark_virtual_operator_call(*call, cls);
            call->children.push_back(std::move(this_addr));
            obj_ir = std::move(call);
        }
        auto deref = make_node(IrKind::UnaryOp, n);
        deref->un_op = UnOp::Deref;
        // #1140 — see the twin in lower_call.cpp: the lvalue-to-rvalue
        // peel comes first, THEN the pointer deref, or a `T*&` receiver
        // (`v[0]->m`) types the object one indirection short.
        if (TypePtr dt = deref_result_type(obj_ir->type)) {
            deref->type = dt;
        }
        // #1050 B8 — the `->` object is a pointer, never an owner.
        obj_ir = pointer_operand_value(   // #1895
            decay(std::move(obj_ir), "`->` object", n));
        deref->children.push_back(std::move(obj_ir));
        obj_ir = std::move(deref);
    }
    // C1 of #1051 — one of the 51 class-deciding consumers. Today
    // `Unknown` still takes the same exit as `No` (the Placeholder
    // below already names the untyped receiver); C5 splits them.
    // #1140 — the OBJECT contract, not the operand one: the `->` arm
    // above has already emitted the deref, so a receiver still typed
    // `Pointer` here is an `S**`, not an `S`. `class_of_operand` would
    // peel that second level and index `S`'s fields out of a pointer.
    Class* cls =
        class_of_object_operand(*obj_ir).class_or_null_folding_unknown();
    if (!cls) {
        // #979 — name the receiver's IR type and the field being
        // accessed instead of a bare bucket.
        return placeholder(n, "member-access on non-class type: "
            + spell_ir_type_for_reason(obj_ir->type) + "."
            + spell_ast_expr(*leaf));
    }

    // A class-typed prvalue (e.g. a call returning `T` by value)
    // needs an addressable identity before we can index a field
    // out of it. Materialise into a hidden temp; its dtor fires
    // at the enclosing block's scope exit.
    obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);

    std::vector<std::size_t> path;
    bool ambiguous = false;
    if (qualifier) {
        // #3164 — `obj.S::x`: a one-component, unqualified qualifier
        // is member-qualified, looked up in the receiver's class first.
        const bool member_qualified = field_ast.children.size() == 2
            && !field_ast.is_global_qualified;
        if (qualified_member_path(cls, *qualifier, leaf->text,
                                   path, ambiguous, member_qualified)) {
            return build_field_chain(std::move(obj_ir), cls, path,
                                      /*subobj_after_first=*/true, n);
        }
        if (ambiguous) {
            emit_ambiguous_member(n, *cls, leaf->text);
            return placeholder(n, "ambiguous member access");
        }
        // Same #815 gap one spelling over: `d.B::n` where `n` is a
        // STATIC of `B` has no field slot for `qualified_member_path`
        // to find. Resolve it in the QUALIFIER's scope (and its
        // bases) — the qualifier is exactly the class the name is
        // looked up in ([basic.lookup.qual]).
        if (Class* qual_cls = member_qualified
                ? member_qualifier_class(cls, *qualifier)
                : class_for_qualifier(*qualifier)) {
            if (IrNodePtr sv = static_member_value_through_bases(
                    qual_cls, leaf->text, n)) {
                return sequence_discarded(std::move(obj_ir),
                                          std::move(sv), n);
            }
        }
        return placeholder(n, "qualified member is not a data field");
    }
    if (find_field(cls, field_ast.text, path, ambiguous)) {
        return build_field_chain(std::move(obj_ir), cls, path,
                                  /*subobj_after_first=*/true, n);
    }
    if (ambiguous) {
        emit_ambiguous_member(n, *cls, field_ast.text);
        return placeholder(n, "ambiguous member access");
    }
    // Static data member accessed through an instance — the
    // static's VALUE doesn't depend on the instance, but per
    // [expr.ref]/3 the object expression is still evaluated (as a
    // discarded-value expression), so `f().c` must call `f`. Look
    // up the name in the class's scope; a non-constexpr static has
    // real storage (`collect_static_data_members` gave it a
    // GlobalVar), so it lowers to the same GlobalRef the
    // `Cls::name` path emits; a constexpr Variable with a literal
    // init folds to the literal. Either way `sequence_discarded`
    // re-attaches the object expression in front (#522).
    //
    // #815 — the declaration may live in a BASE class. Statics have
    // no field slot, so the `find_field` walk above cannot see them,
    // and this lookup used to consult the receiver's OWN scope only:
    // every INHERITED static answered nothing and fell through to
    // the Placeholder below. `this->n` is the shape the issue
    // reports (a dependent base makes it the only legal spelling),
    // but the miss was never template-specific — plain
    // `struct D : B {}; d.n;` failed identically.
    if (IrNodePtr sv = static_member_value_through_bases(
            cls, field_ast.text, n)) {
        return sequence_discarded(std::move(obj_ir), std::move(sv), n);
    }
    // `s.f` that is not called: the address of a static function, an error for another ([expr.ref]/7.3).
    std::vector<Function*> named;
    for (Function* m : cls->methods)
        if (m && !m->is_constructor && !m->is_destructor && m->name == field_ast.text) named.push_back(m);
    if (named.size() == 1 && named.front()->is_static) {
        auto address = make_node(IrKind::FuncAddr, n);
        address->callee = prefer_definition_over_declaration(named.front());
        address->type = module_->types.pointer_to(function_type_of(module_->types, *address->callee));
        return sequence_discarded(std::move(obj_ir), std::move(address), n);
    }
    if (!named.empty() && std::none_of(named.begin(), named.end(), [](const Function* m) { return m->is_static; }))
        report_lowering_error(diag_loc(field_ast), "invalid use of the non-static member function '"
            + std::string(field_ast.text) + "'");
    return placeholder(n, "member is not a data field");
}

// One class's own scope; see the header for the contract.
IrNodePtr Lowerer::static_member_value_in_class(Class* cls,
                                                std::string_view name,
                                                const Node& src) {
    if (!cls || !cls->ast_back) return nullptr;
    Scope* cls_scope = st_.scope_for(cls->ast_back);
    if (!cls_scope) return nullptr;
    std::vector<Declaration*> own;
    class_own_member_set(cls_scope, name, own);
    for (const Declaration* sd : own) {
        // `x.v` where `v` is an enumerator of an enumeration of the class
        // is that enumerator, a prvalue ([expr.ref]/6.5).
        if (sd && sd->kind == DeclKind::Enumerator) {
            return enumerator_constant(*sd, src);
        }
        if (!sd || sd->kind != DeclKind::Variable) continue;
        if (auto it = global_var_map_.find(sd);
            it != global_var_map_.end()) {
            auto out = make_node(IrKind::GlobalRef, src);
            out->global_ref = it->second;
            out->type = it->second->type;
            return out;
        }
        if (auto object = constexpr_member_object(*sd, src)) return object;
        if (!sd->is_constexpr || !sd->ast_node) continue;
        const Node* vd = sd->ast_node;
        if (vd->kind != NodeKind::VarDecl
            || vd->children.size() < 3
            || !vd->children[2]) continue;
        const Node& init = *vd->children[2];
        if (init.kind == NodeKind::IntegerLit) {
            TypePtr t = literal_type(init);
            if (!t) continue;
            auto out = make_node(IrKind::IntConst, src);
            out->int_value = init.int_value;
            out->type = t;
            return out;
        }
        if (init.kind == NodeKind::BoolLit) {
            auto out = make_node(IrKind::BoolConst, src);
            out->bool_value = (init.keyword_id == KeywordId::True);
            out->type = module_->types.bool_t();
            return out;
        }
        if (init.kind == NodeKind::FloatLit) {
            TypePtr t = literal_type(init);
            if (!t) continue;
            auto out = make_node(IrKind::FloatConst, src);
            out->float_value = init.float_value;
            out->text = init.float_spelling();   // #2300 T5
            out->type = t;
            return out;
        }
    }
    return nullptr;
}

// The class, then its transitive bases breadth-first (#815). Own
// members hide inherited ones ([class.member.lookup]), which the
// level-by-level order gives for free; `seen` is the diamond guard.
IrNodePtr Lowerer::static_member_value_through_bases(Class* cls,
                                                     std::string_view name,
                                                     const Node& src) {
    if (!cls) return nullptr;
    std::vector<Class*> level{cls};
    std::unordered_set<Class*> seen{cls};
    while (!level.empty()) {
        for (Class* c : level) {
            if (IrNodePtr v = static_member_value_in_class(c, name, src)) {
                return v;
            }
        }
        std::vector<Class*> next;
        for (Class* c : level) {
            if (!c) continue;
            for (Class* b : c->bases) {
                if (!b || !seen.insert(b).second) continue;
                next.push_back(b);
            }
        }
        level = std::move(next);
    }
    return nullptr;
}

IrNodePtr Lowerer::lower_subscript_expr(const Node& n) {
    if (n.children.size() < 2) {
        return placeholder(n, "subscript missing parts");
    }
    // `arr[k]` after `arr` was substituted to its `InitList`-shape
    // init (constexpr array local / global folded into a static_
    // assert): if the index folds to a constant integer literal,
    // forward the matching element directly. The generic subscript
    // path can't reach an InitList base — it has no array / pointer
    // type. Without this, `static_assert(arr[0] == 10);` for a
    // constexpr array trips the "subscript: base has no type"
    // placeholder.
    if (n.children[0] && n.children[0]->kind == NodeKind::InitList
        && n.children[1]) {
        const Node* idx_ast = n.children[1].get();
        if (idx_ast->kind == NodeKind::IntegerLit) {
            const std::int64_t k = idx_ast->int_value;
            const Node& il = *n.children[0];
            if (k >= 0
                && static_cast<std::size_t>(k) < il.children.size()
                && il.children[static_cast<std::size_t>(k)]) {
                return lower_expr(*il.children[static_cast<std::size_t>(k)]);
            }
        }
    }
    // #692 — a `static operator[]` (C++23 P1169) takes NO receiver:
    // `collect_one_function` synthesises no implicit `this` param for
    // a static member, so prepending one shifts every index by a slot.
    // The object expression is still evaluated for its side effects —
    // `sequence_static_receiver` applies the same rule the static
    // member-call path in lower_call.cpp uses.
    auto emit_static_subscript = [&](Function& m, IrNodePtr recv,
                                     std::vector<IrNodePtr> args)
        -> IrNodePtr {
        auto call = make_node(IrKind::Call, n);
        call->callee = &m;
        call->type = m.return_type;
        for (auto& a : args) call->children.push_back(std::move(a));
        return sequence_static_receiver(n, std::move(call), std::move(recv));
    };
    // #2713 — an `operator[]` operand may be a braced-init-list
    // ([expr.sub]/1): `a[{x, y}]` is `a.operator[]({x, y})`, and the
    // list copy-initialises the picked operator's PARAMETER
    // ([over.sub]/1, [dcl.init.list]/1). `lower_expr` alone has no
    // target type, so `{x, y}` came back as `Placeholder "multi-element
    // brace-init not yet supported"`. Ask the ONE brace-list-at-a-
    // parameter route (`build_brace_list_for_param`, #1290) the call
    // and the overloaded binary operators already use; a list it
    // declines keeps the historical `lower_expr` answer. A ONE-element
    // list is its element's value unless the parameter is an aggregate
    // the list initialises ([over.ics.list]/7) — the #2631 rule of
    // `build_deferred_brace_args`.
    auto lower_index = [&](const Node& idx_ast, const Function& m,
                           std::size_t pidx) -> IrNodePtr {
        const Variable* p = pidx < m.params.size()
                                ? m.params[pidx].get() : nullptr;
        if (idx_ast.kind != NodeKind::InitList || !p || !p->type) {
            return lower_expr(idx_ast);
        }
        if (idx_ast.children.size() == 1) {
            IrNodePtr elem = lower_expr(idx_ast);
            if (!elem || elem->kind == IrKind::Placeholder
                || !callable_select::brace1_aggregate_initialises_param(
                       module_->target.info, *p, elem->type,
                       brace1_elem_kind(&idx_ast))) {
                return elem;
            }
        }
        if (IrNodePtr built = build_brace_list_for_param(idx_ast, p->type)) {
            return built;
        }
        return lower_expr(idx_ast);
    };
    // #2713 — an overload SET of `operator[]` the resolver left unpinned
    // (`T& operator[](const Key&)` + `T& operator[](Key&&)` on every map,
    // indexed by `m[{a, b}]`) is ambiguous to `find_method`, which counts
    // the arguments. Recover with the same type-scored re-pick the written
    // member call `m.operator[]({a, b})` takes in lower_call.cpp
    // (#541/#2017): `repick_method_by_score` reads the operands' IR types,
    // and for a braced list its elements'. It reads its arguments off an
    // ArgList, so the indices are copied into one (the #630 holder pattern
    // of the member-operator arm above); the copies are only pre-lowered for
    // their types, the real operands still lower from `n`.
    auto repick_subscript = [&](Class& cls) -> Function* {
        std::vector<Function*> hits = callable_select::repick_candidates(
            &cls, std::string_view("operator[]"));
        if (hits.size() < 2) return nullptr;
        Node args_holder;
        args_holder.kind = NodeKind::ArgList;
        args_holder.start_loc = n.start_loc;
        args_holder.end_loc = n.end_loc;
        for (std::size_t k = 1; k < n.children.size(); ++k)
            if (n.children[k]) args_holder.children.push_back(deep_copy(*n.children[k]));
        std::vector<TypePtr> arg_types;
        std::vector<std::vector<TypePtr>> list_elem_types;
        SemanticBindingVeto veto;
        prelower_repick_args(args_holder, arg_types, list_elem_types, &veto);
        return callable_select::repick_method_by_score(
            module_->target.info, hits, args_holder, arg_types,
            /*has_implicit_this=*/true, &list_elem_types, &veto);
    };
    // #692 — C++23 P2128: `m[r, c]` is a MULTI-INDEX subscript (the
    // comma inside `[ ]` is an argument separator since C++23), which
    // the parser folds into one SubscriptExpr per operand. Only a
    // class `operator[]` can take that shape, and the pin below is
    // arity-blind, so pick the overload by argument count here and
    // emit the member call with every index as an argument.
    if (n.children.size() > 2) {
        std::vector<const Node*> idx_ast;
        for (std::size_t k = 1; k < n.children.size(); ++k) {
            if (n.children[k]) idx_ast.push_back(n.children[k].get());
        }
        IrNodePtr recv = lower_expr(*n.children[0]);
        if (!recv) return placeholder(n, "subscript: base didn't lower");
        TypePtr probe = recv->type;
        if (probe && probe->kind == TypeKind::Reference && probe->pointee) {
            probe = probe->pointee;
        }
        if (!probe || probe->kind != TypeKind::Struct || !probe->class_def) {
            return placeholder(n, "multidimensional subscript on a "
                                  "non-class type");
        }
        // The resolver's choice, a specialization of a member template too.
        const auto bound = callsite_target_.find(NodeKey{&n});
        Function* multi = bound != callsite_target_.end() ? bound->second : resolve_subscript_target(n);
        if (multi && multi->params.size() != idx_ast.size() + (multi->is_static ? 0u : 1u)) multi = nullptr;
        if (multi) report_inaccessible_operator(n, *multi);
        bool multi_ambig = false;
        if (!multi)
            multi = find_method(probe->class_def, "operator[]",
                                multi_ambig,
                                operand_receiver_is_const(n),
                                static_cast<int>(idx_ast.size()));
        if (!multi && multi_ambig) multi = repick_subscript(*probe->class_def);
        if (!multi) {
            return placeholder(n, "multidimensional subscript: no "
                                  "operator[] of that arity");
        }
        // `params[0]` is `this` on a non-static member; a static one
        // starts its own parameters at 0.
        const std::size_t poff = multi->is_static ? 0u : 1u;
        std::vector<IrNodePtr> args;
        args.reserve(idx_ast.size());
        for (std::size_t k = 0; k < idx_ast.size(); ++k) {
            IrNodePtr arg = lower_index(*idx_ast[k], *multi, k + poff);
            if (!arg) return placeholder(n, "subscript: child didn't lower");
            // #267 — same converting-ctor rule the single-index path
            // applies, one parameter per index.
            TypePtr pt = (k + poff < multi->params.size()
                          && multi->params[k + poff])
                             ? multi->params[k + poff]->type
                             : nullptr;
            maybe_convert_arg_via_ctor(arg, pt, *idx_ast[k],
                                       /*bind_reference=*/true,
                                       /*allow_class_arg=*/true,
                                       ConvInit::Copy, idx_ast[k],
                                       InitCategory::AsWritten, multi,
                                       k + poff);
            // D3 (lower_byval.cpp) — the index is a call ARGUMENT like
            // any other: `pass_arg` does the `to_rvalue` this line used
            // to do eagerly, binds a reference parameter, and builds
            // the D2 caller-owned temp for a by-value class index.
            // Lowering un-decayed is what lets it see the value
            // category at all.
            args.push_back(pass_arg(std::move(arg), pt, *idx_ast[k],
                                    InitCategory::AsWritten, multi,
                                    k + poff));
        }
        if (multi->is_static) {
            return emit_static_subscript(*multi, std::move(recv),
                                         std::move(args));
        }
        recv = materialize_if_class_prvalue(std::move(recv), n);
        auto this_addr = make_node(IrKind::UnaryOp, n);
        this_addr->un_op = UnOp::AddrOf;
        if (recv->type) {
            this_addr->type = module_->types.pointer_to(recv->type);
        }
        // C5 of #1051 — armed, same reason as the member-operator
        // receiver above: `Unknown` used to fold into "no receiver
        // class", so a VIRTUAL `operator[]` on an unclassifiable
        // receiver was static-dispatched and `this_addr` was left
        // untyped as well. Zero firings on the probe corpus.
        if (IrNodePtr ph = require_typed_operand(
                *this, recv, TypePos::MemberBase,
                "receiver of subscript operator", *n.children[0])) {
            return ph;
        }
        Class* recv_cls =
            class_of_operand(*recv).class_or_null_folding_unknown();
        this_addr->children.push_back(std::move(recv));
        auto call = make_node(IrKind::Call, n);
        call->callee = multi;
        call->type = multi->return_type;
        mark_virtual_operator_call(*call, recv_cls);
        call->children.push_back(std::move(this_addr));
        for (auto& a : args) call->children.push_back(std::move(a));
        return call;
    }
    // Class-typed receiver with overloaded `operator[]`: the
    // overload resolver pins the chosen method on
    // `n.resolved_decl`. Lower as a member-call on the base —
    // the IR has no first-class subscript-operator node, so we
    // route through the same `Call(method, &this, idx)` shape
    // used for `a.foo(idx)`. The binding pass pre-populates
    // this for the resolved-decl shape; on miss fall through to
    // the live probe.
    Function* method = nullptr;
    if (auto it = callsite_target_.find(NodeKey{&n});
        it != callsite_target_.end()) {
        method = it->second;
    } else {
        method = resolve_subscript_target(n);
    }
    if (method) {
        report_inaccessible_operator(n, *method);
        IrNodePtr recv = lower_expr(*n.children[0]);
        // D3 — lowered UN-decayed: `pass_arg` below does the
        // `to_rvalue` and needs the value category intact.
        IrNodePtr arg  = lower_index(*n.children[1], *method,
                                     method->is_static ? 0u : 1u);
        if (!recv || !arg) {
            return placeholder(n, "subscript: child didn't lower");
        }
        // #692 — a static `operator[]` starts its own parameters at
        // `params[0]`; there is no `this` slot to skip.
        if (method->is_static) {
            TypePtr spt = (!method->params.empty() && method->params[0])
                              ? method->params[0]->type : TypePtr{};
            maybe_convert_arg_via_ctor(arg, spt, *n.children[1],
                                       /*bind_reference=*/true,
                                       /*allow_class_arg=*/true,
                                       ConvInit::Copy, n.children[1].get(),
                                       InitCategory::AsWritten, method, 0);
            std::vector<IrNodePtr> one;
            one.push_back(pass_arg(std::move(arg), spt, *n.children[1],
                                   InitCategory::AsWritten, method, 0));
            return emit_static_subscript(*method, std::move(recv),
                                         std::move(one));
        }
        recv = materialize_if_class_prvalue(std::move(recv), n);
        // #267 — `m["a"]` on an `operator[](std::string)`: convert the
        // index through the key class's converting ctor, the same rule
        // `lower_call_args` applies to an ordinary by-value argument.
        // Without it the callee's key parameter holds a raw `const
        // char*` and any member call on it reads a field off a scalar.
        // #1932 — and with the SAME flags `lower_call_args` and the
        // member / free operator arms pass: a CLASS index (`m[s]`, `s`
        // a `Str`, `operator[](P&&)` with `P(const Str&)`) and a
        // reference parameter both convert too. The narrower pair this
        // site used to pass predates `pass_arg` and left `&s` in the
        // `P` slot ("FieldAccess parent is not a struct value"). The
        // other four subscript legs carry the same arguments, the
        // operator and the index's place in it included: where the only
        // constructor of the key that takes the index is explicit
        // (`m[s]` of `string_view` keys, `s` a `string`), its conversion
        // function is taken, as for the argument of a named call.
        const TypePtr idx_pt = subscript_index_param_type(*method);
        maybe_convert_arg_via_ctor(arg, idx_pt, *n.children[1],
                                   /*bind_reference=*/true,
                                   /*allow_class_arg=*/true,
                                   ConvInit::Copy, n.children[1].get(),
                                   InitCategory::AsWritten, method, 1);
        // D3 (lower_byval.cpp) — one funnel: this site used to push the
        // index RAW, so a by-value class key (`operator[](Key k)` on
        // every map) was handed an aliasing `Value` copy.
        arg = pass_arg(std::move(arg), idx_pt, *n.children[1],
                       InitCategory::AsWritten, method, 1);
        auto this_addr = make_node(IrKind::UnaryOp, n);
        this_addr->un_op = UnOp::AddrOf;
        if (recv->type) {
            this_addr->type = module_->types.pointer_to(recv->type);
        }
        // C5 of #1051 — armed, same reason as the member-operator
        // receiver above: `Unknown` used to fold into "no receiver
        // class", so a VIRTUAL `operator[]` on an unclassifiable
        // receiver was static-dispatched and `this_addr` was left
        // untyped as well. Zero firings on the probe corpus.
        if (IrNodePtr ph = require_typed_operand(
                *this, recv, TypePos::MemberBase,
                "receiver of subscript operator", *n.children[0])) {
            return ph;
        }
        Class* recv_cls =
            class_of_operand(*recv).class_or_null_folding_unknown();
        this_addr->children.push_back(std::move(recv));
        auto call = make_node(IrKind::Call, n);
        call->callee = method;
        call->type = method->return_type;
        mark_virtual_operator_call(*call, recv_cls);
        call->children.push_back(std::move(this_addr));
        call->children.push_back(std::move(arg));
        return call;
    }
    IrNodePtr base = lower_expr(*n.children[0]);
    IrNodePtr raw_idx = lower_expr(*n.children[1]);
    // #612 — [expr.sub]: `E1[E2]` is `*((E1)+(E2))`, so the operands
    // are commutative and `1[xs]` means `xs[1]`. The parser folds the
    // literal-headed form into a SubscriptExpr with the roles swapped;
    // put the array/pointer operand back on the base side here. Only
    // the built-in form commutes — a class receiver keeps its operand
    // order (its `operator[]` may legitimately take a pointer index),
    // so a Struct base never swaps and the class branch below can keep
    // reading the index AST from `n.children[1]`.
    bool index_first = false;
    if (base && raw_idx && base->type && raw_idx->type) {
        auto peel = [](const TypePtr& t) {
            return (t->kind == TypeKind::Reference && t->pointee) ? t->pointee
                                                                  : t;
        };
        const TypePtr base_probe = peel(base->type);
        const TypePtr idx_probe  = peel(raw_idx->type);
        const bool base_indexable = base_probe->kind == TypeKind::Array
                                    || base_probe->kind == TypeKind::Pointer
                                    || base_probe->kind == TypeKind::Struct;
        const bool idx_indexable = idx_probe->kind == TypeKind::Array
                                   || idx_probe->kind == TypeKind::Pointer;
        const auto to_pointer = [&](IrNodePtr& e, const Node& source) {   // #2764 — `x[1]`, `1[x]` with `operator int*()`
            AstScalarCat category;
            bool unknown = false;
            e = class_operand_for_builtin(std::move(e), source, n, [](TypePtr to) {
                return to && to->kind == TypeKind::Pointer && !to->member_of; }, category, unknown);
        };
        const bool base_class = base_probe->kind == TypeKind::Struct && base_probe->class_def;
        const bool idx_class = idx_probe->kind == TypeKind::Struct && idx_probe->class_def;
        bool index_is_pointer = !base_indexable && idx_indexable;
        if ((base_class || (!base_indexable && idx_class)) && class_operands_convert_for_builtin(n)) {
            const auto is_pointer = [&](const IrNodePtr& e) { return e && e->type && peel(e->type)->kind == TypeKind::Pointer; };
            if (base_class) to_pointer(base, *n.children[0]);
            if (!is_pointer(base) && idx_class) to_pointer(raw_idx, *n.children[1]);
            index_is_pointer = !is_pointer(base) && (idx_indexable || is_pointer(raw_idx));
        }
        if (index_is_pointer) {
            std::swap(base, raw_idx);
            index_first = true;
        }
    }
    // opsub — the index stays UN-decayed until the receiver is known: a
    // CLASS receiver's `operator[]` takes it as a call ARGUMENT, and
    // `pass_arg` needs the value category to bind a reference parameter
    // to the operand itself ([dcl.init.ref]/5.1) — the pinned leg above
    // does the same. Decayed here, `m[s]` bound `operator[](const K&)`
    // to a COPY of `s`, and a reference-typed `k` (`const int& k = s;
    // m[k]`, every `const std::string&` key of a map on a class-template
    // instance) reached the callee as the referent's VALUE where the
    // parameter expects an address — a trap. Only the built-in subscript
    // below reads the index as an rvalue.
    IrNodePtr idx = std::move(raw_idx);
    if (!base || !idx) return placeholder(n, "subscript: child didn't lower");
    if (!base->type) {
        // #979 — name the (AST, pre-#612-swap) base expression instead
        // of a bare bucket.
        std::string base_spelling = (!n.children.empty() && n.children[0])
            ? spell_ast_expr(*n.children[0]) : std::string("?");
        return placeholder(n, "subscript: base has no type: "
            + base_spelling);
    }
    TypePtr elem_type = nullptr;
    // Auto-deref a Reference-to-array. `int (&a)[N]` parameters,
    // alias-bound references etc. — the receiver Value is the
    // underlying array, just reached through a Reference cell.
    // The interpreter's `place_of(VarRef)` for Reference type
    // already returns the referenced cell, so we just unwrap the
    // type slot before checking Array/Pointer shape.
    TypePtr probe = base->type;
    if (probe->kind == TypeKind::Reference && probe->pointee) {
        probe = probe->pointee;
    }
    if (probe->kind == TypeKind::Array) {
        elem_type = probe->array.elem;
    } else if (probe->kind == TypeKind::Pointer) {
        elem_type = probe->pointee;
        // Pointer indexing needs the pointer's rvalue (the
        // address) — the FieldAccess-like array form keeps the
        // base as an lvalue. #1050 B8: a pointer, never an owner.
        base = pointer_operand_value(   // #1895
            decay(std::move(base), "subscript pointer base", n));
    } else if (probe->kind == TypeKind::Struct && probe->class_def) {
        // Class-typed receiver: `try_member_operator` in the
        // resolver bails on TemplateId-typed receivers (e.g.
        // `std::array<int, 3>`), so `n.resolved_decl` may be
        // unset. Mirror lower_call_expr's member-access path —
        // find `operator[]` by name on the receiver's class.
        bool ambig = false;
        Function* method = resolve_member_call_target_pinned(n, probe->class_def);
        if (!method) {
            method = find_method(probe->class_def, "operator[]", ambig,
                                 operand_receiver_is_const(n), 1,
                                 ast_receiver_is_rvalue(*n.children[0]));
        }
        if (!method && ambig) method = repick_subscript(*probe->class_def);
        if (method) {
            // #2713 — the operand was lowered above before any
            // `operator[]` was known, so a braced-init-list came back
            // without a target type; lower it again against the
            // picked operator's parameter.
            if (n.children[1]->kind == NodeKind::InitList) {
                idx = lower_index(*n.children[1], *method,
                                  method->is_static ? 0u : 1u);
                if (!idx) {
                    return placeholder(n, "subscript: child didn't lower");
                }
            }
            // #692 — see the static branch on the resolved-target path.
            if (method->is_static) {
                TypePtr spt = (!method->params.empty() && method->params[0])
                                  ? method->params[0]->type : TypePtr{};
                maybe_convert_arg_via_ctor(idx, spt, *n.children[1],
                                           /*bind_reference=*/true,
                                           /*allow_class_arg=*/true,
                                           ConvInit::Copy,
                                           n.children[1].get(),
                                           InitCategory::AsWritten,
                                           method, 0);
                std::vector<IrNodePtr> one;
                one.push_back(pass_arg(std::move(idx), spt, *n.children[1],
                                       InitCategory::AsWritten, method, 0));
                return emit_static_subscript(*method, std::move(base),
                                             std::move(one));
            }
            base = materialize_if_class_prvalue(std::move(base), n);
            // #267 — see the resolved-target path above.
            const TypePtr idx_pt2 = subscript_index_param_type(*method);
            maybe_convert_arg_via_ctor(idx, idx_pt2, *n.children[1],
                                       /*bind_reference=*/true,
                                       /*allow_class_arg=*/true,
                                       ConvInit::Copy, n.children[1].get(),
                                       InitCategory::AsWritten, method, 1);
            // D3 (lower_byval.cpp) — one funnel, as on the pinned
            // path above: `idx` reaches here UN-decayed (opsub), so
            // `pass_arg` binds a reference parameter to the operand
            // and copy-initialises a by-value class one from it.
            idx = pass_arg(std::move(idx), idx_pt2, *n.children[1],
                           InitCategory::AsWritten, method, 1);
            auto this_addr = make_node(IrKind::UnaryOp, n);
            this_addr->un_op = UnOp::AddrOf;
            if (base->type) {
                this_addr->type = module_->types.pointer_to(base->type);
            }
            this_addr->children.push_back(std::move(base));
            auto call = make_node(IrKind::Call, n);
            call->callee = method;
            call->type = method->return_type;
            mark_virtual_operator_call(*call, probe->class_def);
            call->children.push_back(std::move(this_addr));
            call->children.push_back(std::move(idx));
            return call;
        }
        (void)diagnose_class_operand(n, base->type);
        return placeholder(n, "subscript: base is not array or pointer");
    } else {
        if (idx) (void)diagnose_class_operand(n, idx->type);   // `n[b]`
        return placeholder(n, "subscript: base is not array or pointer");
    }
    idx = to_rvalue(std::move(idx));   // opsub — the built-in form only
    if (!idx) return placeholder(n, "subscript: child didn't lower");
    auto out = make_node(IrKind::Subscript, n);
    out->bool_value = index_first;
    out->type = elem_type;
    out->children.push_back(std::move(base));
    // #1050 B8 — the BUILT-IN subscript only: its index is integral, so a
    // by-address class here is a bitwise image, never an owner. Deliberately
    // NOT applied where `idx` is lowered (above): every `return` between here
    // and there is a CLASS receiver, whose `operator[]` may legitimately take
    // a by-address class BY VALUE or by const reference — `Box<int>::operator
    // [](const Key&)` is valid C++ and runs on this compiler, and decaying
    // before that branch turned it into a Placeholder (B8 review round 2).
    // The class legs route `idx` through `pass_arg`, which is the funnel.
    // #1150 — the index of a built-in subscript is converted to an
    // integral type ([expr.sub]), which a CLASS index reaches only
    // through its conversion function. Before `decay`, so a class that
    // HAS one is converted and only a class with NONE is refused.
    // Of several, the best is the one to `std::ptrdiff_t` ([over.built]).
    if (idx && idx->type && idx->type->kind == TypeKind::Struct) {
        std::array<TypePtr, 2> chosen{};
        const std::size_t at = index_first ? 0 : 1;
        if (class_operands_convert_for_builtin(n, &chosen) && chosen[at])
            idx = apply_user_conversion(std::move(idx), chosen[at], n, ConvInit::Copy, n.children[at].get());
    }
    idx = contextual_convert(std::move(idx), BuiltinOperand::Integral,
                             "built-in subscript index", n);
    out->children.push_back(decay(std::move(idx), "built-in subscript index", n));
    return out;
}

namespace {

// #530 — tell an ARITY-DEAD member call apart from a genuine tie.
// [P2] SoftArityFilter deliberately keeps the whole same-name set when
// arity filtering would empty it, so a call whose argument count fits
// no overload reaches `pick_by_const` with several candidates and comes
// back tagged ambiguous. Reporting that as "non-virtual inheritance
// yields multiple subobjects" — on `deque<int>`, a class with no bases
// at all — cost a full mis-directed investigation.
//
// One-sided like the validator family: answer true only when EVERY
// same-name method has a readable, pack-free, non-variadic parameter
// list and all of them reject this argument count.
bool no_overload_accepts_arity(const Class& cls, std::string_view name,
                               int call_arg_count) {
    if (call_arg_count < 0) return false;
    const auto argc = static_cast<std::size_t>(call_arg_count);
    bool any = false;
    for (const Function* m : cls.methods) {
        if (!m || m->name != name) continue;
        any = true;
        const Node* ast = m->ast_back;
        if (!ast
            || (ast->kind != NodeKind::FuncDef
                && ast->kind != NodeKind::FuncDecl)) {
            return false;
        }
        // `arity_window` counts ParamDecls only, so a trailing `, ...`
        // would silently look like a closed window.
        if (ast->children.size() >= 3 && ast->children[2]) {
            for (const auto& pd : ast->children[2]->children) {
                if (pd && pd->kind == NodeKind::VariadicEllipsis) return false;
            }
        }
        const std::optional<callable_select::ArityWindow> w =
            callable_select::arity_window(ast);
        if (!w || w->has_pack) return false;
        if (argc >= w->required && argc <= w->total) return false;
    }
    return any;
}

}  // namespace

void Lowerer::emit_ambiguous_member(const Node& src, const Class& cls,
                           std::string_view name,
                           int call_arg_count) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(src.start_loc.line);
    loc.column = static_cast<std::uint32_t>(src.start_loc.column);
    if (no_overload_accepts_arity(cls, name, call_arg_count)) {
        // The PRE-segment arity validator reaches the same verdict from
        // the source AST whenever it can pin the receiver down, and its
        // message names the class as written rather than as
        // instantiated. Do not restate it. #530.
        if (diag_.has_error_at(loc)) return;
        diag_.error(loc, "no member '" + std::string(cls.name) + "::"
                              + std::string(name) + "' overload accepts "
                              + std::to_string(call_arg_count)
                              + " argument(s)");
        return;
    }
    diag_.error(loc, "ambiguous member '" + std::string(name)
                          + "' in '" + std::string(cls.name)
                          + "' — non-virtual inheritance yields"
                            " multiple subobjects");
}

}  // namespace detail
}  // namespace ir
