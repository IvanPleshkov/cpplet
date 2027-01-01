#include "ir/lower_internal.h"
#include "ir/object_init.h"
#include "ir/callable_select.h"
#include "semantics/overload_internal.h"
#include "semantics/default_args.h"
#include "semantics/aggregate.h"
#include "semantics/value_category.h"
#include "semantics/instantiate.h"
#include "semantics/constraint.h"
#include "semantics/resolve_auto.h"
#include "semantics/specialize.h"
#include "semantics/overload.h"
#include "semantics/resolver.h"
#include "semantics/intrinsics.h"
#include "semantics/fold_constants.h"
#include "semantics/validate_member_access.h"
#include <algorithm>
#include <functional>
#include <map>
#include <cstdio>
#include <cstdlib>

// Class-typed initialisation helpers.
//
// Bridges the AST shapes that bring a class into existence with the
// IR forms that represent them:
//
//   `T x;` / `T x(args);` / `T x{args};` / `T{args}` / `T(args)` —
//     route through `build_class_ctor_call_block` /
//     `build_class_brace_init_block` when a user-declared ctor
//     matches; otherwise fall back to `lower_class_construct`'s
//     aggregate-init Construct.
//
//   `initializer_list<T> il = {a, b, c};` / forwarding to a
//     `T(initializer_list<E>)` ctor — handled by the trio of
//     `build_il_*_block` helpers (var-decl, call-arg, ctor-call).
//
//   Constructor selection — `pick_constructor` (arity-only +
//     arg-type-aware overloads; both delegate to callable_select,
//     #471), `pick_il_constructor`. Member-template ctor
//     instantiation fallback — `try_instantiate_ctor_template`
//     (CB-72).

namespace ir {
namespace detail {

namespace {

// #1125 — "does this element ALREADY denote an object of the base
// slot's class?", the question both base-subobject arms (the
// declaration route in `lower_class_construct_with_bases` and the
// statement route in `emit_class_aggregate_assigns`) ask right after the
// ownership funnel, and the question that decides between "store the
// element INTO the base subobject" and brace ELISION
// ([dcl.init.aggr]/15, which hands the element to the base's own
// FIRST element instead).
//
// Both arms used to read `probe->type->kind == TypeKind::Struct`
// directly. That is the funnel's OUTPUT type, and the funnel only
// rewrites the value when the class is passed BY ADDRESS: for a
// trivially-copyable base it DECLINES and `OwnedValue::as_value`
// merely wraps the node in `LValueToRValue`, which copies the
// operand's type verbatim (lower_internal.h `to_rvalue`). So an
// element that is a REFERENCE to the base — `Guard gd{std::move(bb),
// 7}`, or a plain lvalue arriving through a `const Base&` parameter —
// stayed `(Reference (Struct Base))`, failed the `->kind` test and was
// brace-ELIDED: the whole base image landed in the base's first
// scalar member, every later element shifted by one subobject and the
// last one was never written (`gd.q == 7`, `gd.tag` untouched).
//
// C1's `class_of_operand` (require_typed.h) is the three-valued form
// of exactly this question and peels the reference for us. It also
// answers `Yes` through a POINTER, which at a base slot is a
// different thing entirely — a `Base*` element is not a `Base`
// object — so the pointer leg is excluded here and keeps the elision
// route it has always taken. `Unknown` likewise keeps its old answer:
// the caller's `require_typed` guard right below is what speaks for
// an untyped element.
bool probe_denotes_base_object(const IrNode& probe, TypePtr slot_type) {
    if (!probe.type || !slot_type || !slot_type->class_def) return false;
    if (probe.type->kind == TypeKind::Pointer) return false;
    const ClassOf co = class_of_operand(probe);
    return co.answer == ClassAnswer::Yes && co.cls == slot_type->class_def;
}

bool class_reaches_base(const Class* derived, const Class* base) {
    if (!derived || !base) return false;
    if (derived == base) return true;
    for (const Class* b : derived->bases) {
        if (class_reaches_base(b, base)) return true;
    }
    for (const Class* b : derived->virtual_subobjects) {
        if (b == base) return true;
    }
    return false;
}

// #1245 — the base slot's SECOND question, and the one the #1051 C5
// gate was never asking. `probe_denotes_base_object` above answers "is
// this element the base object?"; when it is not, the caller falls into
// brace ELISION ([dcl.init.aggr]/15), which hands the element to the
// base's OWN first element. The C5 guard between them asks
// `require_typed` — "the element HAS a type" — which is a different
// question and answers null for any typed value, so a TYPED class value
// of a class unrelated to the base fell straight through and was
// written BITWISE into the base's first scalar, shifting every later
// element by one subobject:
//
//     struct Other { int q; int r; };  Other g{9, 8};
//     struct Base  { int a; int b; };  struct D : Base { int c; };
//     D d{g, 5};        // clang: no viable conversion from 'Other' to 'int'
//
// ran silently and left `d.c` unwritten. This predicate says so.
//
// ONE-SIDED on purpose — silence is not validity. It fires only where
// no conversion cpplet has yet to model could make the program
// well-formed:
//   * the element's class must be PINNED (`ClassAnswer::Yes` through a
//     NON-pointer: `class_of_operand` answers Yes through a `Base*`
//     too, and a pointer at a base slot is a different question that
//     keeps its old route), and must be neither the base nor DERIVED
//     from it — slicing a derived source into a base slot is legal and
//     the funnel above has already sliced it (#1013).
//   * it must declare no IMPLICIT conversion FUNCTION at all.
//     `operator Base()` and `operator int()` are both legal paths — to
//     the base itself and to the first member's type — that the
//     lowerer does not apply at this slot yet; both run WRONG today
//     and turning them into REJECTIONS is not this arm's business. An
//     EXPLICIT one is not a path at all: an aggregate element is
//     COPY-initialised and [over.match.copy]/1 keeps explicit
//     conversion functions out of that candidate set, which is what
//     lets the issue's own `std::function<std::string()>` (whose only
//     conversion function is `explicit operator bool`) be refused.
//     `is_explicit` defaults to FALSE, so a shape whose modifier list
//     never reached the IR stays silent — the safe direction.
//   * the base must be an AGGREGATE, so elision is the rule that
//     actually applies: a non-aggregate base is copy-initialised
//     through the converting funnel above (#1039/#1042), whose decline
//     may be a modelling gap rather than a verdict.
//   * the base's first element must exist and be neither a class nor
//     an ARRAY: a class first member can legitimately convert through
//     its own converting constructor when the elision arm below lowers
//     it, an array is a SUBAGGREGATE that elision recurses into rather
//     than a slot this test describes, and an EMPTY base consumes zero
//     elements, so the element is not really at this slot at all.
bool base_slot_element_cannot_elide(const IrNode& probe, TypePtr slot_type) {
    if (!probe.type || !slot_type || !slot_type->class_def) return false;
    if (probe.type->kind == TypeKind::Pointer) return false;
    const ClassOf co = class_of_operand(probe);
    if (co.answer != ClassAnswer::Yes || !co.cls) return false;
    Class* base_cls = slot_type->class_def;
    if (class_reaches_base(co.cls, base_cls)) return false;
    for (const Function* m : co.cls->methods) {
        if (m && !m->is_explicit && m->name.rfind("operator ", 0) == 0) {
            return false;
        }
    }
    if (callable_select::class_declares_conversion_template(co.cls)) {
        return false;
    }
    if (base_cls->aggregate_verdict != 1) return false;
    if (base_cls->fields.empty()) return false;
    TypePtr first = base_cls->fields[0].type;
    if (!first || first->kind == TypeKind::Struct
        || first->kind == TypeKind::Array) {
        return false;
    }
    return true;
}

std::string base_slot_refusal_reason(const IrNode& probe, TypePtr slot_type) {
    std::string r("base subobject of ");
    r.append(slot_type->class_def->name);
    r.append(": a value of class ");
    r.append(class_of_operand(probe).cls->name);
    r.append(" is neither that base nor derived from it");
    return r;
}

}  // namespace

value_category::MemberProof Lowerer::member_proof_of(const IrNode* v, const Node& e) const {
    const value_category::MemberProof lowered = lowered_member_proof(v);
    if (!value_category::has_category_of_operands(e)) return lowered;
    const auto is_chain = [](const Node& n) {
        return n.kind == NodeKind::MemberAccess || n.kind == NodeKind::SubscriptExpr;
    };
    const auto bare = [](const Node* n) {
        while (n->kind == NodeKind::ParenExpr && !n->children.empty() && n->children[0])
            n = n->children[0].get();
        return n;
    };
    // The shape rules follow members and elements down to a name, a call or a cast. They
    // do not read a category or a `const` through a conditional, a comma or `.*`, and take
    // a `mutable` member of a const object for const.
    const Node* root = bare(&e);
    const bool chain = is_chain(*root);
    while (is_chain(*root) && !root->children.empty() && root->children[0])
        root = bare(root->children[0].get());
    const bool is_mutable = v && v->kind == IrKind::FieldAccess && v->class_ref
        && v->field_index < v->class_ref->fields.size()
        && v->class_ref->fields[v->field_index].is_mutable;
    if (lowered != value_category::MemberProof::Unknown && chain && !is_mutable
        && !value_category::has_category_of_operands(*root)) {
        return lowered;
    }
    NodePtr type = infer_operand_type(e, st_, current_scope_, st_.instance_registry());
    if (!type || argument_value_category(e, type.get(), st_, current_scope_)
                     != refbind::Category::XValue) {
        return lowered;
    }
    const Node* t = type.get();
    if (t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
    // A `const` one binds no `T&&` ([dcl.init.ref]/5): a copy, as for a const member below.
    const bool is_const = value_category::is_const_qualified_type(t, [this](const Node& tid) -> NodePtr {
        return try_reduce_alias_template_id(tid, st_);
    });
    return is_const ? value_category::MemberProof::Unknown : value_category::MemberProof::ProvenXValue;
}

value_category::MemberProof Lowerer::lowered_member_proof(const IrNode* v) const {
    // See the declaration. The walk follows an `ExprBlock` / `Block`
    // tail because [expr.comma]/1 makes the block ITS tail — which is
    // exactly the shape `sequence_discarded` builds for [expr.ref]/3's
    // evaluated-and-discarded object expression, and the shape a
    // static member therefore arrives in.
    int hops = 0;
    while (v && (v->kind == IrKind::ExprBlock || v->kind == IrKind::Block)
           && !v->children.empty() && v->children.back() && ++hops < 8) {
        v = v->children.back().get();
    }
    // #2913 — an ELEMENT of an array data member (`std::move(s).arr[0]`,
    // `std::move(s).grid[0][1]`; [expr.sub]/2: a subscript of an array
    // operand has that operand's category): the proof is the array
    // member's, and the classifier's SubscriptExpr arm hands it to the
    // subscript's first operand. Every link must subscript an ARRAY (a
    // pointer's element is always an lvalue) written as the subscript's
    // FIRST operand (not `0[a]`, whose first operand is the index), down
    // to the `FieldAccess` of the member itself; anything else is
    // `Unknown`, the historical lvalue.
    if (v && v->kind == IrKind::Subscript) {
        for (int links = 0; v && v->kind == IrKind::Subscript; ++links) {
            const IrNode* arr =
                v->children.empty() ? nullptr : v->children[0].get();
            const Node* sub = v->ast_back;
            if (links >= 16 || !arr || !arr->type
                || arr->type->kind != TypeKind::Array || !sub
                || sub->kind != NodeKind::SubscriptExpr
                || sub->children.empty() || !sub->children[0]) {
                return value_category::MemberProof::Unknown;
            }
            const Node* base = sub->children[0].get();
            while (base->kind == NodeKind::ParenExpr
                   && !base->children.empty() && base->children[0]) {
                base = base->children[0].get();
            }
            if (base != arr->ast_back) {
                return value_category::MemberProof::Unknown;
            }
            v = arr;
        }
        if (!v || v->kind != IrKind::FieldAccess) {
            return value_category::MemberProof::Unknown;
        }
    }
    if (!v || v->kind != IrKind::FieldAccess) {
        return value_category::MemberProof::Unknown;
    }
    if (v->type && v->type->kind == TypeKind::Reference) {
        return value_category::MemberProof::Unknown;
    }
    // #1129 round 4 — a CONST data member. [expr.ref]/6 still makes the
    // access an xvalue when the object is an rvalue, but the xvalue is
    // a CONST one, and [dcl.init.ref]/5 then leaves `const T&` as its
    // only viable binding — so the answer is a copy, which is exactly
    // what `Unknown` (the historical lvalue reading) already produces
    // through BOTH halves of the classifier. Answering `Unknown` here
    // rather than teaching the const half a second time is what keeps
    // the two halves from drifting: one bit, one place, and a member
    // this predicate cannot see through never widens.
    if (v->class_ref && v->field_index < v->class_ref->fields.size()
        && v->class_ref->fields[v->field_index].is_const) {
        return value_category::MemberProof::Unknown;
    }
    // #1506 — the DEPTH half. `static_cast<S&&>(s).n.m` is an xvalue by
    // [expr.ref]/6.2 applied at BOTH hops, but the classifier can only
    // apply the paragraph at a hop it has a proof for, and the AST-side
    // recursion has none. So count the further hops HERE, where the
    // links are visible: each nested `.` access lowers to a
    // `FieldAccess` over `&object`, so peel the `AddrOf` and ask the
    // same two questions of the next link, one proven hop each.
    // The count is a BOUND the recursion spends (`MemberProof::nested`),
    // never a blanket licence: an object the walk cannot see through
    // (the `GlobalRef` of a static member, an `ExprBlock`, a `Deref`, a
    // `Call`) simply stops the counting, so the AST hop standing on it
    // is asked as `Unknown` and reads as the conservative lvalue — a
    // copy. Counting the whole chain instead (round 1 of #1506) moved
    // out of a static-storage object: `struct S { static N sn; };
    // static_cast<S&&>(s).sn.m` is ONE IR link under TWO AST hops.
    const IrNode* obj = v->children.empty() ? nullptr : v->children[0].get();
    int hops_proven = 0;
    for (int links = 0; obj && links < 16; ++links) {
        if (obj->kind == IrKind::UnaryOp && obj->un_op == UnOp::AddrOf) {
            obj = obj->children.empty() ? nullptr : obj->children[0].get();
            continue;                       // an address, not a hop
        }
        if (obj->kind != IrKind::FieldAccess) break;
        if (obj->type && obj->type->kind == TypeKind::Reference) break;
        const Field* fld =
            (obj->class_ref
             && obj->field_index < obj->class_ref->fields.size())
                ? &obj->class_ref->fields[obj->field_index]
                : nullptr;
        if (!fld || fld->is_const) break;
        // A BASE subobject access is a `FieldAccess` the LOWERING
        // inserts (the field is named after the base class and typed as
        // it) — it costs an IR link but no source `.` hop, and the
        // recursion spends hops in AST hops. Walk through it without
        // crediting one; the reverse mistake would hand the recursion a
        // spare hop to spend on an object expression nothing proved.
        const bool base_link = fld->type && fld->type->kind == TypeKind::Struct
                               && fld->type->class_def
                               && fld->type->class_def->name == fld->name
                               // (`struct W { N N; }` names a member so, too.)
                               && std::find(obj->class_ref->bases.begin(), obj->class_ref->bases.end(),
                                            fld->type->class_def) != obj->class_ref->bases.end();
        if (!base_link) ++hops_proven;
        obj = obj->children.empty() ? nullptr : obj->children[0].get();
    }
    return {value_category::MemberProof::PlainDataMember, hops_proven};
}

TypePtr Lowerer::ctor_pick_arg_type(const Node& arg_ast, TypePtr ir_type,
                                    value_category::MemberProof proof) {
    // #3114 — a string literal is an lvalue of ARRAY type
    // ([expr.prim.literal]/1, [lex.string]/10); its IR operand is the
    // decayed `StringConst : Pointer(charT)`. A constructor template
    // `template<class U> P(U&&)` deduces `U = const char (&)[N]` from
    // it, and the scorer must see the array to rank that parameter as
    // the identity binding it is (`pass_arg` binds it, #1696); a
    // pointer parameter takes it through [conv.array]
    // (`ctor_param_score`).
    if (arg_ast.kind == NodeKind::StringLit && ir_type
        && ir_type->kind == TypeKind::Pointer && ir_type->pointee
        && ir_type->pointee->kind == TypeKind::Int) {
        return module_->types.array_of(
            ir_type->pointee,
            static_cast<std::uint32_t>(
                string_lit_units(module_->target.info, arg_ast) + 1));
    }
    // Structural lvalue test on the ARGUMENT AST, shared with the
    // semantics side (#526). The private copy this used to keep
    // lacked the CallExpr and cast cases, so `S a(get());` with
    // `S& get()` classified the argument as a prvalue and picked the
    // MOVE ctor where [expr.call]/14 requires the copy.
    if (ir_type
        && ir_type->kind == TypeKind::Reference
        && ir_type->pointee
        && value_category::is_lvalue_expr_shape(arg_ast, proof)) {
        return ir_type->pointee;
    }
    // #648 — the CONST rvalue. `pick_constructor`'s convention reads a
    // `Reference` arg type as "this argument is an xvalue, prefer the
    // move ctor", but [dcl.init.ref]/5 lets an `S&&` parameter bind
    // only a NON-const rvalue: binding `const S&&` to it would drop
    // const, so the only viable candidate is `S(const S&)` (a const
    // lvalue ref binds any rvalue). That is exactly why `std::move` on
    // a const object silently copies. Drop the xvalue signal so the
    // copy ctor scores above the move ctor; without it, cpplet moved
    // out of a const object — mutating through const and double-freeing
    // in ownership types.
    //
    // #793 — the same rule reached through `std::move`. `#648` only
    // ever fired on a return type that spells its const where the
    // walk looks (`const S&&` written out, or a `static_cast<const
    // S&&>`); `std::move`'s instantiated return type is
    // `remove_reference_t<const S&>&&`, whose const hides inside the
    // alias argument. IR types carry NO cv-qualification at all, so
    // `ir_type` cannot answer it either — the const is visible only
    // on the AST, and only after the alias is reduced. Hand the
    // classifier the reduction engine (`try_reduce_alias_template_id`,
    // the same one the canonical-name hook uses) rather than letting
    // it grow a private copy: [P8] keeps ONE classifier, and this
    // keeps ONE alias reducer behind it. Driving that reducer from
    // the IR phase is already established — `lower_type.cpp:2267`
    // builds the same `alias_reduce_hook(st_)` for its spelling
    // path (CB-212). It is read-only: it deep-copies its input,
    // substitutes, and consults `select_specialization`; nothing is
    // registered or materialised, so calling it here cannot perturb
    // the instantiation state lowering is walking.
    if (ir_type
        && ir_type->kind == TypeKind::Reference
        && ir_type->pointee
        && !value_category::is_lvalue_expr_shape(arg_ast, proof)
        && value_category::is_const_qualified_expr_shape(
               arg_ast,
               [this](const Node& tid) -> NodePtr {
                   return try_reduce_alias_template_id(tid, st_);
               },
               // #1129 round 3 — the SAME proof as the category read
               // above. The two halves of [expr.ref]/6 must move
               // together: making the access an xvalue without letting
               // the const veto see through it moves out of a live
               // const object.
               proof)) {
        return ir_type->pointee;
    }
    // #592 — the reverse direction. `pick_constructor`'s convention
    // reads a bare (non-Reference) Struct arg type as "this argument
    // is an lvalue", but a by-value call result (`f()` returning `M`
    // by value) is a PRVALUE and lowers to that same bare Struct type
    // — nothing marks it as an xvalue the way `static_cast<T&&>(x)`
    // does. Left unpromoted, `M m(f());` scored the deleted copy ctor
    // above the move ctor. Promote such args to the Reference signal
    // so the move ctor wins.
    //
    // #1129 round 3 — with the SAME const veto the branch above carries,
    // for the same reason [dcl.init.ref]/5 gives: `C&&` binds only a
    // NON-const rvalue, so a const one has `const C&` as its only viable
    // candidate and clang copies. The veto was unreachable from here
    // while every member access read as an lvalue; the moment
    // [expr.ref]/6 makes `makeCW(5).m` / `static_cast<const W&&>(q).m`
    // an xvalue, this promotion is what hands a MOVE the const object
    // (the mem-initializer route reaches `pick_constructor` through
    // here, not through the funnel's synthesized `T&&` probe — which is
    // why `sink(static_cast<const W&&>(cw).m)` was already right and
    // `G(const W& q) : c(static_cast<const W&&>(q).m)` was not).
    //
    // It reaches a plain const prvalue too — `const M f(); M m(f());`.
    // MEASURED, not assumed (run/local/1129/celide.in): clang runs NO
    // constructor there ([dcl.init]/16.6.1 guaranteed elision), cpplet
    // before this ran the MOVE and now runs the COPY. All three differ,
    // the program stays valid either way, and the copy is the one of
    // cpplet's two answers [dcl.init.ref]/5 permits — `M&&` cannot bind
    // a const rvalue. The elision cpplet is missing at this site is a
    // separate gap (the same one p5 names for a mem-initializer), not
    // something this veto can supply.
    if (ir_type
        && ir_type->kind == TypeKind::Struct
        && !value_category::is_lvalue_expr_shape(arg_ast, proof)
        && !value_category::is_const_qualified_expr_shape(
               arg_ast,
               [this](const Node& tid) -> NodePtr {
                   return try_reduce_alias_template_id(tid, st_);
               },
               proof)) {
        // Not merely "a reference" any more: a prvalue argument is an
        // RVALUE reference for ranking purposes, which is what makes
        // the move ctor win on its own merits instead of on the
        // reference-vs-value tiebreak this used to lean on.
        return module_->types.reference_to(ir_type, RefKind::RValue);
    }
    return ir_type;
}

// Can `argc` supplied args reach every one of `m`'s params — either
// because the arity is exact, or because each unsupplied trailing
// param carries a default argument? The defaults live on the ctor's
// AST ParamDecls, which is also the only place
// `append_ctor_default_args` can read them back from, so the two
// agree by construction: whenever this says yes, the call it builds
// is complete.
static bool ctor_defaults_cover(const Function* m, std::size_t argc) {
    return m && callable_select::ctor_accepts_arity(*m, argc);
}

// A brace list initialising a class-typed member picks a real
// constructor when the member's class has a user-declared ctor the
// list's element count can reach ([dcl.init.aggr]/4.2 copy-initialises
// the member, it does not decompose it). The block builders answer
// that with `emit_member_ctor_call`; the rvalue `Construct` path has
// no place to put a call statement, so it still bails. The implicit
// copy/move ctors #466 synthesizes take the class itself and must not
// count: counting them would reject every single-element nested brace.
std::vector<Function*> ctors_accepting(const Class* c, std::size_t argc) {
    std::vector<Function*> out;
    if (!c) return out;
    for (Function* m : c->methods) {
        if (!m->is_constructor || m->owning_class != c) continue;
        if (!ctor_defaults_cover(m, argc)) continue;
        if (argc == 1 && m->params.size() >= 2) {
            TypePtr pt = m->params[1] ? m->params[1]->type : nullptr;
            while (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
            if (pt && pt->kind == TypeKind::Struct
                && pt->class_def == c) continue;        // copy / move ctor
        }
        out.push_back(m);
    }
    return out;
}

bool class_needs_ctor_call(Class* c, std::size_t argc) {
    return !ctors_accepting(c, argc).empty();
}

// #2431 — [dcl.init.aggr]/5: an element with no initializer-clause is
// initialised from its default member initializer or, failing that,
// copy-initialised from `{}`. For a scalar that is zero and for an
// aggregate free of constructors the executor's value-initialisation
// (`assemble_construct`), so no IR is needed; it IS needed where `{}`
// runs a constructor: a class whose default constructor must run, an
// array of one, an aggregate one of whose members (with no default
// member initializer) is such, or whose default member initializer may
// extend the life of a temporary to its own.
bool Lowerer::omitted_element_needs_init(TypePtr t, int depth) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    if (!t || t->kind != TypeKind::Struct || !t->class_def || depth > 32) return false;
    Class* c = t->class_def;
    if (c->aggregate_verdict
        != static_cast<signed char>(semantics::AggregateVerdict::Aggregate))
        return empty_list_runs_ctor(c);
    if (empty_list_builds_elements(c)) return true;
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        // (A base is an element as well.)
        if (i >= c->field_origin.size()) continue;
        if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0) continue;
        if (i < c->field_init_ast.size() && c->field_init_ast[i]) continue;
        if (omitted_element_needs_init(c->fields[i].type, depth + 1)) return true;
    }
    return false;
}

static bool names_this(const Node& n) {
    return n.kind == NodeKind::ThisExpr
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_this(*c); });
}

// Contract in lower_internal.h.
bool list_is_aggregate_elements(const Class* cls, const Node& list) {
    if (!cls || !cls->is_aggregate() || list.kind != NodeKind::InitList) return false;
    std::size_t clauses = 0;
    bool elements = false;
    for (const auto& c : list.children) {
        if (!c) continue;
        elements = ++clauses > 1 || c->kind == NodeKind::DesignatedInit || c->kind == NodeKind::InitList;
        if (elements) break;
    }
    return elements;
}

// Contract in lower_internal.h.
bool default_initializer_names_this(const Class* c, int depth) {
    if (!c || depth > 8) return true;
    for (const Node* init : c->field_init_ast)
        if (init && names_this(*init)) return true;
    for (const auto& f : c->fields) {
        TypePtr t = f.type;
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        if (t && t->kind == TypeKind::Struct && t->class_def
            && default_initializer_names_this(t->class_def, depth + 1))
            return true;
    }
    return std::any_of(c->bases.begin(), c->bases.end(), [depth](const Class* b) {
        return default_initializer_names_this(b, depth + 1);
    });
}

bool Lowerer::empty_list_extends_temps(const Class* c) {
    if (!c || !c->is_aggregate() || default_initializer_names_this(c)) return false;
    for (std::size_t i = 0; i < c->fields.size() && i < c->field_init_ast.size(); ++i)
        if (c->field_init_ast[i] && i < c->field_origin.size() && c->field_origin[i] == c
            && type_may_hold_binding(c->fields[i].type))
            return true;
    return false;
}

bool Lowerer::empty_list_builds_elements(const Class* c, int depth) {
    if (empty_list_extends_temps(c)) return true;
    if (!c || !c->is_aggregate() || depth > 32) return false;
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        // (A base is an element as well.)
        if (i >= c->field_origin.size()) continue;
        if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0) continue;
        if (i < c->field_init_ast.size() && c->field_init_ast[i]) continue;
        TypePtr t = c->fields[i].type;
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        Class* k = t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
        if (!k) continue;
        Class* il_cls = nullptr;
        if (k->is_aggregate() ? empty_list_builds_elements(k, depth + 1)
                              : !has_default_ctor(k) && pick_il_constructor(k, il_cls))
            return true;
    }
    return false;
}

bool Lowerer::empty_list_runs_ctor(Class* c) {
    if (empty_list_builds_elements(c)) return false;
    Class* il_cls = nullptr;
    return has_default_ctor(c) || pick_il_constructor(c, il_cls);
}

bool Lowerer::has_default_ctor(Class* c) {
    return class_needs_ctor_call(c, 0)
        || (c && c->ast_back && callable_select::class_declares_ctor_template(c)
            && default_ctor_or_template(c, *c->ast_back));
}

// The value of such an element (`omitted_element_needs_init`): `T{}` of
// its class — the default constructor for a class with one, the
// aggregate initialisation from an empty list (recursively the same
// rule) for an aggregate — and for an array every element so. Null when
// a builder declines (the caller declines with it).
IrNodePtr Lowerer::build_omitted_element(TypePtr t, const Node& site) {
    if (!t) return nullptr;
    auto empty = std::make_unique<Node>();
    empty->kind = NodeKind::InitList;
    empty->start_loc = site.start_loc;
    empty->end_loc = site.end_loc;
    empty->tu_index = site.tu_index;
    const Node& list = own_synth_node(std::move(empty));
    if (t->kind == TypeKind::Array) {
        if (t->array.size <= 0) return nullptr;
        auto arr = make_node(IrKind::Construct, list);
        arr->type = t;
        arr->class_ref = nullptr;
        for (std::int64_t i = 0; i < t->array.size; ++i) {
            IrNodePtr e = build_omitted_element(t->array.elem, site);
            if (!e) return nullptr;
            arr->children.push_back(std::move(e));
        }
        return arr;
    }
    if (t->kind != TypeKind::Struct || !t->class_def) return nullptr;
    Class* c = t->class_def;
    if (c->aggregate_verdict
        == static_cast<signed char>(semantics::AggregateVerdict::Aggregate))
        return lower_class_construct(list, c, t);
    // Through the element funnel like a spelled `C()` element: the
    // aggregate's element becomes the object's sole owner (its temp's
    // full-expression destruction is revoked, #1042).
    IrNodePtr built = build_class_init_prvalue(site, list, t, /*allow_il_ctor=*/true);
    if (!built) return nullptr;
    return own_aggregate_element(std::move(built), t, list);
}

// See declaration in lower_internal.h.
bool Lowerer::list_init_needs_call(Class* c, const Node& init_list) {
    if (!c || list_is_aggregate_elements(c, init_list)) return false;
    if (init_list.children.empty() && empty_list_builds_elements(c)) return false;
    if (init_list.children.empty() ? has_default_ctor(c) : class_needs_ctor_call(c, init_list.children.size()))
        return true;
    // A constructor template is not among the methods before it is used.
    if (!init_list.children.empty() && class_has_declared_ctor(c)
        && callable_select::class_declares_ctor_template(c)) {
        std::size_t explicit_n = 0, plain_n = 0;
        callable_select::count_ctor_templates_by_explicitness(c, explicit_n, plain_n,
                                                              module_->target.info);
        if (plain_n > 0) return true;
    }
    // [over.match.list]/1 phase 1 — an `initializer_list` ctor is
    // considered before the arity question is asked at all.
    Class* il_cls = nullptr;
    return select_il_ctor(c, init_list, /*arg_types=*/nullptr, il_cls)
           != nullptr;
}

static bool is_list_constructor(const Function* m) {
    if (!m || !m->is_constructor || m->params.size() < 2 || !m->params[1]) return false;
    TypePtr p = m->params[1]->type;
    if (p && p->kind == TypeKind::Reference) p = p->pointee;
    return callable_select::is_initializer_list_type(p);
}
static bool has_list_constructor(const Class* c) {
    return std::any_of(c->methods.begin(), c->methods.end(), is_list_constructor);
}

bool class_has_declared_ctor(const Class* c) {
    return c && c->aggregate_verdict
                    == static_cast<signed char>(
                           semantics::AggregateVerdict::DeclaredCtor);
}

// #1278 — the ONE question every brace-list route has to ask before it
// decomposes anything: is `{…}` on this class CONSTRUCTOR SELECTION
// ([over.match.list]: phase 1 an `initializer_list` ctor, then phase 2
// every ctor by conversion rank) rather than the aggregate member-wise
// write? [dcl.init.aggr]/1 leg 1 answers it — a class with a
// user-declared constructor is not an aggregate — and the answer does
// not depend on WHERE the list sits: a declared object, a prvalue
// `T{…}`, a call argument, the return object of `return {…}`
// ([stmt.return]/2 + [dcl.init.list]/3), an assignment RHS, a default
// member initializer, a namespace-scope global.
//
// The two exemptions are #1271's, measured there and unchanged here
// (the long rationale is at the refusal in `lower_class_construct`,
// which asks THIS predicate so the condition has one spelling): an
// EMPTY list is value-initialisation ([dcl.init.list]/3.4), which the
// decomposition expresses correctly, and a list carrying a NESTED
// brace element is the #1051 untyped debt — no selector can score an
// element with no type, so blaming the program there would be wrong
// (of a class without an `initializer_list` constructor).
// A DESIGNATED element is deliberately NOT exempt: it is ill-formed on
// a non-aggregate, and every route already skips its ctor probe for
// that spelling ([dcl.init.aggr]/3), so it reaches the refusal exactly
// as it did before this predicate existed.
bool brace_list_is_ctor_selection(const Class* cls, const Node& init_list) {
    if (!class_has_declared_ctor(cls)) return false;
    std::size_t live = 0;
    bool nested = false;
    for (const auto& e : init_list.children) {
        if (!e) continue;
        nested = nested || e->kind == NodeKind::InitList;
        ++live;
    }
    // Where no constructor takes so many arguments, the type of an element
    // does not matter; nor does it for a class with a list constructor, which
    // was asked before, or for `T{{…}}` (`list_ctor_of_the_argument`).
    if (live == 0 || !nested) return live > 0;
    return live == 1 || has_list_constructor(cls)
        || (ctors_accepting(cls, live).empty()
            && !callable_select::class_declares_ctor_template(cls));
}

// The refusal both decomposition routes (the prvalue builder
// `lower_class_construct` and the block builder
// `emit_class_aggregate_assigns`) emit when the predicate above says
// yes and no constructor route claimed the list — one spelling, so the
// two routes cannot drift.
static std::string nonaggregate_refusal_reason(const Class* cls,
                                               const Node& init_list) {
    std::string why = "aggregate route on a class with constructors: '";
    why.append(cls->name.data(), cls->name.size());
    why += "' has a user-declared constructor, so the brace list of ";
    why += std::to_string(init_list.children.size());
    why += " element(s) is constructor overload resolution"
           " ([dcl.init.list]/3), not a member-wise write;"
           " no constructor claimed it here";
    return why;
}

// #1488 — see lower_internal.h. A stamped verdict past `Aggregate` is
// a proof (leg 1 `DeclaredCtor`, or a later leg); verdict 0 (unstamped)
// is not, so an unstamped class keeps the aggregate reading of braces.
bool direct_init_reaches_conversion_fn(const Class* cls, const Node& holder) {
    if (!cls) return false;
    if (holder.kind != NodeKind::InitList) return true;
    return class_has_declared_ctor(cls)
        || cls->aggregate_verdict
               > static_cast<signed char>(
                     semantics::AggregateVerdict::Aggregate);
}

// #882 — the ONE ctor a brace list of `argc` elements must run when
// type-based overload resolution could not pick one, or null when the
// answer is not forced. Deliberately narrow, because its whole job is
// to replace a SILENT positional field-write with a real call:
//
//   * the class must be a stamped NON-AGGREGATE — for an aggregate,
//     positional decomposition is the correct semantics, not a
//     fallback (verdict 0 = unstamped also declines: unknown is not
//     a licence to synthesize a call);
//   * exactly one ctor's arity window may accept `argc` — two or more
//     is a real overload-resolution question that arity alone cannot
//     answer, and guessing would be worse than today's behaviour;
//   * it must have a body a backend can enter, the same liveness test
//     `build_class_init_prvalue` applies to its own picks (a body-less
//     `= default` ctor would trap in the interp).
//
// Zero candidates is the ill-formed case `validate_aggregate_init`
// already rejects at compile time for the VarDecl spelling (#882
// step 4); here it simply declines and leaves the existing path alone.
// See declaration in lower_internal.h.
Function* sole_ctor_for_arity(Class* c, const Node& args, std::size_t argc) {
    if (!c || c->aggregate_verdict <= 1) return nullptr;
    std::vector<Function*> cands = ctors_accepting(c, argc);
    if (cands.size() != 1) return nullptr;
    // A list that is not empty may itself be the argument of an
    // initializer_list constructor, which comes first ([over.match.list]/1.1);
    // `{}` runs the default constructor ([dcl.init.list]/3.5), and in `V({1})`
    // the list is an argument like any other.
    if (argc > 0 && args.kind == NodeKind::InitList && has_list_constructor(c)) return nullptr;
    Function* ctor = cands.front();
    if (!ctor) return nullptr;
    if (ctor->ast_back) {
        const Node& cb = *ctor->ast_back;
        if ((cb.kind != NodeKind::CtorDef || cb.is_defaulted)
            && !ctor->body && !ctor->has_pending_definition) {
            return nullptr;
        }
    } else if (!ctor->body) {
        return nullptr;
    }
    return ctor;
}

// #882 — measurement-only trace of the aggregate-init gates. One line
// per POSITIONAL decomposition of a brace list, from both routes: the
// block builder (`emit_class_aggregate_assigns`) and the prvalue
// builder (`lower_class_construct`). `verdict` is the semantics
// aggregate predicate's answer stamped on the Class
// (`stamp_aggregate_verdicts`); any line whose verdict is not
// `aggregate` is a positional field-write into a NON-aggregate — the
// silent-wrong-code shape #882 exists to close. Routing still runs
// entirely on `class_needs_ctor_call`; this changes no behaviour.
// Silent by default: the golden protocol asserts on combined
// stdout+stderr, so the trace only speaks under `CPPLET_DBG_AGGR=1`.
// `decision` is what the gate DID: `positional` = the class's fields
// were written in declaration order, `ctor-call` = #882 step 5 forced
// the one arity-fitting constructor instead. A `positional` line whose
// verdict is not `aggregate` is the remaining exposure.
static void trace_aggregate_gate(const char* route, const Class* cls,
                                 std::size_t elems,
                                 const char* decision) {
    static const bool kDbg = std::getenv("CPPLET_DBG_AGGR") != nullptr;
    if (!kDbg || !cls) return;
    // Verdict 0 is "the stamp pass never reached this Class" (no
    // Declaration maps to it — synth closures, alias-reached
    // instances), NOT the predicate's NotAClass answer; the stamp
    // pass only ever stores real classifications.
    std::fprintf(stderr,
                 "aggr-gate route=%s class=%.*s verdict=%s elems=%zu"
                 " decision=%s\n",
                 route, static_cast<int>(cls->name.size()), cls->name.data(),
                 cls->aggregate_verdict == 0
                     ? "unstamped"
                     : semantics::aggregate_verdict_name(
                           static_cast<semantics::AggregateVerdict>(
                               cls->aggregate_verdict)),
                 elems, decision);
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::lower_default_element(Class* cls, std::size_t fi, const IrNode* object) {
    const Node* init = fi < cls->field_init_ast.size() ? cls->field_init_ast[fi] : nullptr;
    TypePtr ft = fi < cls->fields.size() ? cls->fields[fi].type : nullptr;
    if (!init || !ft || !cls->ast_back) return nullptr;
    // A synthetic receiver, not an object: what a sibling member is named
    // through, replaced by the object when that has a name here.
    Variable* self = mint_temp(module_->types.pointer_to(module_->types.struct_of(cls)), *init,
                               SlotPolicy::ModuleStatic,
                               TempSpec{"__aggr_minit_this_", /*numbered=*/true, /*is_temp=*/false});
    UnitScope nsdmi_unit(*this, UnitKey::nsdmi(cls, static_cast<int>(fi)), /*edge=*/true);
    Scope* saved_scope = current_scope_;
    Class* saved_cls = current_class_;
    Variable* saved_this = this_var_;
    current_scope_ = st_.scope_for(cls->ast_back);
    current_class_ = cls;
    this_var_ = self;
    const Node& list = il_object_list(*init, ft);
    IrNodePtr value;
    if (list.kind == NodeKind::InitList && ft->kind == TypeKind::Struct && ft->class_def
        && !callable_select::is_initializer_list_type(ft)
        && list_init_needs_call(ft->class_def, list)) {
        value = build_class_init_prvalue(list, list, ft, /*allow_il_ctor=*/true);
        if (value && value->kind != IrKind::Placeholder)
            value = own_aggregate_element(std::move(value), ft, list);
    } else {
        value = lower_aggregate_element(list, ft, spelled_field_type(cls, fi), destination_field_type(cls, fi));
    }
    current_scope_ = saved_scope;
    current_class_ = saved_cls;
    this_var_ = saved_this;
    if (!value || value->kind == IrKind::Placeholder) return nullptr;
    if (object ? !rebind_minit_receiver(value, self, *object, *init) : ir_uses_var(*value, self))
        return nullptr;
    return value;
}

// Contract in lower_internal.h.
void Lowerer::order_temps_by_element(std::size_t before, const std::vector<IrNodePtr>& values) {
    if (registered_temps() < before + 2) return;
    std::unordered_map<const Variable*, std::size_t> element_of;
    for (std::size_t s = 0; s < values.size(); ++s)
        if (values[s])
            for (const auto& [v, rank] : ir::objects_made_in(*values[s])) element_of.emplace(v, s);
    std::vector<Variable*>& temps = block_locals_.back();
    std::vector<std::size_t> places;
    std::vector<Variable*> ordered;
    for (std::size_t i = before; i < temps.size(); ++i) {
        if (!element_of.count(temps[i])) continue;
        places.push_back(i);
        ordered.push_back(temps[i]);
    }
    std::stable_sort(ordered.begin(), ordered.end(), [&](const Variable* a, const Variable* b) {
        return element_of.at(a) < element_of.at(b);
    });
    for (std::size_t i = 0; i < places.size(); ++i) temps[places[i]] = ordered[i];
}

// Contract in lower_internal.h.
void Lowerer::lower_omitted_elements_in_place(Class* cls, const std::vector<std::size_t>& fields,
                                              std::vector<IrNodePtr>& values) {
    const auto omitted = [&](std::size_t s) {
        const std::size_t fi = fields[s];
        return !values[s] && fi < cls->field_init_ast.size() && cls->field_init_ast[fi];
    };
    bool any = false;
    for (std::size_t s = 0; s < values.size() && !any; ++s)
        any = omitted(s) && type_may_hold_binding(cls->fields[fields[s]].type);
    if (!any) return;
    FullExprFrame tried(*this, FrameKind::Speculative);
    std::vector<IrNodePtr> built(values.size());
    std::vector<Variable*> temps;
    bool extends = false;
    for (std::size_t s = 0; s < values.size(); ++s) {
        if (!omitted(s)) continue;
        built[s] = lower_default_element(cls, fields[s], nullptr);
        // One that names `this` stays with the executor, which has the object.
        if (!built[s] && names_this(*cls->field_init_ast[fields[s]])) continue;
        if (!built[s]) { extends = false; break; }
        extends = element_extends_temps(*built[s], cls->fields[fields[s]].type, &temps) || extends;
    }
    if (!extends) return tried.drop();
    tried.commit();
    omitted_element_temps_.insert(temps.begin(), temps.end());
    for (std::size_t s = 0; s < values.size(); ++s)
        if (built[s]) values[s] = std::move(built[s]);
}

// Contract in lower_internal.h.
bool Lowerer::lvalue_conversion_template(Class* from, TypePtr ref, const Node* declared, const IrNode& object, const Node& e) {
    if (ref->pointee->kind != TypeKind::Struct
        || !callable_select::class_declares_conversion_template(from, 0, /*class_yielding_only=*/true)) return false;
    const bool is_const = ast_receiver_is_const(e);
    const int category = conversion_source_category(&object, e);
    const Function* const f = instantiate_class_conversion_template(
        from, ref->pointee, e, /*dst_bt=*/nullptr, /*dst_decl=*/nullptr, /*bound_to=*/{ref, declared},
        [&](const Function& m) { return !m.is_explicit && object_can_call(m, is_const, category); });
    return f && f->return_type && f->return_type->kind == TypeKind::Reference && !f->return_type->ref_is_rvalue;
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::bind_reference_member(const Node& init, TypePtr ref_t, const Node* decl_type) {
    IrNodePtr value = reference_list_temporary(init, ref_t, decl_type, init);
    if (!value) {
        value = lower_expr(init);
        // `R{4}` with `const S& s;` and `S(int)`: the reference binds an `S`
        // made from the clause ([dcl.init.ref]/5.4.1).
        // Or by a conversion function of the clause's class; one that returns a
        // reference is `bind_ref`'s, which binds its result (/5.1.2).
        TypePtr from = value ? value->type : nullptr;
        if (from && from->kind == TypeKind::Reference) from = from->pointee;
        const auto returns_ref = [](const Function* f) {
            return f->return_type && f->return_type->kind == TypeKind::Reference;
        };
        if (ref_t && from && from->kind == TypeKind::Struct && from->class_def) {
            const std::vector<Function*> fns =
                callable_select::conversion_functions_in_hierarchy(from->class_def);
            if (std::none_of(fns.begin(), fns.end(), returns_ref)
                && !lvalue_conversion_template(from->class_def, ref_t, decl_type, *value, init))
                value = convert_class_to_class(std::move(value), ref_t->pointee, init);
        }
        if (value && value->kind != IrKind::Placeholder)
            maybe_convert_arg_via_ctor(value, ref_t, init, /*bind_reference=*/true,
                                       /*allow_class_arg=*/true);
    }
    return bind_ref(std::move(value), ref_t, init, RefBind::Initialise, decl_type);
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::lower_list_element(const Node& val_ast, TypePtr target) {
    if (val_ast.kind != NodeKind::InitList || val_ast.children.empty()
        || !callable_select::is_initializer_list_type(target)
        || lone_element_is_object_of(val_ast, target))
        return nullptr;
    return to_rvalue(build_il_call_arg_block(val_ast, target));
}

// Lower ONE element of an aggregate initialiser against the
// destination member's type. A nested brace list needs that type in
// hand — plain `lower_expr` on an `InitList` has no target type and
// yields the "multi-element brace-init not yet supported"
// placeholder (#272).
IrNodePtr Lowerer::lower_aggregate_element(const Node& val_ast,
                                    TypePtr target, const Node* decl_type, const Node* destination) {
    if (!destination) destination = decl_type;
    // A REFERENCE member ([dcl.init.aggr]/4.3 binds it to the
    // element, it does not copy the referent). The slot stores a
    // `Value*` at the referent, so the element must yield its
    // ADDRESS — route through `bind_ref` exactly like the mem-init
    // path in lower_bodies.cpp does. Without this the proxy-reference
    // idiom (`BitRef{word, mask}` returned by `operator[]`) copied
    // `word`'s VALUE into the reference slot and every write through
    // the proxy landed in that copy — silently lost (#641).
    if (target && target->kind == TypeKind::Reference) {
        return bind_reference_member(val_ast, target, decl_type);
    }
    // #1205 — a string literal against an ARRAY member, on the value
    // route: `f(S{"abc"})` / `return S{"abc"};` / a namespace-scope
    // `S g{"abc"}` all build a `Construct` value list rather than
    // statements, so the literal has to become the element cells here
    // too. Without it `own_converted_aggregate_element` stored the
    // `StringConst` POINTER in the array slot.
    if (const Node* str_lit = string_lit_for_array_init(val_ast, target)) {
        return build_string_lit_array_value(*str_lit, target);
    }
    if (IrNodePtr list = lower_list_element(val_ast, target)) return list;
    if (val_ast.kind == NodeKind::InitList && target) {
        if (target->kind == TypeKind::Struct && target->class_def) {
            if (list_init_needs_call(target->class_def, val_ast)) {
                // #2635 — the element is copy-initialised from the list
                // ([dcl.init.aggr]/4.2), i.e. list-initialisation of the
                // member's class ([over.match.list] picks the constructor):
                // built as the element's own prvalue, the shape a spelled
                // `C{…}` element and an omitted one
                // (`build_omitted_element`, #2431) take, and handed to the
                // element funnel.
                IrNodePtr built = build_class_init_prvalue(
                    val_ast, val_ast, target, /*allow_il_ctor=*/true);
                if (!built || built->kind == IrKind::Placeholder) return nullptr;
                return own_aggregate_element(std::move(built), target, val_ast);
            }
            // (`{x}` with `x` of the class copies `x`: the element owns the copy.)
            return lone_element_is_object_of(val_ast, target)
                ? own_aggregate_element(lower_expr(*val_ast.children[0]), target, val_ast)
                : lower_class_construct(val_ast, target->class_def, target);
        }
        if (target->kind == TypeKind::Array) {
            auto arr = make_node(IrKind::Construct, val_ast);
            arr->type = target;
            arr->class_ref = nullptr;
            for (const auto& e : val_ast.children) {
                if (!e) continue;
                auto ev = lower_aggregate_element(*e, target->array.elem, /*array element: no reference*/ nullptr, destination);
                if (!ev) return nullptr;
                arr->children.push_back(std::move(ev));
            }
            // #2431 — the elements the list leaves out are copy-
            // initialised from `{}` ([dcl.init.aggr]/5.2); where that
            // runs a constructor each one is a child of its own.
            if (target->array.size > 0 && omitted_element_needs_init(target->array.elem)) {
                for (std::size_t i = arr->children.size();
                     i < static_cast<std::size_t>(target->array.size); ++i) {
                    IrNodePtr ev = build_omitted_element(target->array.elem, val_ast);
                    if (!ev) return nullptr;
                    arr->children.push_back(std::move(ev));
                }
            }
            return arr;
        }
        // #865 — an EMPTY `{}` element against a scalar / pointer
        // member value-initialises it ([dcl.init.list]/3.5 →
        // [dcl.init]/8.2 zero-init). The two branches above already
        // carried the class and array targets (a nested aggregate's
        // own members and an NSDMI both fall out of the empty
        // `Construct` they build), but a SCALAR target fell through to
        // `lower_expr`, whose `InitList` arm answers null for the
        // empty list ("caller treats absent init as zero-init",
        // lower_expr.cpp) — and every caller here reads null as "this
        // element does not lower", so the WHOLE aggregate bailed and
        // `build_class_init_prvalue` handed back a
        // `Placeholder "call target unresolved"`. `U{1, {}, 3}`
        // trapped while `U{1, 0, 3}` ran. Same zero constant the
        // `new T()` / `new T{}` value-init paths use, so the two
        // spellings of value-init cannot drift.
        //
        // Deliberately NOT extended to a class target that
        // `class_needs_ctor_call` rejects above: that member needs a
        // real constructor CALL, which this rvalue `Construct` shape
        // has no place to put, and zero-filling it instead would
        // silently skip a user default ctor's body. It keeps
        // Placeholdering — a loud miss beats a wrong value.
        if (val_ast.children.empty()) {
            if (auto zero = zero_init_const(target, val_ast)) return zero;
        }
    }
    // #1004 — a same-class glvalue / alias image is copy- or move-
    // CONSTRUCTED into the element, never stored as a bitwise image
    // (`return {2, std::move(rep)}` left `rep` owning the node the
    // aggregate now held — the remaining #964 mechanism). Everything
    // else is decayed by the helper exactly as `to_rvalue` did here.
    //
    // #959 — the element may need a CONVERTING constructor to become
    // the field's type: `nullptr` into a `unique_ptr<T>` slot, `"ab"`
    // into a `std::string` one. The block path already runs this exact
    // conversion before its `Assign` (`emit_class_aggregate_assigns`,
    // the `field_type->kind == TypeKind::Struct` arm), so without it
    // here the two spellings of one initialisation disagreed: `Res
    // loc{1, nullptr};` built a real `unique_ptr` while `return {1,
    // nullptr};` stored the raw null and the first member call on it
    // trapped with "FieldAccess parent is not a struct value".
    //
    // Same one-sided helper the block path uses — it declines a
    // class-typed source, so an element that is already the field's
    // class keeps today's copy path, and it declines when no viable
    // converting ctor exists.
    //
    // #1042 — the conversion runs INSIDE the funnel (on the way in), so
    // the prvalue it builds is classified and its full-expression
    // registration revoked; the tail used to run here, after the funnel
    // had already passed the raw value through.
    return own_converted_aggregate_element(lower_expr(val_ast), target,
                                           val_ast, destination);
}

// #882 — build the `IrKind::Construct` that CALLS `ctor` with the
// brace list's elements, the shape `build_global_ctor_construct` and
// `build_class_init_prvalue` both produce: `callee` names the ctor and
// `var_ref` names the temporary it constructs into. The temp is owned
// by the enclosing function when there is one and by
// `Module::init_temps` otherwise (a namespace-scope initialiser), the
// same split those two builders use.
//
// Each element is lowered against the ctor's own PARAMETER type, not
// the field it would have landed in positionally — that is the whole
// point of routing here — so a nested brace element reaches
// `lower_aggregate_element`'s target-typed path and a reference
// parameter gets a bound reference rather than a copied value.
// Returns null when any element refuses to lower, leaving the caller's
// existing decomposition untouched.
IrNodePtr Lowerer::build_forced_ctor_construct(const Node& init_list,
                                               Class* cls,
                                               TypePtr cls_type,
                                               Function* ctor) {
    if (!cls || !cls_type || !ctor) return nullptr;
    std::vector<const Node*> elems;
    for (const auto& e : init_list.children) {
        if (e) elems.push_back(e.get());
    }
    // `params[0]` is the synthesized `this`.
    auto param_type = [&](std::size_t i) -> TypePtr {
        const std::size_t pidx = i + 1;
        if (pidx >= ctor->params.size()) return nullptr;
        const Variable* p = ctor->params[pidx].get();
        return p ? p->type : nullptr;
    };
    std::vector<IrNodePtr> arg_irs;
    arg_irs.reserve(elems.size());
    for (std::size_t i = 0; i < elems.size(); ++i) {
        TypePtr pt = param_type(i);
        IrNodePtr ir;
        if (elems[i]->kind == NodeKind::InitList && pt
            && (pt->kind == TypeKind::Reference || pt->kind == TypeKind::Struct)) {
            // #2914 — a nested brace element at a REFERENCE parameter
            // (`R(const P&)` from `return {{3, 4}};`) list-initialises
            // a temporary of the referenced type ([dcl.init.list]/3.10)
            // that the parameter binds: the brace-list-at-a-parameter
            // builder the call route (`f({3, 4})`) and the deferred
            // ctor arguments (`R r{{3, 4}}`) use. `pass_arg` below
            // binds it. `lower_aggregate_element`'s reference arm is
            // for a reference MEMBER, which binds the element itself
            // and has no target type to build a list against. A list
            // that builder declines (`{5}` at a `const int&`) keeps
            // that arm. A class parameter taken by value as well: that arm
            // copies the object into a slot nobody destroys (#1006 below).
            ir = build_brace_list_for_param(*elems[i], pt);
            if (!ir) {
                ir = lower_aggregate_element(
                    *elems[i], pt, spelled_param_type(ctor, i + 1));
            }
        } else if (elems[i]->kind == NodeKind::InitList) {
            // A NESTED brace element is the one shape plain
            // `lower_expr` cannot lower — it needs the destination
            // type in hand (#272). That is what routing here was for.
            ir = lower_aggregate_element(
                *elems[i], pt,
                spelled_param_type(ctor, i + 1));
        } else {
            // #1006 — a plain element is a constructor ARGUMENT, not
            // an aggregate FIELD value, and the two have different
            // ownership rules. `lower_aggregate_element` ends in
            // `own_aggregate_element` (#1004), which copy-constructs a
            // glvalue into an UNREGISTERED slot because a field value
            // has no full-expression frame to die in. At a parameter
            // that copy is `pass_arg`'s job below, into a REGISTERED
            // slot — so running both copied the argument TWICE and
            // leaked the first copy: `H f(T& r) { return {r}; }` with
            // `H(T v)` ran two `T` copy ctors and one fewer dtor,
            // while the same initialisation spelled `H h{r};` (which
            // reaches the ordinary ctor-call path) ran one of each.
            // Use that same route here: lower, convert, then funnel.
            ir = lower_expr(*elems[i]);
            if (ir) {
                maybe_convert_arg_via_ctor(ir, pt, *elems[i],
                                           /*bind_reference=*/true, /*allow_class_arg=*/true,
                                           ConvInit::Copy, nullptr, InitCategory::AsWritten,
                                           ctor, i + 1);
            }
        }
        if (!ir || ir->kind == IrKind::Placeholder) return nullptr;
        // An object of a class without a conversion function to the scalar
        // parameter, a pointer at a number.
        const auto kind_of = [](TypePtr t) {
            if (t && t->kind == TypeKind::Reference) t = t->pointee;
            return t ? t->kind : TypeKind::Void;
        };
        const TypeKind from = kind_of(ir->type), to = kind_of(pt);
        if ((from == TypeKind::Struct
             && (to == TypeKind::Int || to == TypeKind::Float || to == TypeKind::Bool
                 || to == TypeKind::Pointer))
            || (from == TypeKind::Pointer && (to == TypeKind::Int || to == TypeKind::Float))) {
            if (callable_select::ctor_param_score(module_->target.info, *ctor, i, ir->type,
                                                  /*allow_udc=*/true, false,
                                                  ast_receiver_is_const(*elems[i])) < 0)
                return hard_placeholder(init_list, nonaggregate_refusal_reason(cls, init_list));
        }
        arg_irs.push_back(std::move(ir));
    }
    // #630 — `is_temp` is what makes the full-expression frame
    // destroy this materialised temporary at the end of the
    // declaration statement instead of at block exit; a namespace-
    // scope mint keeps the module's `__ginit_` naming and no frame
    // (#1050 B8 routes both through the one minter).
    // Inside a namespace-scope or default member initializer's frame
    // (`ginit_full_expr_`) the slot is a full-expression temporary too:
    // `int i = S(9).get();` destroys it; the frame's closer leaves out
    // the slot that IS the initialized object (`S s = S(9);`).
    const bool full_expr_temp = current_fn_ != nullptr || ginit_full_expr_;
    Variable* tmp = mint_temp(
        cls_type, init_list,
        full_expr_temp ? SlotPolicy::FullExpr : SlotPolicy::ModuleStatic,
        TempSpec{current_fn_ ? std::string_view("__ctorinit_")
                             : std::string_view("__ginit_"),
                 /*numbered=*/true, /*is_temp=*/full_expr_temp});

    auto cn = make_node(IrKind::Construct, init_list);
    cn->class_ref = cls;
    cn->callee = ctor;
    cn->var_ref = tmp;
    cn->type = cls_type;
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        // D3 (lower_byval.cpp) — one funnel: the `bind_ref` /
        // `to_rvalue` fork is `pass_arg`, which additionally builds a
        // by-value class parameter's D2 caller-owned temp. `src` is
        // the ELEMENT's node, not the whole brace list, because the
        // value category is read there.
        cn->children.push_back(
            pass_arg(std::move(arg_irs[i]), param_type(i), *elems[i], InitCategory::AsWritten, ctor, i + 1));
    }
    append_ctor_default_args(*cn, *ctor, arg_irs.size());
    return cn;
}

const Node* Lowerer::list_init_whole_object(const Node& init_list, Class* cls,
                                            IrNodePtr& out) {
    out.reset();
    // The holder's children are the elements: a braced list, or the
    // argument holder of a PARENTHESISED initializer that reached an
    // aggregate builder (P0960, `new A(…)`, `A(…)`) — there the same
    // shape is the copy constructor's ([dcl.init.general]/16.6.2.1),
    // never a one-element aggregate.
    if (!cls
        || (init_list.kind != NodeKind::InitList
            && init_list.kind != NodeKind::ArgList
            && init_list.kind != NodeKind::ParenExpr))
        return nullptr;
    const Node* only = nullptr;
    std::size_t live = 0;
    for (const auto& e : init_list.children) {
        if (!e) continue;
        ++live;
        only = e.get();
    }
    if (live != 1 || !only || only->kind == NodeKind::DesignatedInit) return nullptr;
    // `T{{x}}` calls a constructor with the list `{x}` ([dcl.init.list]/3.7).
    if (only->kind == NodeKind::InitList)
        return !cls->is_aggregate() && list_init_whole_object(*only, cls, out) ? &init_list : nullptr;
    // A probe until it matches: a class temporary the element
    // materialises must not stay registered for a destruction no
    // surviving IR constructs (#1012).
    FullExprFrame probe(*this, FrameKind::Speculative);
    IrNodePtr ir = lower_expr(*only);
    TypePtr t = ir ? ir->type : nullptr;
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    if (!t || t->kind != TypeKind::Struct || !t->class_def) return nullptr;
    if (t->class_def != cls
        && !callable_select::class_is_base_of(cls, t->class_def))
        return nullptr;
    probe.commit();
    out = std::move(ir);
    return only;
}

IrNodePtr Lowerer::list_whole_object_value(IrNodePtr elem, Class* cls,
                                           const Node& src) {
    return own_converted_aggregate_element(std::move(elem),
                                           module_->types.struct_of(cls), src);
}

// #2383 — the ELEMENT types of an aggregate class `c` brace elision can
// walk ([dcl.init.aggr]/2: its direct bases, then its members in declaration
// order), or false when this normaliser does not model the class: not a
// stamped aggregate, a virtual base, an anonymous union of a class or an array, no element.
bool Lowerer::elision_class_elements(Class* c, std::vector<TypePtr>& out) {
    out.clear();
    if (!c || !c->is_aggregate() || !c->virtual_subobjects.empty())
        return false;
    const bool is_union = c->ast_back && c->ast_back->keyword_id == KeywordId::Union;
    const auto is_base = [&](std::size_t i) { return i < c->field_origin.size() && c->field_origin[i] != c; };
    for (std::size_t i = 0; i < c->fields.size(); ++i)
        if (is_base(i)) out.push_back(c->fields[i].type);
    if (std::find(out.begin(), out.end(), nullptr) != out.end()) return false;
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        if (is_base(i)) continue;
        if (c->is_element_gap(i)) continue;
        if (!c->fields[i].type) return false;
        // A union is one element, which the first clause gives to its first member; the
        // braces of an anonymous one are not those of that member.
        if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0 && !is_union
            && (c->fields[i].type->kind == TypeKind::Array || c->fields[i].type->kind == TypeKind::Struct))
            return false;
        out.push_back(c->fields[i].type);
    }
    return !out.empty();
}

// #2383 — [dcl.init.aggr]/16: "If the assignment-expression can
// initialize an element, the element is initialized. Otherwise, if the
// element is itself a subaggregate, brace elision is assumed". For a
// CLASS element `elem`: a literal never initialises an aggregate class;
// any other clause is typed by a speculative lowering — an object of the
// class (or of a class derived from it) initialises the element, a value
// of any other class does when a conversion function yields the element's
// class, one of a non-class type does not. A clause with no type is not
// decided here.
Lowerer::ElideAnswer Lowerer::clause_elides_into_class(const Node& clause,
                                                       TypePtr elem) {
    if (!elem || elem->kind != TypeKind::Struct || !elem->class_def)
        return ElideAnswer::No;
    if (!elem->class_def->is_aggregate()) return ElideAnswer::No;
    switch (clause.kind) {
        case NodeKind::IntegerLit:
        case NodeKind::FloatLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
        case NodeKind::StringLit:
        case NodeKind::NullPtrLit:
            return ElideAnswer::Yes;
        default:
            break;
    }
    TypePtr t = nullptr;
    auto known = elision_clause_type_.find(NodeKey{&clause});
    if (known != elision_clause_type_.end()) {
        t = known->second;
    } else {
        // A probe: whatever the lowering registers is dropped (#1012);
        // the type it finds is kept (`elision_clause_type_`).
        FullExprFrame probe(*this, FrameKind::Speculative);
        IrNodePtr ir = lower_expr(clause);
        if (!ir || ir->kind == IrKind::Placeholder)
            return ElideAnswer::Unsupported;
        t = ir->type;
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t) return ElideAnswer::Unsupported;
        elision_clause_type_.emplace(NodeKey{&clause}, t);
    }
    if (t->kind != TypeKind::Struct) return ElideAnswer::Yes;
    Class* tc = t->class_def;
    if (!tc) return ElideAnswer::Unsupported;
    if (tc == elem->class_def
        || callable_select::class_is_base_of(elem->class_def, tc))
        return ElideAnswer::No;
    // A conversion function of its own (or a base's) that yields the
    // element's class initialises the element ([over.match.copy]).
    if (!callable_select::class_declares_conversion_template(tc)
        && callable_select::conversion_functions_in_hierarchy(tc).empty())
        return ElideAnswer::Yes;
    FullExprFrame probe(*this, FrameKind::Speculative);
    const IrNodePtr whole = convert_class_to_class(lower_expr(clause), elem, clause);
    TypePtr w = whole ? whole->type : nullptr;
    if (w && w->kind == TypeKind::Reference) w = w->pointee;
    if (!w || whole->kind == IrKind::Placeholder) return ElideAnswer::Unsupported;
    return w->kind == TypeKind::Struct && w->class_def == elem->class_def ? ElideAnswer::No
                                                                         : ElideAnswer::Yes;
}

// #2383 — plan the element list of an aggregate of type `target` from
// `list`'s clauses starting at `pos`. `whole_list`: `list` is the
// aggregate's own braced list (every clause must be consumed); otherwise
// the aggregate's braces were elided and it takes as many clauses as it
// has elements, recursively. `needed` is raised by an elision the
// lowering routes do not model themselves (see the declaration).
bool Lowerer::plan_brace_elision(const Node& list, std::size_t& pos,
                                 TypePtr target, bool whole_list,
                                 std::vector<ElisionGroup>& out,
                                 bool& needed, int depth) {
    if (!target || depth > 32) return false;
    std::vector<TypePtr> elems;
    bool unbounded = false;
    bool is_class = false;
    if (target->kind == TypeKind::Array) {
        if (!target->array.elem) return false;
        // An array of unknown bound (`elided_array_extent`) takes every
        // clause of its own list.
        if (target->array.size == 0) {
            if (!whole_list) return false;
            unbounded = true;
        }
    } else if (target->kind == TypeKind::Struct) {
        if (!elision_class_elements(target->class_def, elems)) return false;
        is_class = true;
        // [dcl.init.list]/3.2 — a lone clause of the class's own type (or
        // a derived one) initialises the whole object, before any
        // aggregate reading of the list. Asked only when the clause
        // could otherwise elide into element 0: when that element is no
        // subaggregate, neither reading elides anything, and the probe
        // (a dead slot in the frame for a class prvalue) is skipped.
        const Node* c0 = list.children.empty() ? nullptr
                                               : list.children[0].get();
        if (whole_list && list.children.size() == 1 && c0
            && c0->kind != NodeKind::InitList
            && c0->kind != NodeKind::DesignatedInit) {
            TypePtr e0 = elems.front();
            const bool may_elide =
                e0 && ((e0->kind == TypeKind::Array
                        && clause_elides_into(*c0, e0))
                       || (e0->kind == TypeKind::Struct && e0->class_def
                           && e0->class_def->is_aggregate()));
            if (!may_elide
                || clause_elides_into_class(*c0, target) != ElideAnswer::Yes) {
                out.push_back(ElisionGroup{0, false, {}});
                pos = 1;
                return true;
            }
        }
    } else {
        return false;
    }
    const std::size_t count =
        is_class ? elems.size()
                 : (unbounded ? SIZE_MAX
                              : static_cast<std::size_t>(target->array.size));
    for (std::size_t j = 0; j < count && pos < list.children.size(); ++j) {
        const Node* c = list.children[pos].get();
        if (!c || c->kind == NodeKind::DesignatedInit) return false;
        TypePtr e = is_class ? elems[j] : target->array.elem;
        if (c->kind == NodeKind::InitList) {
            // A braced sub-list initialises this element; its own
            // clauses are planned against the element's type. One this
            // planner cannot decide is kept exactly as written (no
            // `kids`): its braces are the program's own, and the routes
            // read it as they always did.
            ElisionGroup g{pos, false, {}};
            if (e && (e->kind == TypeKind::Array
                      || e->kind == TypeKind::Struct)) {
                std::size_t sub = 0;
                bool sub_needed = false;
                if (plan_brace_elision(*c, sub, e, /*whole_list=*/true,
                                       g.kids, sub_needed, depth + 1))
                    needed = needed || sub_needed;
                else
                    g.kids.clear();
            }
            out.push_back(std::move(g));
            ++pos;
            continue;
        }
        bool elide = false;
        if (list.call_arguments) {
            // In parentheses there are no braces to leave out.
        } else if (e && e->kind == TypeKind::Array) {
            elide = clause_elides_into(*c, e);
        } else if (e && e->kind == TypeKind::Struct) {
            const ElideAnswer a = clause_elides_into_class(*c, e);
            if (a == ElideAnswer::Unsupported) return false;
            elide = a == ElideAnswer::Yes;
        }
        if (!elide) {
            // The braces were elided for an object that no element takes: the
            // routes diagnose the list as it is written.
            const auto type = elision_clause_type_.find(NodeKey{c});
            if (!whole_list && e && e->kind != TypeKind::Struct && e->kind != TypeKind::Reference
                && type != elision_clause_type_.end() && type->second->kind == TypeKind::Struct
                && type->second->class_def
                && !callable_select::class_declares_conversion_template(type->second->class_def)
                && callable_select::conversion_functions_in_hierarchy(type->second->class_def).empty())
                return false;
            out.push_back(ElisionGroup{pos, false, {}});
            ++pos;
            continue;
        }
        ElisionGroup g{pos, true, {}};
        const std::size_t before = pos;
        if (!plan_brace_elision(list, pos, e, /*whole_list=*/false,
                                g.kids, needed, depth + 1))
            return false;
        if (pos == before) return false;   // consumed nothing
        // What the routes do not elide by themselves: into a class
        // element, or into an array member of a class — except the one
        // shape they do (a class whose sole element is an array of
        // scalars: `std::array<int, 3>{1, 2, 3}`).
        if (e->kind == TypeKind::Struct) {
            needed = true;
        } else if (is_class) {
            TypePtr inner = e->array.elem;
            if (elems.size() != 1 || !inner
                || inner->kind == TypeKind::Array
                || inner->kind == TypeKind::Struct)
                needed = true;
        } else if (depth > 0) {
            needed = true;   // `struct T { int m[2][2]; }; T v{{1, 2, 3, 4}};`
        }
        out.push_back(std::move(g));
    }
    if (whole_list && pos < list.children.size()) return false;
    return true;
}

// #2383 — rebuild `list`'s children from the plan: a planned clause is
// the very node, moved; an elided group becomes a synthesized `InitList`
// holding its clauses; a braced sub-list is rebuilt from its own plan.
void Lowerer::apply_brace_elision(Node& list,
                                  const std::vector<ElisionGroup>& plan) {
    std::vector<NodePtr> pool;
    pool.reserve(list.children.size());
    for (auto& c : list.children) pool.push_back(std::move(c));
    std::function<std::vector<NodePtr>(const std::vector<ElisionGroup>&)> emit =
        [&](const std::vector<ElisionGroup>& groups) {
            std::vector<NodePtr> outv;
            for (const ElisionGroup& g : groups) {
                if (g.synth) {
                    auto n = std::make_unique<Node>();
                    n->kind = NodeKind::InitList;
                    const Node* first =
                        g.index < pool.size() ? pool[g.index].get() : nullptr;
                    const Node* anchor = first ? first : &list;
                    n->start_loc = anchor->start_loc;
                    n->end_loc = anchor->end_loc;
                    n->tu_index = list.tu_index;
                    n->children = emit(g.kids);
                    if (!n->children.empty() && n->children.back())
                        n->end_loc = n->children.back()->end_loc;
                    outv.push_back(std::move(n));
                    continue;
                }
                NodePtr p = std::move(pool[g.index]);
                if (p && p->kind == NodeKind::InitList && !g.kids.empty())
                    apply_brace_elision(*p, g.kids);
                outv.push_back(std::move(p));
            }
            return outv;
        };
    list.children = emit(plan);
}

void Lowerer::normalize_brace_elision(const Node& list, TypePtr target) {
    if (list.kind != NodeKind::InitList || list.children.empty() || !target)
        return;
    // A designator names a member of the class itself. The braces of that member's
    // own list may be left out, `{.f = K()}` with `struct A { struct { K k; } f; };`,
    // and so may those inside it: `{.f = {K()}}` with `struct { K k; } f[2];`.
    if (target->kind == TypeKind::Struct && target->class_def && list.children[0]
        && list.children[0]->kind == NodeKind::DesignatedInit) {
        const auto& fields = target->class_def->fields;
        for (const auto& d : list.children) {
            if (!d || d->children.size() != 2 || !d->children[0] || !d->children[1]) continue;
            for (std::size_t i = fields.size(); i-- > 0;) // own members follow those of the bases
                if (fields[i].name == d->children[0]->text) {
                    NodePtr& value = d->children[1];
                    if (value->kind != NodeKind::InitList && fields[i].type
                        && fields[i].type->kind == TypeKind::Struct) {
                        Node only;   // the member as the one element of an array
                        only.kind = NodeKind::InitList;
                        only.start_loc = value->start_loc;
                        only.end_loc = value->end_loc;
                        only.tu_index = list.tu_index;
                        only.children.push_back(std::move(value));
                        normalize_brace_elision(only, module_->types.array_of(fields[i].type, 1));
                        value = std::move(only.children[0]);
                    }
                    normalize_brace_elision(*value, fields[i].type);
                    break;
                }
        }
        return;
    }
    std::vector<ElisionGroup> plan;
    std::size_t pos = 0;
    bool needed = false;
    if (!plan_brace_elision(list, pos, target, /*whole_list=*/true,
                            plan, needed, 0)
        || !needed)
        return;
    // The tree is rewritten in place, as instantiation rewrites it: the
    // braces restored are the ones the program means, so every later
    // reading of this list (another route, a second lowering) sees the
    // same, already-normalised clauses.
    apply_brace_elision(const_cast<Node&>(list), plan);
}

std::size_t Lowerer::elided_array_extent(const Node& list, TypePtr elem) {
    if (list.kind != NodeKind::InitList || !elem) return 0;
    std::vector<ElisionGroup> plan;
    std::size_t pos = 0;
    bool needed = false;
    if (!plan_brace_elision(list, pos, module_->types.array_of(elem, 0),
                            /*whole_list=*/true, plan, needed, 0))
        return 0;
    // Clauses are fewer than elements only where braces were elided, into an
    // array element (`int a[][2] = {1, 2, 3}`) as into a class one.
    if (!needed && std::none_of(plan.begin(), plan.end(),
                                [](const ElisionGroup& g) { return g.synth; }))
        return 0;
    return plan.size();
}

// Lower `{e0, e1, …}` / `{.a = e0, .b = e1, …}` against the class
// type `cls` into an `IrKind::Construct` node — children are the
// arg values in the class's own-field declaration order; the
// interpreter walks `class_ref->fields` and materialises a
// ValueList. Returns null if any element doesn't lower or the
// designated form references an unknown field.
IrNodePtr Lowerer::lower_class_construct(const Node& init_list,
                                  Class* cls,
                                  TypePtr cls_type) {
    if (!cls) return nullptr;
    if (const Node& list = initializer_of(cls, init_list); &list != &init_list)
        return lower_class_construct(list, cls, cls_type);
    // #2383 — a brace-elided list reads as the braced one it means.
    const std::size_t temps_before = registered_temps();
    normalize_brace_elision(init_list, cls_type ? cls_type
                                                : module_->types.struct_of(cls));
    // [dcl.init.list]/3.2 — a single non-designated element of the
    // class's own type, or of a class derived from it, initializes the
    // WHOLE object (copy/move, slicing a derived one), never member 0.
    // Slotting it into the aggregate walk below hands a struct value
    // to the first field, which the interp then reads as that field's
    // scalar (#494 chrono cluster: `constexpr auto mdl{October/last};`
    // zeroed the month). The derived form was left to that walk until
    // #2300 T7d-2a review r2, and trapped "an image larger than its
    // object".
    {
        IrNodePtr ir;
        if (const Node* only = list_init_whole_object(init_list, cls, ir)) {
            // #1050 B3 — a COPY of `only`, not an image of it.
            // `to_rvalue` here handed the caller `LValueToRValue(a)`
            // and called it the new object; every consumer that
            // itself funnels (a by-value parameter, an aggregate
            // element) rescued that by copying the image, but
            // `return {a};` — which reaches this builder through
            // `lower_stmt.cpp`'s InitList arm — bound it straight to
            // the copy constructor's `const T&`.
            return own_class_prvalue(std::move(ir), cls_type, *only);
        }
    }
    // #882 — a NON-AGGREGATE reached the positional-decomposition
    // path. Everything below writes the class's fields in declaration
    // order, which is what an AGGREGATE initialiser means and what a
    // constructor call does NOT mean. When exactly one constructor's
    // arity fits the list, that call is forced no matter what the
    // element types resolved to, so make it instead of writing fields.
    // Declines (and leaves the old path alone) whenever the answer is
    // not forced — see `sole_ctor_for_arity`.
    //
    // Placed inside this builder rather than at any one caller because
    // all six of its call sites — prvalue `T{…}`, a `return {…}`, a
    // nested aggregate element, an NSDMI, a namespace-scope global —
    // reach the same decomposition and had the same silent hole. The
    // std/chrono `year_month{ym.year() + dy, ym.month()}` shape
    // arrives through the RETURN one, which had no ctor probe at all.
    {
        std::size_t live = 0;
        bool designated = false;
        for (const auto& e : init_list.children) {
            if (!e) continue;
            if (e->kind == NodeKind::DesignatedInit) designated = true;
            ++live;
        }
        if (!designated && live > 0) report_list_initialization_error(cls, init_list);
        if (!designated) {
            if (Function* ctor = sole_ctor_for_arity(cls, init_list, live)) {
                if (auto call = build_forced_ctor_construct(
                        init_list, cls, cls_type, ctor)) {
                    trace_aggregate_gate("value", cls,
                                          init_list.children.size(),
                                          "ctor-call");
                    return call;
                }
            }
            // #1106 (routes 3 and 4 of #1095's hole) — the one ctor the
            // list can reach is DECLARED-ONLY (`P(int, int);` defined in
            // another TU, or never). `sole_ctor_for_arity` declined it
            // for having no body, and everything below would write the
            // elements into the fields POSITIONALLY — the aggregate
            // reading of a class that is not an aggregate. That is how
            // the prvalue `P(7, 3)` / `f(P(1, 2))` and the NSDMI `P p{7,
            // 3}` (whose default value is built here) ran with the
            // arguments in the wrong fields. The site says loudly what it
            // cannot do, like every other route; a body-less `= default`
            // and a deleted ctor keep their paths (predicate in
            // callable_select).
            std::vector<Function*> reach = ctors_accepting(cls, live);
            if (reach.size() == 1
                && callable_select::ctor_is_declared_only(reach.front())) {
                trace_aggregate_gate("value", cls,
                                      init_list.children.size(),
                                      "declared-only");
                return hard_placeholder(
                    init_list, callable_select::declared_only_ctor_reason(
                                   cls, reach.front()));
            }
        }
    }
    // #1271 — half (b): everything below this line is the AGGREGATE
    // reading of the brace list (the class's fields written in
    // declaration order), and a class with a user-declared constructor
    // is NOT an aggregate ([dcl.init.aggr]/1 leg 1) — a brace list on
    // it is [over.match.list] constructor overload resolution and
    // nothing else. Reaching here with such a class means every ctor
    // route above declined (no viable ctor, a DELETED best match, an
    // arity nobody accepts), i.e. the program is ill-formed or cpplet
    // cannot select here; either way the old behaviour was a SILENT
    // positional field-write — `U m_{7}` with `U(int) = delete` wrote
    // `{7, 0}` and ran. One check at the decomposition's entry covers
    // all six callers of this builder (prvalue `T{…}`, `return {…}`, a
    // nested aggregate element, an NSDMI, a namespace-scope global, the
    // member-init route), which is the half #1244 left open. The #882
    // sole-ctor rescue and the #1106 declared-only report above still
    // run first — this only refuses what they could not claim.
    // An EMPTY list is out of scope: `T{}` is value-initialization
    // ([dcl.init.list]/3.4), which the decomposition below expresses
    // correctly (every field gets its NSDMI or a zero), and refusing it
    // would take out every `piecewise_construct_t{}`-shaped tag object.
    //
    // One-sided, like every other cpplet diagnostic: a NESTED brace
    // element (`levels.push_back({cut[k], {}})` over `pair<size_t,
    // vector<Sub>>`, from cpplet's own lower_collect.cpp) carries no
    // type of its own, so none of the ctor selectors above can score
    // it — the #1051 untyped debt, not an ill-formed program. Refusing
    // there would blame the program for cpplet's gap and would take out
    // a route that works today (for `pair` the positional write and
    // `pair(const T1&, const T2&)` agree field for field), so a list
    // with any nested-brace element keeps the decomposition. That
    // exemption is the remaining silent bypass of this leg.
    //
    // #1278 — the condition itself moved to `brace_list_is_ctor_selection`
    // (above), so the routes that must run the SELECTOR instead of
    // reaching this refusal ask the very same question. Nothing about
    // the verdict changed.
    if (brace_list_is_ctor_selection(cls, init_list)) {
        trace_aggregate_gate("value", cls, init_list.children.size(),
                             "refused-nonaggregate");
        return hard_placeholder(init_list,
                                nonaggregate_refusal_reason(cls, init_list));
    }
    trace_aggregate_gate("value", cls, init_list.children.size(),
                         "positional");
    // #667 — a class whose base subobjects carry state: the base
    // slots are the FIRST positional elements, ahead of the own
    // members. Falls back to the own-members-only mapping below when
    // that reading doesn't apply, so every shape that lowered before
    // still lowers the same way.
    if (auto with_bases =
            lower_class_construct_with_bases(init_list, cls, cls_type)) {
        return with_bases;
    }
    // Index args by own-field position. A union contributes exactly
    // ONE position ([dcl.init.aggr]/2) even though every member of
    // it owns a layout slot, so the shadow slots drop out of this
    // numbering — and out of the interpreter's matching walk over
    // `class_ref->fields` (#675).
    std::size_t own_count = 0;
    TypePtr single_field_type = nullptr;
    std::size_t single_field = SIZE_MAX;
    std::vector<TypePtr> own_types;
    // Field index behind each own position — needed to ask whether an
    // omitted slot has a default member initializer (#881 below).
    std::vector<std::size_t> own_field_index;
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size() && cls->field_origin[i] == cls) {
            if (cls->is_element_gap(i)) continue;
            if (own_count == 0) single_field = i, single_field_type = cls->fields[i].type;
            own_types.push_back(cls->fields[i].type);
            own_field_index.push_back(i);
            ++own_count;
        }
    }
    // Brace-elision ([dcl.init.aggr]/16): when the class has
    // exactly one own data member of array type and the init
    // list isn't already wrapped in a nested brace-init, treat
    // each top-level element as one array slot. Mirrors the
    // VarDecl-side path in `build_class_brace_init_block`.
    // Required by `std::array{1, 2, 3}`-style prvalues that flow
    // through `substitute_constexpr_locals` (which wraps multi-
    // element InitLists as `CallExpr(Type, InitList)`).
    // #1205 — the prvalue half of the same guard the block builder
    // carries: a lone string literal or designator is not an elided
    // element list, it initialises the array MEMBER (see
    // `emit_class_aggregate_assigns`).
    const Node* pv_elision_only =
        init_list.children.size() == 1 ? init_list.children[0].get() : nullptr;
    const bool pv_elision_blocked =
        pv_elision_only
        && ((pv_elision_only->kind == NodeKind::StringLit
             && string_lit_for_array_init(*pv_elision_only,
                                          single_field_type))
            || pv_elision_only->kind == NodeKind::DesignatedInit);
    if (own_count == 1
        && single_field_type
        && single_field_type->kind == TypeKind::Array
        && init_list.children.size() >= 1
        && !pv_elision_blocked
        && (init_list.children.size() > 1
             || (init_list.children[0]
                  && init_list.children[0]->kind != NodeKind::InitList))) {
        // Build a `Construct` whose single child is an inner
        // Construct of the array.
        auto inner = make_node(IrKind::Construct, init_list);
        inner->type = single_field_type;
        TypePtr elided_elem_t = single_field_type->array.elem;
        for (const auto& elem : init_list.children) {
            if (!elem) continue;
            // #1013 — a brace-ELIDED element lands in the array member
            // and is an aggregate element like any other: the #1004
            // funnel copy/move-constructs a same-class glvalue instead
            // of storing a bitwise image. `to_rvalue` here meant
            // `std::array<T,2>{a, b}` bit-copied both sources, which
            // then double-freed at scope exit. Every other shape is
            // decayed by the helper exactly as `to_rvalue` did.
            //
            // #1042 — and it needs the CONVERTING half too: this loop
            // was the one element site with no conversion at all, so
            // `Pair{1, 2}` as a PRVALUE (`f(Pair{1, 2})`,
            // `return Pair{1, 2};`) stored the raw `int` into the `T`
            // slot and the first member access on it trapped with
            // "FieldAccess parent is not a struct value".
            auto val_ir = own_converted_aggregate_element(
                lower_expr(*elem), elided_elem_t, *elem, destination_field_type(cls, single_field));
            if (!val_ir) return nullptr;
            inner->children.push_back(std::move(val_ir));
        }
        // #2431 — the elements the elided list leaves out are copy-
        // initialised from `{}` like the braced array member's
        // (`lower_aggregate_element`): `Three t3{c, d}` with `T a[3]`
        // runs `T()` for `a[2]`.
        if (single_field_type->array.size > 0
            && omitted_element_needs_init(elided_elem_t)) {
            for (std::size_t i = inner->children.size();
                 i < static_cast<std::size_t>(single_field_type->array.size); ++i) {
                IrNodePtr ev = build_omitted_element(elided_elem_t, init_list);
                if (!ev) return nullptr;
                inner->children.push_back(std::move(ev));
            }
        }
        auto out = make_node(IrKind::Construct, init_list);
        out->class_ref = cls;
        out->type = cls_type;
        out->children.push_back(std::move(inner));
        return out;
    }
    std::vector<IrNodePtr> arg_irs(own_count);
    // Designator → own position. Naming a union member that is not
    // its group's representative (`U u{.d = 2.5}`) still targets the
    // group's ONE position; the value keeps the NAMED member's type,
    // which is what makes it the active member — the same shape a
    // plain `u.d = 2.5` store leaves in the shared slot (#675).
    auto own_idx_by_name = [&](std::string_view nm,
                               TypePtr& out_type,
                               std::size_t& out_field) -> std::size_t {
        std::size_t k = 0;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i >= cls->field_origin.size()
                || cls->field_origin[i] != cls) continue;
            if (cls->fields[i].name == nm) {
                out_type = cls->fields[i].type;
                out_field = i;
                if (!cls->is_union_shadow_slot(i)) return k;
                // Shadow member: count the positions up to its
                // representative instead.
                const std::size_t rep =
                    static_cast<std::size_t>(cls->field_union_rep[i]);
                std::size_t r = 0;
                for (std::size_t j = 0; j < rep; ++j) {
                    if (j < cls->field_origin.size()
                        && cls->field_origin[j] == cls
                        && !cls->is_element_gap(j)) ++r;
                }
                return r;
            }
            if (!cls->is_element_gap(i)) ++k;
        }
        return SIZE_MAX;
    };
    std::size_t positional = 0;
    for (const auto& elem : init_list.children) {
        if (!elem) continue;
        std::size_t slot;
        TypePtr slot_type = nullptr;
        std::size_t named_field = SIZE_MAX;
        const Node* val_ast = elem.get();
        if (elem->kind == NodeKind::DesignatedInit) {
            if (elem->children.size() < 2) return nullptr;
            const Node& fname = *elem->children[0];
            if (fname.kind != NodeKind::NameRef) return nullptr;
            slot = own_idx_by_name(fname.text, slot_type, named_field);
            if (slot == SIZE_MAX) return nullptr;
            val_ast = elem->children[1].get();
        } else {
            slot = positional++;
            if (slot < own_types.size()) slot_type = own_types[slot];
            // `{.f = 3}` for an anonymous union names the member to initialise.
            const Node* named = slot < own_count && elem->kind == NodeKind::InitList
                                        && elem->children.size() == 1
                                    ? elem->children[0].get() : nullptr;
            const std::size_t fi = named ? own_field_index[slot] : SIZE_MAX;
            if (named && named->kind == NodeKind::DesignatedInit && named->children.size() == 2
                && named->children[0]->kind == NodeKind::NameRef
                && fi < cls->field_union_rep.size() && cls->field_union_rep[fi] >= 0) {
                if (own_idx_by_name(named->children[0]->text, slot_type, named_field) != slot)
                    return nullptr;
                val_ast = named->children[1].get();
            }
        }
        if (slot >= own_count) return nullptr;
        if (!val_ast) return nullptr;
        arg_irs[slot] = lower_aggregate_element(*val_ast, slot_type,
                                                spelled_field_type(cls, slot < own_field_index.size()
                                                                    ? own_field_index[slot]
                                                                    : SIZE_MAX),
                                                destination_field_type(cls, slot < own_field_index.size()
                                                                    ? own_field_index[slot]
                                                                    : SIZE_MAX));
        if (!arg_irs[slot]) return nullptr;
        // #2431 — a designator naming a union member other than its
        // group's first: record WHICH member this element initialises
        // (`IrNodePayload::union_member`); the executor stores through it.
        if (named_field != SIZE_MAX && cls->is_union_shadow_slot(named_field))
            arg_irs[slot]->union_member = static_cast<std::int32_t>(named_field);
    }
    // [dcl.init.aggr]/5 — an OMITTED element with no default member
    // initializer is copy-initialised from an empty list, which for a
    // class type runs its default constructor. A `Construct` child is
    // a VALUE and cannot carry a call, so this route has no way to
    // express that; leaving the slot null zeroed the member silently
    // (#881, prvalue half).
    //
    // Decline instead, which is exactly what the SPELLED `{}` element
    // already does — `lower_aggregate_element` returns null for it one
    // level down, this function bails, and the caller falls back to
    // the block-based route that CAN emit the call. That fallback is
    // why `U u = U{1, {}}` worked while `U u = U{1}` did not; both now
    // reach it. Where no fallback exists the result is a Placeholder,
    // i.e. a loud miss rather than a wrong value — the same trade the
    // #865 comment records.
    //
    // #2431 — the decline is now the last resort: an omitted element
    // whose `{}` must run a constructor (a class's default constructor,
    // an array of such, an aggregate holding one) gets that construction
    // as its own child (`build_omitted_element`), built in place like a
    // spelled element. Only where that builder declines does this route.
    for (std::size_t s = 0; s < own_types.size(); ++s) {
        if (arg_irs[s]) continue;
        TypePtr t = own_types[s];
        // A default member initializer wins over value-initialisation
        // ([dcl.init.aggr]/5.1) and is applied elsewhere; only a slot
        // with nothing at all needs the constructor.
        const std::size_t fi = own_field_index[s];
        if (fi < cls->field_init_ast.size() && cls->field_init_ast[fi]) {
            continue;
        }
        if (fi < cls->field_union_rep.size() && cls->field_union_rep[fi] >= 0) continue;
        if (!omitted_element_needs_init(t)) continue;
        arg_irs[s] = build_omitted_element(t, init_list);
        if (!arg_irs[s]) return nullptr;
    }
    lower_omitted_elements_in_place(cls, own_field_index, arg_irs);
    order_temps_by_element(temps_before, arg_irs);
    auto out = make_node(IrKind::Construct, init_list);
    out->class_ref = cls;
    out->type = cls_type;
    // A designated list names no base ([dcl.init.list]/3.1): each is an
    // omitted element too.
    if (cls->virtual_subobjects.empty()
        && std::all_of(init_list.children.begin(), init_list.children.end(),
                       [](const NodePtr& e) { return !e || e->kind == NodeKind::DesignatedInit; })) {
        std::vector<TypePtr> bases;
        for (std::size_t i = 0; i < cls->fields.size(); ++i)
            if (i < cls->field_origin.size() && cls->field_origin[i] != cls)
                bases.push_back(cls->fields[i].type);
        if (std::any_of(bases.begin(), bases.end(),
                        [&](TypePtr t) { return omitted_element_needs_init(t); })) {
            out->construct_covers_bases = true;
            for (TypePtr t : bases) {
                out->children.push_back(omitted_element_needs_init(t)
                                            ? build_omitted_element(t, init_list) : nullptr);
                if (!out->children.back() && omitted_element_needs_init(t)) return nullptr;
            }
        }
    }
    for (auto& a : arg_irs) {
        out->children.push_back(a ? std::move(a) : nullptr);
    }
    return out;
}

// [dcl.init.aggr]/2 — the ELEMENTS of an aggregate are its direct
// base classes in declaration order, FOLLOWED BY its direct
// non-static data members. `lower_class_construct`'s mapping counts
// own members only, which is right for a base-less aggregate and
// loses the base the moment one carries state: for `struct X : A
// { int d; }`, `X{{3}, 4}` slotted `{3}` onto `d` and had one
// element too many, so the whole prvalue bailed to a Placeholder
// (#667 — the var-decl route got its half in e7615e5; this is the
// prvalue half: a call argument, a returned temporary, a
// namespace-scope global, and the `overloaded{l1, l2}` CTAD idiom).
//
// The `Construct` built here carries `construct_covers_bases`, so
// its children fill the positional element list "base slots, then
// own slots" and the interpreter places them that way.
//
// Returns null — and the caller keeps the legacy own-members-only
// mapping, so no shape that lowered before changes — when:
//   * the class has no base slots (nothing new to map), or a
//     virtual base (never an aggregate, [dcl.aggr]/1, and its vbase
//     slots sit in the same `field_origin != cls` band);
//   * a designator appears: designators name direct non-static data
//     MEMBERS ([dcl.init.list]/3.1), which is what the legacy
//     mapping already does;
//   * a base element is neither its own braced list nor an
//     expression of that base's type — brace ELISION into a base
//     ([dcl.init.aggr]/15) stays unmodelled.
//
// That last fallback is deliberately quiet rather than the var-decl
// route's loud bail: an EMPTY base occupies a slot here too, so
// `struct D : E { int a; int b; };  D{4, 5}` reaches it, and eliding
// through an empty base is the common case that must keep working.
// The cost is that eliding through a base that DOES carry state
// (`X{5}` for `struct X : A { int d; }`) keeps landing on the own
// members — pre-existing wrong-slot behaviour, unchanged here.
IrNodePtr Lowerer::lower_class_construct_with_bases(const Node& init_list,
                                                     Class* cls,
                                                     TypePtr cls_type) {
    if (!cls || !cls->virtual_subobjects.empty()) return nullptr;
    const std::size_t temps_before = registered_temps();
    std::vector<std::size_t> slots;          // base slots, then own slots
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size() && cls->field_origin[i] != cls) {
            slots.push_back(i);
        }
    }
    const std::size_t base_slot_count = slots.size();
    if (base_slot_count == 0) return nullptr;
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size() && cls->field_origin[i] != cls) {
            continue;
        }
        if (cls->is_element_gap(i)) continue;   // #675
        slots.push_back(i);
    }

    std::vector<const Node*> elems;
    for (const auto& e : init_list.children) {
        if (!e) continue;
        if (e->kind == NodeKind::DesignatedInit) return nullptr;
        elems.push_back(e.get());
    }

    std::vector<IrNodePtr> vals;
    std::size_t cursor = 0;
    for (std::size_t s = 0; s < slots.size() && cursor < elems.size(); ++s) {
        const std::size_t slot = slots[s];
        const bool slot_is_base = s < base_slot_count;
        TypePtr slot_type = cls->fields[slot].type;
        const Node* elem = elems[cursor];
        if (slot_is_base && elem->kind != NodeKind::InitList) {
            // #1013 — a BASE slot is an aggregate element too. The
            // funnel slices a DERIVED source to its base subobject and
            // copy/move-constructs it; `to_rvalue` stored the whole
            // derived image into the base slot, so `DA{d, 8}` (with
            // `struct DA : B`, `struct D : B`) never matched the
            // same-class test below and fell into the ELISION arm,
            // handing a class value to `B`'s first scalar member. A
            // non-class element still decays exactly as before, so the
            // real elision shape `X{5}` is untouched.
            //
            // #1039 — unless the base is NOT an aggregate. Brace
            // elision ([dcl.init.aggr]/15) only ever fills a
            // SUBAGGREGATE's own elements; a base with a user-provided
            // constructor is copy-initialised from the element instead
            // (`struct B { B(int); }; struct DA : B { int k; };
            // DA{2, 5}` calls `B(int)`), so such a slot takes the
            // CONVERTING funnel entry (#1042) and the converted
            // prvalue then matches the same-class test below. The
            // probe stays NON-converting for an aggregate base — a
            // scalar must not be turned into a base object there.
            // Verdict 0 (unstamped) keeps the elision route: unknown
            // is not a licence to synthesize a constructor call, and
            // when no converting constructor is viable the funnel
            // passes the value through unchanged, so the elision arm
            // below still runs exactly as it did.
            const bool base_not_aggregate =
                slot_type && slot_type->class_def
                && slot_type->class_def->aggregate_verdict >= 2;
            IrNodePtr probe =
                base_not_aggregate
                    ? own_converted_aggregate_element(lower_expr(*elem),
                                                      slot_type, *elem)
                    : own_aggregate_element(
                          convert_class_to_class(lower_expr(*elem), slot_type, *elem),
                          slot_type, *elem);
            // #1125 — the class-ness question, asked of the funnel's
            // output through `class_of_operand` so a REFERENCE to the
            // base counts as the base object it denotes (see
            // `probe_denotes_base_object` at the top of this file).
            if (probe && probe_denotes_base_object(*probe, slot_type)) {
                vals.push_back(std::move(probe));
                ++cursor;
                continue;
            }
            // #1051 C5 — the probe's TYPE *is* the class decision at a
            // base slot, and an absent one silently chose the WRONG
            // arm: the brace-ELISION path below hands the element to
            // the base's first scalar MEMBER, which is the very bug
            // #1013 fixed for a derived source, one missing type away.
            // Two halves, and the slot's class is KNOWN in both — this
            // is the `ClassAnswer::Yes` side of the fold, not a guess
            // about an operand nobody typed:
            //   * the ownership funnel above already refused an untyped
            //     value at a BY-ADDRESS base slot
            //     (`reject_if_untyped_by_address`) and handed back a
            //     Placeholder — which this site then DROPPED on the
            //     floor, so the refusal never reached the tree (#1106's
            //     shape). Propagate it; do NOT mint a second one, the
            //     census has already counted that firing.
            //   * for a base the lowerer copies BITWISE the funnel
            //     declines and has nothing to say, so the untyped value
            //     went down the elision arm unremarked. `require_typed`
            //     at `TypePos::AggregateElement` says so instead.
            // The real elision shape `X{5}` is untouched: a literal —
            // any TYPED non-class element — makes `type_unusable` false,
            // so `require_typed` answers null and the arm below runs
            // exactly as before. A base slot whose own class is unknown
            // is likewise left alone.
            if (probe && slot_type && slot_type->kind == TypeKind::Struct
                && slot_type->class_def) {
                if (probe->kind == IrKind::Placeholder) return probe;
                if (IrNodePtr ph = require_typed(
                        *this, *probe, TypePos::AggregateElement,
                        "base subobject of ", slot_type->class_def,
                        *elem)) {
                    return ph;
                }
            }
            // #1245 — and the RIGHT-type half of the same decision: a
            // typed class value that is neither the base nor derived
            // from it cannot be brace-elided into a scalar first
            // member. A `hard_placeholder`, because the site has
            // PROVED the program ill-formed rather than "cpplet cannot
            // lower this here" — the NSDMI and global-init routes must
            // not zero-fill over it (#1106).
            if (probe && base_slot_element_cannot_elide(*probe, slot_type)) {
                return hard_placeholder(
                    *elem, base_slot_refusal_reason(*probe, slot_type));
            }
            // #677 — brace ELISION into a STATEFUL base
            // ([dcl.init.aggr]/15): `X{5}` for `struct X : A { int d; }`
            // hands `5` to A's own first element, NOT to `d`. The
            // previous quiet fallback to the legacy own-members mapping
            // put the value in the wrong subobject silently. Modelled
            // for FLAT bases (no sub-bases, no virtual bases) — the
            // base's own elements take the next initializers, packed
            // into a nested Construct for the base slot; deeper
            // elision keeps the old behaviour via the caller.
            Class* base_cls = slot_type ? slot_type->class_def : nullptr;
            if (!base_cls || !base_cls->virtual_subobjects.empty()) {
                return nullptr;
            }
            for (const Class* org : base_cls->field_origin) {
                if (org != base_cls) return nullptr;
            }
            auto sub = make_node(IrKind::Construct, *elem);
            sub->class_ref = base_cls;
            sub->type = slot_type;
            for (std::size_t f = 0;
                 f < base_cls->fields.size() && cursor < elems.size(); ++f) {
                IrNodePtr v = lower_aggregate_element(
                    *elems[cursor], base_cls->fields[f].type,
                    spelled_field_type(base_cls, f), destination_field_type(base_cls, f));
                if (!v) return nullptr;
                sub->children.push_back(std::move(v));
                ++cursor;
            }
            vals.push_back(std::move(sub));
            continue;
        }
        IrNodePtr v = lower_aggregate_element(*elem, slot_type,
                                              spelled_field_type(cls, slot), destination_field_type(cls, slot));
        if (!v) return nullptr;
        vals.push_back(std::move(v));
        ++cursor;
    }
    if (cursor < elems.size()) return nullptr;   // too many elements
    // The elements the list leaves out ([dcl.init.aggr]/5), a base among
    // them, where `{}` runs a constructor. An `X{}` with none is left to the
    // legacy path (empty `Construct`, all slots defaulted).
    vals.resize(slots.size());
    for (std::size_t s = 0; s < slots.size(); ++s) {
        TypePtr t = cls->fields[slots[s]].type;
        if (vals[s] || (slots[s] < cls->field_init_ast.size() && cls->field_init_ast[slots[s]])
            || !omitted_element_needs_init(t))
            continue;
        vals[s] = build_omitted_element(t, init_list);
        if (!vals[s]) return nullptr;
    }
    lower_omitted_elements_in_place(cls, slots, vals);
    order_temps_by_element(temps_before, vals);
    while (!vals.empty() && !vals.back()) vals.pop_back();
    if (vals.empty()) return nullptr;

    auto out = make_node(IrKind::Construct, init_list);
    out->class_ref = cls;
    out->type = cls_type;
    out->construct_covers_bases = true;
    for (auto& v : vals) out->children.push_back(std::move(v));
    return out;
}

// Build the unrolled IR for `T name = { e0, e1, … };` or the
// designated form `{ .a = …, .b = … }` against a class type:
//
//   Block {
//     VarDecl name (Struct T)             ← default-init
//     Assign FieldAccess(name, 0) = e0
//     Assign FieldAccess(name, 1) = e1
//     …
//   }
//
// For designators, the field index comes from the class's own
// data members (looked up by name). For positional elements, the
// index walks the class's own data members in source order.
// Returns null if anything looks unhandled — caller falls back
// to the regular var-decl lowering (which emits a placeholder).
// Ctor selection delegates — the implementations (and the policy
// docs that govern them) live in callable_select.{h,cpp} (#471).
// Kept as Lowerer members so the ~15 call sites across the lower_*
// files stay unchanged.
Function* Lowerer::pick_constructor(Class* cls, std::size_t arg_count) {
    return callable_select::pick_constructor_by_arity(cls, arg_count);
}

Function* Lowerer::pick_constructor(Class* cls,
                            const std::vector<TypePtr>& arg_types) {
    return callable_select::pick_constructor_by_types(
        module_->target.info, cls, arg_types);
}

// #2160 r3 — the per-argument constness the constructor scorer's UDC
// tier asks `pick_scalar_conversion` with: the same
// `ast_receiver_is_const` reading `apply_user_conversion` takes of the
// operand it converts, so viability and emission ask ONE question.
std::vector<bool> Lowerer::arg_constness(
        const std::vector<const Node*>& arg_asts) {
    std::vector<bool> out;
    out.reserve(arg_asts.size());
    for (const Node* a : arg_asts) {
        out.push_back(a && a->kind != NodeKind::InitList
                      && ast_receiver_is_const(*a));
    }
    return out;
}

// #2631 r2 — see lower_internal.h. Read off the clause's semantic type
// (`infer_type`): an enumeration is a NameRef there while its IR type is
// a plain `Int`, and a pointer keeps its pointee's cv, which the IR type
// drops. An alias spelling (`std::size_t`) is not proven — Unknown is
// the safe answer (the pre-#2631 element scoring).
callable_select::Brace1Elem Lowerer::brace1_elem_kind(const Node* arg) {
    using callable_select::Brace1Elem;
    if (arg && arg->kind == NodeKind::InitList && arg->children.empty())
        return Brace1Elem::NoElement;
    if (!arg || arg->kind != NodeKind::InitList
        || arg->children.empty() || !arg->children[0]) {
        return Brace1Elem::Unknown;
    }
    if (arg->children.size() > 1) {
        // #3034 — `j({{1, 2}, {3, 4}})`: nothing but braced clauses;
        // `v({1, 2})`: nothing but arithmetic literals.
        bool lists = true, literals = true;
        for (const auto& c : arg->children) {
            if (!c) return Brace1Elem::Unknown;
            lists = lists && c->kind == NodeKind::InitList;
            literals = literals
                && (c->kind == NodeKind::IntegerLit
                    || c->kind == NodeKind::FloatLit
                    || c->kind == NodeKind::CharLit
                    || c->kind == NodeKind::BoolLit);
        }
        return lists ? Brace1Elem::BracedList
             : literals ? Brace1Elem::Arithmetic : Brace1Elem::Unknown;
    }
    const Node& clause = *arg->children[0];
    switch (clause.kind) {
        case NodeKind::IntegerLit:
        case NodeKind::FloatLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
            return Brace1Elem::Arithmetic;
        case NodeKind::InitList:
            return Brace1Elem::BracedList;
        case NodeKind::DesignatedInit:
            return Brace1Elem::Unknown;
        default:
            break;
    }
    // #3034 — an enumerator: an enumeration is never `Arithmetic` here
    // (an `int` does not convert to it, nor a scoped one to an `int`).
    {
        const Node* leaf = &clause;
        if (clause.kind == NodeKind::QualifiedName && !clause.children.empty()
            && clause.children.back())
            leaf = clause.children.back().get();
        const Declaration* d = leaf->resolved_decl ? leaf->resolved_decl
                                                   : clause.resolved_decl;
        if ((clause.kind == NodeKind::NameRef
             || clause.kind == NodeKind::QualifiedName)
            && d && d->kind == DeclKind::Enumerator) {
            return d->enum_decl_node
                    && d->enum_decl_node->keyword_id != KeywordId::Class
                ? Brace1Elem::UnscopedEnum : Brace1Elem::Unknown;
        }
    }
    NodePtr t = infer_type(clause, st_, current_scope_);
    const Node* n = t.get();
    while (n && (n->kind == NodeKind::ReferenceType
                 || n->kind == NodeKind::QualifiedType)
           && !n->children.empty()) {
        n = n->children[0].get();
    }
    if (!n) return Brace1Elem::Unknown;
    if (n->kind == NodeKind::BuiltinType) {
        return n->keyword_id == KeywordId::Void
                || n->keyword_id == KeywordId::Nullptr
            ? Brace1Elem::Unknown : Brace1Elem::Arithmetic;
    }
    if (n->kind == NodeKind::PointerType && !n->children.empty()
        && n->children[0]
        && n->children[0]->kind != NodeKind::QualifiedType) {
        return Brace1Elem::PlainPointer;
    }
    return Brace1Elem::Unknown;
}

// Contract in lower_internal.h.
const Node& Lowerer::initializer_of(const Class* cls, const Node& holder) {
    if (!cls || !cls->ast_back || holder.children.size() != 1 || !holder.children[0]) return holder;
    const Node& only = *holder.children[0];
    if (holder.kind == NodeKind::ParenGroup && only.kind == NodeKind::ArgList) {
        const Node& inner = initializer_of(cls, only);
        return &inner == &only ? holder : inner;
    }
    const bool in_parentheses = holder.kind == NodeKind::ArgList || holder.kind == NodeKind::ParenExpr;
    if ((!in_parentheses && holder.kind != NodeKind::InitList) || only.kind != NodeKind::InitList) return holder;
    const Scope* const body = st_.scope_for(cls->ast_back);
    if (!body || !body->owning_decl) return holder;
    if (!in_parentheses) {   // `T{{…}}`: the types of the elements refuse no nested list
        report_list_initialization_error(cls, holder);
        return holder;
    }
    using By = ListTaker::By;
    const ListTaker taker = constructor_taking_list(only, *body->owning_decl, st_, current_scope_);
    const char* const error = taker.by == By::None ? "no constructor takes the braced list"
        : taker.by == By::Ambiguous ? "the call of a constructor with the braced list is ambiguous"
        : taker.by == By::Copy && taker.by_explicit
        ? "the chosen constructor is explicit in copy-list-initialization" : nullptr;
    if (error && deleted_call_reported_.insert(NodeKey{&only}).second)
        report_lowering_error(diag_loc(only), error);
    return taker.by == By::Copy ? only : holder;
}

// Contract in lower_internal.h.
void Lowerer::report_list_initialization_error(const Class* cls, const Node& list) {
    const Scope* const body = cls && cls->ast_back ? st_.scope_for(cls->ast_back) : nullptr;
    if (!body || !body->owning_decl || constexpr_if_depth_ != 0
        || deleted_call_reported_.count(NodeKey{&list})) return;
    const char* const error = list_initialization_error(list, *body->owning_decl, st_, current_scope_);
    if (!error) return;
    deleted_call_reported_.insert(NodeKey{&list});
    const Node* const nested = list.children.size() == 1 ? list.children[0].get() : nullptr;
    report_lowering_error(diag_loc(nested && nested->kind == NodeKind::InitList ? *nested : list), error);
}

std::vector<callable_select::Brace1Elem> Lowerer::brace1_elem_kinds(
        const std::vector<const Node*>& arg_asts) {
    std::vector<callable_select::Brace1Elem> out;
    out.reserve(arg_asts.size());
    for (const Node* a : arg_asts) out.push_back(brace1_elem_kind(a));
    return out;
}

// Emit `Block(VarDecl(default a), ExprStmt(Call(ctor, &a, args)))`
// when `cls` has a user-declared ctor with matching arity. Returns
// nullptr when no ctor is found — caller falls through to the
// existing aggregate / placeholder paths. `args_holder` is the
// node carrying the call-side argument children (an `InitList` for
// `A a{4, 5}`, an `ArgList` for `A a(4, 5)`).
// Pick a constructor whose first non-default param has IR
// type `Struct(initializer_list<E>)`. Returns the ctor and
// sets `out_il_cls` to the initializer_list class instance
// (so callers can find its `begin_` / `size_` fields). Multi-
// param IL ctors are allowed if the trailing params have
// default args — `vector(initializer_list<T>, Allocator =
// Allocator())` fits the common case.
Function* Lowerer::pick_il_constructor(Class* cls, Class*& out_il_cls) {
    const std::vector<ListCtor> all = list_constructors(cls);
    out_il_cls = all.size() == 1 ? all[0].list : nullptr;
    return all.size() == 1 ? all[0].fn : nullptr;
}

// Contract in lower_internal.h.
std::vector<Lowerer::ListCtor> Lowerer::list_constructors(const Class* cls, const Function* of_template) {
    std::vector<ListCtor> out;
    for (Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls || m->params.size() < 2)
            continue;   // [this, il, …]
        // (A template gives a constructor for each list anew: `list_ctor_of_template`.)
        if (m != of_template && (m->is_template_instance
                                 || (m->inherited_from && m->inherited_from->is_template_instance)))
            continue;
        const Variable* p = m->params[1].get();
        if (!p || !callable_select::is_initializer_list_type(p->type)) continue;
        const bool ref = p->type->kind == TypeKind::Reference;
        if (ref && !p->type->ref_is_rvalue && p->ast_back
            && !p->ast_back->children.empty() && p->ast_back->children[0]) {
            // The list is an rvalue: no `T&`, no `const volatile T&`
            // ([dcl.init.ref]/5).
            const Node* t = p->ast_back->children[0].get();
            const value_category::AliasReducer reduce = [this](const Node& tid) -> NodePtr {
                return try_reduce_alias_template_id(tid, st_);
            };
            if (!value_category::is_cv_qualified_type(t, KeywordId::Const, reduce)
                || value_category::is_cv_qualified_type(t, KeywordId::Volatile, reduce))
                continue;
        }
        // #3034 — [over.match.list]/1.1: the initializer-list
        // constructors are tried with the braced list as the SINGLE
        // argument, so one whose further parameters are not all
        // defaulted (`T(initializer_list<P>, size_type, int = 0)`, the
        // unordered containers' `(il, n)`) is not a candidate of this
        // phase — not a rival that makes the pick ambiguous.
        if (!callable_select::ctor_accepts_arity(*m, 1)) continue;
        out.push_back({m, (ref ? p->type->pointee : p->type)->class_def});
    }
    return out;
}

// Contract in lower_internal.h.
Lowerer::ListCtor Lowerer::list_ctor_of_template(Class* cls, const Node& list) {
    if (list.children.empty() || !callable_select::class_declares_ctor_template(cls)) return {};
    Node holder;
    holder.kind = NodeKind::ArgList;
    holder.start_loc = list.start_loc;
    holder.end_loc = list.end_loc;
    holder.children.push_back(deep_copy(list));
    ctor_templates_asked_ = CtorTemplates::List;
    Function* const fn = try_instantiate_own_ctor_template(cls, holder, list, CtorTemplateConstraints::Decide,
                                                           InitCategory::AsWritten, /*copy_candidate=*/false);
    if (fn)
        for (const ListCtor& c : list_constructors(cls, fn))
            if (c.fn == fn) return c;
    return {};
}

ListArgument Lowerer::list_taken(const ListCtor& ctor, const Node& list) {
    const Variable& p = *ctor.fn->params[1];
    const Class* const cls = ctor.fn->owning_class;
    if (!p.ast_back || p.ast_back->children.empty() || !p.ast_back->children[0]) return {};
    return list_argument_taken(list, *p.ast_back->children[0], st_, current_scope_,
                               cls && cls->ast_back ? st_.scope_for(cls->ast_back) : nullptr);
}

// Contract in lower_internal.h.
Lowerer::ListCtor Lowerer::best_list_ctor(const std::vector<ListCtor>& ctors, const Node& args,
                                          const std::vector<TypePtr>& arg_types) {
    using namespace callable_select;
    if (ctors.size() == 1) return ctors[0];
    // Bands of `second_standard_conversion_rank`, a user-defined conversion
    // below them; -1: not known.
    constexpr int kUserDefined = 0;
    const auto rank_to = [&](const auto& rank_to, const TypePtr& e, const Node& elem, TypePtr a) -> int {
        const auto arith = [](const TypePtr& t) {
            return !t->enum_of && !t->member_of
                && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                    || t->kind == TypeKind::Bool);
        };
        // [over.ics.list]/8, /10: a class takes a list by a user-defined
        // conversion; a scalar takes `{}` as it is, `{x}` like `x`.
        if (elem.kind == NodeKind::InitList) {
            if (e->kind == TypeKind::Struct) return kUserDefined;
            if (e->kind == TypeKind::Array || elem.children.size() > 1) return -1;
            if (elem.children.empty()) return kScalarConvExact;
            if (!elem.children[0] || elem.children[0]->kind == NodeKind::InitList) return -1;
            FullExprFrame probe(*this, FrameKind::Speculative);   // dropped
            const IrNodePtr x = lower_expr(*elem.children[0]);
            return rank_to(rank_to, e, *elem.children[0], x ? x->type : nullptr);
        }
        while (a && a->kind == TypeKind::Reference) a = a->pointee;
        if (!a) return -1;
        if (a == e) return kScalarConvExact;
        if (e->kind == TypeKind::Struct)
            return a->kind == TypeKind::Struct && class_is_base_of(e->class_def, a->class_def)
                ? kScalarConvConversion : kUserDefined;
        if (a->kind == TypeKind::Struct) return kUserDefined;
        if (arith(a) && arith(e))
            return second_standard_conversion_rank(module_->target.info, a, e);
        if (a->kind == TypeKind::Array && e->kind == TypeKind::Pointer
            && a->array.elem == e->pointee)
            return kScalarConvExact;
        return e->kind == TypeKind::Pointer && !e->member_of ? kScalarConvConversion : -1;
    };
    std::vector<int> ranks;
    for (const ListCtor& c : ctors) {
        IlFields f;
        if (!resolve_il_fields(c.list, f) || !f.elem_type) return {};
        int worst = kScalarConvExact;
        std::size_t k = 0;
        for (const auto& el : args.children) {
            if (!el) continue;
            const int r = rank_to(rank_to, f.elem_type, *el, k < arg_types.size() ? arg_types[k] : nullptr);
            ++k;
            if (r < 0) return {};
            worst = std::min(worst, r);
        }
        ranks.push_back(worst);
    }
    // [over.ics.rank]/3.2.3: of two references, the `&&` binds the rvalue.
    const auto better = [&](std::size_t i, std::size_t j) {
        if (ranks[i] != ranks[j]) return ranks[i] > ranks[j];
        const TypePtr p = ctors[i].fn->params[1]->type, q = ctors[j].fn->params[1]->type;
        if (ctors[i].list == ctors[j].list && p->kind == TypeKind::Reference
            && q->kind == TypeKind::Reference && p->ref_is_rvalue != q->ref_is_rvalue) return p->ref_is_rvalue;
        // [over.match.best]/2.4
        return !ctors[i].fn->is_template_instance && ctors[j].fn->is_template_instance;
    };
    for (std::size_t i = 0; i < ctors.size(); ++i) {
        bool best = true;
        for (std::size_t j = 0; j < ctors.size() && best; ++j) best = i == j || better(i, j);
        if (best) return ctors[i];
    }
    return {};
}

// The object an `initializer_list` constructor is called with, as its first
// parameter takes it: a value, or the address of the object (a reference).
IrNodePtr Lowerer::pass_list_object(IrNodePtr list, const Function& ctor,
                                    const Node& src) {
    const TypePtr pt = ctor.params.size() > 1 && ctor.params[1]
        ? ctor.params[1]->type : nullptr;
    if (pt && pt->kind == TypeKind::Reference)
        return bind_ref(std::move(list), pt, src, RefBind::Initialise,
                        /*dest_type_ast=*/nullptr);
    return to_rvalue(std::move(list));
}

static bool element_provably_not(const TypePtr& e, const Node& elem, const TypePtr& a);

// A null pointer constant that is written as one ([conv.ptr]/1).
static bool null_pointer_literal(const Node& elem) {
    const Node* lit = &elem;
    while (lit->kind == NodeKind::ParenExpr && !lit->children.empty() && lit->children[0])
        lit = lit->children[0].get();
    return lit->kind == NodeKind::NullPtrLit
        || (lit->kind == NodeKind::IntegerLit && lit->int_value == 0);
}

// See declaration in lower_internal.h.
bool Lowerer::il_elems_convertible(const Node& args,
                                   const std::vector<TypePtr>& arg_types,
                                   Class* il_cls) {
    IlFields f;
    if (!resolve_il_fields(il_cls, f)) return false;
    TypePtr e = f.elem_type;
    if (!e) return false;
    auto arith = [](const TypePtr& t) {
        return t && (t->kind == TypeKind::Int
                     || t->kind == TypeKind::Float
                     || t->kind == TypeKind::Bool);
    };
    std::size_t k = 0;
    for (const auto& c : args.children) {
        if (!c) continue;
        const Node& elem = *c;
        TypePtr a = k < arg_types.size() ? arg_types[k] : nullptr;
        ++k;
        // A nested brace element (`{{1, 2}, {3}}`) is list-initialised
        // straight into the E slot by `emit_il_backing_elem`, so judge
        // it by shape: `lower_expr` types it as the "multi-element
        // brace-init" placeholder, i.e. `a` is useless here.
        if (elem.kind == NodeKind::InitList) {
            if (e->kind == TypeKind::Struct || e->kind == TypeKind::Array) {
                continue;
            }
            // `{{1}}` into a scalar E is the degenerate single-element
            // shape `lower_expr` already unwraps; anything wider is not
            // something the backing-array emitter can place.
            if (elem.children.size() == 1 && arith(e)) continue;
            // `{{}}`: one element, zero ([dcl.init.list]/3.11).
            if (elem.children.empty()) continue;
            return false;
        }
        // No usable type for this element — `lower_expr` could not
        // type it, or the caller had nothing lowered. UNKNOWN IS NOT
        // A REJECTION: answering false here would move the whole
        // initialisation off the IL route on no evidence at all.
        if (!a) continue;
        if (a->kind == TypeKind::Reference && a->pointee) a = a->pointee;
        if (a == e) continue;
        // The one family this lowering PROVABLY cannot place: a
        // pointer or array element into an arithmetic E. There is no
        // conversion for it anywhere in the element emitter —
        // `emit_il_backing_elem`'s helper goes builtin→class, never
        // pointer→arithmetic — so the element would be stored raw.
        // This is the #860 shape and the #853 guard in one line:
        // `std::string{"abc"}` must reach `basic_string(const
        // CharT*)` rather than build an `initializer_list<char>`
        // holding one `const char*`.
        if (arith(e)
            && (a->kind == TypeKind::Pointer || a->kind == TypeKind::Array)) {
            return false;
        }
        // A CLASS element into an arithmetic E is the same story from
        // the other side: reaching `char` from a class needs a
        // conversion FUNCTION, which the element emitter does not
        // run. (This is what keeps `vector<int> v{other_vector}` on
        // the copy constructor.)
        if (arith(e) && a->kind == TypeKind::Struct) return false;
        if (element_provably_not(e, elem, a)) return false;
        // Everything else is ADMITTED, deliberately one-sided in the
        // direction that keeps list-initialisation on the IL route:
        //   * class E from any element — the converting ctor may be a
        //     TEMPLATE (`function<int()>` from a closure type) or a
        //     class→class converting ctor, and `pick_constructor`
        //     sees neither, so probing it here and rejecting on a
        //     miss would silently drop real initializer_list ctors
        //     (`Box b{A(1), A(2)}`, `vector<function<int()>> v{f, g}`);
        //   * pointer E from a literal `0`, from a class that converts;
        //   * anything whose viability this coarse check cannot judge.
        // Being wrong in this direction costs a raw store on the IL
        // route; being wrong in the other costs the IL ctor itself,
        // i.e. aggregate-initialising a class's private members —
        // strictly worse, and the regression #859/#860's first cut
        // introduced.
        continue;
    }
    return true;
}

// See declaration in lower_internal.h — the ONE predicate all four
// list-initialisation spellings ask.
Function* Lowerer::select_il_ctor(Class* cls, const Node& args,
                                  const std::vector<TypePtr>* arg_types,
                                  Class*& out_il_cls) {
    out_il_cls = nullptr;
    if (!cls) return nullptr;
    // [dcl.init]/16 — only the BRACE spelling is list-initialisation,
    // so `T(a, b)`'s `ArgList` never reaches phase 1; and
    // [dcl.init.list]/3.4 value-initialises the empty list `T{}`
    // through the default constructor, when `T` has one
    // ([over.match.list]/1). A class with none runs its
    // `initializer_list` constructor on an empty list.
    if (args.kind != NodeKind::InitList
        || (args.children.empty() && has_default_ctor(cls))) {
        return nullptr;
    }
    std::vector<ListCtor> ctors = list_constructors(cls);
    const ListCtor of_template = list_ctor_of_template(cls, args);
    if (of_template.fn) ctors.push_back(of_template);
    if (ctors.empty()) return nullptr;
    std::vector<TypePtr> probed;
    if (!arg_types) {
        // The caller has no lowered elements (the declaration and
        // call-argument sites hand the brace list straight to a
        // builder). Probe them here — the IR is thrown away either
        // way, so run the probe under its OWN `block_locals_` frame
        // and drop that frame: a class temp `lower_expr` materialised
        // on the way would otherwise be registered for scope-exit
        // destruction while no surviving IR ever constructs it (the
        // same "register only once the builder commits" rule the
        // #853 sites follow, one level up).
        FullExprFrame probe(*this, FrameKind::Speculative);   // dropped
        for (const auto& c : args.children) {
            if (!c) continue;
            // A nested brace element is judged by SHAPE in
            // `il_elems_convertible` (`lower_expr` has no target type
            // for it and would only mint a placeholder), so don't
            // spend a lowering on it.
            if (c->kind == NodeKind::InitList) {
                probed.push_back(nullptr);
                continue;
            }
            IrNodePtr ir = lower_expr(*c);
            probed.push_back(ir ? ir->type : nullptr);
        }
        arg_types = &probed;
    }
    using Taken = ListArgument::Taken;
    std::vector<ListCtor> viable;
    std::vector<ListArgument> taken;
    for (const ListCtor& c : ctors) {
        const ListArgument t = list_taken(c, args);
        if (t.taken == Taken::No
            || (t.taken == Taken::Unknown && !il_elems_convertible(args, *arg_types, c.list)))
            continue;
        viable.push_back(c);
        taken.push_back(t);
    }
    if (viable.empty()) return nullptr;
    const auto takes_all = [&](const ListCtor& c, const ListArgument& t) {
        if (t.taken == Taken::Yes) return true;
        IlFields f;
        return resolve_il_fields(c.list, f)
            && std::all_of(args.children.begin(), args.children.end(), [&](const NodePtr& e) {
                   return !e || element_conversion(f.elem_type, *e) == ElemConv::Yes;
               });
    };
    bool known_ranks = false;
    if (viable.size() > 1) {
        // One that is known to take every element goes before one that is only
        // not known to refuse: that one converts by a user's function at best.
        // Of those of a known rank the best remain.
        std::vector<ListCtor> known;
        bool unranked = false;
        int best_rank = ListArgument::kByUser;
        for (const ListArgument& t : taken)
            if (t.taken == Taken::Yes) best_rank = std::min(best_rank, t.rank);
        for (std::size_t i = 0; i < viable.size(); ++i) {
            if (!takes_all(viable[i], taken[i])) continue;
            unranked = unranked || taken[i].taken != Taken::Yes;
            if (taken[i].taken != Taken::Yes || taken[i].rank == best_rank)
                known.push_back(viable[i]);
        }
        known_ranks = !known.empty() && !unranked;
        if (!known.empty()) viable = std::move(known);
    }
    ListCtor best = best_list_ctor(viable, args, *arg_types);
    if (!best.fn && viable.size() == 2 && viable.back().fn == of_template.fn)
        best = viable.front();   // not known to be worse than the template
    // No other constructor is asked once one of these is viable
    // ([over.match.list]/1).
    if (!best.fn && known_ranks && constexpr_if_depth_ == 0 && !diag_.has_error_at(diag_loc(args))
        && deleted_call_reported_.insert(NodeKey{&args}).second)
        report_lowering_error(diag_loc(args), "call to constructor of class '"
            + std::string(cls->name) + "' is ambiguous: two of its "
              "'std::initializer_list' constructors take the list");
    // An element is admitted above unless it provably cannot become an E. Of
    // several constructors, or for a reference to a list, that is not enough
    // where an ordinary constructor may take the elements: each must be known
    // to convert (`V(const std::initializer_list<Ec>&)` beside `V(int, int)`).
    if (best.fn && (ctors.size() > 1 || best.fn->params[1]->type->kind == TypeKind::Reference)
        && ordinary_ctor_may_take(cls, args, *arg_types)
        && !takes_all(best, list_taken(best, args))) return nullptr;
    out_il_cls = best.list;
    return best.fn;
}

// Contract in lower_internal.h.
bool Lowerer::ordinary_ctor_may_take(const Class* cls, const Node& args,
                                     const std::vector<TypePtr>& arg_types) {
    if (callable_select::class_declares_ctor_template(cls)) return true;
    std::vector<const Node*> elems;
    for (const auto& c : args.children) if (c) elems.push_back(c.get());
    const auto type_of = [&](std::size_t i) {
        TypePtr a = i < arg_types.size() ? arg_types[i] : nullptr;
        while (a && a->kind == TypeKind::Reference) a = a->pointee;
        return a;
    };
    for (const Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls
            || !callable_select::ctor_accepts_arity(*m, elems.size())
            || (m->params.size() > 1 && m->params[1]
                && callable_select::is_initializer_list_type(m->params[1]->type)))
            continue;
        // A copy takes an object of the class, or one that converts to it.
        if (callable_select::copy_move_ctor(*m, cls) != callable_select::CopyMoveCtor::No
            && type_of(0) && type_of(0)->kind != TypeKind::Struct)
            continue;
        bool may = true;
        for (std::size_t i = 0; i < elems.size() && may && i + 1 < m->params.size(); ++i) {
            TypePtr p = m->params[i + 1] ? m->params[i + 1]->type : nullptr;
            while (p && p->kind == TypeKind::Reference) p = p->pointee;
            const TypePtr a = type_of(i);
            // A closure converts to a function pointer and to nothing else.
            if (p && a && a->kind == TypeKind::Struct && class_is_lambda_closure(a->class_def)
                && (p->kind == TypeKind::Int || p->kind == TypeKind::Float
                    || (p->kind == TypeKind::Pointer && p->pointee
                        && p->pointee->kind != TypeKind::Function)))
                may = false;
            else may = !p || !a || elems[i]->kind == NodeKind::InitList
                || (!element_provably_not(p, *elems[i], a)
                    && element_conversion(p, *elems[i]) != ElemConv::No);
        }
        if (may) return true;
    }
    return false;
}

// Find an own-field by name in `cls`'s own field list, skipping
// inherited base slots.
bool Lowerer::find_own_field(Class* cls, std::string_view name,
                     std::uint32_t& out_idx, TypePtr& out_type) {
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size()
            && cls->field_origin[i] != cls) continue;
        if (cls->fields[i].name == name) {
            out_idx = static_cast<std::uint32_t>(i);
            out_type = cls->fields[i].type;
            return true;
        }
    }
    return false;
}

// A lexical name cannot acquire a binding from a base which was
// dependent at the definition. Calls get here after semantic ADL has run.
bool Lowerer::diagnose_dependent_base_name(const Node& name, bool call) {
    if (!current_class_ || !current_scope_ || constexpr_if_depth_ != 0
        || name.kind != NodeKind::NameRef || name.is_global_qualified
        || name.unqualified_lookup_bound_at_definition) return false;
    bool dependent_base = false;
    for (bool dep : current_class_->base_is_dependent) dependent_base |= dep;
    if (!dependent_base) return false;
    if (call && name.resolved_decl && name.resolved_decl->kind == DeclKind::Function) {
        const Scope* owner = name.resolved_decl->owning_scope;
        while (owner && owner->kind == ScopeKind::TemplateParams) owner = owner->parent;
        if (owner && (owner->kind == ScopeKind::Namespace || owner->kind == ScopeKind::Global))
            return false; // the dependent call found a free function through ADL
    }
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = current_scope_;
    req.tu = name.tu_index;
    req.definition_context = true;
    if (!lookup_declared_before(st_, req, name.tu_order).dependent_base_only)   // #2612
        return false;
    const std::string message = "unqualified name '" + std::string(name.text)
        + "' is not visible in the template definition (member of a dependent base)";
    if (deleted_call_reported_.insert(NodeKey{&name}).second)
        report_lowering_error(diag_loc(name), message);
    return true;
}

// #1940 r2 — see the declaration. A field is VISIBLE when `cls` owns
// it or it is reached through one of `cls`'s NON-dependent base edges;
// it is HIDDEN when it exists only below a dependent edge of `cls`. Depth-bounded like every hierarchy walk here.
bool Lowerer::unqualified_field_only_in_dependent_bases(
        std::string_view name) {
    Class* cls = current_class_;
    if (!cls) return false;
    // The class's own scope declaring the name — a member, or a
    // using-declaration (`using B<T>::fn;` makes the dependent base's
    // member a member of this class, [namespace.udecl]/1) — is found
    // first, and is not this rule's business.
    const Scope* cs = current_scope_;
    while (cs && cs->kind != ScopeKind::Class) cs = cs->parent;
    if (cs && cs->find_direct(name)) return false;
    // `any` — the name is a field anywhere below; `visible` — reached
    // through non-dependent edges only.
    struct Walk {
        Lowerer& L;
        std::string_view name;
        bool any = false;
        bool visible = false;
        void run(Class* c, bool dep_path, int depth) {
            if (!c || depth > 64 || visible) return;
            for (std::size_t i = 0; i < c->fields.size(); ++i) {
                if (i < c->field_origin.size() && c->field_origin[i] != c)
                    continue;
                if (c->fields[i].name == name) {
                    any = true;
                    if (!dep_path) visible = true;
                    break;
                }
            }
            for (std::size_t b = 0; b < c->bases.size(); ++b) {
                // Only `cls`'s OWN base edges matter: a base reached
                // is a complete class, whose own lookup examines all
                // of ITS bases ([temp.dep]/3 speaks of the template
                // being defined, not of the classes it derives from).
                const bool dep = depth == 0
                                 && b < c->base_is_dependent.size()
                                 && c->base_is_dependent[b];
                run(c->bases[b], dep_path || dep, depth + 1);
            }
        }
    } w{*this, name};
    w.run(cls, false, 0);
    return w.any && !w.visible;
}

// Synthesise `Block(
//     VarDecl(__il_arr),
//     for k in 0..N-1: Assign(Subscript(__il_arr, k), elem_k),
//     VarDecl(__il_obj),
//     Assign(FieldAccess(__il_obj, begin_), &__il_arr[0]),
//     Assign(FieldAccess(__il_obj, size_), N),
//     VarDecl(user),
//     ExprStmt(Call(ctor, &user, __il_obj)),
//  )`
// when the matched ctor takes an `initializer_list<E>` by value
// and the call site is a brace-init. The user's `v_ptr` Variable
// ends up holding the ctor's effect on its `this` storage.
// CB-47: `std::initializer_list<E> il{e0, e1, …};` — synthesise
// backing storage and bind the user's variable as the IL view.
//
//   Block {
//     E[N] __il_arr;
//     __il_arr[k] = e_k …
//     <user> il;                       ← default-init (begin_=0,size_=0)
//     il.begin_ = &__il_arr[0];
//     il.size_  = N;
//   }
//
// Returns null if the IL class's expected `begin_` / `size_`
// fields can't be located (silently falls back to the bare
// VarDecl path so existing constexpr-only consumers keep
// working).
// See declaration in lower_internal.h.
bool Lowerer::emit_il_backing_elem(IrNode& block, const Node& elem_ast,
                           TypePtr elem_type, Variable* arr_var,
                           TypePtr arr_type, std::uint32_t k,
                           const Node& loc_ast) {
    auto subs = make_node(IrKind::Subscript, loc_ast);
    subs->type = elem_type;
    {
        auto vr = make_node(IrKind::VarRef, loc_ast);
        vr->var_ref = arr_var;
        vr->type = arr_type;
        subs->children.push_back(std::move(vr));
    }
    {
        auto idx = make_node(IrKind::IntConst, loc_ast);
        idx->int_value = static_cast<std::int64_t>(k);
        idx->type = module_->types.int_t(::target::IntKind::Int);
        subs->children.push_back(std::move(idx));
    }
    if (elem_ast.kind == NodeKind::InitList
        && elem_type && elem_type->kind == TypeKind::Struct
        && elem_type->class_def
        && !callable_select::is_initializer_list_type(elem_type)
        && list_init_needs_call(elem_type->class_def, elem_ast)) {
        if (!emit_member_ctor_call(block, elem_type->class_def, *subs,
                                   elem_ast, /*check_access=*/true))   // #2956
            return false;
        // [except.ctor]/3 — as below: `sum({{1}, {throwing()}})` ends the
        // first element alone.
        mark_ctor_progress(*block.children.back(), arr_var, k);
        return true;
    }
    // #1050 B3 — the backing array's element slot is an aggregate
    // element like any other, and `lower_aggregate_element` IS the
    // funnel entry for one (`own_converted_aggregate_element`, #1042).
    // Two leftovers of the pre-funnel shape used to sit on top of it:
    //
    //   * an outer `to_rvalue` over the funnel's OUTPUT. Every path out
    //     of `lower_aggregate_element` is already an rvalue — `as_value`
    //     decays the declined and elided ones itself — so the wrap was a
    //     no-op except on the one shape it must never touch: the
    //     `Materialize` the funnel builds for a dtor-only class's
    //     bitwise copy (`struct D { int v; ~D(); }`). Wrapping THAT in
    //     `LValueToRValue` turns the object the funnel just constructed
    //     back into an image of it, which is exactly the census's
    //     "assignment RHS is not built by the funnel" row.
    //
    //   * the #801 converting-constructor tail. Since #1042 the
    //     conversion runs INSIDE the funnel, on the way in, so this
    //     copy always declined (its source is already an `E`) — dead
    //     code that only made the site look like it had a second
    //     policy of its own.
    //
    // `__il_arr` itself is still never destroyed; that is #1002 and is
    // deliberately out of scope here.
    auto rhs = lower_aggregate_element(elem_ast, elem_type,
                                       /*initializer_list element: no reference*/ nullptr);
    if (!rhs) return false;
    auto assign = make_node(IrKind::Assign, loc_ast);
    assign->type = elem_type;
    assign->children.push_back(std::move(subs));
    assign->children.push_back(std::move(rhs));
    auto stmt = make_node(IrKind::ExprStmt, loc_ast);
    stmt->children.push_back(std::move(assign));
    // [except.ctor]/2 per ELEMENT (#1050 B7 review): now that the array
    // is destroyed (#1002), an element the list never reached — the
    // list's third `E(3)` when `E(99)` threw — must not get a `~E`. The
    // same progress mark array MEMBERS carry (#764): `emit_array_dtor_
    // calls` guards element `k` on it.
    mark_ctor_progress(*stmt, arr_var, k);
    block.children.push_back(std::move(stmt));
    return true;
}

// See declaration in lower_internal.h.
bool Lowerer::resolve_il_fields(Class* il_cls, IlFields& out) {
    if (!il_cls) return false;
    if (!find_own_field(il_cls, "begin_", out.begin_idx, out.begin_type)) {
        return false;
    }
    if (!out.begin_type
        || out.begin_type->kind != TypeKind::Pointer
        || !out.begin_type->pointee) return false;
    if (!find_own_field(il_cls, "size_", out.size_idx, out.size_type)) {
        return false;
    }
    out.elem_type = out.begin_type->pointee;
    return true;
}

// See declaration in lower_internal.h.
Variable* Lowerer::emit_il_backing_array(IrNode& container,
                                         const Node& init_list,
                                         const IlFields& f, TypePtr arr_type,
                                         std::string_view name,
                                         const Node& loc_ast) {
    // #929 — this array and the IL object below are compiler
    // temporaries of the initialiser, not declared objects. Saying so
    // (`is_temp`) is what lets `wrap_static_local_once` tell them apart
    // from the variable the user wrote: they are emitted BEFORE it, so a
    // scan for "the declared object" picked the backing array and built
    // the once-guard around the wrong thing.
    //
    // #1002 (#1050 B7) — the backing array is a temporary of the
    // full-expression that contains the braced list ([dcl.init.list]/6):
    // registered with the innermost frame (`SlotPolicy::FullExpr`), so
    // `~E` runs on every element at the end of that full-expression. A
    // DECLARED `initializer_list` variable's array must outlive the
    // statement instead; that caller sets `lives_with_declaration` and
    // the declaration's frame hands the array to the enclosing scope
    // (the static promotion carries it).
    //
    // #1050 B8 — the whole name is the CALLER's (`__il_arr` /
    // `__il_arg_arr`), so the one minter numbers nothing here.
    Variable* arr_var = mint_temp(
        arr_type, loc_ast, SlotPolicy::FullExpr,
        TempSpec{name, /*numbered=*/false, /*is_temp=*/true});
    {
        auto vd = make_node(IrKind::VarDecl, loc_ast);
        vd->var_ref = arr_var;
        // #3213 — every element is copy-initialised below ([dcl.init.list]
        // /6), a complete object of its own.
        vd->bare_storage = true;
        container.children.push_back(std::move(vd));
    }
    const std::uint32_t n_elems =
        static_cast<std::uint32_t>(init_list.children.size());
    for (std::uint32_t k = 0; k < n_elems; ++k) {
        const Node* elem_ast = init_list.children[k].get();
        if (!elem_ast) continue;
        if (!emit_il_backing_elem(container, *elem_ast, f.elem_type, arr_var,
                                  arr_type, k, loc_ast)) {
            return nullptr;
        }
    }
    // The array is complete after the temporaries of its elements'
    // initializers, so it ends before them ([class.temporary]/7). What an
    // element that throws leaves of it ends behind them
    // (`emit_frame_temp_dtors`).
    if (!block_locals_.empty()) {
        std::vector<Variable*>& frame = block_locals_.back();
        const auto at = std::find(frame.begin(), frame.end(), arr_var);
        if (at != frame.end() && at + 1 != frame.end()) {
            list_element_temps_[arr_var].assign(at + 1, frame.end());
            std::rotate(at, at + 1, frame.end());
        }
    }
    return arr_var;
}

// See declaration in lower_internal.h.
void Lowerer::emit_il_field_fill(IrNode& container, Variable* il_var,
                                 TypePtr il_type, Class* il_cls,
                                 const IlFields& f, Variable* arr_var,
                                 TypePtr arr_type, std::uint32_t n_elems,
                                 const Node& loc_ast) {
    if (!arr_var) {
        // <il>.begin_ = nullptr — an empty list has no backing array; its
        // `begin_` is null, as `initializer_list()` makes it (#2300 T7c:
        // the object is bytes, no longer a zero cell).
        auto il_vr = make_node(IrKind::VarRef, loc_ast);
        il_vr->var_ref = il_var;
        il_vr->type = il_type;
        auto fa = make_node(IrKind::FieldAccess, loc_ast);
        fa->class_ref = il_cls;
        fa->field_index = f.begin_idx;
        fa->type = f.begin_type;
        fa->children.push_back(std::move(il_vr));
        auto null = make_node(IrKind::NullPtrConst, loc_ast);
        null->type = f.begin_type;
        auto assign = make_node(IrKind::Assign, loc_ast);
        assign->type = f.begin_type;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(null));
        auto stmt = make_node(IrKind::ExprStmt, loc_ast);
        stmt->children.push_back(std::move(assign));
        container.children.push_back(std::move(stmt));
    }
    if (arr_var) {
        // <il>.begin_ = &<arr>[0]
        auto vr = make_node(IrKind::VarRef, loc_ast);
        vr->var_ref = arr_var;
        vr->type = arr_type;
        auto idx0 = make_node(IrKind::IntConst, loc_ast);
        idx0->int_value = 0;
        idx0->type = module_->types.int_t(::target::IntKind::Int);
        auto subs = make_node(IrKind::Subscript, loc_ast);
        subs->type = f.elem_type;
        subs->children.push_back(std::move(vr));
        subs->children.push_back(std::move(idx0));
        auto addr = make_node(IrKind::UnaryOp, loc_ast);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(f.elem_type);
        addr->children.push_back(std::move(subs));
        auto il_vr = make_node(IrKind::VarRef, loc_ast);
        il_vr->var_ref = il_var;
        il_vr->type = il_type;
        auto fa = make_node(IrKind::FieldAccess, loc_ast);
        fa->class_ref = il_cls;
        fa->field_index = f.begin_idx;
        fa->type = f.begin_type;
        fa->children.push_back(std::move(il_vr));
        auto assign = make_node(IrKind::Assign, loc_ast);
        assign->type = f.begin_type;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(addr));
        auto stmt = make_node(IrKind::ExprStmt, loc_ast);
        stmt->children.push_back(std::move(assign));
        container.children.push_back(std::move(stmt));
    }
    // <il>.size_ = N
    {
        auto il_vr = make_node(IrKind::VarRef, loc_ast);
        il_vr->var_ref = il_var;
        il_vr->type = il_type;
        auto fa = make_node(IrKind::FieldAccess, loc_ast);
        fa->class_ref = il_cls;
        fa->field_index = f.size_idx;
        fa->type = f.size_type;
        fa->children.push_back(std::move(il_vr));
        auto n_const = make_node(IrKind::IntConst, loc_ast);
        n_const->int_value = static_cast<std::int64_t>(n_elems);
        n_const->type = f.size_type;
        auto assign = make_node(IrKind::Assign, loc_ast);
        assign->type = f.size_type;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(n_const));
        auto stmt = make_node(IrKind::ExprStmt, loc_ast);
        stmt->children.push_back(std::move(assign));
        container.children.push_back(std::move(stmt));
    }
}

IrNodePtr Lowerer::build_il_var_init_block(const Node& var_decl_ast,
                                   Variable* v_ptr,
                                   const Node& init_list) {
    Class* il_cls = v_ptr->type ? v_ptr->type->class_def : nullptr;
    IlFields f;
    if (!resolve_il_fields(il_cls, f)) return nullptr;
    const std::uint32_t n_elems =
        static_cast<std::uint32_t>(init_list.children.size());
    TypePtr arr_type = module_->types.array_of(f.elem_type, n_elems);
    TypePtr il_type = v_ptr->type;

    auto block = make_node(IrKind::Block, var_decl_ast);

    // 1. Hidden backing array, per-element assigns.
    Variable* arr_var = n_elems == 0 ? nullptr
        : emit_il_backing_array(*block, init_list, f, arr_type,
                                "__il_arr", var_decl_ast);
    if (n_elems > 0 && !arr_var) return nullptr;
    // The variable IS the initializer_list: its backing array lives as
    // long as it does ([dcl.init.list]/6; #1002 / #1050 B7). Not by
    // clearing `is_temp` — `declared_object_of` (#929) keys on that to
    // tell the array from the user's variable under the static once-guard
    // — but by the flag the frame and the promotion both read.
    if (arr_var) arr_var->lives_with_declaration = true;

    // 2. User var — default-init (yields a zero-init IL slot).
    {
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = v_ptr;
        block->children.push_back(std::move(vd));
    }

    // 3./4. il.begin_ = &__il_arr[0]; il.size_ = N
    emit_il_field_fill(*block, v_ptr, il_type, il_cls, f, arr_var, arr_type,
                       n_elems, var_decl_ast);
    return block;
}

// Namespace-scope initializer_list global — `constexpr auto a =
// {5, 6, 7};` (#495 ranges cluster: every corpus snippet iterating
// such a global saw begin_ == nullptr / size_ == 0, and vacuous
// truths like `none_of(empty)` masked it). The statement-shaped
// `build_il_var_init_block` needs a function to hold locals; a
// global's init is an EXPRESSION, so instead: materialise the
// backing array as its own hidden GLOBAL (appended to
// `pending_globals` — the caller flushes after its loop, since
// pushing into `module_->globals` mid-iteration would invalidate
// the loop) and yield `Construct il_cls {&__il_garr[0], N}`. The
// interp's lazy global_place orders the two automatically: reading
// the IL global's init dereferences GlobalRef(__il_garr), which
// initialises the array on first touch.
// The array of the list `build_global_il_object` made; null for an empty list.
static GlobalVar* hidden_list_array(const IrNode& list) {
    const IrNode* e = list.children.empty() ? nullptr : list.children[0].get();
    while (e && (e->kind == IrKind::UnaryOp || e->kind == IrKind::Subscript) && !e->children.empty())
        e = e->children[0].get();
    return e && e->kind == IrKind::GlobalRef ? e->global_ref : nullptr;
}

IrNodePtr Lowerer::build_global_il_init(
        GlobalVar& gv, const Node& init_list,
        std::vector<std::unique_ptr<GlobalVar>>& pending_globals) {
    Class* il_cls = gv.type ? gv.type->class_def : nullptr;
    IrNodePtr out = build_global_il_object(il_cls, init_list,
                                           pending_globals);
    if (!out) return nullptr;
    out->type = gv.type;
    // The array lives as long as the list ([dcl.init.list]/6).
    if (GlobalVar* arr = hidden_list_array(*out))
        if (IrNodePtr d = destroy_global_list_array(*arr, init_list))
            module_->static_local_dtors.push_back({nullptr, std::move(d), nullptr, arr});
    return out;
}

IrNodePtr Lowerer::destroy_global_list_array(GlobalVar& arr, const Node& at) {
    if (!array_element_needs_dtor_call(arr.type)) return nullptr;
    auto base = make_node(IrKind::GlobalRef, at);
    base->global_ref = &arr;
    base->type = arr.type;
    auto seq = make_node(IrKind::Block, at);
    emit_array_dtor_calls(*seq, *base, arr.type, at, nullptr, 0);
    return seq->children.empty() ? nullptr : std::move(seq);
}

// See declaration in lower_internal.h.
IrNodePtr Lowerer::build_global_il_object(
        Class* il_cls, const Node& init_list,
        std::vector<std::unique_ptr<GlobalVar>>& pending_globals) {
    IlFields f;
    if (!resolve_il_fields(il_cls, f)) return nullptr;
    // The `Construct` below is positional, so unlike the statement
    // forms this one also needs the two fields in canonical order.
    if (f.begin_idx != 0 || f.size_idx != 1) return nullptr;
    TypePtr elem = f.elem_type;

    auto arr_init = make_node(IrKind::Construct, init_list);
    arr_init->class_ref = nullptr;
    std::uint32_t n = 0;
    for (const auto& e : init_list.children) {
        if (!e) continue;
        // A nested brace element against a class E is a
        // list-initialisation of that element in its own right (#932).
        // #929 declined it here on the grounds that a ctor CALL needs
        // a statement context this route does not have; it does not,
        // because the `Construct` node the interpreter runs carries
        // its own receiver slot.
        if (e->kind == NodeKind::InitList
            && elem && elem->kind == TypeKind::Struct
            && elem->class_def) {
            auto sub = build_global_list_init_element(elem, *e,
                                                      pending_globals);
            if (!sub) return nullptr;
            arr_init->children.push_back(std::move(sub));
            ++n;
            continue;
        }
        // #1050 B3 — the namespace-scope twin of the two leftovers
        // `emit_il_backing_elem` documents: the outer `to_rvalue` over
        // the funnel's output (a no-op except on the `Materialize` a
        // dtor-only class's copy produces, which it turned back into an
        // image) and the #801 converting tail, dead since #1042 moved
        // that conversion inside the funnel.
        auto rhs = lower_aggregate_element(*e, elem,
                                           /*initializer_list element: no reference*/ nullptr);
        if (!rhs || rhs->kind == IrKind::Placeholder) return nullptr;
        arr_init->children.push_back(std::move(rhs));
        ++n;
    }
    if (n == 0) {   // no array: `begin_` is null, as `emit_il_field_fill`
        auto none = make_node(IrKind::NullPtrConst, init_list);
        none->type = f.begin_type;
        auto zero = make_node(IrKind::IntConst, init_list);
        zero->int_value = 0;
        zero->type = f.size_type;
        auto out = make_node(IrKind::Construct, init_list);
        out->class_ref = il_cls;
        out->type = module_->types.struct_of(il_cls);
        out->children.push_back(std::move(none));
        out->children.push_back(std::move(zero));
        return out;
    }
    TypePtr arr_type = module_->types.array_of(elem, n);
    arr_init->type = arr_type;

    auto arr_gv = std::make_unique<GlobalVar>();
    std::string nm = "__il_garr_";
    nm.append(std::to_string(temp_counter_++));
    arr_gv->name = st_.intern(nm);
    arr_gv->type = arr_type;
    arr_gv->start_loc = init_list.start_loc;
    arr_gv->init = std::move(arr_init);
    arr_gv->definition_on_use = cmp_current_global_
        && cmp_current_global_->definition_on_use;
    arr_gv->part_of_initializer = true;
    GlobalVar* arr = arr_gv.get();
    pending_globals.push_back(std::move(arr_gv));

    // &__il_garr[0]
    auto vr = make_node(IrKind::GlobalRef, init_list);
    vr->global_ref = arr;
    vr->type = arr_type;
    auto idx0 = make_node(IrKind::IntConst, init_list);
    idx0->int_value = 0;
    idx0->type = module_->types.int_t(::target::IntKind::Int);
    auto subs = make_node(IrKind::Subscript, init_list);
    subs->type = elem;
    subs->children.push_back(std::move(vr));
    subs->children.push_back(std::move(idx0));
    auto addr = make_node(IrKind::UnaryOp, init_list);
    addr->un_op = UnOp::AddrOf;
    addr->type = f.begin_type;
    addr->children.push_back(std::move(subs));

    auto n_const = make_node(IrKind::IntConst, init_list);
    n_const->int_value = static_cast<std::int64_t>(n);
    n_const->type = f.size_type;

    auto out = make_node(IrKind::Construct, init_list);
    out->class_ref = il_cls;
    out->type = module_->types.struct_of(il_cls);
    out->children.push_back(std::move(addr));
    out->children.push_back(std::move(n_const));
    return out;
}

// See declaration in lower_internal.h.
IrNodePtr Lowerer::build_global_il_ctor_construct(
        TypePtr target_type, const Node& init_list, Function* il_ctor,
        Class* il_cls,
        std::vector<std::unique_ptr<GlobalVar>>& pending_globals) {
    if (!il_ctor || !il_cls || !target_type || !target_type->class_def) {
        return nullptr;
    }
    IrNodePtr il_obj = build_global_il_object(il_cls, init_list,
                                              pending_globals);
    if (!il_obj) return nullptr;
    // An argument's array ends with the full-expression ([class.temporary]/4).
    if (GlobalVar* arr = hidden_list_array(*il_obj))
        if (IrNodePtr d = destroy_global_list_array(*arr, init_list))
            global_list_arg_dtors_.emplace_back(arr, std::move(d));
    // The init temp is what the interpreter constructs into before
    // the value lands in the global — same contract as
    // `build_global_ctor_construct`, whose `Construct` shape this
    // mirrors exactly (class_ref + callee + var_ref + args).
    Variable* tmp = mint_temp(
        target_type, init_list, SlotPolicy::ModuleStatic,
        TempSpec{"__ginit_", /*numbered=*/true, /*is_temp=*/false});

    auto cn = make_node(IrKind::Construct, init_list);
    cn->class_ref = target_type->class_def;
    cn->callee = il_ctor;
    cn->var_ref = tmp;
    cn->type = target_type;
    cn->children.push_back(pass_list_object(std::move(il_obj), *il_ctor, init_list));
    append_ctor_default_args(*cn, *il_ctor, 1);
    return cn;
}

// See declaration in lower_internal.h.
IrNodePtr Lowerer::build_il_ctor_construct_expr(TypePtr target_type,
                                                const Node& init_list,
                                                Function* il_ctor,
                                                Class* il_cls) {
    if (!il_ctor || !il_cls || !target_type || !target_type->class_def) {
        return nullptr;
    }
    TypePtr il_type = module_->types.struct_of(il_cls);
    if (!il_type) return nullptr;
    // `ExprBlock(VarDecl __il_arg_arr, <element assigns>,
    //            VarDecl __il_tmp, <field fills>, VarRef __il_tmp)` —
    // the SAME builder the four #853 call-argument sites use, so the
    // element lowering (the ownership funnel, the nested-brace leg)
    // has exactly one spelling.
    IrNodePtr il_obj = build_il_call_arg_block(init_list, il_type);
    if (!il_obj) return nullptr;

    // The object the ctor constructs into, exactly as
    // `build_global_il_ctor_construct` shapes it (class_ref + callee +
    // var_ref + args) — the interpreter's `Construct` arm binds the
    // slot in the evaluating env, so it is per-object here too.
    Variable* tmp = mint_temp(
        target_type, init_list, SlotPolicy::ConsumerOwns,
        TempSpec{"__il_minit_", /*numbered=*/true, /*is_temp=*/false});

    auto cn = make_node(IrKind::Construct, init_list);
    cn->class_ref = target_type->class_def;
    cn->callee = il_ctor;
    cn->var_ref = tmp;
    cn->type = target_type;
    cn->children.push_back(pass_list_object(std::move(il_obj), *il_ctor, init_list));
    append_ctor_default_args(*cn, *il_ctor, 1);
    return cn;
}

// See declaration in lower_internal.h.
IrNodePtr Lowerer::build_global_list_init_element(
        TypePtr elem, const Node& elem_ast,
        std::vector<std::unique_ptr<GlobalVar>>& pending_globals) {
    Class* ec = elem ? elem->class_def : nullptr;
    if (!ec) return nullptr;
    // A list of lists: the element refers to an array of its own
    // ([dcl.init.list]/3.6).
    if (IrNodePtr list = lower_list_element(elem_ast, elem)) return list;
    // Designators mean aggregate semantics ([dcl.init.aggr]/3) and
    // are never list-initialisation — leave them to the positional
    // tail below.
    bool designated = false;
    for (const auto& c : elem_ast.children) {
        if (c && c->kind == NodeKind::DesignatedInit) designated = true;
    }
    // [over.match.list]/1 phase 1 — E's own `initializer_list` ctor.
    // This arm is what carries `vector<vector<int>>`, and it recurses:
    // the nested IL object's own backing array runs right back
    // through this helper.
    if (!designated) {
        Class* sub_il = nullptr;
        Function* sub_ctor = select_il_ctor(ec, elem_ast,
                                            /*arg_types=*/nullptr, sub_il);
        if (sub_ctor && sub_il && sub_ctor->body) {
            if (auto out = build_global_il_ctor_construct(
                    elem, elem_ast, sub_ctor, sub_il, pending_globals)) {
                return out;
            }
        }
    }
    // Phase 2 — an ordinary ctor the element count reaches. The
    // receiver slot is `build_global_ctor_construct`'s own init temp,
    // so this nests inside the array `Construct` the same way.
    if (!designated && class_needs_ctor_call(ec, elem_ast.children.size())) {
        std::vector<const Node*> args;
        for (const auto& c : elem_ast.children) {
            if (c) args.push_back(c.get());
        }
        if (auto out = own_constructed_element(
                build_global_ctor_construct(elem_ast, elem, args), elem, elem_ast)) {
            return out;
        }
    }
    // E really is an aggregate — positional decomposition IS the
    // semantics here, not a fallback (`struct P { int a, b; };
    // std::vector<P> g = {{1,2},{3,4}};`).
    // #1050 B3 — same as the two sites above: `lower_aggregate_element`
    // is the funnel entry and already yields a value; the outer
    // `to_rvalue` only ever re-imaged the `Materialize` it hands back
    // for a dtor-only class.
    auto out = lower_aggregate_element(elem_ast, elem,
                                       /*initializer_list element: no reference*/ nullptr);
    if (!out || out->kind == IrKind::Placeholder) return nullptr;
    return out;
}

// Block-scope sibling of `build_global_il_init` (#495). A
// `static_assert` can't read a runtime local's storage, so
// `substitute_constexpr_locals` folds `constexpr auto a = {5, 6, 7};`
// down to a copy of its `InitList` at every use, and the member-call
// shortcut in `lower_call_expr` answered `a.begin()` / `a.end()` with
// the plain integers 0 / N. Their difference comes out right by
// accident, but `*a.begin()` dereferences a null pointer — the exact
// shape the namespace-scope form handles correctly. So give the
// folded list the same treatment: one hidden global backing array,
// shared by every fold of the same variable, and a real pointer into
// it.
//
// Why a GLOBAL and not a local of the current function: the assert is
// evaluated outside any frame (`module_->static_asserts`), which is
// what made the local unreadable in the first place. This runs during
// `lower_bodies`, before `lower_global_initializers` starts iterating
// `module_->globals`, so appending here is safe; the array carries no
// `ast_back`, so that later loop skips it.
IrNodePtr Lowerer::build_const_il_iter(const Node& init_list, bool at_end) {
    auto owner = il_subst_decl_.find(&init_list);
    if (owner == il_subst_decl_.end()) return nullptr;
    const Declaration* d = owner->second;

    GlobalVar* arr = nullptr;
    auto cached = il_const_backing_.find(d);
    if (cached != il_const_backing_.end()) {
        arr = cached->second;
    } else {
        auto arr_init = make_node(IrKind::Construct, init_list);
        arr_init->class_ref = nullptr;
        TypePtr elem = nullptr;
        std::uint32_t n = 0;
        for (const auto& e : init_list.children) {
            if (!e) continue;
            auto rhs = to_rvalue(lower_expr(*e));
            if (!rhs || rhs->kind == IrKind::Placeholder) return nullptr;
            if (!elem) elem = rhs->type;
            arr_init->children.push_back(std::move(rhs));
            ++n;
        }
        // An empty list has no element type to build an array from,
        // and `begin() == end()` is all it can be asked — which the
        // caller's 0 / N answer already gets right.
        if (!elem || n == 0) return nullptr;
        TypePtr arr_type = module_->types.array_of(elem, n);
        arr_init->type = arr_type;

        auto arr_gv = std::make_unique<GlobalVar>();
        // Numbered off the globals table, not `temp_counter_` —
        // that one resets per function body, and two functions each
        // holding a folded IL constant would mint the same name.
        std::string nm = "__il_carr_";
        nm.append(std::to_string(module_->globals.size()));
        arr_gv->name = st_.intern(nm);
        arr_gv->type = arr_type;
        arr_gv->start_loc = init_list.start_loc;
        arr_gv->init = std::move(arr_init);
        arr_gv->definition_on_use = static_definition_on_use(d->owning_scope);
        arr = arr_gv.get();
        module_->globals.push_back(std::move(arr_gv));
        il_const_backing_[d] = arr;
    }
    if (!arr->type || arr->type->kind != TypeKind::Array) return nullptr;
    TypePtr elem = arr->type->array.elem;
    const std::uint32_t n = arr->type->array.size;

    // &__il_carr[0]
    auto vr = make_node(IrKind::GlobalRef, init_list);
    vr->global_ref = arr;
    vr->type = arr->type;
    auto idx0 = make_node(IrKind::IntConst, init_list);
    idx0->int_value = 0;
    idx0->type = module_->types.int_t(::target::IntKind::Int);
    auto subs = make_node(IrKind::Subscript, init_list);
    subs->type = elem;
    subs->children.push_back(std::move(vr));
    subs->children.push_back(std::move(idx0));
    auto addr = make_node(IrKind::UnaryOp, init_list);
    addr->un_op = UnOp::AddrOf;
    addr->type = module_->types.pointer_to(elem);
    addr->children.push_back(std::move(subs));
    if (!at_end) return addr;

    // `end()` is `begin() + N` — the one-past-the-end pointer the
    // real `initializer_list::end()` computes from its two fields.
    auto n_const = make_node(IrKind::IntConst, init_list);
    n_const->int_value = static_cast<std::int64_t>(n);
    n_const->type = module_->types.int_t(module_->target.info.size_type);
    auto sum = make_node(IrKind::BinaryOp, init_list);
    sum->bin_op = BinOp::Add;
    sum->type = addr->type;
    sum->children.push_back(std::move(addr));
    sum->children.push_back(std::move(n_const));
    return sum;
}

// CB-47 call-site form. The arg is a brace-init `{e0, e1, ...}`
// and the callee param's type is `initializer_list<E>`. We
// synthesise a hidden IL local + backing array in the current
// function's locals, run the setup as part of an ExprBlock, and
// yield the IL local's lvalue as the trailing expression so the
// surrounding call-arg site (rvalue OR reference bind) sees a
// legitimate IL identity. Mirrors `build_il_var_init_block`
// structurally but the user-visible IL variable is replaced by
// a synthetic one.
IrNodePtr Lowerer::build_il_call_arg_block(const Node& init_list,
                                    TypePtr il_type) {
    if (!il_type) return nullptr;
    Class* il_cls = il_type->class_def;
    IlFields f;
    if (!resolve_il_fields(il_cls, f)) return nullptr;
    const std::uint32_t n_elems =
        static_cast<std::uint32_t>(init_list.children.size());
    TypePtr arr_type = module_->types.array_of(f.elem_type, n_elems);

    // Synthesise hidden IL temp variable.
    Variable* il_var = mint_temp(
        il_type, init_list, SlotPolicy::ConsumerOwns,
        TempSpec{"__il_tmp", /*numbered=*/false, /*is_temp=*/false});

    // n_elems == 0 case: no backing array — IL stays
    // default-initialised (begin_=nullptr, size_=0).
    auto eb = make_node(IrKind::ExprBlock, init_list);

    Variable* arr_var = nullptr;
    if (n_elems > 0) {
        arr_var = emit_il_backing_array(*eb, init_list, f, arr_type,
                                        "__il_arg_arr", init_list);
        if (!arr_var) return nullptr;
    }

    // IL local — default-init then field-fill.
    {
        auto vd = make_node(IrKind::VarDecl, init_list);
        vd->var_ref = il_var;
        eb->children.push_back(std::move(vd));
    }
    // `il.begin_ = &__il_arg_arr[0]` only when there IS an array;
    // `il.size_ = N` unconditionally, so the slot stays explicit at
    // N == 0 even though default-init already zeroed it.
    emit_il_field_fill(*eb, il_var, il_type, il_cls, f, arr_var, arr_type,
                       n_elems, init_list);

    // Trailing expression: the IL local's lvalue.
    auto out_vr = make_node(IrKind::VarRef, init_list);
    out_vr->var_ref = il_var;
    out_vr->type = il_type;
    eb->children.push_back(std::move(out_vr));
    eb->type = il_type;
    return eb;
}

IrNodePtr Lowerer::build_il_ctor_call_block(const Node& var_decl_ast,
                                     Variable* v_ptr,
                                     const Node& init_list,
                                     Function* ctor,
                                     Class* il_cls) {
    if (!ctor) return nullptr;
    // The IL class's `begin_` field's pointee type is the element
    // type E. Recover it from the field's IR type.
    IlFields f;
    if (!resolve_il_fields(il_cls, f)) return nullptr;
    const std::uint32_t n_elems =
        static_cast<std::uint32_t>(init_list.children.size());
    TypePtr arr_type = module_->types.array_of(f.elem_type, n_elems);
    TypePtr il_type = module_->types.struct_of(il_cls);

    auto block = make_node(IrKind::Block, var_decl_ast);

    // 1./2. Hidden array local + per-element subscript Assigns.
    Variable* arr_var = n_elems == 0 ? nullptr
        : emit_il_backing_array(*block, init_list, f, arr_type,
                                "__il_arr", var_decl_ast);
    if (n_elems > 0 && !arr_var) return nullptr;

    // 3. Hidden IL local.
    // #929, see emit_il_backing_array.
    Variable* il_var = mint_temp(
        il_type, var_decl_ast, SlotPolicy::ConsumerOwns,
        TempSpec{"__il_obj", /*numbered=*/false, /*is_temp=*/true});
    {
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = il_var;
        block->children.push_back(std::move(vd));
    }

    // 4./5. Assign `__il_obj.begin_ = &__il_arr[0]`, `__il_obj.size_ = N`.
    emit_il_field_fill(*block, il_var, il_type, il_cls, f, arr_var, arr_type,
                       n_elems, var_decl_ast);

    // 6. User var default init. #704: the ctor call in step 7
    //    re-evaluates sibling-reading default member initializers.
    {
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = v_ptr;
        vd->ctor_init_storage = true;
        block->children.push_back(std::move(vd));
    }

    // 7. `Call(ctor, &user, __il_obj, <defaults>...)`.
    {
        auto user_vr = make_node(IrKind::VarRef, var_decl_ast);
        user_vr->var_ref = v_ptr;
        user_vr->type = v_ptr->type;
        auto this_addr = make_node(IrKind::UnaryOp, var_decl_ast);
        this_addr->un_op = UnOp::AddrOf;
        this_addr->type = module_->types.pointer_to(v_ptr->type);
        this_addr->children.push_back(std::move(user_vr));
        auto il_vr = make_node(IrKind::VarRef, var_decl_ast);
        il_vr->var_ref = il_var;
        il_vr->type = il_type;
        auto call = make_node(IrKind::Call, var_decl_ast);
        call->callee = ctor;
        call->type = ctor->return_type;
        call->children.push_back(std::move(this_addr));
        call->children.push_back(pass_list_object(std::move(il_vr), *ctor, init_list));
        append_ctor_default_args(*call, *ctor, 1);
        auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
        stmt->children.push_back(std::move(call));
        // [except.ctor]/2 (#696, #1146) — as on the ctor-call route
        // (`build_class_ctor_call_block`): `v_ptr` is a constructed
        // object only once this call returns, so its scope-exit dtor is
        // guarded on it and an initializer-list constructor that throws
        // — after its own subobject unwind (#764) destroyed what it had
        // built — leaves nothing for the scope to destroy again.
        mark_ctor_progress(*stmt, v_ptr, 0);
        block->children.push_back(std::move(stmt));
    }
    return block;
}

// See declaration in lower_internal.h.
IrNodePtr Lowerer::build_il_new_block(const Node& n, IrNodePtr& new_node,
                                      const Node& init_list,
                                      Function* il_ctor, Class* il_cls,
                                      std::int64_t mode) {
    if (!new_node || new_node->kind != IrKind::New) return nullptr;
    // #1251 — no `current_fn_` requirement: the only storage this
    // builder mints is `build_il_call_arg_block`'s backing array and IL
    // object, whose `VarDecl`s live INSIDE the returned ExprBlock;
    // `commit_temp` parks the slots with the module when there is no
    // function. Without this, `struct S { std::vector<int>* p_ = new
    // std::vector<int>{1, 2, 3}; };` fell to the arity-ranked
    // `pick_constructor` and allocated `vector<int>(1, 2)`.
    if (!il_ctor || !il_cls) return nullptr;
    TypePtr ptr_t = new_node->type;
    if (!ptr_t) return nullptr;
    TypePtr il_type = module_->types.struct_of(il_cls);
    if (!il_type) return nullptr;
    // `build_il_call_arg_block` is the shape we want minus the New:
    // `ExprBlock(<backing array>, VarDecl il, <field fills>, VarRef il)`.
    // Peel the trailing lvalue off and the block becomes the setup
    // prologue; the lvalue becomes the ctor's argument.
    IrNodePtr setup = build_il_call_arg_block(init_list, il_type);
    if (!setup || setup->children.size() < 2) return nullptr;
    if (!setup->children.back()
        || setup->children.back()->kind != IrKind::VarRef) {
        return nullptr;
    }
    IrNodePtr il_lvalue = std::move(setup->children.back());
    setup->children.pop_back();
    // Past this point nothing can fail, so `new_node` is safe to
    // consume.
    new_node->int_value = mode;
    new_node->callee = il_ctor;
    new_node->children.push_back(pass_list_object(std::move(il_lvalue), *il_ctor, init_list));
    append_ctor_default_args(*new_node, *il_ctor, 1);
    // #689 — a class-scope `operator new` still owns the storage.
    // A no-op for the placement mode, which allocates nothing.
    IrNodePtr tail = apply_class_operator_new(std::move(new_node), n);
    setup->type = ptr_t;
    setup->children.push_back(std::move(tail));
    return setup;
}

// Deduction-free half of the member-template instantiation the ctor
// fallback performs: materialise `member` (a TemplateDecl of `cls`)
// under `mapping`, drain / resolve / collect what that created, and
// hand back the resulting concrete method. Shared with the conversion-
// operator template route (#783).
Function* Lowerer::instantiate_member_template_late(
        const Node& member, const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, Class* cls,
        const Declaration* outer_inst, const Node& loc_src) {
    // #855 — everything appended to the registry from here on is
    // an instance born AFTER run_pipeline's resolve fixpoint, so
    // nothing has pinned the call sites in its body yet. Remember
    // where the tail starts; the drain below is followed by the
    // resolve pass those instances missed.
    const std::size_t pre_inst_entries = reg_.entries().size();
    // #1201 — a request root: a late instantiation whose deduced
    // mapping still binds an unbound parameter has no key to be filed
    // under, so do not ask (the gate now ASSERTS on it).
    if (request_key_is_dependent(mapping, pack_mapping)) return nullptr;
    Declaration* inst_decl = outer_inst
        ? instantiate_on_demand(member, mapping, pack_mapping,
                                 outer_inst, st_, reg_, diag_)
        : instantiate_on_demand(member, mapping, pack_mapping,
                                 st_, reg_, diag_);
    static const bool dbg_late = std::getenv("CPPLET_DBG_PICK") != nullptr;
    if (dbg_late) {
        std::fprintf(stderr, "[late-inst] inst_decl=%p ast=%p\n",
                     (const void*)inst_decl,
                     inst_decl ? (const void*)inst_decl->ast_node : nullptr);
    }
    if (!inst_decl || !inst_decl->ast_node) return nullptr;
    // CB-183.c — the freshly-substituted ctor body may carry
    // nested explicit TemplateIds like `new __fn_holder<R, F,
    // Args...>(f)` whose primaries weren't reached by the
    // batch `instantiate_all` pass (R/F/Args were dependent
    // then; F is bound now). Drain those nested requests
    // inline so the `new` sees a real
    // `__fn_holder<int, fn-ptr, int>` instance to back its
    // lowering. Then IR-collect any class instance not yet
    // mapped in `class_ast_to_ir_` so downstream `lower_type`
    // resolves the matching ir::Class.
    // CB-190 — if the new ctor instance's tree contains a per-
    // instance closure ClassDecl synthesized by
    // `synthesize_pack_capture_closures` (any ClassDecl among
    // the CtorDef's children — the synth pushes them there), the
    // closure's local VarDecl has been retyped to the new class.
    // Re-run overload resolution on the body so any CallExpr
    // whose deduction depends on the closure's type re-deduces
    // against the per-instance class and pins the right
    // function-template instance (`runner<__lambda_0_0>` instead
    // of the primary's `runner<__lambda_0>` instance). Skipping
    // this re-resolve in the no-closure-synth case avoids
    // disturbing already-correct sites that re-resolution might
    // re-pin differently.
    bool has_synth_closure = false;
    if (inst_decl->ast_node) {
        for (const auto& ch : inst_decl->ast_node->children) {
            if (ch && ch->kind == NodeKind::ClassDecl) {
                has_synth_closure = true;
                break;
            }
        }
    }
    if (has_synth_closure) {
        resolve_overloads(st_, reg_, diag_,
                          const_cast<Node&>(*inst_decl->ast_node));
    }
    // #855 — DRAIN and RESOLVE to a fixpoint, not once each.
    //
    // The completion step the phase-time path gives every instance
    // and this one used to skip: `run_pipeline`'s resolve fixpoint
    // walks the whole registry, so an instance created BEFORE it
    // has `resolved_decl` pinned on the call sites in its body;
    // the ctor instance above and everything the drain
    // materialises for it were created after, and arrive at the
    // lowerer unpinned. `resolve_call_target_free` then falls back
    // to UNQUALIFIED lookup of the callee's leaf name from the
    // enclosing scope, which for a recursive static walker
    // (`tget<U, Head, Tail...>::at` calling `tget<U, Tail...>::at`
    // in std/variant) finds the enclosing class's OWN `at` and
    // self-recurses until the storage chain runs out
    // ("FieldAccess index out of range").
    //
    // The two halves feed each other, so ONE of each is not
    // enough: the drain materialises instances the resolve pass
    // must then walk, and the resolve pass' picker can itself
    // instantiate — and THOSE were never drained, so their own
    // nested TemplateIds stayed unmaterialised. Alternate until a
    // round adds nothing (#2124: anywhere in the round, the
    // pipeline's own test). The resolve half is restricted
    // to the registry TAIL each round so no pre-existing,
    // already-correct pin is re-derived — the same caution the
    // `has_synth_closure` gate above encodes.
    //
    // Bounded like run_pipeline's two resolve fixpoints (#446):
    // real input settles in two rounds (the second files nothing),
    // so exhausting the cap means the loop is not
    // converging, and per #446 that is a HARD ERROR rather than a
    // silent hand-off of a half-resolved tree to the lowerer. It is no
    // flag because nothing can reach it without a compiler bug.
    // A round that deduced a type does not count: `f<N>` returning
    // `f<N - 1>() + 1` has its type a round later than `f<N - 1>`.
    int max_rounds = 8;
    constexpr int kMostRounds = 1024;
    // #856 — remember where the registry stood before the loop, so
    // the CB-190 FuncDef-collection gate below can tell whether the
    // loop actually minted anything (see the comment there).
    const std::size_t pre_drain_entries = reg_.entries().size();
    bool converged = false;
    //
    // #2124 — and the rest of the round. `run_pipeline`'s residual
    // loop (compiler.cpp, CB200) gives an instance born in a round
    // every per-instance pass of that round, in this order: the #1618
    // declared-type sweep + the object-call request drain, the
    // instantiation drain, mark dependent names, fold intrinsics, fold
    // `if constexpr` (#772), resolve, `auto` — and the FINAL segment
    // folds intrinsics and `if constexpr` once more just before
    // lowering (#876). The instances born here used to get only the
    // drain / resolve / `auto` third of that, so a
    // `std::is_same_v<T, int>` that the primary's variable-template
    // fold had turned into `__is_same(T, int)` stayed an unresolved
    // CALL in the substituted body (a trap at run time: "call target
    // unresolved: __is_same"), both arms of every `if constexpr` were
    // lowered, and a declared type `decltype(fn(declval<T*>()))`
    // through an object with a template `operator()` never filed its
    // `operator()` instance (an untyped Placeholder). The SAME helpers
    // the pipeline's passes run on their instance half
    // (`*_in_registry_tail`, which those passes call with `from == 0`;
    // the sweep's own incremental state), restricted to the tail this
    // call created, in the pipeline's order — so an instance gets the
    // same tree whichever phase it was born in (an instance the
    // resolver already filed is a cache hit above and the tail is
    // empty: nothing re-runs). The root is never re-walked: the
    // pipeline finished it.
    DeclaredTypeSweepState late_sweep;
    late_sweep.root_done = true;
    late_sweep.instances_done = pre_inst_entries;
    for (int round = 0; round < max_rounds; ++round) {
        const std::size_t round_start = reg_.entries().size();
        if (lower_root_) {
            sweep_declared_type_object_calls(st_, *lower_root_, reg_,
                                             late_sweep);
        }
        drain_object_call_requests(st_, reg_, diag_);
        drain_pending_instances(st_, reg_, diag_);
        mark_dependent_names_in_registry_tail(st_, reg_, pre_inst_entries);
        semantics::fold_intrinsics_in_registry_tail(
            st_, input_path_, reg_, &diag_, pre_inst_entries,
            /*final_pass=*/false);
        semantics::evaluate_if_constexpr_in_registry_tail(
            reg_, st_, pre_inst_entries, /*final_pass=*/false);
        // Over the whole late tail every round as well: a callee whose
        // class was named only by this round's fold
        // (`call<form_v<F, Args...>>::template run<R>(…)` with a
        // closure `F`, #780) is in a body an earlier round walked.
        resolve_overloads_in_new_instances(st_, reg_, diag_,
                                            pre_inst_entries, late_objects_);
        // #1606 R1 — the third completion step the phase-time path
        // gives every instance: `auto` deduction (run_pipeline's
        // `resolve_auto_types*` hops walk the whole registry; these
        // instances were born after them). Over the WHOLE late tail
        // every round, not just the new part: a deduction reads the
        // pins the resolve half just made, and one that could not be
        // made last round can be now; a deduced slot has no `auto`
        // anchor left, so re-walking one is a no-op. Without it the
        // per-instance closure synthesized into a constructor-template
        // instance kept its `operator()`'s `auto` return and every
        // call of it (`(*heap)()`) was untyped.
        const int deduced = resolve_auto_types_in_registry_tail(st_, reg_, pre_inst_entries);
        if (deduced != 0 && max_rounds < kMostRounds) ++max_rounds;
        const std::size_t after_resolve = reg_.entries().size();
        // The pipeline's own fixpoint test (#2124): a round that filed
        // nothing anywhere — sweep, drain or resolve — and left no
        // object-call request behind. An entry the drain filed this
        // round has not been swept yet, so it earns one more round
        // (a cache hit files nothing and stops at once).
        if (after_resolve == round_start && deduced == 0
            && !has_object_call_requests(st_)) {
            // #2141 — a request this round's drain DEFERRED (a block
            // alias of a `decltype` whose operand call the resolve half
            // above has only now pinned — instantiate_aliases.cpp
            // `local_decltype_alias_state`) is asked once more; what it
            // files is resolved by the next round. Progress-gated: no new
            // entry, no further round. So is a body that named the variables of its
            // pattern while it was scanned: `C<decltype(l)>` with `auto l = [] {};`.
            const auto& born = reg_.entries();
            const bool waits = std::any_of(born.begin() + static_cast<std::ptrdiff_t>(pre_inst_entries), born.end(),
                                           [](const auto& i) { return i && i->scan_waits_for_locals; });
            if (waits || !reg_.deferred_requests().empty()) {
                const std::size_t pre_retry = reg_.entries().size();
                drain_pending_instances(st_, reg_, diag_);
                if (reg_.entries().size() != pre_retry) continue;
            }
            if (semantics::settle_if_constexpr_of_undeduced_returns(reg_, st_, pre_inst_entries)) {
                if (max_rounds < kMostRounds) ++max_rounds;
                continue;
            }
            converged = true;
            break;
        }
    }
    if (converged) {
        // #2124 — the FINAL segment's two instance folds (compiler.cpp
        // `fold_intrinsics#final`, `evaluate_if_constexpr#final`).
        semantics::fold_intrinsics_in_registry_tail(
            st_, input_path_, reg_, &diag_, pre_inst_entries,
            /*final_pass=*/true);
        semantics::evaluate_if_constexpr_in_registry_tail(
            reg_, st_, pre_inst_entries, /*final_pass=*/true);
    }
    late_objects_.clear();
    if (!converged) {
        DiagnosticLocation eloc;
        eloc.line =
            static_cast<std::uint32_t>(loc_src.start_loc.line);
        eloc.column =
            static_cast<std::uint32_t>(loc_src.start_loc.column);
        diag_.error(eloc,
            "late template instantiation did not converge after "
            + std::to_string(max_rounds)
            + " drain/resolve rounds while instantiating a"
              " constructor template; refusing to lower a"
              " half-resolved instance");
        return nullptr;
    }
    const bool late_resolved =
        reg_.entries().size() != pre_drain_entries;
    // c6f5 — judge the instances this drain minted by the phase-A rule
    // (`Instance::superseded_closure_decoy`); every collection loop
    // below skips a decoy the way `lower()`'s own loops do.
    const std::vector<const Node*> revived =
        revive_pattern_closures(st_, reg_, pre_inst_entries);
    stamp_superseded_closure_decoys(st_, lower_root_, reg_,
                                    &closure_decoy_index_);
    std::vector<const Node*> new_class_trees;
    // Snapshot the pre-collection class set so we can detect
    // closures synthesized into FuncDef/CtorDef instances below.
    const std::size_t pre_class_count = module_->classes.size();
    for (const Node* closure : revived) collect_classes(*closure);
    for (const auto& entry : reg_.entries()) {
        if (!entry || entry->pruned || !entry->tree) continue;
        if (entry->tree->kind != NodeKind::ClassDecl) continue;
        if (instance_of_superseded_closure(*entry)) continue;
        if (class_ast_to_ir_.count(NodeKey{entry->tree.get()})) continue;
        collect_classes(*entry->tree);
        // The instance of `template<class A, class B> struct pair;` gets no class of its own (#1499): it is
        // not new, and would be so at each drain, with all the passes below over the whole module.
        if (class_ast_to_ir_.count(NodeKey{entry->tree.get()})) new_class_trees.push_back(entry->tree.get());
    }
    // CB-190 — also walk FuncDef/CtorDef instances for
    // per-instance closure ClassDecls that `synthesize_pack_
    // capture_closures` dropped into the function body's tree.
    // The loop above filters to `kind == ClassDecl` entries, so
    // a templated ctor instantiated on demand here (e.g. a
    // `template<class F, class... Args> C(F, Args...)` with a
    // pack-capture closure inside) misses the synth ClassDecls
    // unless we recurse through its CtorDef/FuncDef explicitly.
    // collect_classes' FuncDef + CtorDef cases recurse into
    // children, so a single call per instance picks up the
    // trailing synth ClassDecls.
    for (const auto& entry : reg_.entries()) {
        if (!entry || entry->pruned || !entry->tree) continue;
        const NodeKind k = entry->tree->kind;
        if (k != NodeKind::FuncDef && k != NodeKind::CtorDef) continue;
        if (instance_of_superseded_closure(*entry)) continue;
        collect_classes(*entry->tree);
    }
    // #1037 — the same qualification the phase-A route runs, over the
    // classes this late drain just added (from `pre_class_count`), so a
    // late-collected class's name is its registry key too and nothing
    // is prefixed twice.
    qualify_class_names(pre_class_count);
    // Any new ir::Class added by the FuncDef/CtorDef walk above
    // needs the standard flatten + collect_functions pass too.
    for (std::size_t ci = pre_class_count; ci < module_->classes.size(); ++ci) {
        Class* cls_p = module_->classes[ci].get();
        if (!cls_p || !cls_p->ast_back) continue;
        // Skip if already in new_class_trees (the first loop
        // covered it via direct ClassDecl entry).
        bool already = false;
        for (const Node* t : new_class_trees) {
            if (t == cls_p->ast_back) { already = true; break; }
        }
        if (already) continue;
        new_class_trees.push_back(cls_p->ast_back);
    }
    // CB-190 — also collect any FuncDef instance added by the
    // resolve_overloads-driven instantiate_on_demand above
    // (e.g. `runner<__lambda_0_0>` requested fresh because the
    // ctor's body now references a per-instance closure type).
    // Without this, lower_call's `resolve_call_target_free`
    // can't find the new Function in `fn_ast_to_ir_` and falls
    // back to the previously-created primary-typed instance.
    // Gated by `has_synth_closure` for the same reason as the
    // resolve_overloads call above — plus `late_resolved` (#856):
    // #855's drain/resolve fixpoint PINS the call sites inside the
    // instances it mints, but nothing collects the FuncDef
    // instances those pins point AT. A body that calls through a
    // value (`f(args...)`) does not care — the lowerer resolves
    // callable-object calls itself — but a body that DELEGATES to
    // another template (`__fn_invoker<R, F>::call(f, args...)`, the
    // shape [func.invoke]'s member-pointer arm needs) has no
    // `ir::Function` to point at and lowers to
    // `Placeholder "call target unresolved"`.
    if (has_synth_closure || late_resolved) {
        for (const auto& entry : reg_.entries()) {
            if (!entry || entry->pruned || !entry->tree) continue;
            const NodeKind ek = entry->tree->kind;
            if (ek != NodeKind::FuncDef && ek != NodeKind::FuncDecl) continue;
            if (instance_of_superseded_closure(*entry)) continue;
            if (fn_ast_to_ir_.count(NodeKey{entry->tree.get()})) continue;
            Class* fn_owning = nullptr;
            const bool fn_is_static_member =
                entry->decl
                && entry->decl->specialization_of
                && entry->decl->specialization_of->is_static_member;
            if (!fn_is_static_member
                && entry->decl && entry->decl->owning_scope
                && entry->decl->owning_scope->kind == ScopeKind::Class
                && entry->decl->owning_scope->owning_decl
                && entry->decl->owning_scope->owning_decl->ast_node) {
                auto it = class_ast_to_ir_.find(NodeKey{entry->decl->owning_scope->owning_decl->ast_node});
                if (it != class_ast_to_ir_.end()) {
                    fn_owning = it->second;
                }
            }
            collect_one_function(*entry->tree, fn_owning, {});
        }
    }
    if (!new_class_trees.empty()) {
        resolve_class_bases();
        for (const Node* tree : new_class_trees) {
            flatten_class_fields(*tree);
            collect_functions(*tree);
        }
        // The static members `lower()` gave the classes it knew.
        if (lower_root_) collect_static_data_members(*lower_root_, pre_class_count);
        // #1127 — a class first seen HERE never passed the two
        // synthesis passes of `lower()` (they ran before body
        // lowering began), so it had no implicit copy/move ctor and
        // no destructor at all. The visible victim is the
        // per-instance closure class `synthesize_pack_capture_
        // closures` drops into a ctor-template instance
        // (`__lambda_0_0` inside `std::thread`'s ctor template):
        // `new decltype(closure)(closure)` in std/thread then had no
        // copy ctor to call and bitwise-imaged a closure holding a
        // `stop_token`, so the heap copy neither bumped nor released
        // its refcount. Two of the four passes `lower()` runs in this band, in
        // its order (ctors first — their implicit-move gate reads USER dtors,
        // which the dtor pass is about to hide by adding implicit
        // ones); the two marker passes (`mark_nsdmi_ctor_owned` #787,
        // `mark_array_fields_ctor_owned` #1012) are NOT re-run — a late
        // class keeps both flags false, the safe eager path. Both
        // synthesis passes walk `module_->classes` from the start;
        // both are idempotent for a class that already has its
        // special members (the ctor pass' own-method scan sees the
        // synthesized copy/move, the dtor pass sees the synthesized
        // dtor), so pre-existing classes are untouched. Must precede
        // the flatten below so a derived class inherits the fresh
        // implicit dtor, exactly as in `lower()`.
        synthesize_implicit_constructors();
        synthesize_implicit_destructors();
        // CB-183.d — vtable for the new classes. Inherit
        // methods from bases first (`flatten_class_methods`)
        // then build the per-class vtable so virtual dispatch
        // through `__fn_base<R, Args...>* p_` lands on
        // `__fn_holder<R, F, Args...>::invoke`. Both helpers
        // walk `module_->classes` from the start; their internal
        // idempotency (vtable populated only when empty;
        // flatten guard skips already-flattened classes) keeps
        // pre-existing classes untouched.
        flatten_class_methods();
        build_vtables();
    }
    // The instance Function may not yet be in `fn_ast_to_ir_`
    // because the IR-collection pass ran before this on-demand
    // instantiation. Register it now as a method of `cls`.
    auto it = fn_ast_to_ir_.find(NodeKey{inst_decl->ast_node});
    if (it == fn_ast_to_ir_.end()) {
        const Node& inst_ast = *inst_decl->ast_node;
        // #1069 (held back) — the declaration modifiers of a member
        // TEMPLATE sit on the `DeclModifierList` that wraps the
        // ctor/function inside the `TemplateDecl`, and the
        // instantiated tree is the wrapped CtorDef / FuncDef alone, so
        // collecting it with this EMPTY `DeclMods` drops every one of
        // them — `explicit` included, which is why the ctor-template
        // rescue in `convert_arg_via_ctor` cannot re-apply
        // [over.match.copy]/1 to a late instance. Reading them off
        // `member`'s own `DeclModifierList` is the fix; it is BLOCKED
        // together with that leg (see the #1069 note in
        // `convert_arg_via_ctor`).
        if (inst_ast.kind == NodeKind::CtorDef
            || inst_ast.kind == NodeKind::CtorDecl) {
            collect_one_constructor(inst_ast, cls, {});
        } else {
            collect_one_function(inst_ast, cls, {});
        }
        it = fn_ast_to_ir_.find(NodeKey{inst_decl->ast_node});
    }
    if (dbg_late) {
        std::fprintf(stderr, "[late-inst] ir lookup found=%d owning_ok=%d\n",
                     (int)(it != fn_ast_to_ir_.end()),
                     (int)(it != fn_ast_to_ir_.end() && it->second
                           && it->second->owning_class == cls));
    }
    // Any method of `cls` qualifies — the ctor route only ever passes
    // constructor templates, the #783 route passes conversion
    // operators.
    if (it != fn_ast_to_ir_.end() && it->second
        && it->second->owning_class == cls) {
        // CB-155 — mark so the picker doesn't reuse this per-T
        // instance for an arg of a different concrete type (e.g.
        // `any(int)` instance picked up for `any(double)` and
        // baking `sizeof(int)` into the discriminator).
        it->second->is_template_instance = true;
        // #2021 — instantiation owns the substituted explicit condition.
        it->second->is_explicit = inst_decl->is_explicit;
        return it->second;
    }
    return nullptr;
}

// #783 — `template<class T> operator T() const`: no concrete conversion
// operator exists until the template is instantiated for the target,
// so `int i = a;` found nothing and the class value fell through to
// the scalar Convert (0). Find the conversion-operator template in the
// class body whose target IS its own type parameter, bind that
// parameter to `dst`, and instantiate through the same late route the
// ctor-template fallback uses. Builtin integral / floating / bool
// targets only; everything else keeps the old (no-op) answer.
// #2124 r3 — declared in lower_internal.h.
int Lowerer::builtin_scalar_identity(const Node& t) {
    // T2 (#2300) — the identity IS the kind: the ONE mapping
    // (`semantics::int_kind_of`) for the integer kinds, then `float`,
    // `double`, `long double` after them. 0 = not a builtin scalar.
    if (const std::optional<target::IntKind> k = semantics::int_kind_of(t)) {
        return 1 + static_cast<int>(*k);
    }
    if (t.kind != NodeKind::BuiltinType) return 0;
    const int base = 1 + static_cast<int>(target::kIntKindCount);
    const bool lg = (t.type_modifiers & kTypeModLong) != 0;
    switch (t.keyword_id) {
        case KeywordId::Float:   return lg ? base + 2 : base;
        case KeywordId::Double:  return lg ? base + 2 : base + 1;
        // the extended floating types: each its own identity (a TYPE,
        // never the standard type of its format — `_Float32` is not
        // `float`)
        case KeywordId::Float16:     return base + 3;
        case KeywordId::Float32:     return base + 4;
        case KeywordId::Float64:     return base + 5;
        case KeywordId::Float128:    return base + 6;
        case KeywordId::BFloat16:    return base + 7;
        case KeywordId::GnuFloat128: return base + 8;
        default:                 return 0;
    }
}

const Node* Lowerer::declared_scalar_builtin(const Node* n,
                                             const TypePtr& dst) {
    if (!dst) return nullptr;
    for (int hop = 0; n && hop < 16; ++hop) {
        switch (n->kind) {
            case NodeKind::VarDecl:
            case NodeKind::ParamDecl:
            case NodeKind::ReferenceType:
            case NodeKind::ParenExpr:   // `(D)(s)`: a parenthesised type
                n = n->children.empty() ? nullptr : n->children[0].get();
                continue;
            case NodeKind::QualifiedType:
                n = n->children.empty() ? nullptr : n->children.back().get();
                continue;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                // The resolver's pin on the name (a QualifiedName's
                // last component carries it when the node does not).
                const Declaration* d = n->resolved_decl;
                if (!d && n->kind == NodeKind::QualifiedName
                    && !n->children.empty() && n->children.back()) {
                    d = n->children.back()->resolved_decl;
                }
                const Node* ad = d ? d->ast_node.get() : nullptr;
                if (ad && ad->children.size() >= 2
                    && ad->kind == NodeKind::UsingAliasDecl) {
                    n = ad->children[1].get();
                    continue;
                }
                if (ad && ad->children.size() >= 2
                    && ad->kind == NodeKind::TypedefDecl) {
                    n = ad->children[0].get();
                    continue;
                }
                // #2124 r4 — an ENUM destination (unscoped or scoped,
                // with or without a fixed underlying type): T is the
                // enum itself ([temp.deduct.conv]/1 — clang deduces
                // T = E for `E e = s;`), so the name IS the answer.
                if (ad && ad->kind == NodeKind::EnumDecl) {
                    return lowers_exactly_to(*n, dst) ? n : nullptr;
                }
                // No alias pin: the peel `infer_type` uses (lookup,
                // member-type paths through an instance's scope), then
                // a `Cls<args>::member` alias reduced by substitution.
                if (const Node* p = peel_type_alias_chain(n, st_,
                                                          current_scope_,
                                                          &reg_);
                    p && p != n) {
                    n = p;
                    continue;
                }
                if (n->kind == NodeKind::QualifiedName) {
                    if (NodePtr r = reduce_member_alias_for_key(*n, st_)) {
                        n = r.get();
                        module_->synth_ast_nodes.push_back(std::move(r));
                        continue;
                    }
                }
                return nullptr;
            }
            case NodeKind::TemplateId: {
                // An alias-template specialisation (`Al<long long>`).
                NodePtr r = try_reduce_alias_template_id(*n, st_);
                if (!r) return nullptr;
                n = r.get();
                module_->synth_ast_nodes.push_back(std::move(r));
                continue;
            }
            case NodeKind::DecltypeExpr: {
                // The type `decltype(e)` denotes, by the inference
                // `lower_type`'s own DecltypeExpr arm asks; the node
                // lives as long as the module (`synth_ast_nodes`).
                NodePtr denoted = infer_decltype_type(*n, st_, current_scope_,
                                                      &reg_);
                if (!denoted) return nullptr;
                n = denoted.get();
                module_->synth_ast_nodes.push_back(std::move(denoted));
                continue;
            }
            case NodeKind::BuiltinType: {
                if (builtin_scalar_identity(*n) == 0) return nullptr;
                return lowers_exactly_to(*n, dst) ? n : nullptr;
            }
            default:
                return nullptr;
        }
    }
    return nullptr;
}

// The IR type stays the authority: a node that does not lower to
// exactly `dst` (its KIND, #2300 T3) is not this destination.
bool Lowerer::lowers_exactly_to(const Node& type_node, const TypePtr& dst) {
    TypePtr t = lower_type(type_node);
    if (!t || !dst || t->kind != dst->kind) return false;
    if (t->kind == TypeKind::Int && !same_int_kind_identity(t, dst)) {
        return false;
    }
    if (t->kind == TypeKind::Float && t->float_.kind != dst->float_.kind) {
        return false;
    }
    return true;
}

// #2124 r4 — the EnumDecl a type NAME is pinned to (the node's own pin,
// or a QualifiedName's last component — `lower_type`'s enum arm reads
// the same two); null for anything else.
const Node* Lowerer::enum_named_by(const Node& n) {
    if (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    const Declaration* d = n.resolved_decl;
    if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) {
        d = n.children.back()->resolved_decl;
    }
    const Node* ad = d ? d->ast_node.get() : nullptr;
    return ad && ad->kind == NodeKind::EnumDecl ? ad : nullptr;
}

bool Lowerer::same_declared_scalar(const Node& a, const Node& b) {
    if (const int ia = builtin_scalar_identity(a)) {
        return ia == builtin_scalar_identity(b);
    }
    const Node* ea = enum_named_by(a);
    return ea && ea == enum_named_by(b);
}

const Node* Lowerer::declared_object_type(const Node* n, std::optional<unsigned>& referent_cv, bool* lvalue) {
    referent_cv = std::nullopt;
    unsigned cv = 0;
    for (int hop = 0; n && hop < 32; ++hop) {
        switch (n->kind) {
        case NodeKind::VarDecl: case NodeKind::ParamDecl: case NodeKind::ParenExpr:
            n = ast_helpers::child_at(*n, 0);
            break;
        case NodeKind::ReferenceType:   // a cv before it says nothing ([dcl.ref]/1)
            referent_cv = cv = 0;
            if (lvalue) *lvalue |= n->punct_id == PunctuatorId::Amp;   // `&` and `&&` are `&`
            n = ast_helpers::child_at(*n, 0);
            break;
        case NodeKind::QualifiedType:
            cv |= n->keyword_id == KeywordId::Const ? 1u : n->keyword_id == KeywordId::Volatile ? 2u : 0u;
            if (referent_cv) referent_cv = cv;
            n = n->children.empty() ? nullptr : n->children.back().get();
            break;
        default:
            if (const Node* const named = value_category::alias_hop_through_pin(n)) {
                n = named;
                break;
            }
            return n;
        }
    }
    return nullptr;
}

bool Lowerer::declared_pointer_cv(const Node* n, std::vector<unsigned>& out,
                                  bool* identical_only) {
    out.clear();
    if (identical_only) *identical_only = false;
    // The declared type down to the pointer: a declaration's type child,
    // a reference, the pointer's OWN cv (top-level: no part of what it
    // points to), parentheses and pinned alias names.
    bool lvalue_ref = false;
    bool top_const = false;
    for (int hop = 0; n && n->kind != NodeKind::PointerType; ++hop) {
        if (hop >= 16) return false;
        switch (n->kind) {
            case NodeKind::ReferenceType:
                // The reference's form and the cv of what it refers to
                // (a cv written before it qualifies the reference
                // itself, which [dcl.ref]/1 ignores).
                lvalue_ref = n->punct_id != PunctuatorId::LogicalAnd;
                top_const = false;
                n = n->children.empty() ? nullptr : n->children[0].get();
                continue;
            case NodeKind::VarDecl:
            case NodeKind::ParamDecl:
            case NodeKind::ParenExpr:
                n = n->children.empty() ? nullptr : n->children[0].get();
                continue;
            case NodeKind::QualifiedType:
                if (n->keyword_id == KeywordId::Const) top_const = true;
                n = n->children.empty() ? nullptr : n->children.back().get();
                continue;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                const Declaration* d = n->resolved_decl;
                if (!d && n->kind == NodeKind::QualifiedName
                    && !n->children.empty() && n->children.back()) {
                    d = n->children.back()->resolved_decl;
                }
                const Node* ad = d ? d->ast_node.get() : nullptr;
                if (ad && ad->children.size() >= 2
                    && ad->kind == NodeKind::UsingAliasDecl) {
                    n = ad->children[1].get();
                    continue;
                }
                if (ad && ad->children.size() >= 2
                    && ad->kind == NodeKind::TypedefDecl) {
                    n = ad->children[0].get();
                    continue;
                }
                return false;
            }
            default:
                return false;
        }
    }
    if (!n) return false;
    // A resolver-pinned alias name's target, or null.
    auto alias_target = [](const Node* t) -> const Node* {
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        const Node* ad = d ? d->ast_node.get() : nullptr;
        if (ad && ad->children.size() >= 2
            && ad->kind == NodeKind::UsingAliasDecl) {
            return ad->children[1].get();
        }
        if (ad && ad->children.size() >= 2
            && ad->kind == NodeKind::TypedefDecl) {
            return ad->children[0].get();
        }
        return nullptr;
    };
    // Each level's pointee cv, outermost first, through pinned aliases
    // (`using CI = const int; CI*` is `const int*`); the leaf must name
    // its type directly (a fundamental type, or a class / enum by a
    // pinned name) — anything else could carry cv this walk cannot see.
    for (int depth = 0; n && n->kind == NodeKind::PointerType; ++depth) {
        if (depth >= 16 || n->children.empty()) return false;
        const Node* p = n->children[0].get();
        unsigned cv = 0;
        for (int hop = 0; p && hop < 16; ++hop) {
            if (p->kind == NodeKind::QualifiedType) {
                if (p->keyword_id == KeywordId::Const) cv |= 1u;
                if (p->keyword_id == KeywordId::Volatile) cv |= 2u;
                p = p->children.empty() ? nullptr : p->children.back().get();
                continue;
            }
            if (const Node* a = alias_target(p)) {
                p = a;
                continue;
            }
            break;
        }
        if (!p) return false;
        out.push_back(cv);
        n = p;
    }
    if (n->kind == NodeKind::BuiltinType) {
        if (identical_only) *identical_only = lvalue_ref && !top_const;
        return true;
    }
    if (n->kind != NodeKind::NameRef && n->kind != NodeKind::QualifiedName) {
        return false;
    }
    const Declaration* d = n->resolved_decl;
    if (!d && n->kind == NodeKind::QualifiedName && !n->children.empty()
        && n->children.back()) {
        d = n->children.back()->resolved_decl;
    }
    const Node* ad = d ? d->ast_node.get() : nullptr;
    if (!ad || (ad->kind != NodeKind::ClassDecl
                && ad->kind != NodeKind::EnumDecl)) {
        return false;
    }
    if (identical_only) *identical_only = lvalue_ref && !top_const;
    return true;
}

int Lowerer::pointer_qualification_verdict(const std::vector<unsigned>& from,
                                           const std::vector<unsigned>& to) {
    if (from.size() != to.size()) return -2;
    if (from == to) return 0;
    // [conv.qual]/3: level j may gain cv only (never lose one), and a
    // level that gains one needs `const` at every level above it in
    // `to` (the pointer's own top level excluded — index 0 is the cv
    // of what the outermost pointer points to).
    bool above_all_const = true;
    for (std::size_t i = 0; i < from.size(); ++i) {
        if (from[i] & ~to[i]) return -1;
        if (from[i] != to[i] && !above_all_const) return -1;
        if (!(to[i] & 1u)) above_all_const = false;
    }
    return 1;
}

bool Lowerer::conversion_yields_exactly(const Function* m,
                                        const TypePtr& dst,
                                        const Node* dst_bt) {
    const TypePtr& rt = m ? m->return_type : TypePtr{};
    if (!rt || !dst || rt->kind != dst->kind) return false;
    switch (rt->kind) {
        case TypeKind::Bool: break;
        case TypeKind::Int:
            if (!same_int_kind_identity(rt, dst)) return false;
            break;
        case TypeKind::Float:
            if (rt->float_.kind != dst->float_.kind) return false;
            break;
        default:
            // Pointers: the width-and-pointee match it always was.
            return same_scalar_type(rt, dst);
    }
    if (!dst_bt) return true;
    const Node* rbt = declared_scalar_builtin(m->ret_type_ast, rt);
    if (!rbt) return true;
    return same_declared_scalar(*rbt, *dst_bt);
}

namespace {
// The type `t` as a program writes it; null where the IR type does not tell.
NodePtr type_as_written(TypePtr t, const Node& at, SymbolTable& st) {
    if (!t) return nullptr;
    const Node* ast = static_cast<const Node*>(t->enum_of);
    if (!ast && t->kind == TypeKind::Bool) return semantics::int_kind_type_node(::target::IntKind::Bool, at);
    if (!ast && t->kind == TypeKind::Int) return semantics::int_kind_type_node(t->int_.kind, at);
    if (t->kind == TypeKind::Float) return semantics::float_kind_type_node(t->float_.kind, at);
    NodePtr n = std::make_unique<Node>();
    n->start_loc = at.start_loc;
    n->end_loc = at.end_loc;
    if (t->kind == TypeKind::Void) {
        n->kind = NodeKind::BuiltinType;
        n->keyword_id = KeywordId::Void;
        return n;
    }
    if (t->kind == TypeKind::Pointer) {
        NodePtr pointee = type_as_written(t->pointee, at, st);
        if (!pointee) return nullptr;
        n->kind = NodeKind::PointerType;
        n->children.push_back(std::move(pointee));
        return n;
    }
    // A class or an enumeration names itself through its own Declaration, the shape
    // `SemanticBindingVeto::implicit_param_type` builds; an instance with its arguments.
    if (!ast && t->kind == TypeKind::Struct && t->class_def) ast = t->class_def->ast_back;
    const Scope* const cs = ast ? st.scope_for(ast) : nullptr;
    const ::Declaration* const cd = cs ? cs->owning_decl : nullptr;
    if (!cd || cd->is_template || cd->ast_node != ast) return nullptr;
    if (cd->is_specialization) return semantics::instance_type_node(*cd, at, st.instance_registry());
    n->kind = NodeKind::NameRef;
    n->text = cd->name;
    n->resolved_decl = cd;
    return n;
}
// The type a conversion function `operator P()` yields, as deduction compares it with the
// destination ([temp.deduct.conv]/2-4): without the reference, without cv, and without the cv of what
// a pointer points to, which the IR type of the destination does not know.
NodePtr conversion_pattern(const Node& type) {
    const Node* t = &type;
    while ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
           && !t->children.empty() && t->children[0]) t = t->children[0].get();
    NodePtr copy = deep_copy(*t);
    if (copy->kind == NodeKind::PointerType && !copy->children.empty() && copy->children[0])
        copy->children[0] = conversion_pattern(*copy->children[0]);
    return copy;
}
// The cv of the pointee levels of `type`, a pointer to one of the template parameters `names` (`const U*`,
// `U* const*`), for a destination with the cv `dst`: the parameter stands for a type with the cv of `dst`.
// Empty when `type` is no such pointer.
std::vector<unsigned> deduced_pointer_cv(const Node& type, const std::unordered_set<std::string_view>& names,
                                         const std::vector<unsigned>& dst) {
    const auto unqualified = [](const Node* t, unsigned& cv) {
        while ((t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType)
               && !t->children.empty() && t->children.back()) {
            if (t->kind == NodeKind::QualifiedType)
                cv |= t->keyword_id == KeywordId::Const ? 1u : t->keyword_id == KeywordId::Volatile ? 2u : 0u;
            t = t->children.back().get();
        }
        return t;
    };
    unsigned top = 0;
    std::vector<unsigned> cv;
    const Node* t = unqualified(&type, top);
    while (t->kind == NodeKind::PointerType && !t->children.empty() && t->children[0]) {
        cv.push_back(0);
        t = unqualified(t->children[0].get(), cv.back());
    }
    if (t->kind != NodeKind::NameRef || !names.count(t->text) || cv.empty() || cv.size() > dst.size()) return {};
    cv.back() |= dst[cv.size() - 1];
    cv.insert(cv.end(), dst.begin() + static_cast<std::ptrdiff_t>(cv.size()), dst.end());
    return cv;
}
// The type `target`, without cv as an IR type is written, with the cv of the destination where a template parameter of
// `yields`, the type of a conversion function template, takes it ([temp.deduct.conv]): `operator U*` makes a `const int*`
// with `U = const int`, `operator U` with `U = const int*`, and `operator U&` a `const int&` with `U = const int`.
// `cv`: of each level that a pointer points to. `referent`: of what a reference refers to, null for an object.
NodePtr with_destination_cv(NodePtr target, const Node& yields, const std::unordered_set<std::string_view>& names,
                            const std::vector<unsigned>* cv, std::optional<unsigned> referent) {
    unsigned own = 0;
    const auto unqualified = [&](const Node* t) {
        own = 0;
        while (t->kind == NodeKind::QualifiedType && !t->children.empty() && t->children.back()) {
            own |= t->keyword_id == KeywordId::Const ? 1u : t->keyword_id == KeywordId::Volatile ? 2u : 0u;
            t = t->children.back().get();
        }
        return t;
    };
    const Node* t = unqualified(&yields);
    const bool reference = t->kind == NodeKind::ReferenceType && !t->children.empty() && t->children[0];
    if (reference) t = unqualified(t->children[0].get());
    std::size_t depth = 0;
    for (; t->kind == NodeKind::PointerType && !t->children.empty() && t->children[0]; ++depth) t = unqualified(t->children[0].get());
    if (t->kind != NodeKind::NameRef || !names.count(t->text)) return target;
    const auto qualify = [](NodePtr& type, unsigned with) {
        for (const unsigned bit : {1u, 2u}) {
            if (!(with & bit) || !type) continue;
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = bit == 1u ? KeywordId::Const : KeywordId::Volatile;
            q->children.push_back(std::move(type));
            type = std::move(q);
        }
    };
    Node* level = target.get();
    for (std::size_t i = 0; cv && level->kind == NodeKind::PointerType && i < cv->size(); ++i) {
        NodePtr& pointee = level->children[0];
        level = pointee.get();
        if (i + 1 >= depth) qualify(pointee, (*cv)[i] & (i + 1 == depth ? ~own : ~0u));
    }
    if (reference && referent && depth == 0) qualify(target, *referent & ~own);
    return target;
}
bool names_one_of(const Node& n, const std::unordered_set<std::string_view>& names) {
    return (n.kind == NodeKind::NameRef && names.count(n.text))
        || std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && names_one_of(*c, names); });
}
}  // namespace

Function* Lowerer::try_instantiate_conversion_template(Class* cls, TypePtr dst,
                                                       const Node& loc_src,
                                                       const Node* dst_bt,
                                                       const std::vector<unsigned>* dst_cv,
                                                       const Node* dst_decl, const BoundReference& bound_to,
                                                       const UsableConversion& usable) {
    static const bool dbg = std::getenv("CPPLET_DBG_PICK") != nullptr;
    if (dbg) std::fprintf(stderr, "[conv-tmpl] cls=%s ast=%p dst=%d\n",
                          cls ? std::string(cls->name).c_str() : "?", cls ? (const void*)cls->ast_back : nullptr,
                          dst ? (int)dst->kind : -1);
    if (!cls || !cls->ast_back || !dst) return nullptr;
    std::optional<unsigned> referent_cv;
    bool lvalue = false;
    const Node* const dst_type = declared_object_type(dst_decl, referent_cv, &lvalue);
    std::optional<unsigned> bound_cv;
    bool bound_lvalue = false;
    declared_object_type(bound_to.declared, bound_cv, &bound_lvalue);
    // T, deduced from the destination ([temp.deduct.conv]/1-3: cv and
    // a reference already peeled by `declared_scalar_builtin`). From
    // the DECLARED node when the site has one — a copy of the
    // fundamental type the program wrote, in the parser's own
    // spelling (`short` / `long` are `int` + a width modifier — #2124:
    // a bare `Long` keyword filed `operator T<long>` beside the
    // resolver's `operator T<long int>` and folded `is_same_v<T,
    // long>` to false); an ENUM destination names the enum itself
    // (T = E, as clang deduces). Without a node (#2124 r4 — a route
    // that reaches none; the indirect calls reach one through
    // `indirect_callee_param_decl`), T is the IR type's KIND spelled
    // back by THE mapping's inverse (`semantics::int_kind_type_node` /
    // `float_kind_type_node`) — exact for every fundamental type since
    // #2300 T3 made the kind the IR identity (`long` / `long long`,
    // `char` / `signed char`, `int` / `wchar_t` used to share one IR
    // type here, which named the commonest — #2131's residue, gone). An
    // unfixed enumeration's IR type spells its storage kind (the IR
    // has no enum identity). Built only once a conversion template is
    // found below.
    auto make_target = [&]() -> NodePtr {
        if (dst_bt) {
            NodePtr t = deep_copy(*dst_bt);
            // One spelling per type: `short` / `long` as `int` + the
            // width modifier, `signed int` as `int` (an enum name is
            // copied as written).
            if (t->kind == NodeKind::BuiltinType) {
                if (t->keyword_id == KeywordId::Short) {
                    t->keyword_id = KeywordId::Int;
                    t->type_modifiers |= kTypeModShort;
                } else if (t->keyword_id == KeywordId::Long) {
                    t->keyword_id = KeywordId::Int;
                    if (!(t->type_modifiers & kTypeModLongLong)) {
                        t->type_modifiers |= kTypeModLong;
                    }
                }
                if (t->keyword_id == KeywordId::Int) {
                    t->type_modifiers &=
                        static_cast<std::uint8_t>(~kTypeModSigned);
                }
            }
            t->start_loc = loc_src.start_loc;
            t->end_loc = loc_src.end_loc;
            return t;
        }
        // The IR type of a pointer to a member or to a function is not written back.
        if (dst->member_of || (dst->kind == TypeKind::Pointer && dst->pointee && dst->pointee->kind == TypeKind::Function))
            return dst_type && (dst_type->kind == NodeKind::MemberPointerType || dst_type->kind == NodeKind::PointerType)
                ? deep_copy(*dst_type) : nullptr;
        return type_as_written(dst, loc_src, st_);
    };
    if (dst->kind == TypeKind::Void) return nullptr;
    if (dst->kind == TypeKind::Pointer) dst_bt = nullptr;
    const Node* class_body = nullptr;
    for (const auto& c : cls->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return nullptr;
    const Declaration* outer_inst = nullptr;
    if (Scope* class_scope = st_.scope_for(cls->ast_back)) {
        outer_inst = class_scope->owning_decl;
    }
    // The templates that yield the destination, each with its arguments; the
    // best of them is instantiated ([over.match.best.general]/2.5-2.6).
    struct Candidate {
        const Node* member;
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        std::vector<NodePtr> storage;
        bool names_parameter;
        const Declaration* decl;
        bool first;    // one that a reference binds directly, before one that makes a value
        bool binds;
    };
    std::vector<Candidate> candidates;
    NodePtr target;
    for (const auto& member : class_body->children) {
        if (!member || member->kind != NodeKind::TemplateDecl) continue;
        const Node* w = template_wrapped_decl(*member);
        if (dbg) std::fprintf(stderr, "[conv-tmpl]   member tdecl wrapped kind=%d children=%zu\n",
                              w ? (int)w->kind : -1, w ? w->children.size() : 0);
        // One without a definition can have a specialisation that has it.
        if (!w || (w->kind != NodeKind::FuncDef && w->kind != NodeKind::FuncDecl) || w->children.size() < 2) continue;
        const Node& nm = *w->children[1];
        if (dbg) std::fprintf(stderr, "[conv-tmpl]   name kind=%d nchildren=%zu text=%s\n",
                              (int)nm.kind, nm.children.size(), std::string(nm.text).c_str());
        if (nm.kind != NodeKind::OperatorName) continue;
        if (!w->children[0] || member->children.empty() || !member->children[0]
            || member->children[0]->kind != NodeKind::TemplateParamList) {
            continue;
        }
        const Node& tparams = *member->children[0];
        std::unordered_set<std::string_view> names;
        for (const auto& p : tparams.children)
            if (const Node* pn = p ? ast_helpers::template_param_name_node(*p) : nullptr) names.insert(pn->text);
        if (!target) target = make_target();
        if (!target) return nullptr;
        mark_dependent_names(st_, const_cast<Node&>(*member));
        // `operator W<T>()` deduces T from the destination; `template <int N = 7> operator int()`
        // names no parameter, and then the type it yields decides below.
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
        // What a reference is bound to ([over.match.ref]/1): `int&` to an lvalue, `const int&` to an lvalue before a
        // value, `int&&` to no lvalue. An object is made of each, of a value before a `const U&` (g++; for clang++ the
        // two are as good).
        bool reference = false;
        std::optional<unsigned> own_cv;
        declared_object_type(w->children[0].get(), own_cv, &reference);
        if (referent_cv) {
            if (own_cv && (*own_cv & ~*referent_cv)) continue;
            if (lvalue ? *referent_cv != 1u && !(own_cv && reference) : own_cv && reference) continue;
        }
        // `int&` binds no `const int&`, no `int&&` and no value.
        const bool binds = !bound_cv || (!(own_cv.value_or(0) & ~*bound_cv)
                                         && ((own_cv && reference) || *bound_cv == 1u || !bound_lvalue));
        const bool first = referent_cv ? own_cv && reference == lvalue
            : bound_to.type ? own_cv && binds && reference != bound_to.type->ref_is_rvalue
                            : !dst_decl || !own_cv || *own_cv == 0;   // nothing is known: as they are declared
        // `operator const U*()` yields no `int*` ([temp.deduct.conv]/4).
        if (dst_cv) {
            const std::vector<unsigned> cv = deduced_pointer_cv(*w->children[0], names, *dst_cv);
            if (!cv.empty() && pointer_qualification_verdict(cv, *dst_cv) == -1) continue;
        }
        const NodePtr pattern = conversion_pattern(*w->children[0]);
        const bool names_parameter = names_one_of(*pattern, names);
        const NodePtr to = with_destination_cv(deep_copy(*target), *w->children[0], names, dst_cv, referent_cv);
        if (names_parameter
            && !deduce_pattern_public(*pattern, *to, names, mapping, storage, st_.target_info(),
                                      /*strict_partial_spec=*/false, &pack_mapping)) continue;
        bool complete = !tparams.children.empty();
        for (const auto& p : tparams.children) {
            const Node* pn = p ? ast_helpers::template_param_name_node(*p) : nullptr;
            if (pn && (mapping.count(pn->text) || pack_mapping.count(pn->text))) continue;
            if (p && p->is_pack) {
                if (pn) pack_mapping.emplace(pn->text, std::vector<const Node*>{});
                continue;
            }
            const Node* const written = p ? ast_helpers::template_param_default(*p) : nullptr;
            if (!written) { complete = false; break; }
            if (!pn) continue;   // an unnamed one: nothing reads it
            storage.push_back(fill_default_arg(*written, mapping, nullptr, *p, st_.target_info()));
            if (!storage.back()) { complete = false; break; }
            mapping[pn->text] = storage.back().get();
        }
        if (!complete) continue;
        if (tparams.children.size() > 1) {
            const Scope* const scope = current_scope_ ? current_scope_ : &st_.root();
            if (used_template_default_prunes(*member, mapping, pack_mapping, st_, scope)) continue;
        }
        const Declaration* decl = st_.primary_for_template_decl(member.get());
        if (decl && decl->associated_constraints()) {
            const ConstraintResult met = evaluate_associated_constraints(
                decl->associated_constraints(), mapping, pack_mapping, st_, decl->owning_scope);
            if (!met.satisfied && !met.undecided) continue;
        }
        candidates.push_back({member.get(), std::move(mapping), std::move(pack_mapping),
                              std::move(storage), names_parameter, decl, first, binds});
    }
    const auto better = [&](const Candidate& a, const Candidate& b) {
        if (a.first != b.first && (referent_cv || bound_to.type)) return a.first;
        if (conversion_template_more_specialized(*a.member, *b.member, st_.target_info())) return true;
        if (conversion_template_more_specialized(*b.member, *a.member, st_.target_info())) return false;
        if (a.first != b.first) return a.first;
        return a.decl && b.decl
            && is_more_constrained(a.decl->associated_constraints(), {}, {},
                                   b.decl->associated_constraints(), {}, {}, st_,
                                   a.decl->owning_scope, a.member->children[0].get(),
                                   b.member->children[0].get());
    };
    std::stable_sort(candidates.begin(), candidates.end(), better);
    bool refused = false;
    for (Candidate& c : candidates) {
        if (refused && !c.binds) continue;   // the caller reports the one that the object cannot call
        Function* f = instantiate_member_template_late(
                *c.member, c.mapping, c.packs, cls, outer_inst, loc_src);
        if (f && (!c.names_parameter || dst->kind == TypeKind::Struct || dst->kind == TypeKind::Pointer)) {
            TypePtr rt = f->return_type;
            if (rt && rt->kind == TypeKind::Reference) rt = rt->pointee;
            const bool same = rt
                && (dst->kind == TypeKind::Struct
                        ? rt->kind == TypeKind::Struct && rt->class_def == dst->class_def
                        : dst->kind == TypeKind::Pointer   // `operator U*&()` too
                              ? rt->kind == TypeKind::Pointer && same_scalar_type(rt, dst)
                              : conversion_yields_exactly(f, dst, dst_bt));
            if (!same) continue;
        }
        if (dbg) std::fprintf(stderr, "[conv-tmpl]   instantiated -> %p\n", (const void*)f);
        if (f && usable && !usable(*f)) {
            refused = true;
            continue;
        }
        if (f) {
            // Explicitness was copied from the instantiated declaration
            // by instantiate_member_template_late, including explicit(cond).
            return f;
        }
    }
    return nullptr;
}


// #1116 / #2047 / #2179 — the copy / move constructors of a class as
// candidates for ONE argument of the class itself, against the class's
// (or a base's inherited) constructor templates. The implicitly-declared
// members have no `Function` when the synthesis kept none (a trivial
// one), so the set is read from the declarations: a constructor of
// `cls` whose first parameter is a reference to `cls` (a template
// instance is not one), plus the implicit copy constructor `const X&`
// when none is declared ([class.copy.ctor]/6-7) and the implicit move
// constructor `X&&` when the class declares no copy constructor, copy
// or move assignment operator or destructor (/8). Two facts only the
// subobject analysis knows come from `semantics::constructor_facts`
// (the one `__is_constructible` reads): whether the implicit copy
// constructor takes `const X&` or `X&` (/7: a subobject's own copy
// constructor takes `M&`), and whether the implicit move is USABLE — a
// defaulted move the subobjects define as deleted is ignored by
// overload resolution (/10) and keeps no `Function`, so the rvalue
// falls to the copy constructor or to a template. Facts the analysis
// does not know (or that still wait for a later fold) leave the copy
// `const X&` and the implicit move undecided.

namespace {

struct SelfCopyMoveSet {
    bool readable = true;
    std::vector<int> copy_cv;     // lvalue-reference referents' cv
    std::vector<int> move_cv;     // rvalue-reference referents' cv
    int implicit_move = 0;        // 1 declared, 0 not, -1 undecided
};

SelfCopyMoveSet self_copy_move_set(const Class* cls,
                                   const semantics::ConstructorFacts& facts) {
    SelfCopyMoveSet s;
    const bool facts_decided = facts.known && !facts.pending;
    const int implicit_copy_cv =
        facts_decided && !facts.implicit_copy_const ? 0 : 1;
    bool user_copy = false, user_move = false, user_assign = false;
    bool user_dtor = false;
    for (const Function* m : cls->methods) {
        if (!m || m->owning_class != cls || m->is_template_instance) continue;
        if (m->is_destructor) {
            // The synthesized destructor points back at the class
            // (`synthesize_implicit_destructors`); a declared one at its
            // own declaration.
            if (!m->ast_back || m->ast_back->kind != NodeKind::ClassDecl) {
                user_dtor = true;
            }
            continue;
        }
        if (m->params.size() < 2 || !m->params[1]) continue;
        const TypePtr pt = m->params[1]->type;
        if (!m->is_constructor) {
            if (m->name != "operator=" || m->implicitly_declared
                || m->params.size() != 2 || !pt) {
                continue;
            }
            const TypePtr r = pt->kind == TypeKind::Reference ? pt->pointee : pt;
            if (r && r->kind == TypeKind::Struct && r->class_def == cls) {
                user_assign = true;
            }
            continue;
        }
        if (!callable_select::ctor_accepts_arity(*m, 1)) continue;
        if (!pt || pt->kind != TypeKind::Reference) continue;
        if (!pt->pointee) { s.readable = false; continue; }   // CB-180
        if (pt->pointee->kind != TypeKind::Struct
            || pt->pointee->class_def != cls) {
            continue;
        }
        const int cv = m->implicitly_declared
            ? (pt->ref_is_rvalue ? 0 : implicit_copy_cv)
            : callable_select::declared_referent_cv(*m, 0);
        if (cv < 0) { s.readable = false; continue; }
        if (pt->ref_is_rvalue) {
            s.move_cv.push_back(cv);
            if (!m->implicitly_declared) user_move = true;
        } else {
            s.copy_cv.push_back(cv);
            if (!m->implicitly_declared) user_copy = true;
        }
    }
    if (cls->copy_assign_constrained_out || cls->move_assign_constrained_out) {
        user_assign = true;
    }
    if (s.copy_cv.empty() && !user_copy) s.copy_cv.push_back(implicit_copy_cv);
    if (s.move_cv.empty() && !user_move && !user_copy && !user_assign
        && !user_dtor) {
        s.implicit_move = !facts_decided ? -1
                        : facts.implicit_move_usable ? 1 : 0;
    }
    return s;
}

// How the first parameter of a constructor template binds one argument
// of the class: `T` (by value), `T&`, `const T&`, `T&&` (forwarding — a
// pack `T&&...` too), `const T&&`, with `T` a type parameter of that
// template; the same by-value / `const Q&` forms with some other `Q` are
// read as a bound (`...AtBest`). Anything else is `Unknown`; a template
// that cannot take one argument is `NotCandidate`.
enum class SelfTmplParam { NotCandidate, ByValue, LRef, ConstLRef,
                           Forwarding, ConstRRef, Unknown,
                           // a bound only: that binding or worse
                           ByValueAtBest, ConstLRefAtBest,
                           // `X<U>&` and `X<U>&&` in the class template `X`
                           OwnLRef, OwnRRef };

SelfTmplParam self_tmpl_first_param(const Node& member) {
    const Node* ctor = nullptr;
    const Node* tparams = nullptr;
    if (member.kind != NodeKind::TemplateDecl
        || !callable_select::member_is_ctor_template(member, &ctor, &tparams)
        || !ctor) {
        return SelfTmplParam::NotCandidate;
    }
    if (ctor->children.size() < 2 || !ctor->children[1]
        || ctor->children[1]->kind != NodeKind::ParamList) {
        return SelfTmplParam::Unknown;
    }
    const Node* first = nullptr;
    std::size_t k = 0;
    for (const auto& pd : ctor->children[1]->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (k++ == 0) { first = pd.get(); continue; }
        const bool has_default = pd->children.size() >= 3 && pd->children[2];
        if (!has_default && !pd->is_pack) return SelfTmplParam::NotCandidate;
    }
    if (!first) return SelfTmplParam::NotCandidate;   // a default ctor
    if (first->children.empty() || !first->children[0] || !tparams) {
        return SelfTmplParam::Unknown;
    }
    // A type parameter of THIS template, a pack exactly when the
    // function parameter is one.
    auto own_type_param = [&](const Node* n, bool want_pack) {
        if (!n || n->kind != NodeKind::NameRef || !n->children.empty()) {
            return false;
        }
        for (const auto& tp : tparams->children) {
            if (tp && tp->kind == NodeKind::TemplateTypeParam
                && !tp->children.empty() && tp->children[0]
                && tp->children[0]->kind == NodeKind::NameRef
                && tp->children[0]->text == n->text) {
                return tp->is_pack == want_pack;
            }
        }
        return false;
    };
    const Node* t = first->children[0].get();
    int ref = 0;                                       // 1 `&`, 2 `&&`
    if (t->kind == NodeKind::ReferenceType) {
        if (t->punct_id == PunctuatorId::Amp) ref = 1;
        else if (t->punct_id == PunctuatorId::LogicalAnd) ref = 2;
        else return SelfTmplParam::Unknown;           // unstamped
        if (t->children.empty() || !t->children[0]) return SelfTmplParam::Unknown;
        t = t->children[0].get();
    }
    bool is_const = false;
    if (t->kind == NodeKind::QualifiedType) {
        if (t->keyword_id != KeywordId::Const || t->children.empty()
            || !t->children[0]) {
            return SelfTmplParam::Unknown;
        }
        is_const = true;
        t = t->children[0].get();
    }
    if (!own_type_param(t, first->is_pack)) {
        // [temp.deduct.call]/4: `T*`, `T(&)[N]` with `T` this template's
        // own deduce nothing from an object of a class. A conversion
        // function of the class is not asked by the deduction.
        const Node* inner = t;
        while (inner
               && (inner->kind == NodeKind::PointerType
                   || inner->kind == NodeKind::ArrayType
                   || (inner != t && inner->kind == NodeKind::QualifiedType))) {
            inner = inner->children.empty() ? nullptr : inner->children[0].get();
        }
        if (inner && inner != t && own_type_param(inner, first->is_pack)) {
            return SelfTmplParam::NotCandidate;
        }
        // Any other by-value or `const Q&` first parameter — `T*`,
        // `Wrapper<T>`, `const allocator<U>&` — binds an argument of the
        // class AT BEST as `T` / `const T&` would: once it deduces the
        // class itself it is that binding, and otherwise the argument
        // reaches it by a derived-to-base or user-defined conversion, or
        // not at all ([over.best.ics]). So it can tie a copy constructor
        // but never beat one. (#2024 part 2 read these two forms the same
        // way; a non-const `Q&` / `Q&&` stays unread, as it did there.)
        if (first->is_pack) return SelfTmplParam::Unknown;
        if (ref == 0) return SelfTmplParam::ByValueAtBest;
        if (ref == 1 && is_const) return SelfTmplParam::ConstLRefAtBest;
        // Parameters of its own for all arguments of the class: an object of the class deduces them.
        const auto names_own_class = [&](const Node& id) {
            if (id.kind != NodeKind::TemplateId || id.children.size() != 2 || !id.children[0] || !id.children[1]
                || !ctor->children[0] || id.children[0]->kind != NodeKind::NameRef
                || id.children[0]->text != ctor->children[0]->text) return false;
            std::vector<std::string_view> seen;
            for (const auto& a : id.children[1]->children) {
                if (!own_type_param(a.get(), false) || std::find(seen.begin(), seen.end(), a->text) != seen.end())
                    return false;
                seen.push_back(a->text);
            }
            return !seen.empty();
        };
        if (!is_const && names_own_class(*t)) return ref == 1 ? SelfTmplParam::OwnLRef : SelfTmplParam::OwnRRef;
        return SelfTmplParam::Unknown;
    }
    if (ref == 0) return SelfTmplParam::ByValue;
    if (ref == 1) return is_const ? SelfTmplParam::ConstLRef : SelfTmplParam::LRef;
    return is_const ? SelfTmplParam::ConstRRef : SelfTmplParam::Forwarding;
}

// One binding of the argument: kind 0 none (not viable), 1 by value,
// 2 an lvalue reference, 3 an rvalue reference; `cv` the referent's.
struct SelfBinding { int kind = 0; int cv = 0; };

SelfBinding self_tmpl_binding(SelfTmplParam p, bool rvalue, int cv) {
    switch (p) {
    case SelfTmplParam::ByValue:   return {1, 0};
    case SelfTmplParam::ConstLRef: return {2, 1};
    // `T` deduces the argument's own cv: `X&` / `const X&` for an
    // lvalue; a non-const rvalue binds no `X&`, a const one `const X&`.
    case SelfTmplParam::LRef:
        if (!rvalue) return {2, cv};
        return cv ? SelfBinding{2, 1} : SelfBinding{};
    // [temp.deduct.call]/3: `T` = `X&` / `const X&` for an lvalue.
    case SelfTmplParam::Forwarding: return {rvalue ? 3 : 2, cv};
    case SelfTmplParam::ConstRRef:
        return rvalue ? SelfBinding{3, 1} : SelfBinding{};
    // Nothing to deduce the cv from, and `X<U>&&` is no forwarding reference.
    case SelfTmplParam::OwnLRef: return !rvalue && !cv ? SelfBinding{2, 0} : SelfBinding{};
    case SelfTmplParam::OwnRRef: return rvalue && !cv ? SelfBinding{3, 0} : SelfBinding{};
    default: return {};
    }
}

// [over.ics.rank]/3.2.3 and /3.2.6 for two viable bindings of the same
// argument: +1 `a` is better, -1 `b` is, 0 neither (a by-value
// identity against a reference binding is indistinguishable).
int self_binding_compare(SelfBinding a, SelfBinding b, bool rvalue) {
    if (a.kind == 1 || b.kind == 1) return 0;
    if (rvalue && a.kind != b.kind) return a.kind == 3 ? 1 : -1;
    if (a.cv == b.cv) return 0;
    if ((a.cv & b.cv) == a.cv) return 1;
    if ((a.cv & b.cv) == b.cv) return -1;
    return 0;
}

// One reading of the argument (category, cv) and of the implicit move.
enum class SelfOne { NotCandidate, NotBetter, Better, Unknown };

SelfOne self_tmpl_verdict_for(SelfTmplParam p, const SelfCopyMoveSet& s,
                              bool rvalue, int cv, bool implicit_move) {
    if (p == SelfTmplParam::NotCandidate) return SelfOne::NotCandidate;
    if (p == SelfTmplParam::Unknown || !s.readable) return SelfOne::Unknown;
    // An upper bound decides only a loss: what ties or loses at best
    // still does; what would win at best may not be viable at all.
    const SelfTmplParam bound =
        p == SelfTmplParam::ByValueAtBest   ? SelfTmplParam::ByValue
      : p == SelfTmplParam::ConstLRefAtBest ? SelfTmplParam::ConstLRef
      : p;
    if (bound != p) {
        const SelfOne v = self_tmpl_verdict_for(bound, s, rvalue, cv, implicit_move);
        return v == SelfOne::Better ? SelfOne::Unknown : v;
    }
    const SelfBinding t = self_tmpl_binding(p, rvalue, cv);
    if (t.kind == 0) return SelfOne::NotCandidate;
    auto beats = [&](SelfBinding c) {
        return self_binding_compare(t, c, rvalue) > 0;
    };
    for (int c : s.copy_cv) {
        // [dcl.init.ref]/5: an lvalue reference binds an lvalue whose cv
        // it covers; an rvalue only when it is `const`, not `volatile`.
        const bool viable = (cv & ~c) == 0 && (!rvalue || c == 1);
        if (viable && !beats({2, c})) return SelfOne::NotBetter;
    }
    std::vector<int> moves = s.move_cv;
    if (implicit_move) moves.push_back(0);
    for (int c : moves) {
        const bool viable = rvalue && (cv & ~c) == 0;
        if (viable && !beats({3, c})) return SelfOne::NotBetter;
    }
    return SelfOne::Better;
}

}  // namespace

const Node* Lowerer::single_self_class_arg(Class* cls,
                                           const Node& args_holder) {
    const Node* arg0 = nullptr;
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        if (arg0) return nullptr;
        arg0 = c.get();
    }
    if (!arg0 || !cls) return nullptr;
    NodePtr at = infer_type(*arg0, st_, current_scope_);
    if (!at) return nullptr;
    TypePtr lt = lower_type(*at);
    while (lt && lt->kind == TypeKind::Reference) lt = lt->pointee;
    return lt && lt->kind == TypeKind::Struct && lt->class_def == cls
        ? arg0 : nullptr;
}

Lowerer::SelfCtorArg Lowerer::self_ctor_arg(Class* cls, const Node* arg,
                                            InitCategory cat) {
    SelfCtorArg a;
    if (cat == InitCategory::Lvalue) a.rvalue = 0;
    else if (init_category_is_xvalue(cat)) a.rvalue = 1;
    if (cat == InitCategory::ConstRvalue) a.cv = 1;
    if (!arg || !cls || !cls->ast_back) return a;
    IrOperandShape shape;
    shape.kind = IrOperandShape::Kind::Class;
    shape.class_ast = cls->ast_back;
    NodePtr at = argument_binding_type(*arg, shape, st_, current_scope_, &reg_);
    if (!at) return a;
    if (a.rvalue < 0) {
        switch (argument_value_category(*arg, at.get(), st_, current_scope_)) {
        case refbind::Category::LValue:  a.rvalue = 0; break;
        case refbind::Category::XValue:  a.rvalue = 1; break;
        case refbind::Category::PRValue: a.rvalue = 1; a.prvalue = true; break;
        case refbind::Category::Unknown: break;
        }
    }
    // The referent's cv, written or through a pinned alias (`using CX =
    // const X;`); the bottom must name the CLASS itself, or an alias
    // this walk cannot read might hide a `const`.
    const Node* x = at.get();
    bool is_const = false;
    for (int hops = 0; x && hops < 16; ++hops) {
        if (x->kind == NodeKind::ReferenceType || x->kind == NodeKind::QualifiedType) {
            if (x->children.empty()) { x = nullptr; break; }
            if (x->kind == NodeKind::QualifiedType) {
                if (x->keyword_id == KeywordId::Const) is_const = true;
                else if (x->keyword_id == KeywordId::Volatile) a.volatile_arg = true;
                else return a;
            } else {
                // [dcl.ref]/1: cv applied to a reference is ignored.
                is_const = false;
                a.volatile_arg = false;
            }
            x = x->children[0].get();
            continue;
        }
        if (const Node* next = value_category::alias_hop_through_pin(x)) {
            x = next;
            continue;
        }
        break;
    }
    if (is_const) { a.cv = 1; return a; }
    if (a.cv >= 0 || !x) return a;
    const Node* named = x;
    if (!x->resolved_decl && !x->children.empty()) {
        if (x->kind == NodeKind::QualifiedName && x->children.back()) {
            named = x->children.back().get();
        } else if (x->kind == NodeKind::TemplateId && x->children[0]) {
            named = x->children[0].get();
        }
    }
    const Declaration* d = named->resolved_decl;
    if (d && d->kind == DeclKind::Type && d->ast_node
        && d->ast_node->kind == NodeKind::ClassDecl) {
        a.cv = 0;
    }
    return a;
}

Lowerer::SelfTmplVerdict Lowerer::self_ctor_template_verdict(
        const Node& member, const Class* cls, const SelfCtorArg& a) {
    const SelfTmplParam p = self_tmpl_first_param(member);
    if (p == SelfTmplParam::NotCandidate) return SelfTmplVerdict::NotCandidate;
    if (a.volatile_arg || !cls) return SelfTmplVerdict::Unknown;
    const Scope* cs = cls->ast_back ? st_.scope_for(cls->ast_back) : nullptr;
    const SelfCopyMoveSet s = self_copy_move_set(
        cls, semantics::constructor_facts(cs ? cs->owning_decl : nullptr, st_));
    // Every reading the known facts leave open must agree.
    bool any = false, all_better = true, all_not_cand = true;
    bool any_better = false;
    for (int r = 0; r <= 1; ++r) {
        if (a.rvalue >= 0 && a.rvalue != r) continue;
        for (int cv = 0; cv <= 1; ++cv) {
            if (a.cv >= 0 && a.cv != cv) continue;
            for (int im = 0; im <= 1; ++im) {
                if (s.implicit_move >= 0 && s.implicit_move != im) continue;
                const SelfOne v =
                    self_tmpl_verdict_for(p, s, r == 1, cv, im == 1);
                if (v == SelfOne::Unknown) return SelfTmplVerdict::Unknown;
                any = true;
                if (v == SelfOne::Better) any_better = true;
                else all_better = false;
                if (v != SelfOne::NotCandidate) all_not_cand = false;
            }
        }
    }
    if (!any) return SelfTmplVerdict::Unknown;
    if (all_better) return SelfTmplVerdict::Better;
    if (all_not_cand) return SelfTmplVerdict::NotCandidate;
    if (!any_better) return SelfTmplVerdict::NotBetter;
    return SelfTmplVerdict::Unknown;
}

bool Lowerer::ctor_templates_lose_to_self_copy(const Class* owner,
                                               const Class* cls,
                                               const SelfCtorArg& a) {
    if (!owner || !owner->ast_back) return false;
    const Node* class_body = nullptr;
    for (const auto& c : owner->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return false;
    for (const auto& m : class_body->children) {
        if (!m || m->kind != NodeKind::TemplateDecl) continue;
        const SelfTmplVerdict v = self_ctor_template_verdict(*m, cls, a);
        if (v != SelfTmplVerdict::NotBetter
            && v != SelfTmplVerdict::NotCandidate) {
            return false;
        }
    }
    return true;
}

// As written; null for a constructor without a declaration.
static const Node* first_parameter_type(const Function& ctor) {
    const Node* const list = ctor.ast_back && ctor.ast_back->children.size() > 1 ? ctor.ast_back->children[1].get() : nullptr;
    const Node* const p = list && list->kind == NodeKind::ParamList && !list->children.empty() ? list->children[0].get() : nullptr;
    return p && p->kind == NodeKind::ParamDecl && !p->children.empty() ? p->children[0].get() : nullptr;
}

static bool refers_to_const(const Node& reference) {
    const Node* const t = reference.children.empty() ? nullptr : reference.children[0].get();
    return t && t->kind == NodeKind::QualifiedType && t->keyword_id == KeywordId::Const;
}

Function* Lowerer::prefer_self_ctor_template(Class* cls, Function* crowned,
                                             const Node& arg,
                                             InitCategory cat,
                                             const Node& args_holder,
                                             const Node& loc_src,
                                             bool allow_explicit) {
    if (!cls || !cls->ast_back
        || !callable_select::class_declares_ctor_template(cls)) {
        return crowned;
    }
    // `crowned` must be what the template competes with: a copy / move
    // constructor of `cls` (or the implicit one, null).
    if (crowned) {
        if (crowned->is_template_instance || !crowned->is_constructor
            || crowned->owning_class != cls || crowned->params.size() < 2
            || !crowned->params[1] || !crowned->params[1]->type) {
            return crowned;
        }
        const TypePtr pt = crowned->params[1]->type;
        if (pt->kind != TypeKind::Reference || !pt->pointee
            || pt->pointee->kind != TypeKind::Struct
            || pt->pointee->class_def != cls) {
            return crowned;
        }
    }
    // The holder the instantiation deduces from must hold that one
    // argument (a placement-new holder can be the argument itself).
    if (!single_self_class_arg(cls, args_holder)) return crowned;
    const SelfCtorArg a = self_ctor_arg(cls, &arg, cat);
    if (a.rvalue < 0 || a.cv < 0 || a.prvalue || a.volatile_arg) return crowned;
    const Node* class_body = nullptr;
    for (const auto& c : cls->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return crowned;
    bool any_better = false, any_tie = false;
    for (const auto& m : class_body->children) {
        if (!m || m->kind != NodeKind::TemplateDecl) continue;
        // [over.match.copy]: copy-initialization has no explicit one. The value of
        // `explicit(!is_convertible_v<U1&, T1>)` is known of the instance below.
        bool conditional = false;
        if (!allow_explicit
            && callable_select::ctor_template_is_explicit(*m, module_->target.info, &conditional)
            && !conditional) {
            continue;
        }
        switch (self_ctor_template_verdict(*m, cls, a)) {
        case SelfTmplVerdict::Better:
            any_better = true;
            break;
        case SelfTmplVerdict::NotCandidate: break;
        // `pair(const pair<U1, U2>&)` beside `pair(pair<U1, U2>&)`.
        case SelfTmplVerdict::NotBetter:
            if (!crowned) return crowned;
            any_tie = true;
            break;
        default:                            return crowned;
        }
    }
    if (!any_better) return crowned;
    Function* tf = allow_explicit ? nullptr : try_converting_ctor_template(
        cls, args_holder, loc_src, cat, CtorTemplateConstraints::RequireGuards);
    if (!tf) {
        tf = try_instantiate_own_ctor_template(
            cls, args_holder, loc_src, CtorTemplateConstraints::RequireGuards,
            cat);
    }
    if (!tf || tf == crowned || !tf->is_template_instance
        || tf->owning_class != cls || (!allow_explicit && tf->is_explicit)) {
        return crowned;
    }
    // The one that was picked may be one that ties with the copy constructor.
    if (any_tie) {
        const Node* const by_template = first_parameter_type(*tf);
        const Node* const by_copy = first_parameter_type(*crowned);
        if (!by_template || !by_copy || by_template->kind != NodeKind::ReferenceType
            || by_copy->kind != NodeKind::ReferenceType
            || (by_template->punct_id == by_copy->punct_id && refers_to_const(*by_template) == refers_to_const(*by_copy))) {
            return crowned;
        }
    }
    return tf;
}

// wave-d10 — contract in lower_internal.h.
Function* Lowerer::derived_ctor_template_over_implicit(
        Class* cls, const Class* derived, const Node& args_holder,
        const Node& loc_src, InitCategory cat, bool allow_explicit) {
    if (!cls || !derived || !cls->ast_back
        || !callable_select::class_declares_ctor_template(cls)) {
        return nullptr;
    }
    Function* tf = try_instantiate_own_ctor_template(
        cls, args_holder, loc_src, CtorTemplateConstraints::RequireGuards,
        cat);
    if (!tf || !tf->is_template_instance || tf->owning_class != cls
        || (!allow_explicit && tf->is_explicit) || tf->params.size() < 2
        || !tf->params[1] || !tf->params[1]->type) {
        return nullptr;
    }
    TypePtr q = tf->params[1]->type;
    if (q->kind == TypeKind::Reference) q = q->pointee;
    if (!q || q->kind != TypeKind::Struct || q->class_def != derived) {
        return nullptr;
    }
    return tf;
}

// wave-d10 — [temp.deduct]/8 for a constructor template, the check
// `rank_template_candidate` makes of every function template: a
// NON-type template parameter whose substituted TYPE is provably
// ill-formed (`template<class T, enable_if_t<is_same_v<T, int>, int> =
// 0> A(T)` for `T = char`) or a function parameter whose substituted
// type is (`enable_if_t<P<T>>* = nullptr`) is a substitution failure:
// not a candidate. The one oracle, one-sided (`signature_type_prunes`
// through `function_template_signature_prunes`, which reads a
// constructor's template parameters but not its parameter list, and
// `type_provably_ill_formed_under`).
static bool ctor_template_signature_prunes(const Node& member,
                                           const SubstitutionMap& mapping,
                                           const SubstitutionPackMap& packs,
                                           SymbolTable& st,
                                           const Scope* scope) {
    if (function_template_signature_prunes(member, mapping, packs, st,
                                           scope)) {
        return true;
    }
    const Node* ctor = nullptr;
    if (!callable_select::member_is_ctor_template(member, &ctor) || !ctor) {
        return false;
    }
    for (const auto& part : ctor->children) {
        if (!part || part->kind != NodeKind::ParamList) continue;
        for (const auto& pd : part->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl || pd->children.empty()
                || !pd->children[0]) {
                continue;
            }
            if (type_provably_ill_formed_under(*pd->children[0], mapping,
                                               packs, st, scope)) {
                return true;
            }
        }
    }
    return false;
}

// Is everything that may refuse the constructor template `member` after the deduction known to be a type: the
// default of a type parameter, the type of another template parameter or of a function parameter? `void_t<…>`
// is one whatever its arguments are, so each `decltype` in it has to have a type too.
bool Lowerer::ctor_template_guards_hold(const Node& member, const SubstitutionMap& mapping,
                                        const SubstitutionPackMap& packs) {
    const auto operands_have_types = [&](const auto& self, const Node& t) -> bool {
        if (t.kind == NodeKind::DecltypeExpr) return lower_type(t) != nullptr;
        return std::all_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) { return !c || self(self, *c); });
    };
    const auto is_type = [&](const Node* written) {
        if (!written) return true;
        const SubstitutionResult type = substitute(*written, mapping, packs, st_.target_info());
        return type.ok && type.tree && lower_type(*type.tree) && operands_have_types(operands_have_types, *type.tree);
    };
    const auto type_of = [](const Node& p) { return p.children.empty() ? nullptr : p.children[0].get(); };
    const Node* ctor = nullptr;
    const Node* params = nullptr;
    if (!callable_select::member_is_ctor_template(member, &ctor, &params) || !ctor || !params) return false;
    for (const auto& p : params->children) {
        if (!p) return false;
        if (p->kind == NodeKind::TemplateTypeParam ? !is_type(ast_helpers::template_param_default(*p))
            : p->kind == NodeKind::TemplateNonTypeParam && !is_type(type_of(*p))) return false;
    }
    const Node* const taken = ctor->children.size() > 1 ? ctor->children[1].get() : nullptr;
    return taken && taken->kind == NodeKind::ParamList
        && std::all_of(taken->children.begin(), taken->children.end(), [&](const NodePtr& p) {
               return !p || p->kind != NodeKind::ParamDecl || p->is_pack || is_type(type_of(*p));
           });
}

// Member-template ctor instantiation fallback. Walks the class
// body for `template<class U…> Cls(…params…)` ctors, deduces the
// template args from the call's arg expressions, and triggers
// `instantiate_on_demand`. Returns the resulting concrete ctor
// Function on success, nullptr when no match. CB-72.
Function* Lowerer::try_instantiate_ctor_template(
        Class* cls, const Node& args_holder, const Node& loc_src,
        CtorTemplateConstraints constraints, InitCategory first_arg_cat) {
    if (Function* f = try_instantiate_own_ctor_template(
            cls, args_holder, loc_src, constraints, first_arg_cat)) {
        return f;
    }
    return try_instantiate_inherited_ctor_template(
        cls, args_holder, loc_src, constraints, first_arg_cat);
}

Function* Lowerer::try_converting_ctor_template(Class* cls, const Node& args_holder,
                                                const Node& loc_src,
                                                InitCategory first_arg_cat,
                                                CtorTemplateConstraints constraints) {
    std::size_t explicit_n = 0, plain_n = 0;
    callable_select::count_ctor_templates_by_explicitness(cls, explicit_n, plain_n,
                                                          module_->target.info);
    if (explicit_n == 0 || explicit_n + plain_n < 2) return nullptr;
    ctor_templates_asked_ = CtorTemplates::Converting;
    Function* f = try_instantiate_own_ctor_template(
        cls, args_holder, loc_src, constraints, first_arg_cat);
    return f && !f->is_explicit ? f : nullptr;
}

Function* Lowerer::try_ctor_template_for_init(Class* cls, const Node& args_holder, const Node& loc_src,
                                              bool allow_explicit, InitCategory first_arg_cat,
                                              CtorTemplateConstraints constraints) {
    Function* const f = allow_explicit
        ? nullptr : try_converting_ctor_template(cls, args_holder, loc_src, first_arg_cat, constraints);
    return f ? f : try_instantiate_ctor_template(cls, args_holder, loc_src, constraints, first_arg_cat);
}

// #1873 — [namespace.udecl]/13: `using B::B;` makes B's constructor
// TEMPLATES candidates of the derived class too. Only B's concrete
// ctors had forwarders (`synthesize_implicit_constructors`), so a
// derived class never saw the template leg and — once the concrete
// pick learned the closure → function-pointer conversion — crowned an
// inherited `B(int (*)(int))` over the deduced `B(F)`. Deduce and
// instantiate on B (the same leg B's own construction runs), then let
// the synthesis add the forwarder for the new B ctor exactly as for a
// declared one (its hiding rule keeps the set duplicate-free) and
// return the derived class's forwarder to it.
Function* Lowerer::try_instantiate_inherited_ctor_template(
        Class* cls, const Node& args_holder, const Node& loc_src,
        CtorTemplateConstraints constraints, InitCategory first_arg_cat) {
    if (!cls || !cls->ast_back) return nullptr;
    const Node* class_body = nullptr;
    for (const auto& c : cls->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) {
            class_body = c.get(); break;
        }
    }
    if (!class_body) return nullptr;
    std::size_t call_arity = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++call_arity;
    }
    // [over.match.funcs.general]/9: a constructor inherited from C whose
    // first parameter is a reference to cv P — including one
    // instantiated from a template — is not a candidate for a
    // single-argument construction of D when C is reference-related to
    // P and P to D. D's own copy / move constructor is the one that
    // runs: an inherited `template<class T> C(const T&)` or `C(T&&)`
    // with T deduced as D (or a base of D below C) is out.
    const Node* self_arg = single_self_class_arg(cls, args_holder);
    // #2953 — and when `cls` declares no copy or move constructor of its
    // own, NO inherited constructor survives for one argument of `cls`:
    // a first parameter that is a reference to it (what `T&&` /
    // `const T&` deduce) is excluded outright by the paragraph above,
    // and any other binding is at best the identity its implicit copy /
    // move constructor also has, which [over.match.best]/2.4 (a
    // non-template) and /2.7 (a non-inherited constructor) prefer. So
    // the leg declines BEFORE deducing: the exclusion test below runs
    // on an instantiated `bc`, and instantiating `template<class T>
    // CB(T&&)` for `D&` already compiles its body for D ([temp.inst]/11
    // forbids that). A class with a user-declared copy or move
    // constructor keeps the ranked route below.
    if (self_arg && self_arg->kind != NodeKind::InitList) {
        bool user_copy_or_move = false;
        for (const Function* m : cls->methods) {
            if (!m || !m->is_constructor || m->owning_class != cls
                || m->implicitly_declared) {
                continue;
            }
            // An unlowered parameter type may be the self reference
            // (CB-180): counted as one, so the leg runs as before.
            if (callable_select::copy_move_ctor(*m, cls)
                != callable_select::CopyMoveCtor::No) {
                user_copy_or_move = true;
                break;
            }
        }
        if (!user_copy_or_move) return nullptr;
    }
    const SelfCtorArg self_facts =
        self_ctor_arg(cls, self_arg, first_arg_cat);
    // Does `b` itself inherit constructors (`using A::A;`)?
    auto class_inherits_ctors = [&](Class* b) {
        if (!b || !b->ast_back) return true;
        for (const auto& c : b->ast_back->children) {
            if (!c || c->kind != NodeKind::ClassBody) continue;
            for (const auto& m : c->children) {
                if (m && m->kind == NodeKind::UsingDecl
                    && inherited_ctor_base(b, *m)) {
                    return true;
                }
            }
        }
        return false;
    };
    auto excluded_for_one_argument = [&](const Class* base,
                                         const Function& f) {
        return call_arity == 1 && f.params.size() >= 2 && f.params[1]
            && callable_select::inherited_ctor_excluded_for_one_argument(
                   base, cls, f.params[1]->type);
    };
    for (const auto& ch : class_body->children) {
        if (!ch || ch->kind != NodeKind::UsingDecl) continue;
        Class* base = inherited_ctor_base(cls, *ch);
        if (!base || base == cls) continue;
        // #2941 — one argument of `cls` itself: an inherited template
        // that binds it no better than `cls`'s own copy / move
        // constructor loses ([over.match.best]/2.4 and /2.7: the
        // non-template, non-inherited constructor wins the tie) —
        // `template<class T> CB(T)` [T = E] against E's implicit copy.
        // Asked of B's own templates, so only for a B that inherits
        // none in turn.
        if (self_arg && !class_inherits_ctors(base)
            && ctor_templates_lose_to_self_copy(base, cls, self_facts)) {
            continue;
        }
        Function* bc = try_instantiate_ctor_template(
            base, args_holder, loc_src, constraints, first_arg_cat);
        if (!bc) continue;
        if (excluded_for_one_argument(base, *bc)) continue;
        synthesize_implicit_constructors();
        for (Function* m : cls->methods)
            if (m && m->owning_class == cls && m->inherited_from == bc) return m;
        // (One with the same parameter types stands for it otherwise.)
        for (Function* m : cls->methods) {
            if (!m || m->owning_class != cls || !m->is_constructor) continue;
            if (m->params.size() != bc->params.size()) continue;
            bool same = true;
            for (std::size_t i = 1; i < m->params.size(); ++i) {
                if (!m->params[i] || !bc->params[i]
                    || m->params[i]->type != bc->params[i]->type) {
                    same = false;
                    break;
                }
            }
            if (same) return m;
        }
    }
    return nullptr;
}

// #2067 round 2 — declared in lower_internal.h. The arity window is
// `callable_select::arity_window`: a call may omit trailing DEFAULTED
// parameters (#774 — `vector(InputIt first, InputIt last, const
// Allocator& a = Allocator())` is a candidate for a two-argument call;
// `a != call_arity` once rejected every range constructor spelled with
// an allocator default and `std::vector<int> v(p, q)` lowered to a
// Placeholder), and a pack absorbs the rest once the head parameters
// are supplied.
std::vector<const Node*> Lowerer::ctor_templates_callable_with(
        const Class* cls, std::size_t call_arity) {
    std::vector<const Node*> out;
    if (!cls || !cls->ast_back) return out;
    for (const auto& body : cls->ast_back->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& member : body->children) {
            if (!member || member->kind != NodeKind::TemplateDecl || is_constructor_specialization(*member)) continue;
            const Node* w = template_wrapped_decl(*member);
            if (!w || (w->kind != NodeKind::CtorDef
                       && w->kind != NodeKind::CtorDecl)) {
                continue;
            }
            const auto win = callable_select::arity_window(w);
            if (!win) continue;
            if (!win->has_pack
                && (call_arity < win->required || call_arity > win->total)) {
                continue;
            }
            if (win->has_pack && call_arity + 1 < win->required) continue;
            out.push_back(member.get());
        }
        break;
    }
    return out;
}

// A failed constructor search is a diagnostic only for this known subset.
// Both declaration initialization and by-value arguments use the same proof;
// incomplete standard headers without a reachable converting ctor defer.
bool Lowerer::failed_cross_instance_conversion_is_provable(
        Class* src_cls, Class* dst_cls) {
    auto declares_cross_instance_ctor = [](const Class* c) {
        for (const Node* m :
             ctor_templates_callable_with(c, 1)) {
            const Node* ctor = template_wrapped_decl(*m);
            if (!ctor || ctor->children.size() < 2
                || !ctor->children[0] || !ctor->children[1]
                || ctor->children[1]->kind != NodeKind::ParamList) {
                continue;
            }
            const std::string_view self = ctor->children[0]->text;
            for (const auto& pd : ctor->children[1]->children) {
                if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                const Node* t = pd->children.empty()
                    ? nullptr : pd->children[0].get();
                while (t && (t->kind == NodeKind::ReferenceType
                             || t->kind == NodeKind::QualifiedType)
                       && !t->children.empty()) {
                    t = t->children[0].get();
                }
                if (t && t->kind == NodeKind::TemplateId
                    && !t->children.empty() && t->children[0]) {
                    const Node& h = *t->children[0];
                    const std::string_view head =
                        h.kind == NodeKind::QualifiedName
                            && !h.children.empty()
                            && h.children.back()
                            ? h.children.back()->text
                            : h.text;
                    if (!self.empty() && head == self) return true;
                }
                break;          // the one argument's parameter
            }
        }
        return false;
    };
    auto template_head = [](std::string_view nm) {
        const std::size_t lt = nm.find('<');
        return lt == std::string_view::npos
            ? std::string_view{} : nm.substr(0, lt);
    };
    std::vector<std::size_t> base_path;
    bool ambiguous = false;
    return src_cls && dst_cls && src_cls != dst_cls
        && src_cls->name != dst_cls->name
        && !template_head(src_cls->name).empty()
        && template_head(src_cls->name) == template_head(dst_cls->name)
        && declares_cross_instance_ctor(dst_cls)
        && !path_to_subobject(src_cls, dst_cls, base_path, ambiguous);
}

// Is `member` the template of an initializer-list constructor ([dcl.init.list]/2)
// that a braced list may call?
static bool template_takes_initializer_list(const Node& member, const SymbolTable& st) {
    const Node* const ctor = template_wrapped_decl(member);
    const auto arity = ctor ? callable_select::arity_window(ctor) : std::nullopt;
    if (!arity || arity->required > 1 || arity->total == 0 || ctor->children.size() < 2 || !ctor->children[1])
        return false;
    const auto& params = ctor->children[1]->children;
    const auto first = std::find_if(params.begin(), params.end(),
        [](const NodePtr& p) { return p && p->kind == NodeKind::ParamDecl; });
    if (first == params.end() || (*first)->is_pack || (*first)->children.empty()) return false;
    const auto inner = [](const Node* t) { return t->children.empty() ? nullptr : t->children[0].get(); };
    const Node* type = (*first)->children[0].get();
    bool is_const = true;
    if (type && type->kind == NodeKind::ReferenceType) {   // a temporary: no `T&`
        is_const = type->punct_id == PunctuatorId::LogicalAnd;
        type = inner(type);
    }
    for (; type && type->kind == NodeKind::QualifiedType; type = inner(type))
        is_const = is_const || type->keyword_id == KeywordId::Const;
    if (type && type->kind == NodeKind::QualifiedName && !type->children.empty()) type = type->children.back().get();
    if (!is_const || !type || type->kind != NodeKind::TemplateId) return false;
    const Node* head = inner(type);
    const Declaration* named = head ? head->resolved_decl : nullptr;
    if (head && head->kind == NodeKind::QualifiedName && !head->children.empty()) head = head->children.back().get();
    if (!named && head) named = head->resolved_decl;
    return named ? is_std_initializer_list_template(named, st) : head && head->text == "initializer_list";
}

Function* Lowerer::try_instantiate_own_ctor_template(
        Class* cls, const Node& args_holder, const Node& loc_src,
        CtorTemplateConstraints constraints, InitCategory first_arg_cat,
        bool copy_candidate) {
    const CtorTemplates asked = std::exchange(ctor_templates_asked_, CtorTemplates::All);
    if (!cls || !cls->ast_back) return nullptr;
    const Node& cd = *cls->ast_back;
    const Node* class_body = nullptr;
    for (const auto& c : cd.children) {
        if (c && c->kind == NodeKind::ClassBody) {
            class_body = c.get(); break;
        }
    }
    if (!class_body) return nullptr;
    const auto is_asked = [&](const Node& member) {
        bool conditional = false;   // the value is asked with the arguments of the template, below
        return asked == CtorTemplates::Converting
            ? !callable_select::ctor_template_is_explicit(member, module_->target.info, &conditional) || conditional
            : asked == CtorTemplates::All || template_takes_initializer_list(member, st_);
    };
    // Synthesise an ArgList from args_holder's children — the
    // deduction API wants an ArgList-shaped Node.
    Node synth_args;
    synth_args.kind = NodeKind::ArgList;
    synth_args.start_loc = loc_src.start_loc;
    synth_args.end_loc = loc_src.end_loc;
    // Borrow the child nodes by shallow-copying their pointers
    // back through the holder. The ArgList here is only read by
    // deduction; we need ParamDecl-position type inference to
    // see each arg, which uses `infer_type(*c)`. Source AST
    // nodes are stable, so a borrowed deep_copy is fine.
    for (const auto& c : args_holder.children) {
        if (c) synth_args.children.push_back(deep_copy(*c));
    }
    // #2712 — [class.copy.elision]/3 + [temp.deduct.call]/3: a first
    // argument the caller vouches for as an RVALUE (`first_arg_cat`: the
    // return route's implicit move, `return m;` of a local) is an xvalue
    // for DEDUCTION too, not only for the viability gate below. The
    // deduction API reads the category off the argument's AST shape, and
    // a NAME is an lvalue there, so a forwarding reference
    // `template<class U> Opt(U&&)` deduced `U = M&` and the instance's
    // `static_cast<U&&>(v)` copied — through a deleted copy ctor, a
    // "no callable copy constructor" Placeholder. So the deduction copy
    // of that argument is spelled as the xvalue the paragraph says it
    // is, `static_cast<T&&>(arg)` with T the argument's own (cv-kept,
    // reference-peeled) type. Only an lvalue SHAPE is rewritten, and
    // only when its type is known; anything else deduces as before.
    // #2767 — a `ConstRvalue` too: the cv-kept type makes the cast
    // `static_cast<const C&&>(c)`, so `U` deduces `const C`.
    if (init_category_is_xvalue(first_arg_cat)
        && !synth_args.children.empty() && synth_args.children[0]
        && value_category::is_lvalue_expr_shape(*synth_args.children[0])) {
        NodePtr at = infer_type(*synth_args.children[0], st_, current_scope_);
        while (at && at->kind == NodeKind::ReferenceType
               && !at->children.empty() && at->children[0]) {
            NodePtr inner = deep_copy(*at->children[0]);
            at = std::move(inner);
        }
        if (at && at->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = PunctuatorId::LogicalAnd;
            ref->start_loc = synth_args.children[0]->start_loc;
            ref->end_loc = synth_args.children[0]->end_loc;
            ref->children.push_back(std::move(at));
            auto cast = std::make_unique<Node>();
            cast->kind = NodeKind::NamedCast;
            cast->keyword_id = KeywordId::StaticCast;
            cast->start_loc = ref->start_loc;
            cast->end_loc = ref->end_loc;
            cast->children.push_back(std::move(ref));
            cast->children.push_back(std::move(synth_args.children[0]));
            synth_args.children[0] = std::move(cast);
        }
    }
    // Locate the outer class Declaration via the class scope's
    // `owning_decl` — this is what `instantiate_on_demand`'s
    // outer_class_inst parameter wants so the substituted ctor
    // body sees the class-template's substituted params.
    const Declaration* outer_inst = nullptr;
    if (Scope* class_scope = st_.scope_for(cls->ast_back)) {
        outer_inst = class_scope->owning_decl;
    }
    Scope* enclosing_scope = current_scope_
        ? current_scope_ : &st_.root();
    const std::size_t call_arity = synth_args.children.size();

    // #2024 part 2 — ONE argument of `cls` itself: the copy / move
    // constructors are candidates too ([class.copy.ctor]/6-8), declared
    // or implicit (an implicit one has no `Function` when the synthesis
    // kept none: the caller's no-ctor route IS it). A template
    // specialisation `C(T)` with `T = C` by value, or `C(const T&)`, has
    // the same identity conversion sequence as that non-template
    // ([over.best.ics]/6), so [over.match.best]/2.4 crowns the
    // non-template: `std::pair<S, int> pr(S(1), 2)` ran `S(T)` [T = S]
    // for `first(std::forward<S>(x))` and built `first` from `int(x)`.
    // #1116 / #2179 — and the same holds for a forwarding `C(U&&)` once
    // the argument is known: `U` deduces `const C&` from a const lvalue
    // (a tie with `C(const C&)`, #2179) and `C` from an xvalue (a tie
    // with a move constructor). Only a template that binds STRICTLY
    // better ([over.ics.rank]/3.2.3, /3.2.6) — or one the predicate
    // cannot read — keeps the template leg. One-sided: this can only
    // decline.
    // #2962 — not for `copy_candidate == false`: with the class's own
    // copy constructor explicit in a copy-initialisation there is no
    // copy candidate for the template to tie with.
    if (const Node* arg0 = copy_candidate
            ? single_self_class_arg(cls, args_holder) : nullptr) {
        if (ctor_templates_lose_to_self_copy(
                cls, cls, self_ctor_arg(cls, arg0, first_arg_cat))) {
            return nullptr;
        }
    }

    // #1128 — [temp.constr.decl]: a constrained ctor template whose
    // requires-clause is NOT satisfied for the deduced arguments is not
    // a candidate at all. `rank_template_candidate` (overload_signature.cpp) has
    // always applied this to function templates; this selector never
    // did, so `template<class U> requires (sizeof(U) == 1) R(U&&)` was
    // instantiated for `U = R` — crowning a ctor the standard excludes,
    // and (worse) instantiating a body that is ill-formed for exactly
    // the argument the constraint rules out. Same predicate, one call:
    // `evaluate_constraint`, against the mapping deduction just
    // produced. It is one-sided (unintrospectable shapes fall open to
    // "satisfied"), so this can only ever REMOVE a provably-excluded
    // candidate.
    auto constraint_satisfied = [&](const Node& member,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& packs) {
        // A clause behind the parameters and the constraint of `Big auto&&` are in the declaration alone.
        const Declaration* const constructor = st_.primary_for_template_decl(&member);
        const Node* const wrapped = template_wrapped_decl(member);
        if (constructor && wrapped && wrapped->children.size() > 1 && wrapped->children[1]
            && overload_internal::makes_a_constructor_by_value(*constructor, *wrapped, *wrapped->children[1], mapping, packs, st_,
                                            enclosing_scope)) return false;
        const Declaration* const declared = constraints >= CtorTemplateConstraints::RequireGuards ? constructor : nullptr;
        if (!declared && constraints == CtorTemplateConstraints::RequireGuards) return false;
        const AssociatedConstraints all = declared ? declared->associated_constraints()
                                                   : AssociatedConstraints{template_head_constraint(member), nullptr};
        const Scope* const written = st_.scope_for(&member);
        const auto converts = [&] {
            return asked != CtorTemplates::Converting
                || !template_specialization_is_explicit(member, callable_select::ctor_template_is_explicit(member, module_->target.info),
                                                        mapping, packs, st_, written ? written : enclosing_scope);
        };
        if (!all) return converts();
        if (constraints == CtorTemplateConstraints::RequireProven
            && ((all.head && constraint_reaches_requires_expr(*all.head, enclosing_scope))
                || (all.trailing && constraint_reaches_requires_expr(*all.trailing, enclosing_scope)))) {
            return false;   // see the enum: no proof available
        }
        // `requires (number<T>())` calls the static member of the class that the constructor is in.
        const SubstitutionContext written_in(written ? written : enclosing_scope);
        (void)take_atom_asking_itself();
        const auto result = evaluate_associated_constraints(all, mapping, packs, st_, enclosing_scope);
        // `requires (__is_constructible(T, U))` where the copy of a `U` asks for the constraints of this constructor.
        if (const auto at = take_atom_asking_itself()) {
            Node place;
            place.start_loc = *at;
            place.tu_index = member.tu_index;
            if (!diag_.has_error_at(diag_loc(place)))
                diag_.error(diag_loc(place), "the value of this constraint depends on itself ([temp.constr.atomic])");
        }
        return result.satisfied
            && (constraints == CtorTemplateConstraints::Decide || !result.undecided) && converts();
    };

    // Deduce + instantiate the ctor wrapped by template-decl `member`,
    // register the resulting Function as a method of `cls`, and return
    // it. Shared by both selection passes below.
    // #2067 — [over.match.viable]/4 + [dcl.init.ref]/5.4.4: a parameter
    // `X&&` that is NOT a forwarding reference (`unique_ptr(unique_ptr<
    // U, E>&&)`, `W(W<U>&&)`, `C(T&&)` with `T` the enclosing class's
    // parameter) never binds an LVALUE argument, so the ctor is not
    // viable for one. Deduction succeeds regardless (`U` is deduced from
    // the class the lvalue names), and this selector had no viability
    // step, so `std::unique_ptr<B> b = d;` with `d` a named
    // `unique_ptr<D>` ran the converting MOVE ctor and silently emptied
    // `d` (clang: no viable conversion). What the parameter IS comes
    // from deduction's own classifier (`reference_param_kind`, deduce.h
    // — alias-transparent, reference-collapsing, and it knows every
    // spelling of the ctor template's own type parameter: `class U`,
    // `C U`, `std::convertible_to<T> U`, round 2); only its `RValue`
    // answer refuses, never `Forwarding` / `Unknown`. One-sided on the
    // argument side too: only an argument spelled as a NAME is read as
    // an lvalue here (a variable, a parameter, a named reference — all
    // lvalues, [expr.prim.id.unqual]/3); every other shape keeps the
    // old answer, and so does a first argument the caller vouches for
    // as an rvalue (`first_arg_cat`: the return route's implicit move).
    auto rvalue_ref_param_refuses_lvalue_arg = [&](const Node& member) {
        const Node* inner = template_wrapped_decl(member);
        if (!inner || (inner->kind != NodeKind::CtorDef
                       && inner->kind != NodeKind::CtorDecl)
            || inner->children.size() < 2 || !inner->children[1]
            || inner->children[1]->kind != NodeKind::ParamList) {
            return false;
        }
        std::size_t k = 0;
        for (const auto& pd : inner->children[1]->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            const std::size_t i = k++;
            if (pd->is_pack) return false;       // positions shift
            if (i >= args_holder.children.size()) break;
            // #2767 — not a `ConstRvalue`: a non-forwarding `X&&` cannot
            // bind a const xvalue either ([dcl.init.ref]/5).
            if (i == 0 && first_arg_cat == InitCategory::Rvalue) continue;
            const Node* a = args_holder.children[i].get();
            // An enumerator is a prvalue ([expr.prim.id.unqual]/3).
            if (!a || (a->kind != NodeKind::NameRef
                       && a->kind != NodeKind::QualifiedName)
                || !value_category::is_lvalue_expr_shape(*a)) {
                continue;
            }
            if (pd->children.empty() || !pd->children[0]) continue;
            if (reference_param_kind(&member, *pd->children[0])
                == ReferenceParamKind::RValue) {
                // Round 3 — counted, so the caller's (class, type)
                // negative cache never records a CATEGORY verdict.
                ++ctor_tmpl_category_refusals_;
                return true;
            }
        }
        return false;
    };

    // The ctor-template Declaration scope_builder filed for `member`
    // in this class's scope (null when there is none).
    const Scope* class_scope_for_pick = st_.scope_for(cls->ast_back);
    auto ctor_template_decl = [&](const Node* member) -> const ::Declaration* {
        if (!class_scope_for_pick) return nullptr;
        for (const auto& entry : class_scope_for_pick->by_name) {
            for (const ::Declaration* d : entry.second) {
                if (d && d->template_decl_node == member) return d;
            }
        }
        return nullptr;
    };
    // Of a parameter that deduces nothing the deduction knows a few conversions, the ranking all of them:
    // `template <class T> N(int*, const T&)` takes `(nullptr, a)`.
    const auto deduce = [&](const Node& member, SubstitutionMap& mapping, SubstitutionPackMap& packs,
                            std::vector<NodePtr>& storage) {
        if (deduce_template_args(member, synth_args, st_, enclosing_scope, mapping, packs, storage)) return true;
        const ::Declaration* const decl = ctor_template_decl(&member);
        std::vector<const Node*> given;
        for (const auto& c : synth_args.children) {
            // An argument of no known type (a `co_yield` that is moved out of the list) proves nothing.
            if (c->kind != NodeKind::InitList && !infer_type(*c, st_, enclosing_scope, &reg_)) return false;
            given.push_back(c.get());
        }
        if (!decl || !pick_ctor_template({decl}, given, st_, enclosing_scope, &reg_)) return false;
        mapping.clear();
        packs.clear();
        storage.clear();
        return deduce_template_args(member, synth_args, st_, enclosing_scope, mapping, packs, storage,
                                    /*ignore_non_deduced_params=*/true);
    };
    // One that is explicit for these arguments is no candidate of a conversion: it must not win the ranking.
    const auto is_candidate = [&](const Node& member) {
        if (!is_asked(member)) return false;
        if (asked != CtorTemplates::Converting) return true;
        mark_dependent_names(st_, const_cast<Node&>(member));
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        std::vector<NodePtr> storage;
        return !deduce(member, mapping, packs, storage) || constraint_satisfied(member, mapping, packs);
    };
    auto instantiate_member = [&](const Node& member) -> Function* {
        if (rvalue_ref_param_refuses_lvalue_arg(member)) return nullptr;
        // Mark inner-template param uses dependent so `substitute`
        // performs the U→deduced replacement (CB-72) — the global
        // mark_dependent_names pass doesn't reliably reach inner
        // member-ctor templates.
        mark_dependent_names(st_, const_cast<Node&>(member));
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> owned_storage;
        if (!deduce(member, mapping, pack_mapping, owned_storage)) return nullptr;
        // Before `instantiate_member_template_late`, never after: an
        // excluded template's body may be ill-formed for this very
        // argument, and instantiating it would emit the Placeholder
        // that body deserves for a ctor that is not even a candidate.
        if (!constraint_satisfied(member, mapping, pack_mapping)) {
            return nullptr;
        }
        // #2150 — a used default template argument that is provably
        // ill-formed is a substitution failure: not a candidate.
        if (used_template_default_prunes(member, mapping, pack_mapping,
                                         st_, enclosing_scope)) {
            return nullptr;
        }
        if (ctor_template_signature_prunes(member, mapping, pack_mapping,
                                           st_, enclosing_scope)) {
            return nullptr;
        }
        if (constraints >= CtorTemplateConstraints::RequireGuards
            && !ctor_template_guards_hold(member, mapping, pack_mapping)) {
            return nullptr;
        }
        if (const ::Declaration* const decl = ctor_template_decl(&member)) {
            std::vector<const Node*> given;
            for (const auto& c : synth_args.children) given.push_back(c.get());
            if (ctor_template_member_type_refuses(*decl, given, st_, enclosing_scope, &reg_)) return nullptr;
        }
        // A braced argument deduces nothing. One that does not convert to the parameter the other
        // arguments deduced leaves the template not viable ([over.ics.list]): `V({}, tm)` of
        // `template<class T> V(T, T)`, where `Tm` has no default constructor.
        const Node* const ctor = template_wrapped_decl(member);
        const Node* const params = ctor && ctor->children.size() > 1 ? ctor->children[1].get() : nullptr;
        for (std::size_t i = 0; params && params->kind == NodeKind::ParamList
                 && i < params->children.size() && i < args_holder.children.size(); ++i) {
            const Node* const param = params->children[i].get();
            const Node* const arg = args_holder.children[i].get();
            if (!param || param->is_pack || param->children.empty() || !param->children[0]) break;
            if (!arg) continue;
            const SubstitutionResult type =
                substitute(*param->children[0], mapping, pack_mapping, st_.target_info());
            if (!type.ok || !type.tree) continue;
            if (arg->kind == NodeKind::InitList) {
                if (list_provably_unconvertible(*arg, *type.tree, st_, current_scope_, enclosing_scope)) return nullptr;
                continue;
            }
            // Nor is a template viable whose reference does not bind the argument: `T(U&)` for
            // an rvalue ([dcl.init.ref]/5).
            if (type.tree->kind != NodeKind::ReferenceType) continue;
            const NodePtr from = infer_operand_type(*arg, st_, current_scope_, &reg_);
            if (!from) continue;
            const auto category = i != 0 || first_arg_cat == InitCategory::AsWritten
                ? argument_value_category(*arg, from.get(), st_, current_scope_)
                : init_category_is_xvalue(first_arg_cat) ? refbind::Category::XValue : refbind::Category::LValue;
            if (reference_param_refuses_argument(*type.tree, *from, category, st_, current_scope_, enclosing_scope)) {
                ++ctor_tmpl_category_refusals_;
                return nullptr;
            }
        }
        return instantiate_member_template_late(member, mapping, pack_mapping,
                                                cls, outer_inst, loc_src);
    };

    // Pass 1 — gated body-order pick. Restricted to two shapes where
    // first-deduces-in-body-order is reliable: the single-user-param
    // ctor (CB-72, `reference_wrapper`-style) and a multi-arg ctor
    // whose FIRST param is a concrete (non-template) type (CB-103,
    // tag-dispatch like `in_place_t`). Anything more general (e.g. two
    // overlapping ctors with deducible first params) is left for the
    // partial-ordering pass below — full overload resolution over a
    // class's whole ctor set (const/ref-qualifier and conversion
    // ranking) isn't modelled here, so an unrestricted body-order
    // pick lands on the wrong overload for rich sets like `span`'s.
    auto inner_arity = [](const Node* ctor) -> std::size_t {
        const auto w = callable_select::arity_window(ctor);
        return w ? w->total : 0;
    };
    // #1309 — [over.ics.rank]/3.2.3 BEFORE body order. Two ctor
    // TEMPLATES that both deduce for the same call are not
    // interchangeable when they differ in the reference FORM of a
    // parameter the call passes an rvalue to: `pair(pair<U1,U2>&&)`
    // beats `pair(const pair<U1,U2>&)` for a prvalue/xvalue argument,
    // and taking the first that deduces in body order copied where the
    // standard moves (a move-only member then had no callable copy
    // ctor at all — the `multimap<int, unique_ptr<int>>` insert of
    // #1309). Score each candidate over the argument positions whose
    // ARGUMENT is an rvalue shape: +1 where the parameter is `X&&`,
    // -1 where it is `X&`; a stable sort by descending score leaves
    // body order intact wherever the forms agree, so this can only
    // reorder a set the old code decided by declaration position.
    // Deliberately AST-only (no types): this pass runs before the
    // candidate is instantiated, and the discriminator is the
    // `punct_id` of the parameter's `ReferenceType`.
    // #1309 review (rounds 1-2) — the +1 for `X&&` is paid ONLY for an
    // argument that is PROVABLY a non-const rvalue: an ALLOWLIST of
    // shapes, because a const rvalue binds `const X&` and never `X&&`
    // ([dcl.init.ref]/5) and paying the bonus for one MOVED OUT OF a
    // const object (`static_cast<const Box<int>&&>(csrc)`, a call
    // returning `const Box<int>`, the same through `?:`). A denylist of
    // const shapes re-opened the bug on every shape it could not see
    // (round 2's `flag ? cmk() : cmk()`), so unrecognised shapes score
    // nothing and the set keeps body order — the pre-#1309 answer.
    //   * a functional cast / braced temporary `T(…)` / `T{…}` whose head
    //     names a TYPE: a prvalue of T, const only if T is spelled so;
    //   * `std::move(x)` of a NAMED variable whose declared type is not
    //     const (`decl_ast_type_is_const`) — an xvalue of that type;
    //   * a call whose resolved callee returns a plain non-const class
    //     type (a prvalue) or a non-const `X&&` (an xvalue);
    //   * a named cast to a non-const `X&&` or to a non-const `X`.
    auto type_node_is_const = [](const Node* t) -> bool {
        return t && t->kind == NodeKind::QualifiedType
               && t->keyword_id == KeywordId::Const;
    };
    auto head_names_type = [](const Node& h) -> bool {
        const Node* n = &h;
        if (n->kind == NodeKind::TemplateId && !n->children.empty()
            && n->children[0] && !n->resolved_decl) {
            n = n->children[0].get();
        }
        if (n->resolved_decl && n->resolved_decl->kind == DeclKind::Type) {
            return true;
        }
        if (n->kind == NodeKind::QualifiedName && !n->children.empty()
            && n->children.back() && n->children.back()->resolved_decl
            && n->children.back()->resolved_decl->kind == DeclKind::Type) {
            return true;
        }
        return false;
    };
    auto callee_leaf_text = [](const Node& h) -> std::string_view {
        if (h.kind == NodeKind::NameRef) return h.text;
        if (h.kind == NodeKind::QualifiedName && !h.children.empty()
            && h.children.back()) {
            return h.children.back()->text;
        }
        return {};
    };
    std::function<bool(const Node&)> arg_is_nonconst_rvalue;
    arg_is_nonconst_rvalue = [&](const Node& a) -> bool {
        switch (a.kind) {
            case NodeKind::ParenExpr:
                return a.children.size() == 1 && a.children[0]
                       && arg_is_nonconst_rvalue(*a.children[0]);
            case NodeKind::CallExpr: {
                if (a.children.empty() || !a.children[0]) return false;
                const Node& head = *a.children[0];
                if (head_names_type(head)) {
                    return !type_node_is_const(&head);   // `T(…)` / `T{…}`
                }
                const ::Declaration* d = a.resolved_decl
                                             ? a.resolved_decl
                                             : head.resolved_decl;
                if (!d || !d->ast_node || d->ast_node->children.empty()
                    || !d->ast_node->children[0]
                    || (d->ast_node->kind != NodeKind::FuncDef
                        && d->ast_node->kind != NodeKind::FuncDecl)) {
                    return false;
                }
                const Node* ret = d->ast_node->children[0].get();
                const std::string_view leaf = callee_leaf_text(head);
                if (leaf == "move" && a.children.size() >= 2 && a.children[1]
                    && a.children[1]->children.size() == 1
                    && a.children[1]->children[0]
                    && ret->kind == NodeKind::ReferenceType
                    && ret->punct_id == PunctuatorId::LogicalAnd) {
                    // `std::move(x)` — a PROOF, not a name (round 3's
                    // review: a user `const Box<int> move(Box<int>&)`
                    // is not one): the RESOLVED callee must return an
                    // rvalue reference (`remove_reference_t<T>&&` —
                    // dependent, so its const is x's) AND the named
                    // argument's declared type must not be const. A
                    // `move` returning anything else falls through to
                    // the generic call arm below (round 4's review).
                    const Node& x = *a.children[1]->children[0];
                    return x.kind == NodeKind::NameRef && x.resolved_decl
                           && x.resolved_decl->ast_node
                           && !decl_ast_type_is_const(*x.resolved_decl->ast_node)
                           && !ast_receiver_is_const(x);
                }
                if (ret->kind == NodeKind::ReferenceType) {
                    return ret->punct_id == PunctuatorId::LogicalAnd
                           && !ret->children.empty() && ret->children[0]
                           && !type_node_is_const(ret->children[0].get());
                }
                if (ret->kind == NodeKind::BuiltinType) return false;   // not a class
                return !type_node_is_const(ret);
            }
            case NodeKind::NamedCast: {
                if (a.children.empty() || !a.children[0]) return false;
                const Node* t = a.children[0].get();
                if (t->kind == NodeKind::ReferenceType) {
                    return t->punct_id == PunctuatorId::LogicalAnd
                           && !t->children.empty() && t->children[0]
                           && !type_node_is_const(t->children[0].get());
                }
                return !type_node_is_const(t);
            }
            default:
                return false;
        }
    };
    auto rvalue_bind_score = [&](const Node* ctor) -> int {
        if (!ctor || ctor->children.size() < 2 || !ctor->children[1]
            || ctor->children[1]->kind != NodeKind::ParamList) return 0;
        int score = 0;
        std::size_t i = 0;
        for (const auto& pd : ctor->children[1]->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            const std::size_t idx = i++;
            if (idx >= synth_args.children.size()) break;
            const Node* arg = synth_args.children[idx].get();
            if (!arg || value_category::is_lvalue_expr_shape(*arg)) continue;
            if (pd->children.empty() || !pd->children[0]) continue;
            const Node* pty = pd->children[0].get();
            if (pty->kind != NodeKind::ReferenceType) continue;
            if (pty->punct_id == PunctuatorId::LogicalAnd) {
                if (arg_is_nonconst_rvalue(*arg)) ++score;   // allowlist
            } else if (pty->punct_id == PunctuatorId::Amp
                       && !pty->children.empty() && pty->children[0]
                       && !type_node_is_const(pty->children[0].get())) {
                --score;   // an rvalue never binds a NON-const `X&`;
                           // `const X&` binds every rvalue and keeps 0
            }
        }
        return score;
    };
    struct Pass1Candidate {
        const Node* member;
        int score;
        std::size_t order;
    };
    std::vector<Pass1Candidate> pass1;
    for (const auto& member : class_body->children) {
        if (!member || member->kind != NodeKind::TemplateDecl || is_constructor_specialization(*member)) continue;
        // The wrapped ctor may sit one layer deeper inside a
        // `DeclModifierList` when the ctor carries modifiers
        // (`constexpr Cls(...)` / `explicit Cls(...)`).
        const Node* wrapped = nullptr;
        for (const auto& tc : member->children) {
            if (!tc) continue;
            if (tc->kind == NodeKind::CtorDef
                || tc->kind == NodeKind::CtorDecl) {
                wrapped = tc.get(); break;
            }
            if (tc->kind == NodeKind::DeclModifierList) {
                for (const auto& mc : tc->children) {
                    if (mc && (mc->kind == NodeKind::CtorDef
                                || mc->kind == NodeKind::CtorDecl)) {
                        // CB-72 shape: single-user-param ctor template.
                        if (call_arity == 1
                            && inner_arity(mc.get()) == 1) {
                            wrapped = mc.get();
                        }
                        // CB-103 shape: multi-arg ctor template whose
                        // FIRST param is a concrete (non-template) type.
                        else if (call_arity >= 2
                                 && inner_arity(mc.get()) == call_arity
                                 && mc->children.size() >= 2
                                 && mc->children[1]
                                 && mc->children[1]->kind
                                         == NodeKind::ParamList) {
                            const Node& pl = *mc->children[1];
                            const Node* first_pd = nullptr;
                            for (const auto& c : pl.children) {
                                if (c && c->kind == NodeKind::ParamDecl) {
                                    first_pd = c.get();
                                    break;
                                }
                            }
                            if (first_pd
                                && !first_pd->children.empty()
                                && first_pd->children[0]) {
                                const Node* pty = first_pd->children[0].get();
                                if (pty->kind == NodeKind::NameRef
                                    && pty->resolved_decl
                                    && pty->resolved_decl->kind
                                            != DeclKind::TemplateParam) {
                                    wrapped = mc.get();
                                }
                            }
                        }
                        break;
                    }
                }
                if (wrapped) break;
            }
        }
        if (!wrapped) continue;
        if (!is_candidate(*member)) continue;
        pass1.push_back({member.get(), rvalue_bind_score(wrapped),
                         pass1.size()});
    }
    std::stable_sort(pass1.begin(), pass1.end(),
                     [](const Pass1Candidate& a, const Pass1Candidate& b) {
                         return a.score > b.score;
                     });
    auto pick_by_ranking = [&](const std::vector<const Node*>& members) -> Function* {
        std::vector<const ::Declaration*> group;
        for (const Node* member : members) {
            const ::Declaration* d = ctor_template_decl(member);
            if (!d) return nullptr;
            group.push_back(d);
        }
        if (group.size() < 2) return nullptr;
        // #2087 — the DEDUCTION arguments (`synth_args`), not the
        // caller's: a first argument vouched for as an rvalue is spelled
        // there as the xvalue it is (#2712), so `W(W<U>&&)` outranks
        // `W(const W<U>&)` for `return r;` of an implicitly movable `r`.
        std::vector<const Node*> call_args;
        call_args.reserve(synth_args.children.size());
        for (const auto& c : synth_args.children) {
            if (c) call_args.push_back(c.get());
        }
        const ::Declaration* win = pick_ctor_template(
            group, call_args, st_, enclosing_scope, &reg_);
        if (!win || !win->template_decl_node) return nullptr;
        return instantiate_member(*win->template_decl_node);
    };
    // #1821 — [over.match.best] over the candidates this pass takes:
    // they go through the function-template picker first
    // (`pick_ctor_template`, overload_selection.cpp — per-argument conversion
    // ranking, reference binding [over.ics.rank]/3.2.3 included, then
    // [temp.func.order] via `is_more_specialized`, then constraints),
    // the same code a free function template call is decided by.
    // Before, the first candidate that deduced in (score, body) order
    // won, so `template<class C> S(C&)` took an lvalue `IL<int>` ahead
    // of the more specialised `template<class E> S(IL<E>)`. No unique
    // winner (or a winner this selector's own constraint gate
    // refuses) falls back to that order — the #1309 rvalue-binding
    // score, then body order — i.e. unchanged.
    // First among all the templates that take so many arguments: this pass leaves
    // `template<class U> explicit B(U*, int)` out, which is better than `B(U, int)`.
    std::vector<const Node*> callable;
    for (const Node* member : ctor_templates_callable_with(cls, call_arity)) {
        if (!is_candidate(*member)) continue;
        mark_dependent_names(st_, const_cast<Node&>(*member));
        callable.push_back(member);
    }
    const bool left_out = std::any_of(callable.begin(), callable.end(), [&](const Node* member) {
        return std::none_of(pass1.begin(), pass1.end(), [&](const Pass1Candidate& c) { return c.member == member; });
    });
    if (!pass1.empty() && left_out) {
        if (Function* f = pick_by_ranking(callable)) return f;
    }
    std::vector<const Node*> pass1_members;
    for (const Pass1Candidate& cand : pass1) pass1_members.push_back(cand.member);
    if (Function* f = pick_by_ranking(pass1_members)) return f;
    // Two alike initializer-list constructors: none is called.
    if (asked == CtorTemplates::List && pass1.size() > 1) return nullptr;
    for (const Pass1Candidate& cand : pass1) {
        if (Function* f = instantiate_member(*cand.member)) return f;
    }

    // Pass 2 — partial ordering over the overlapping-template-ctor case
    // the gates skip: collect every member-template ctor whose arity
    // matches the call (or that is variadic) and that deduces, then
    // pick the unique most-specialised by [temp.func.order]. This is
    // what lets `span<T>(It, size_type)` (more specialised) win over
    // `span<T>(It, End)` for a `(ptr, count)` call instead of the
    // picker returning neither. CB-143.
    std::vector<const Node*> viable;   // TemplateDecl nodes
    for (const Node* member : callable) {
        SubstitutionMap m;
        SubstitutionPackMap pm;
        std::vector<NodePtr> os;
        if (!deduce(*member, m, pm, os)) continue;
        // #1128 — same gate in the partial-ordering pass, so an
        // excluded template cannot dominate a satisfied sibling and
        // then hand back nothing.
        if (!constraint_satisfied(*member, m, pm)) continue;
        if (used_template_default_prunes(*member, m, pm, st_,
                                         enclosing_scope)) {
            continue;
        }
        if (ctor_template_signature_prunes(*member, m, pm, st_,
                                           enclosing_scope)) {
            continue;
        }
        // #2067 round 2 — the viability step `instantiate_member` takes,
        // here too: a refused candidate must not dominate a viable one
        // and then hand back nothing.
        if (rvalue_ref_param_refuses_lvalue_arg(*member)) continue;
        viable.push_back(member);
    }
    if (viable.empty()) return nullptr;
    // The conversions decide before the order does ([over.match.best]/2):
    // `S(const T&, C&&)` and `S(T&&, C&&)` are ranked by what binds the
    // first argument, and neither is more specialised.
    if (Function* f = pick_by_ranking(viable)) return f;
    const Node* chosen = nullptr;
    for (std::size_t i = 0; i < viable.size(); ++i) {
        bool dominates_all = true;
        for (std::size_t j = 0; j < viable.size(); ++j) {
            if (i == j) continue;
            // B2 — only the parameters this call has arguments for
            // take part ([temp.deduct.partial]/3.1).
            if (!is_more_specialized(*viable[i], *viable[j], module_->target.info, call_arity)) {
                dominates_all = false;
                break;
            }
        }
        if (dominates_all) {
            if (chosen) return nullptr;  // two winners → ambiguous
            chosen = viable[i];
        }
    }
    if (!chosen) return nullptr;
    return instantiate_member(*chosen);
}

// #3124 — contract in lower_internal.h.
bool Lowerer::class_has_ctor_template_candidates(Class* cls) {
    if (!cls || !cls->ast_back) return false;
    if (callable_select::class_declares_ctor_template(cls)) return true;
    for (const auto& child : cls->ast_back->children) {
        if (!child || child->kind != NodeKind::ClassBody) continue;
        for (const auto& member : child->children) {
            if (!member || member->kind != NodeKind::UsingDecl) continue;
            Class* base = inherited_ctor_base(cls, *member);
            if (base && base != cls
                && class_has_ctor_template_candidates(base)) {
                return true;
            }
        }
    }
    return false;
}

namespace {

// #3124 r2 — the parameter of `ctor` at argument `i` (references
// peeled), or null past its end.
TypePtr ctor_param_at(const Function& ctor, std::size_t i) {
    const std::size_t pidx = i + 1;   // params[0] is `this`
    if (pidx >= ctor.params.size() || !ctor.params[pidx]) return nullptr;
    TypePtr pt = ctor.params[pidx]->type;
    if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
    return pt;
}

// #3124 r2 — does argument type `at` reach class parameter `pt` only
// through a user-defined conversion: a non-class source, or one of a
// class that is neither `pt`'s nor derived from it. Unknown → false.
bool position_needs_udc(TypePtr pt, TypePtr at) {
    if (!pt || pt->kind != TypeKind::Struct || !pt->class_def) return false;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    if (!at) return false;
    if (at->kind != TypeKind::Struct) return true;
    if (!at->class_def) return false;
    return at->class_def != pt->class_def
        && !callable_select::class_is_base_of(pt->class_def, at->class_def);
}

}  // namespace

// #3124 r2 — contract in lower_internal.h.
bool Lowerer::template_ctor_needs_arg_conversion(
    const Function* ctor, const std::vector<TypePtr>& arg_types) {
    if (!ctor) return false;
    const bool from_template = ctor->is_template_instance
        || (ctor->inherited_from && ctor->inherited_from->is_template_instance);
    if (!from_template) return false;
    return ctor_args_need_udc(ctor, arg_types);
}

// #3124 r3 — contract in lower_internal.h.
bool Lowerer::ctor_args_need_udc(const Function* ctor,
                                 const std::vector<TypePtr>& arg_types,
                                 const std::vector<const Node*>* arg_asts) {
    if (!ctor) return false;
    const bool asts_line_up = arg_asts && arg_asts->size() == arg_types.size();
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        const TypePtr pt = ctor_param_at(*ctor, i);
        if (asts_line_up && (*arg_asts)[i]
            && (*arg_asts)[i]->kind == NodeKind::InitList
            && callable_select::is_initializer_list_type(pt)) {
            continue;
        }
        if (position_needs_udc(pt, arg_types[i])) {
            return true;
        }
    }
    return false;
}

// #3124 r3 — contract in lower_internal.h.
Function* Lowerer::rank_udc_template_against_concrete(
        Function* tf, Function* concrete,
        const std::vector<TypePtr>& arg_types,
        const std::vector<bool>* arg_is_null) {
    if (!tf || !concrete || tf == concrete) return tf ? tf : concrete;
    auto arith = [](const TypePtr& t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                     || t->kind == TypeKind::Bool);
    };
    // The scorer band that counts as a BETTER standard sequence, not a
    // nuance — `prefer_better_ctor_template`'s margin.
    constexpr int kBetterSequenceMargin = 10;
    bool better = false, worse = false;
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        // An ellipsis takes an argument worse than any parameter does ([over.ics.rank]/2.1).
        const auto by_ellipsis = [&](const Function& f) {
            return i + 1 >= f.params.size() && callable_select::ctor_has_c_ellipsis(f); };
        if (by_ellipsis(*concrete) || by_ellipsis(*tf)) {
            better = better || !by_ellipsis(*tf);
            worse = worse || !by_ellipsis(*concrete);
            continue;
        }
        const TypePtr cp = ctor_param_at(*concrete, i);
        const TypePtr tp = ctor_param_at(*tf, i);
        if (!cp || !tp) return concrete;   // a default / ellipsis position
        TypePtr at = arg_types[i];
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        const bool cu = position_needs_udc(cp, at);
        const bool tu = position_needs_udc(tp, at);
        if (cu && tu) {
            // [over.ics.rank]/3.3: two user-defined conversion sequences
            // are comparable only through the same conversion function
            // or constructor; otherwise they are INDISTINGUISHABLE
            // ([over.ics.rank]/3), so the position decides nothing — into
            // the same class or into two different ones (`F(U, Z)` /
            // `F(int, Y)` for `F(1.5, 8)`: the first position decides).
            continue;
        }
        if (cu) { better = true; continue; }
        if (tu) { worse = true; continue; }
        if (arith(at) && arith(cp) && arith(tp)) {
            const int rc = callable_select::second_standard_conversion_rank(
                module_->target.info, at, cp);
            const int rt = callable_select::second_standard_conversion_rank(
                module_->target.info, at, tp);
            if (rc <= 0 || rt <= 0) return concrete;
            if (rt > rc) better = true;
            if (rt < rc) worse = true;
            continue;
        }
        const bool null_i = arg_is_null && i < arg_is_null->size()
            && (*arg_is_null)[i];
        const int sc = callable_select::ctor_param_score(
            module_->target.info, *concrete, i, arg_types[i],
            /*allow_udc=*/false, null_i);
        const int st = callable_select::ctor_param_score(
            module_->target.info, *tf, i, arg_types[i],
            /*allow_udc=*/false, null_i);
        if (sc < 0 || st < 0) return concrete;
        if (st >= sc + kBetterSequenceMargin) better = true;
        if (sc >= st + kBetterSequenceMargin) worse = true;
    }
    return better && !worse ? tf : concrete;
}

// #1128 / #1265 — [over.ics.rank]/3.2.3, extracted from
// `select_init_ctor` so the placement-new route asks the same question
// (contract and the narrowness argument in lower_internal.h). Hands
// back `crowned` unchanged unless a forwarding ctor TEMPLATE outranks
// it; never widens the candidate set on its own.
Function* Lowerer::prefer_forwarding_ctor_template(
        Class* cls, Function* crowned,
        const std::vector<TypePtr>& arg_types,
        const std::vector<const Node*>* arg_asts,
        const Node& args_holder, const Node& loc_src,
        bool allow_explicit) {
    // #3124 — an INHERITED template is a candidate as well
    // ([namespace.udecl]/13): `try_instantiate_ctor_template` below
    // deduces it on the base and hands back `cls`'s forwarder. Gating on
    // `cls`'s own body left `D : B { using B::B; }` with the inherited
    // `B(const X&)` for `D e(X{});` beside `template<class U> B(U&&)`.
    if (!crowned || !cls || !cls->ast_back
        || !class_has_ctor_template_candidates(cls)) {
        return crowned;
    }
    // The var-decl / prvalue callers build `arg_types` from the
    // non-null children of `args_holder`, in order; mirror that to
    // index the ASTs. A caller that already has the list (the
    // placement-new route, whose `args_holder` can be a single
    // non-ArgList node) hands it in instead.
    std::vector<const Node*> owned_asts;
    if (!arg_asts) {
        for (const auto& c : args_holder.children) {
            if (c) owned_asts.push_back(c.get());
        }
        arg_asts = &owned_asts;
    }
    // #1116 / #2047 — ONE argument of `cls` itself and a crowned copy /
    // move constructor: the template wins wherever it binds strictly
    // better, an lvalue as well as an rvalue ([over.ics.rank]/3.2.6:
    // `B(U&&)` [U = B&] over `B(const B&)` for a non-const lvalue).
    if (arg_types.size() == 1 && arg_asts->size() == 1 && (*arg_asts)[0]) {
        Function* f = prefer_self_ctor_template(
            cls, crowned, *(*arg_asts)[0], InitCategory::AsWritten,
            args_holder, loc_src, allow_explicit);
        if (f != crowned) return f;
    }
    auto param_type = [](const Function* f,
                         std::size_t i) -> TypePtr {
        const std::size_t pidx = i + 1;
        if (!f || pidx >= f->params.size() || !f->params[pidx]) {
            return TypePtr{};
        }
        return f->params[pidx]->type;
    };
    auto binds_rvalue_ref = [&](const Function* f, std::size_t i) {
        TypePtr pt = param_type(f, i);
        return pt && pt->kind == TypeKind::Reference && pt->ref_is_rvalue;
    };
    std::vector<std::size_t> rvalue_positions;
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        if (i >= arg_asts->size() || !(*arg_asts)[i]) continue;
        if (value_category::is_lvalue_expr_shape(*(*arg_asts)[i])) continue;
        TypePtr at = arg_types[i];
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        if (!at || at->kind != TypeKind::Struct) continue;
        TypePtr pt = param_type(crowned, i);
        if (!pt || pt->kind != TypeKind::Reference) continue;
        if (pt->ref_is_rvalue) continue;
        rvalue_positions.push_back(i);
    }
    if (rvalue_positions.empty()) return crowned;
    Function* tf = try_ctor_template_for_init(
        cls, args_holder, loc_src, allow_explicit, InitCategory::AsWritten,
        CtorTemplateConstraints::RequireSatisfied);
    if (!tf) return crowned;
    // The template is a candidate only if it survives the same two
    // filters the concrete pick ran: [over.match.copy]/1's `explicit`
    // exclusion, and (in `try_instantiate_ctor_template` itself, #1128)
    // its own requires-clause (an inherited template's forwarder
    // carries its base constructor's `explicit`).
    if (tf == crowned || (!allow_explicit && tf->is_explicit)) {
        return crowned;
    }
    for (std::size_t i : rvalue_positions) {
        if (!binds_rvalue_ref(tf, i)) return crowned;
    }
    // Better reference binding at one position cannot compensate for a
    // worse conversion elsewhere. This rescue only displaces the concrete
    // pick when every other conversion is provably no worse.
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        if (std::find(rvalue_positions.begin(), rvalue_positions.end(), i)
            != rvalue_positions.end()) continue;
        const int old_score = callable_select::ctor_param_score(
            module_->target.info, *crowned, i, arg_types[i], false, false);
        const int new_score = callable_select::ctor_param_score(
            module_->target.info, *tf, i, arg_types[i], false, false);
        if (old_score < 0 || new_score < old_score) return crowned;
    }
    return tf;
}

// refbind S6 — contract in lower_internal.h. Only the shape the
// synthesis mints: an implicitly-declared constructor or `operator=` of
// `fn.owning_class` whose one user parameter lowered to a reference to
// that same class. The copy form is `const X&` — [class.copy.ctor]/7
// and [class.copy.assign]/2 make it `X&` only when a subobject's own
// copy member takes a non-const reference, which the IR does not
// record; the IR pickers never told the two apart either.
const Node* SemanticBindingVeto::implicit_param_type(
        const Function& fn, const Variable& pv) const {
    for (const auto& e : implicit_params_) {
        if (e.first == &fn) return e.second.get();
    }
    NodePtr built;
    Class* cls = fn.owning_class;
    const TypePtr t = pv.type;
    if (st && fn.implicitly_declared && cls && cls->ast_back
        && (fn.is_constructor || fn.name == "operator=")
        && fn.params.size() == 2 && fn.params[1].get() == &pv
        && t && t->kind == TypeKind::Reference && t->pointee
        && t->pointee->kind == TypeKind::Struct
        && t->pointee->class_def == cls) {
        const Scope* cs = st->scope_for(cls->ast_back);
        const ::Declaration* cd = cs ? cs->owning_decl : nullptr;
        if (cd) {
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = cd->name;
            name->resolved_decl = cd;
            NodePtr referent = std::move(name);
            if (!t->ref_is_rvalue) {
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = KeywordId::Const;
                q->children.push_back(std::move(referent));
                referent = std::move(q);
            }
            auto r = std::make_unique<Node>();
            r->kind = NodeKind::ReferenceType;
            r->punct_id = t->ref_is_rvalue ? PunctuatorId::LogicalAnd
                                           : PunctuatorId::Amp;
            r->children.push_back(std::move(referent));
            built = std::move(r);
        }
    }
    const Node* out = built.get();
    implicit_params_.emplace_back(&fn, std::move(built));
    return out;
}

const Node* SemanticBindingVeto::parameter_type(
        const Function& fn, const Variable& pv) const {
    if (pv.ast_back && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]) {
        const Node* const t = pv.ast_back->children[0].get();
        // `using CR = const int&; C(CR)` — the reference the alias names.
        const Node* r = t;
        for (int hop = 0; r && r->kind != NodeKind::ReferenceType && hop < 8; ++hop)
            r = value_category::alias_hop_through_pin(r);
        return r && r->kind == NodeKind::ReferenceType ? r : t;
    }
    return implicit_param_type(fn, pv);
}

// refbind S5 (#2275) / S6 — contract in lower_internal.h.
callable_select::BindingAnswer SemanticBindingVeto::answer(
        const Function& fn, std::size_t i, std::size_t param_idx) const {
    using callable_select::BindingAnswer;
    if (st && i < lists.size() && lists[i] && param_idx < fn.params.size() && fn.params[param_idx]) {
        const Node* t = parameter_type(fn, *fn.params[param_idx]);
        if (!t) return BindingAnswer::Unknown;
        const Scope* const at = fn.owning_class && fn.owning_class->ast_back
            ? st->scope_for(fn.owning_class->ast_back) : nullptr;
        const TypePtr ir = fn.params[param_idx]->type;
        const TypePtr of = ir && ir->kind == TypeKind::Reference ? ir->pointee : ir;
        if (of && list_provably_unconvertible(*lists[i], *t, *st, scope, at)) return BindingAnswer::Refuses;
        // `{}` and `{a, b}` make a temporary, which no `T&` binds
        // ([dcl.init.list]/3.10); `{x}` may stand for `x` itself (/3.9).
        if (lists[i]->children.size() == 1 || t->kind != NodeKind::ReferenceType
            || t->punct_id != PunctuatorId::Amp || t->children.empty()
            || value_category::is_const_qualified_type(t)) return BindingAnswer::Unknown;
        t = peel_type_alias_chain(t->children[0].get(), *st, at, reg);
        const bool read = t && !tree_has_dependent_name_ref(*t)
            && (t->kind == NodeKind::BuiltinType || t->kind == NodeKind::PointerType
                || (t->kind == NodeKind::NameRef && t->resolved_decl
                    && t->resolved_decl->kind == DeclKind::Type));
        return read ? BindingAnswer::Refuses : BindingAnswer::Unknown;
    }
    if (!st || i >= args.size() || !args[i] || i >= shapes.size()
        || shapes[i].kind == IrOperandShape::Kind::Unknown) {
        return BindingAnswer::Unknown;
    }
    if (param_idx >= fn.params.size() || !fn.params[param_idx]) {
        return BindingAnswer::Unknown;
    }
    const Variable& pv = *fn.params[param_idx];
    // A lowered non-reference parameter is no reference binding.
    if (pv.type && pv.type->kind != TypeKind::Reference) {
        return BindingAnswer::Unknown;
    }
    // The parameter's SEMANTIC type is its declaration's. A synthesized
    // copy / move member has none; its parameter is the one the
    // standard declares for it (`implicit_param_type`).
    const Node* ptp = parameter_type(fn, pv);
    if (!ptp) return BindingAnswer::Unknown;
    const Node& pt = *ptp;
    if (pt.kind != NodeKind::ReferenceType) return BindingAnswer::Unknown;
    const Scope* param_scope = nullptr;
    if (fn.owning_class && fn.owning_class->ast_back) {
        param_scope = st->scope_for(fn.owning_class->ast_back);
    }
    // A function is no pointer, nor is an array or `0`; the pointer it converts to is a new
    // value, which no `void (*&)()` binds ([conv.func], [conv.ptr]/1, [dcl.init.ref]/5).
    const auto to_a_pointer_object = [&] {
        if (pt.punct_id != PunctuatorId::Amp || pt.children.empty()
            || value_category::is_const_qualified_type(&pt)) return false;
        const Node* const to = peel_type_alias_chain(pt.children[0].get(), *st, param_scope, reg);
        return to && to->kind == NodeKind::PointerType;
    };
    if (zero_literal(i) && to_a_pointer_object()) return BindingAnswer::Refuses;
    const ArgFacts* f = facts_for(i);
    if (!f) {
        if (!to_a_pointer_object()) return BindingAnswer::Unknown;
        const NodePtr from = infer_operand_type(*args[i], *st, scope, reg);
        const Node* of = from.get();
        if (of && of->kind == NodeKind::ReferenceType && !of->children.empty()) of = of->children[0].get();
        if (of) of = ast_helpers::peel_cv(of);
        return of && (of->kind == NodeKind::ArrayType || of->kind == NodeKind::FunctionType)
            ? BindingAnswer::Refuses : BindingAnswer::Unknown;
    }
    switch (reference_param_binding(pt, *f->type, f->cat, *st, scope,
                                    param_scope)) {
    case ReferenceParamAnswer::Binds: return BindingAnswer::Binds;
    case ReferenceParamAnswer::Refuses: return BindingAnswer::Refuses;
    case ReferenceParamAnswer::Unknown: break;
    }
    return BindingAnswer::Unknown;
}

const SemanticBindingVeto::ArgFacts* SemanticBindingVeto::facts_for(
        std::size_t i) const {
    if (!st || i >= args.size() || !args[i] || i >= shapes.size()
        || shapes[i].kind == IrOperandShape::Kind::Unknown) {
        return nullptr;
    }
    if (facts_.size() < args.size()) facts_.resize(args.size());
    ArgFacts& f = facts_[i];
    if (!f.done) {
        f.done = true;
        f.type = argument_binding_type(*args[i], shapes[i], *st, scope, reg);
        if (f.type) {
            f.cat = i < proven_xvalue.size() && proven_xvalue[i]
                ? refbind::Category::XValue
                : argument_value_category(*args[i], f.type.get(), *st, scope);
            // The type of an expression is no reference ([expr.type]/1).
            if (shapes[i].kind == IrOperandShape::Kind::Array && f.type->kind == NodeKind::ReferenceType
                && !f.type->children.empty() && f.type->children[0])
                f.type = deep_copy(*f.type->children[0]);
        }
    }
    return f.type ? &f : nullptr;
}

// #2593 r5 — the array type the declaration of `d` WRITES for a named
// variable or parameter, cv as spelled on the element (the reference of
// a declared `T (&)[N]` peeled), or null when the declaration does not
// spell its whole type as an array: a class-scope variable, `constexpr`
// (an implied const the written node lacks), `auto` / `decltype`, a
// typedef-spelled array, a structured binding, a dependent type.
static const Node* written_array_type(const Declaration* d) {
    if (!d || d->kind != DeclKind::Variable || d->is_constexpr
        || !d->owning_scope || d->owning_scope->kind == ScopeKind::Class
        || !d->ast_node
        || (d->ast_node->kind != NodeKind::VarDecl
            && d->ast_node->kind != NodeKind::ParamDecl)
        || d->ast_node->children.empty() || !d->ast_node->children[0]) {
        return nullptr;
    }
    const Node* t = d->ast_node->children[0].get();
    if (t->kind == NodeKind::ReferenceType) {
        t = t->children.empty() ? nullptr : t->children[0].get();
    }
    if (!t || t->kind != NodeKind::ArrayType || tree_has_dependent_name_ref(*t)) {
        return nullptr;
    }
    return t;
}

// #2593 — contract in callable_select.h. A by-value parameter of a
// non-class type only: a reference is `answer`'s question, and a class
// parameter is initialised by a constructor the IR scorer ranks itself.
int SemanticBindingVeto::standard_rank(const Function& fn, std::size_t i,
                                       std::size_t param_idx) const {
    return rank_parameter(fn, i, param_idx, /*cv_only=*/false);
}

bool SemanticBindingVeto::cv_rules_out(const Function& fn, std::size_t i,
                                       std::size_t param_idx) const {
    return rank_parameter(fn, i, param_idx, /*cv_only=*/true) == -1;
}

int SemanticBindingVeto::rank_parameter(const Function& fn, std::size_t i,
                                        std::size_t param_idx, bool cv_only) const {
    constexpr int kUnknown = callable_select::BindingVeto::kRankUnknown;
    if (param_idx >= fn.params.size() || !fn.params[param_idx]) return kUnknown;
    const Variable& pv = *fn.params[param_idx];
    const TypePtr ty = pv.type && pv.type->kind == TypeKind::Reference
        ? pv.type->pointee : pv.type;
    if (!ty || ty->kind == TypeKind::Struct) return kUnknown;
    if (ty != pv.type) {
        const Node* t = parameter_type(fn, pv);
        return t && t->kind == NodeKind::ReferenceType && !t->children.empty()
                       && t->children[0]
                   ? rank_at(fn, i, *t->children[0], /*referent=*/true, cv_only)
                   : kUnknown;
    }
    // The declaration's own type: a synthesized member has none here.
    if (!pv.ast_back || pv.ast_back->children.empty()
        || !pv.ast_back->children[0]) {
        return kUnknown;
    }
    return rank_at(fn, i, *pv.ast_back->children[0], /*referent=*/false, cv_only);
}

// Contract in callable_select.h.
int SemanticBindingVeto::standard_tier(const Function& fn, std::size_t i,
                                       std::size_t param_idx) const {
    if (param_idx >= fn.params.size() || !fn.params[param_idx]
        || !fn.params[param_idx]->type) {
        return -1;
    }
    const Variable& pv = *fn.params[param_idx];
    const bool ref = pv.type->kind == TypeKind::Reference;
    const TypePtr pt = ref ? pv.type->pointee : pv.type;
    if (!pt || pt->kind == TypeKind::Struct) return -1;
    if (ref && answer(fn, i, param_idx) != callable_select::BindingAnswer::Binds) return -1;
    const int r = standard_rank(fn, i, param_idx);
    // 40 is a user-defined conversion.
    if (r < 0 || r >= 40) return -1;
    if (r < 20) return 0;
    if (r < 30) return 1;
    const bool pointer = shapes[i].kind == IrOperandShape::Kind::Pointer
        || shapes[i].kind == IrOperandShape::Kind::Array
        || (i < rank_by_inference.size() && rank_by_inference[i]);
    return pointer && pt->kind == TypeKind::Bool ? 3 : 2;
}

int SemanticBindingVeto::rank_at(const Function& fn, std::size_t i,
                                 const Node& written, bool referent,
                                 bool cv_only) const {
    constexpr int kUnknown = callable_select::BindingVeto::kRankUnknown;
    if (!st || tree_has_dependent_name_ref(written)) return kUnknown;
    const Scope* param_scope = nullptr;
    if (fn.owning_class && fn.owning_class->ast_back) {
        param_scope = st->scope_for(fn.owning_class->ast_back);
    }
    // `using CA = const A; D(CA)`: the cv of an array is its element's.
    const Node* named = peel_type_alias_chain(&written, *st, param_scope, reg);
    const NodePtr elem_cv = array_with_element_cv(named ? *named : written, *st, param_scope, reg);
    const Node* bare = peel_type_alias_chain(elem_cv ? elem_cv.get() : &written,
                                             *st, param_scope, reg);
    // A function's type is inferred as the pointer it decays to, and a string
    // literal's too: a reference to the function or the array is not ranked.
    if (referent && bare && bare->kind == NodeKind::FunctionType) return kUnknown;
    const bool to_array = referent && bare && bare->kind == NodeKind::ArrayType;
    const NodePtr adjusted = bare && !referent ? adjusted_parameter_pattern(*bare) : nullptr;
    const Node& pt = adjusted ? *adjusted : written;
    // A string literal or an ARRAY is no binding question
    // (`argument_binding_type` refuses the one and finds the other's
    // array type at odds with the decayed pointer operand), but at a
    // by-value pointer parameter each is ranked like any argument — the
    // literal by the type the ranker infers for it, an array by the type
    // its declaration writes (below) — and array-to-pointer is an
    // Exact-rank lvalue transformation (`char[4]` to `char*` Exact, to
    // `const char*` a qualification adjustment; a literal to `char*` not
    // convertible).
    const Node* e = i < args.size() ? args[i] : nullptr;
    while (e && e->kind == NodeKind::ParenExpr && !e->children.empty()) {
        e = e->children[0].get();
    }
    NodePtr arr_type;
    const Node* at = nullptr;
    refbind::Category cat = refbind::Category::LValue;
    if (e && e->kind == NodeKind::StringLit && !to_array) {
        arr_type = infer_operand_type(*e, *st, scope, reg);
        at = arr_type.get();
    } else if (const ArgFacts* f = facts_for(i)) {
        at = f->type.get();
        cat = f->cat;
    } else if (e && i < rank_by_inference.size() && rank_by_inference[i]) {
        arr_type = infer_operand_type(*e, *st, scope, reg);
        if (arr_type && arr_type->kind == NodeKind::FunctionType) {
            auto p = std::make_unique<Node>();   // [conv.func]
            p->kind = NodeKind::PointerType;
            p->children.push_back(std::move(arr_type));
            arr_type = std::move(p);
        }
        if (arr_type && !tree_has_dependent_name_ref(*arr_type)) at = arr_type.get();
    } else if (e && i < shapes.size()
               && (shapes[i].kind == IrOperandShape::Kind::Pointer
                   || shapes[i].kind == IrOperandShape::Kind::Array)
               && e->kind == NodeKind::NameRef) {
        // #2593 r3/r5 — an ARRAY is ranked only by the type its
        // declaration WRITES, never by an inferred one: the operand type
        // drops cv the declaration implies (a member reached through a
        // const object, `constexpr`, a structured binding's referent, an
        // `auto` deduction — the #2586 follow-up), and ranking such an
        // operand `char[N]` crowns `Y(char*)` silently. Only a variable
        // or parameter outside class scope whose written type is an
        // `ArrayType` (or a reference to one), not `constexpr`; anything
        // else stays Unknown — a loud tie, never a pick.
        at = written_array_type(e->resolved_decl);
    }
    if (!at) return kUnknown;
    if (cv_only) return qualification_rules_out(*at, pt, *st, scope, param_scope) ? -1 : 0;
    const int r = argument_standard_rank(*at, pt, cat, *st, scope,
                                         param_scope);
    return r < 0 ? -1 : r;
}

// Contract in callable_select.h.
callable_select::BindingAnswer SemanticBindingVeto::class_converts_from(const Function& ctor,
                                                                       std::size_t i) const {
    using callable_select::BindingAnswer;
    const Node* const list = i < lists.size() ? lists[i] : nullptr;
    if (!st || i >= args.size() || (!args[i] && !list) || i + 1 >= ctor.params.size()
        || !ctor.params[i + 1] || !ctor.owning_class || !ctor.owning_class->ast_back) {
        return BindingAnswer::Unknown;
    }
    const Node* const pt = parameter_type(ctor, *ctor.params[i + 1]);
    // `{3}` is taken by a constructor of the class that has a list for it, too.
    if (list)
        return pt && list_converts_to_class(*list, *pt, *st, scope, st->scope_for(ctor.owning_class->ast_back))
            ? BindingAnswer::Binds : BindingAnswer::Unknown;
    const std::optional<bool> takes = pt
        ? converting_constructor_takes(*args[i], *pt, *st, scope,
                                       st->scope_for(ctor.owning_class->ast_back))
        : std::nullopt;
    return !takes ? BindingAnswer::Unknown : *takes ? BindingAnswer::Binds : BindingAnswer::Refuses;
}

std::vector<const Node*> SemanticBindingVeto::ranked_args(std::vector<NodePtr>& made) const {
    std::vector<const Node*> given = args;
    for (std::size_t i = 0; i < args.size() && i < proven_xvalue.size(); ++i) {
        const ArgFacts* const facts = proven_xvalue[i] ? facts_for(i) : nullptr;
        if (!facts) continue;
        made.push_back(declval_expression(*facts->type));
        given[i] = made.back().get();
    }
    return given;
}

// Contract in callable_select.h. Only for a call with an argument of a class: a user-defined conversion can
// tie, and so can `C(const C&)` and `C(const volatile C&)`, or with a list, which the scorer does not rank.
Function* SemanticBindingVeto::best_of_tied(
        const Class& cls, const std::vector<Function*>& tied) const {
    if (!st || !cls.ast_back || args.empty()) return nullptr;
    bool asked = false;
    std::vector<NodePtr> made;
    std::vector<const Node*> given = ranked_args(made);
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!args[i] && i < lists.size() && lists[i]) {
            given[i] = lists[i];
            asked = true;
            continue;
        }
        if (!args[i] || !facts_for(i)) return nullptr;
        asked = asked || shapes[i].kind == IrOperandShape::Kind::Class;
    }
    const Scope* cs = asked ? st->scope_for(cls.ast_back) : nullptr;
    const ::Declaration* decl = cs ? cs->owning_decl : nullptr;
    const ::Declaration* best =
        decl ? best_constructor_if_plain(*decl, given, *st, scope, reg) : nullptr;
    if (!best || !best->ast_node) return nullptr;
    for (Function* f : tied) {
        if (f->ast_back == best->ast_node) return f;
    }
    return nullptr;
}

// Contract in callable_select.h.
bool SemanticBindingVeto::selects(const Function& ctor, bool allow_explicit) const {
    const Class* const cls = ctor.owning_class;
    if (!st || !cls || !cls->ast_back || !ctor.ast_back || args.empty()) return false;
    if (selected_.cls != cls) {
        selected_ = {};
        selected_.cls = cls;
    }
    const Node*& chosen = selected_.ctor[allow_explicit];
    if (!std::exchange(selected_.known[allow_explicit], true)) {
        std::vector<NodePtr> made;
        std::vector<const Node*> given = ranked_args(made);
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (!args[i] && i < lists.size() && lists[i]) given[i] = lists[i];
            else if (!args[i] || !facts_for(i)) return false;
        }
        const Scope* const cs = st->scope_for(cls->ast_back);
        const ::Declaration* const decl = cs ? cs->owning_decl : nullptr;
        const ::Declaration* const best =
            decl ? best_constructor_if_plain(*decl, given, *st, scope, reg, allow_explicit) : nullptr;
        chosen = best ? best->ast_node.get() : nullptr;
    }
    return chosen == ctor.ast_back;
}

static bool class_may_convert(const Class* c, int depth = 0);

// refbind S5 (#2275) — contract in lower_internal.h.
SemanticBindingVeto Lowerer::binding_veto(
        const std::vector<const Node*>& args,
        const std::vector<const IrNode*>& irs, InitCategory cat0,
        const std::vector<TypePtr>* types) const {
    SemanticBindingVeto v;
    v.st = &st_;
    v.scope = current_scope_;
    v.reg = &reg_;
    v.args = args;
    v.lists.resize(args.size());
    for (std::size_t k = 0; k < args.size(); ++k)
        if (args[k] && args[k]->kind == NodeKind::InitList) std::swap(v.args[k], v.lists[k]);
    v.shapes.reserve(args.size());
    v.proven_xvalue.reserve(args.size());
    for (std::size_t k = 0; k < args.size(); ++k) {
        IrOperandShape shape;
        const IrNode* ir = k < irs.size() ? irs[k] : nullptr;
        TypePtr t = ir ? ir->type
            : (types && k < types->size() ? (*types)[k] : TypePtr{});
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (t && t->member_of) {
            shape.kind = IrOperandShape::Kind::MemberPointer;
        } else if (t) {
            switch (t->kind) {
            case TypeKind::Struct:
                if (t->class_def && t->class_def->ast_back) {
                    shape.kind = IrOperandShape::Kind::Class;
                    shape.class_ast = t->class_def->ast_back;
                }
                break;
            case TypeKind::Int: shape.kind = IrOperandShape::Kind::Integer; break;
            case TypeKind::Bool: shape.kind = IrOperandShape::Kind::Bool; break;
            case TypeKind::Float: shape.kind = IrOperandShape::Kind::Floating; break;
            case TypeKind::Pointer: shape.kind = IrOperandShape::Kind::Pointer; break;
            // A reference binds it; a parameter that is no reference takes the
            // pointer it decays to ([conv.array]).
            case TypeKind::Array: shape.kind = IrOperandShape::Kind::Array; break;
            default: break;
            }
        }
        v.shapes.push_back(shape);
        v.never_converts.push_back(t && t->kind == TypeKind::Struct && t->class_def
                                   && !class_may_convert(t->class_def));
        v.rank_by_inference.push_back(
            t && (t->member_of || t->kind == TypeKind::Function
                  || (t->kind == TypeKind::Pointer && t->pointee
                      && t->pointee->kind == TypeKind::Function)));
        bool xv = false;
        if (args[k] && ir) {
            // #1506 — the IR proved `E.m` a plain data member of an
            // object it walked: an xvalue where the AST shape rule reads
            // an lvalue ([expr.ref]/6.2). The SAME proof
            // `ctor_pick_arg_type` reads, so the score and the veto
            // agree on the category; it overrides the classifier.
            const value_category::MemberProof proof = member_proof_of(ir, *args[k]);
            const Node* e = args[k];
            while (e->kind == NodeKind::ParenExpr && !e->children.empty()
                   && e->children[0]) {
                e = e->children[0].get();
            }
            xv = proof == value_category::MemberProof::ProvenXValue
                || (proof != value_category::MemberProof::Unknown
                    && e->kind == NodeKind::MemberAccess
                    && !value_category::is_lvalue_expr_shape(*args[k], proof));
        }
        // [class.copy.elision]/3 — the caller treats the operand as an
        // rvalue in the first overload resolution.
        if (k == 0 && init_category_is_xvalue(cat0)) xv = true;
        v.proven_xvalue.push_back(xv ? 1 : 0);
    }
    return v;
}

// contract in lower_internal.h.
Function* Lowerer::prefer_ranked_ctor_template(
        Class* cls, Function* crowned, const std::vector<TypePtr>& arg_types,
        const Node& args_holder, const Node& loc_src, bool allow_explicit) {
    if (!crowned || crowned->is_template_instance || !cls || !cls->ast_back
        || !class_has_ctor_template_candidates(cls)
        || (callable_select::class_declares_ctor_template(cls)
            && ctor_templates_callable_with(cls, arg_types.size()).empty())) {
        return crowned;
    }
    std::vector<const Node*> args;
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        if (c->kind == NodeKind::PackExpansion) return crowned;
        args.push_back(c.get());
    }
    if (args.size() != arg_types.size()) return crowned;
    const Class* derived = nullptr;
    for (std::size_t i = 0; i < args.size(); ++i) {
        // A braced list has no type; the semantic picker ranks it by the
        // parameter it initializes ([over.ics.list]). Nor has `nullptr` one here.
        if (args[i]->kind == NodeKind::InitList || ast_helpers::peel_parens(args[i])->kind == NodeKind::NullPtrLit)
            continue;
        TypePtr t = arg_types[i];
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || (t->kind == TypeKind::Struct && (!t->class_def || t->class_def == cls))) return crowned;
        if (t->kind == TypeKind::Struct && callable_select::class_is_base_of(cls, t->class_def)) {
            if (args.size() != 1) return crowned;
            derived = t->class_def;
        }
    }
    const Scope* class_scope = st_.scope_for(cls->ast_back);
    const ::Declaration* decl = class_scope ? class_scope->owning_decl : nullptr;
    if (!decl
        || !best_constructor_if_template(*decl, args, st_, current_scope_, &reg_, allow_explicit)) {
        return crowned;
    }
    // The ranking has decided its constraints, a requires-expression included.
    Function* tf = try_ctor_template_for_init(cls, args_holder, loc_src, allow_explicit);
    if (!tf || (!allow_explicit && tf->is_explicit)) return crowned;
    // The semantic picker does not see the implicit copy or move constructor, which takes a base of the object:
    // only what takes the object itself is better ([over.ics.rank]/4.4).
    if (derived) {
        TypePtr t = tf->params.size() > 1 && tf->params[1] ? tf->params[1]->type : TypePtr{};
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || t->kind != TypeKind::Struct || t->class_def != derived) return crowned;
    }
    // `M({})` may also make an `M` for the implicit move constructor, which the
    // semantic picker does not see: a user-defined conversion, as the one to
    // another class is ([over.ics.list]/7), and no template.
    if (args.size() == 1 && args[0]->kind == NodeKind::InitList && tf->params.size() > 1 && tf->params[1]) {
        TypePtr t = tf->params[1]->type;
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (t && t->kind == TypeKind::Struct && !callable_select::is_initializer_list_type(t)) return crowned;
    }
    return tf;
}

// #1944 — contract in lower_internal.h.
Function* Lowerer::prefer_better_ctor_template(
        Class* cls, Function* crowned,
        const std::vector<TypePtr>& arg_types,
        const std::vector<bool>* arg_is_null,
        const Node& args_holder, const Node& loc_src,
        bool allow_explicit,
        const callable_select::BindingVeto* veto) {
    Function* const scored = prefer_better_ctor_template_by_score(
        cls, crowned, arg_types, arg_is_null, args_holder, loc_src, allow_explicit, veto);
    // The score leaves out a template whose clause reaches a requires-expression:
    // a template that beats `crowned` need not be the best of the templates
    // (`template<class T> M(T&&) requires requires(T t) { t + 1; }` beside
    // `template<class T> M(const T&)`). The ranking asks all of them.
    Function* const ranked = prefer_ranked_ctor_template(cls, crowned, arg_types, args_holder, loc_src,
                                                         allow_explicit);
    return ranked != crowned ? ranked : scored;
}

Function* Lowerer::prefer_better_ctor_template_by_score(
        Class* cls, Function* crowned,
        const std::vector<TypePtr>& arg_types,
        const std::vector<bool>* arg_is_null,
        const Node& args_holder, const Node& loc_src,
        bool allow_explicit,
        const callable_select::BindingVeto* veto) {
    // #3124 — an inherited template competes too (`using B::B;` with
    // B's `template<class T> B(const T&)` against an inherited
    // `B(const bool&)` for `D d(5)`); see `prefer_forwarding_ctor_template`.
    if (!crowned || !cls || !cls->ast_back || crowned->is_template_instance
        || !class_has_ctor_template_candidates(cls)) {
        return crowned;
    }
    // Narrow on purpose (the [over.match.best]/2.1-vs-2.4 question for
    // SCALAR arguments, the `V(const bool&)` / `V(5)` shape): a
    // class-typed argument is the forwarding tiebreak's
    // (`prefer_forwarding_ctor_template`) and the copy / move
    // constructor's business, and a constrained template whose
    // constraint the evaluator cannot DECIDE is refused for the reason
    // that tiebreak gives — `evaluate_constraint` is fail-open on the
    // shapes it cannot introspect (`RequireSatisfied`).
    //
    // refbind S5 (#2275) — except a class argument `crowned` binds to a
    // BASE of its class (by reference, or by value: the slice). That is
    // a derived-to-base Conversion ([over.best.ics]/6), which a
    // template deducing the argument's own class beats with an identity
    // binding — `template<class U> T(const U&)` against `T(const B&)`
    // for a `const D` (corpus ctor-00111). Before S5 a NON-viable
    // concrete sibling (`T(P&)`) tied the base one, the tie dropped the
    // concrete pick, and the no-match rescue found the template by
    // accident; the veto removes the sibling, so the comparison has to
    // be made here, on its merits.
    //
    // A class argument `crowned` binds as ITS OWN class at a by-value
    // parameter (`C(int, Z)` / `template<class U> C(U, Z)` for
    // `C(1.5, Z(8))`) is an identity on both sides ([over.best.ics]/6,
    // [over.ics.ref]/1): that position decides nothing, and the scalar
    // positions do ([over.match.best]/2.1) — `same_class_position`
    // below. Before, any such argument kept the concrete pick, so the
    // `int` conversion of `1.5` beat the template's exact `U = double`.
    bool same_class_position = false;
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        TypePtr t = arg_types[i];
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (!t || t->kind == TypeKind::Array) return crowned;
        if (t->kind != TypeKind::Struct) continue;
        TypePtr pt = i + 1 < crowned->params.size() && crowned->params[i + 1]
            ? crowned->params[i + 1]->type : TypePtr{};
        if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
        const bool ellipsis_position = i + 1 >= crowned->params.size()
            && callable_select::ctor_has_c_ellipsis(*crowned);
        if (!ellipsis_position && pt && pt->kind == TypeKind::Struct
            && pt->class_def && t->class_def
            && pt->class_def == t->class_def) {
            same_class_position = true;
        } else if (!ellipsis_position
            && (!pt || pt->kind != TypeKind::Struct || !pt->class_def
                || !t->class_def || pt->class_def == t->class_def
                || !callable_select::class_is_base_of(pt->class_def,
                                                      t->class_def))) {
            return crowned;
        }
        // #3124 — an INHERITED template is not asked: a class position
        // keeps the concrete pick there.
        if (!callable_select::class_declares_ctor_template(cls)) return crowned;
    }
    auto score = [&](const Function& f, std::vector<int>* per) -> int {
        int sum = 0;
        for (std::size_t i = 0; i < arg_types.size(); ++i) {
            const bool null_i = arg_is_null && i < arg_is_null->size()
                && (*arg_is_null)[i];
            const int s = callable_select::ctor_param_score(
                module_->target.info, f, i, arg_types[i], /*allow_udc=*/false, null_i);
            if (s < 0) return -1;
            if (veto && veto->refuses(f, i)) return -1;
            if (per) per->push_back(s);
            sum += s;
        }
        return sum;
    };
    const int crowned_sum = score(*crowned, nullptr);
    if (crowned_sum < 0) return crowned;
    // Only a crowned ctor that CONVERTS some argument can be beaten,
    // and only then is instantiating the template (a side effect: the
    // instance joins `cls->methods`) worth it — `Box(int)` for an `int`
    // is exact and stays alone.
    bool converts = false;
    for (std::size_t i = 0; i < arg_types.size() && !converts; ++i) {
        TypePtr at = arg_types[i];
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        TypePtr pt = i + 1 < crowned->params.size() && crowned->params[i + 1]
            ? crowned->params[i + 1]->type : TypePtr{};
        if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
        converts = !pt || pt != at;
    }
    if (!converts) return crowned;
    // The instantiated candidate below carries its own explicitness,
    // including a dependent explicit(condition) (#2021).
    // #2715 — a constrained template takes part when its
    // associated constraints are PROVABLY satisfied for the deduced
    // arguments ([over.match.viable]/3), exactly as in the forwarding
    // tiebreak above; only an undecided clause is refused (the
    // evaluator's fail-open answer is no evidence). Refusing every
    // constrained template crowned the converting `C(long)` over an
    // exact `template<flt U> C(U)` for `C c(1.0)`. A clause reaching a
    // requires-expression is refused outright (`RequireProven`): the
    // walker's "decided" pass there is no proof (corpus m2: a FUN call
    // with no viable candidate crowned the template over `V(double)`).
    Function* tf = try_ctor_template_for_init(
        cls, args_holder, loc_src, allow_explicit, InitCategory::AsWritten,
        CtorTemplateConstraints::RequireProven);
    if (!tf || tf == crowned || (!allow_explicit && tf->is_explicit)) {
        return crowned;
    }
    const int tf_sum = score(*tf, nullptr);
    // A same-class position (admitted above) is neutral when one of the
    // two parameters there is BY VALUE: by-value and reference-binding
    // identities are indistinguishable ([over.ics.rank]/3.2 compares
    // two reference bindings only). Two reference parameters are left to
    // the concrete pick (their cv / `&&` the IR type cannot tell apart).
    // A derived-to-base position is the template's when it binds the
    // argument's own class, as below; every other position must be
    // arithmetic on all three sides and is ranked as the wave-d10 rule
    // below ranks it. The template wins only when it is better at one
    // position and worse at none ([over.match.best]/2.1; a tie is the
    // non-template's, /2.4).
    if (same_class_position) {
        auto arith = [](const TypePtr& t) {
            return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                         || t->kind == TypeKind::Bool);
        };
        bool better = false, worse = false;
        for (std::size_t i = 0; i < arg_types.size(); ++i) {
            const TypePtr cr = i + 1 < crowned->params.size()
                && crowned->params[i + 1] ? crowned->params[i + 1]->type
                                          : TypePtr{};
            const TypePtr tr = i + 1 < tf->params.size() && tf->params[i + 1]
                ? tf->params[i + 1]->type : TypePtr{};
            if (!cr || !tr) return crowned;
            const TypePtr cp = cr->kind == TypeKind::Reference ? cr->pointee : cr;
            const TypePtr tp = tr->kind == TypeKind::Reference ? tr->pointee : tr;
            TypePtr at = arg_types[i];
            if (at && at->kind == TypeKind::Reference) at = at->pointee;
            if (!at || !cp || !tp) return crowned;
            if (at->kind == TypeKind::Struct) {
                if (tp->kind != TypeKind::Struct || tp->class_def != at->class_def) {
                    return crowned;
                }
                if (cp->kind == TypeKind::Struct && cp->class_def == at->class_def) {
                    if (cr->kind == TypeKind::Reference
                        && tr->kind == TypeKind::Reference) {
                        return crowned;
                    }
                    continue;
                }
                better = true;   // derived-to-base against identity
                continue;
            }
            if (!arith(at) || !arith(cp) || !arith(tp)) return crowned;
            const int rc = callable_select::second_standard_conversion_rank(
                module_->target.info, at, cp);
            const int rt = callable_select::second_standard_conversion_rank(
                module_->target.info, at, tp);
            if (rc <= 0 || rt <= 0) return crowned;
            if (rt > rc) better = true;
            if (rt < rc) worse = true;
        }
        return better && !worse ? tf : crowned;
    }
    // refbind S5 — a CLASS position (admitted above only where `crowned`
    // binds a base of the argument's class) is decided by the RANK, not
    // by the scorer's numbers: the template wins it when it binds the
    // argument's own class (identity, [over.ics.rank]/4.4 against the
    // derived-to-base Conversion), and the scalar positions must be no
    // worse ([over.match.best]/2.1). The by-value slice band (83) and
    // an rvalue's `const T&` / by-value identity score (90) are closer
    // than the scalar margin below, which is about scorer nuances
    // between scalar bands.
    bool any_class_position = false;
    for (TypePtr t : arg_types) {
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        if (t && t->kind == TypeKind::Struct) any_class_position = true;
    }
    if (any_class_position) {
        std::vector<int> cp, tp;
        if (score(*crowned, &cp) < 0 || score(*tf, &tp) < 0) return crowned;
        for (std::size_t i = 0; i < arg_types.size(); ++i) {
            TypePtr t = arg_types[i];
            if (t && t->kind == TypeKind::Reference) t = t->pointee;
            if (t && t->kind == TypeKind::Struct) {
                TypePtr pt = i + 1 < tf->params.size() && tf->params[i + 1]
                    ? tf->params[i + 1]->type : TypePtr{};
                if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
                if (!pt || pt->kind != TypeKind::Struct
                    || pt->class_def != t->class_def) {
                    return crowned;
                }
            } else if (i >= tp.size() || i >= cp.size() || tp[i] < cp[i]) {
                return crowned;
            }
        }
        return tf;
    }
    // wave-d10 — every position ARITHMETIC on both sides (the argument
    // and each constructor's parameter, through one reference): the
    // [over.ics.rank]/4 rank decides ([over.match.best]/2.1), exact >
    // promotion > conversion, asked of the ONE rule the scorer's
    // arithmetic tiers read (`second_standard_conversion_rank`). The
    // band margin below reads exact (65) against a promotion (63) as a
    // scorer nuance, so `template<class T> C(T)` (T = `char`, exact)
    // lost to `C(int)` (a promotion) for a `char` argument and the
    // non-template ran. The template wins when it is no worse at every
    // position and better at one; equal ranks are the non-template's
    // ([over.match.best]/2.4).
    if (tf_sum >= 0) {
        bool all_arith = !arg_types.empty();
        bool better = false, worse = false;
        auto arith = [](const TypePtr& t) {
            return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                         || t->kind == TypeKind::Bool);
        };
        auto param_at = [](const Function& f, std::size_t i) {
            TypePtr pt = i + 1 < f.params.size() && f.params[i + 1]
                ? f.params[i + 1]->type : TypePtr{};
            if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
            return pt;
        };
        for (std::size_t i = 0; i < arg_types.size() && all_arith; ++i) {
            TypePtr at = arg_types[i];
            if (at && at->kind == TypeKind::Reference) at = at->pointee;
            const TypePtr cp = param_at(*crowned, i);
            const TypePtr tp = param_at(*tf, i);
            if (!arith(at) || !arith(cp) || !arith(tp)) {
                all_arith = false;
                break;
            }
            const int rc = callable_select::second_standard_conversion_rank(
                module_->target.info, at, cp);
            const int rt = callable_select::second_standard_conversion_rank(
                module_->target.info, at, tp);
            if (rc <= 0 || rt <= 0) {
                all_arith = false;
                break;
            }
            if (rt > rc) better = true;
            if (rt < rc) worse = true;
        }
        if (all_arith) return better && !worse ? tf : crowned;
    }
    // A BETTER conversion sequence, not a scorer nuance: the template
    // must win by a whole rank band (an exact / promotion binding
    // against a conversion — `int` → `const int&` 65 vs `int` → `bool`
    // 30); one point (a reference-binding bonus, 60 vs 61 for
    // `string_view(const char*)` against an SFINAE-excluded range
    // template this check cannot see) is no evidence.
    constexpr int kBetterSequenceMargin = 10;
    return tf_sum >= crowned_sum + kBetterSequenceMargin ? tf : crowned;
}

// #2179 — contract in lower_internal.h.
bool Lowerer::argument_is_const(const Node& e,
                                value_category::MemberProof proof) {
    if (ast_receiver_is_const(e)) return true;
    return value_category::is_const_qualified_expr_shape(
        e,
        [this](const Node& tid) -> NodePtr {
            return try_reduce_alias_template_id(tid, st_);
        },
        proof);
}

namespace {

// #2179 — the reference binding a constructor's ONE parameter makes of an
// argument of class `cls` itself, as far as [over.ics.rank]/3.2.3 and
// /3.2.6 read it: the reference's kind and whether its referent is
// `const`. False when `f` cannot take one argument, its parameter is no
// reference to `cls`, or the referent's cv is unreadable or `volatile`.
// The implicitly declared copy / move constructor binds `const C&` /
// `C&&` ([class.copy.ctor]/7-8); every other one is read off its
// declaration (a template instance's is the substituted one).
struct SameClassRefParam {
    bool rvalue_ref = false;
    bool const_referent = false;
};

bool same_class_ref_param(const Function& f, const Class* cls,
                          SameClassRefParam& out) {
    if (!f.is_constructor || f.params.size() < 2 || !f.params[1]
        || !f.params[1]->type || !callable_select::ctor_accepts_arity(f, 1)) {
        return false;
    }
    const TypePtr t = f.params[1]->type;
    if (t->kind != TypeKind::Reference || !t->pointee
        || t->pointee->kind != TypeKind::Struct || t->pointee->class_def != cls) {
        return false;
    }
    out.rvalue_ref = t->ref_is_rvalue;
    if (f.implicitly_declared) {
        out.const_referent = !t->ref_is_rvalue;
        return true;
    }
    const Variable& pv = *f.params[1];
    const Node* pt = pv.ast_back && !pv.ast_back->children.empty()
        ? pv.ast_back->children[0].get() : nullptr;
    if (!pt || value_category::is_cv_qualified_type(pt, KeywordId::Volatile, {})) {
        return false;
    }
    out.const_referent =
        value_category::is_cv_qualified_type(pt, KeywordId::Const, {});
    return true;
}

// [dcl.init.ref]/5: `C&` binds only a non-const lvalue, `C&&` only a
// non-const rvalue, `const C&&` any rvalue, `const C&` anything.
bool same_class_ref_binds(SameClassRefParam p, bool arg_rvalue,
                          bool arg_const) {
    if (p.rvalue_ref) return arg_rvalue && (p.const_referent || !arg_const);
    return p.const_referent || (!arg_rvalue && !arg_const);
}

}  // namespace

// Contract in lower_internal.h.
Function* Lowerer::ctor_of_exact_object(const Class& cls, bool rvalue, bool is_const, bool copy_init) {
    Function* found = nullptr;
    for (Function* m : cls.methods) {
        SameClassRefParam p;
        if (!m || m->owning_class != &cls || m->is_template_instance || !same_class_ref_param(*m, &cls, p)
            || p.rvalue_ref != rvalue || p.const_referent != is_const)
            continue;
        // An implicit `C(C&)` is written down as `C(const C&)`.
        if (found || m->implicitly_declared || m->constraint_satisfied || m->constraint_dependent || (copy_init && m->is_explicit)
            || callable_select::is_deleted_function(m))
            return nullptr;
        found = m;
    }
    return found;
}

// #2938 — contract in lower_internal.h.
Function* Lowerer::prefer_const_rvalue_ctor(Class* cls, Function* crowned,
                                            bool allow_explicit) {
    if (!cls) return crowned;
    if (crowned) {
        SameClassRefParam c;
        if (!same_class_ref_param(*crowned, cls, c) || c.rvalue_ref
            || !c.const_referent) {
            return crowned;
        }
    }
    for (Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls
            || m->is_template_instance || m->implicitly_declared
            || (!allow_explicit && m->is_explicit)) {
            continue;
        }
        SameClassRefParam p;
        if (same_class_ref_param(*m, cls, p) && p.rvalue_ref
            && p.const_referent) {
            return m;
        }
    }
    return crowned;
}

// #2962 — contract in lower_internal.h.
Function* Lowerer::copy_init_ctor_template_only(
        Class* cls, const Node& args_holder, const IrNode* arg_ir,
        const Node& loc_src, InitCategory first_arg_cat) {
    if (!cls || !cls->ast_back || !arg_ir
        || !callable_select::class_declares_ctor_template(cls)) {
        return nullptr;
    }
    const Node* arg = nullptr;
    std::size_t argc = 0;
    for (const auto& c : args_holder.children) {
        if (c) { ++argc; arg = c.get(); }
    }
    if (argc != 1 || arg->kind == NodeKind::InitList) return nullptr;
    const value_category::MemberProof proof = member_proof_of(arg_ir, *arg);
    const bool arg_rvalue = init_category_is_xvalue(first_arg_cat)
        || (first_arg_cat != InitCategory::Lvalue
            && !value_category::is_lvalue_expr_shape(*arg, proof));
    const bool arg_const = first_arg_cat == InitCategory::ConstRvalue
        || argument_is_const(*arg, proof);
    // The class's OWN templates: its copy constructor is a declaration
    // of its own, so an inherited one is never the only candidate left
    // ([over.match.funcs]/9 excludes one binding a `cls` argument).
    Function* tf = try_instantiate_own_ctor_template(
        cls, args_holder, loc_src, CtorTemplateConstraints::RequireGuards,
        first_arg_cat, /*copy_candidate=*/false);
    if (!tf || tf->is_explicit || !callable_select::ctor_accepts_arity(*tf, 1)
        || tf->params.size() < 2 || !tf->params[1] || !tf->params[1]->type) {
        return nullptr;
    }
    // The deduced first parameter must be a reference binding the source
    // directly — to `cls` itself or to one of its bases (`template<class
    // T> X(const Base<T>&)`) — and [dcl.init.ref]/5 must allow it.
    const TypePtr pt = tf->params[1]->type;
    if (pt->kind != TypeKind::Reference || !pt->pointee
        || pt->pointee->kind != TypeKind::Struct || !pt->pointee->class_def
        || (pt->pointee->class_def != cls
            && !callable_select::class_is_base_of(pt->pointee->class_def,
                                                  cls))) {
        return nullptr;
    }
    const Variable& pv = *tf->params[1];
    const Node* pta = pv.ast_back && !pv.ast_back->children.empty()
        ? pv.ast_back->children[0].get() : nullptr;
    if (!pta || value_category::is_cv_qualified_type(pta, KeywordId::Volatile, {}))
        return nullptr;
    SameClassRefParam t;
    t.rvalue_ref = pt->ref_is_rvalue;
    t.const_referent =
        value_category::is_cv_qualified_type(pta, KeywordId::Const, {});
    return same_class_ref_binds(t, arg_rvalue, arg_const) ? tf : nullptr;
}

// #2179 — IR-aware entry point for the shared same-class ranking.
// Keep the incoming call sites, but use the same semantic category/cv
// proof as the copy funnel and inherited-constructor selection.
Function* Lowerer::prefer_same_class_ctor_template(
        Class* cls, Function* crowned, const Node& args_holder,
        const IrNode* arg_ir, const Node& loc_src, bool allow_explicit,
        InitCategory first_arg_cat) {
    if (!arg_ir) return crowned;
    TypePtr at = arg_ir->type;
    while (at && at->kind == TypeKind::Reference) at = at->pointee;
    if (!at || at->kind != TypeKind::Struct) return crowned;
    if (at->class_def != cls) {
        // The same #2938 choice for an xvalue of a const class DERIVED
        // from `cls` (`S e(std::move(d))` with `const D d`): both
        // `const S&` and `const S&&` bind its `S` subobject, and
        // [over.ics.rank]/3.2.3 prefers the rvalue reference. Only the
        // copy constructor already picked gives way, to the class's own
        // `S(const S&&)`.
        if (!crowned || !cls || !at->class_def
            || !callable_select::class_is_base_of(cls, at->class_def)) {
            return crowned;
        }
        const Node* only = nullptr;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (only) return crowned;
            only = c.get();
        }
        if (!only || only->kind == NodeKind::InitList) return crowned;
        const value_category::MemberProof proof = member_proof_of(arg_ir, *only);
        if (arg_ir->type->kind == TypeKind::Reference
            && arg_ir->type->ref_is_rvalue
            && (first_arg_cat == InitCategory::ConstRvalue
                || (first_arg_cat == InitCategory::AsWritten
                    && !value_category::is_lvalue_expr_shape(*only, proof)
                    && argument_is_const(*only, proof)))) {
            return prefer_const_rvalue_ctor(cls, crowned, allow_explicit);
        }
        return crowned;
    }
    const Node* arg = single_self_class_arg(cls, args_holder);
    if (!arg) return crowned;
    // #2938 — an XVALUE of `const C` (`static_cast<const C&&>(a)`,
    // `std::move(ca)`, or a caller's `ConstRvalue`): every caller's
    // cv-less probe spells it as an lvalue (#648), which crowns the
    // copy constructor over a declared `C(const C&&)`.
    const value_category::MemberProof proof = member_proof_of(arg_ir, *arg);
    if (first_arg_cat == InitCategory::ConstRvalue
        || (first_arg_cat == InitCategory::AsWritten && arg_ir->type
            && arg_ir->type->kind == TypeKind::Reference
            && arg_ir->type->ref_is_rvalue
            && !value_category::is_lvalue_expr_shape(*arg, proof)
            && argument_is_const(*arg, proof))) {
        crowned = prefer_const_rvalue_ctor(cls, crowned, allow_explicit);
    }
    return prefer_self_ctor_template(cls, crowned, *arg, first_arg_cat,
                                     args_holder, loc_src, allow_explicit);
}

// Contract in lower_internal.h.
Lowerer::InitCtorPick Lowerer::constructor_of_new(Class* cls, const std::vector<TypePtr>& types,
                                                  const std::vector<IrNodePtr>& operands, const Node& initializer,
                                                  const Node& loc_src) {
    // The elements of a `std::initializer_list` are for no constructor ([dcl.init.list]/3.7).
    if (callable_select::is_initializer_list_type(module_->types.struct_of(cls))) return {};
    // The object of `new C{C(1)}` is the one that the argument makes: it needs no constructor ([dcl.init.general]/16.6.1).
    const bool made = same_class_prvalue(operands, cls);
    const auto select = [&](const Node& arguments) {
        return select_init_ctor(cls, types, operands_of(operands), arguments, loc_src, ConvInit::Direct,
                                /*forwarding_tiebreak=*/true, /*check_access=*/!made, /*quiet=*/made);
    };
    if (initializer.kind == NodeKind::ArgList || initializer.kind == NodeKind::ParenExpr
        || initializer.kind == NodeKind::InitList)
        return select(initializer);
    Node one;
    one.kind = NodeKind::ArgList;
    one.start_loc = initializer.start_loc;
    one.end_loc = initializer.end_loc;
    one.children.push_back(deep_copy(initializer));
    return select(one);
}

// Contract in lower_internal.h.
Function* Lowerer::list_ctor_of_the_argument(Class* cls, Function* picked, const std::vector<const Node*>& args,
                                             bool nested) {
    if (args.size() != 1 || !args[0] || args[0]->kind != NodeKind::InitList) return picked;
    const Scope* const body = cls->ast_back ? st_.scope_for(cls->ast_back) : nullptr;
    if (const ::Declaration* const taker = body && body->owning_decl
            ? constructor_taking_list(*args[0], *body->owning_decl, st_, current_scope_, nested).ctor : nullptr)
        for (Function* m : cls->methods)
            if (m && m->is_constructor && taker->ast_node && m->ast_back == taker->ast_node) return m;
    if (nested || (picked && !is_list_constructor(picked))) return picked;
    Class* list_cls = nullptr;
    Function* const best = select_il_ctor(cls, *args[0], /*arg_types=*/nullptr, list_cls);
    return best ? best : picked;
}

// #1092 — the one constructor selector for initialising a class object
// from a positional argument list (contract in lower_internal.h).
// Everything here was `build_class_ctor_call_block`'s inline body until
// the namespace-scope / NSDMI route needed the same four steps.
Lowerer::InitCtorPick Lowerer::select_init_ctor(
        Class* cls, const std::vector<TypePtr>& arg_types,
        const std::vector<IrNodePtr>& arg_irs, const Node& args_holder,
        const Node& loc_src, ConvInit init_ctx, bool forwarding_tiebreak,
        bool check_access) {
    return select_init_ctor(cls, arg_types, operands_of(arg_irs), args_holder, loc_src, init_ctx,
                            forwarding_tiebreak, check_access, /*quiet=*/false);
}

Lowerer::InitCtorPick Lowerer::select_init_ctor(
        Class* cls, const std::vector<TypePtr>& arg_types,
        const std::vector<const IrNode*>& arg_irs, const Node& args_holder,
        const Node& loc_src, ConvInit init_ctx, bool forwarding_tiebreak,
        bool check_access, bool quiet) {
    InitCtorPick out;
    // `{{…}}` of an aggregate is a clause for its first element ([dcl.init.list]/3.3), never
    // an object of the class for its copy constructor.
    if (!cls || list_is_aggregate_elements(cls, args_holder)) return out;
    // Type-aware picker: filters by arity AND scores each
    // candidate's param types against the lowered arg types,
    // so `H b(a)` with `H(int)` + `H(const H&)` ctors picks the
    // copy ctor (the only one whose first param matches `H`)
    // rather than bailing on "two same-arity matches".
    // #1071 — [over.match.copy]/1: in copy-initialisation `T t = e;`
    // the candidate set excludes `explicit` constructors. The var-decl
    // route used to run the UNFILTERED pick, so `V v = 5;` beside
    // `explicit V(int)` + `template<class T> V(const T&)` crowned the
    // explicit one and never reached the ctor-template rescue below —
    // while `take(5)` and `Agg{5}`, which go through
    // `convert_arg_via_ctor` (#1062), correctly picked the template.
    // Same filter, same rescue, same diagnosis here; the whole
    // difference between the two routes is now this one flag.
    //
    // #1157 — #801's standing exception ("the null constant keeps the
    // unfiltered candidate set until `nullptr` carries its own type")
    // is retired here exactly as it is in `convert_arg_via_ctor`: the
    // per-argument null-constant bit now travels INTO the score, so a
    // non-explicit `C(nullptr_t)` is a real candidate and the hatch is
    // no longer accept-only — it would let an `explicit` ctor win a
    // copy-initialisation (`struct X { explicit X(nullptr_t); X(int*);
    // }; X x = nullptr;` must pick `X(int*)`), and silently RUN the
    // explicit one where the program is ill-formed. The diagnosis below
    // is what covers that second case now.
    // #1731 — the element count of each braced-init-list argument, for
    // [over.ics.list]/10 in the picker. Every caller builds `arg_types`
    // from the non-null children of `args_holder` in order; a holder
    // that does not line up that way passes no counts.
    std::vector<std::size_t> arg_brace_elems;
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        arg_brace_elems.push_back(c->kind == NodeKind::InitList
                                      ? c->children.size()
                                      : 0);
    }
    const std::vector<std::size_t>* brace_elems =
        arg_brace_elems.size() == arg_types.size() ? &arg_brace_elems
                                                   : nullptr;
    // #2160 r3 — each argument's constness, for the UDC tier below (the
    // emitter's own `ast_receiver_is_const` reading); laid out like the
    // brace counts, so a holder that does not line up passes none.
    std::vector<const Node*> holder_args;
    for (const auto& c : args_holder.children) {
        if (c) holder_args.push_back(c.get());
    }
    std::vector<bool> arg_is_null;
    arg_is_null.reserve(arg_irs.size());
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        const Node* ast = holder_args.size() == arg_irs.size()
            ? holder_args[i] : nullptr;
        arg_is_null.push_back(arg_irs[i] && is_nullptr_argument(*arg_irs[i], ast));
    }
    const std::vector<bool> arg_const_bits = arg_constness(holder_args);
    // #2631 r2 — laid out like the brace counts, too.
    const auto brace1_kind_store = brace1_elem_kinds(holder_args);
    const std::vector<callable_select::Brace1Elem>* brace1_kinds =
        brace1_kind_store.size() == arg_types.size() ? &brace1_kind_store
                                                     : nullptr;
    const std::vector<bool>* arg_is_const =
        arg_const_bits.size() == arg_types.size() ? &arg_const_bits
                                                  : nullptr;
    const bool allow_explicit = init_ctx == ConvInit::Direct;
    // refbind S5 (#2275) — the [dcl.init.ref]/5 veto, laid out like the
    // brace counts: a holder that does not line up with `arg_types`
    // vetoes nothing. A braced argument is never vetoed (null slot).
    SemanticBindingVeto veto_store;
    const SemanticBindingVeto* veto = nullptr;
    if (holder_args.size() == arg_types.size()) {
        std::vector<const Node*> veto_args;
        std::vector<const IrNode*> veto_irs;
        for (std::size_t k = 0; k < holder_args.size(); ++k) {
            veto_args.push_back(holder_args[k]);
            veto_irs.push_back(k < arg_irs.size() ? arg_irs[k]
                                                  : nullptr);
        }
        veto_store = binding_veto(veto_args, veto_irs);
        veto = &veto_store;
    }
    bool tied = false;   // #2593
    const bool list_of_one_list =
        (args_holder.kind == NodeKind::InitList || &args_holder == list_args_holder_)
        && brace_elems && brace_elems->size() == 1
        && ((*brace_elems)[0] > 1
            || (brace1_kinds && (*brace1_kinds)[0] == callable_select::Brace1Elem::BracedList));
    out.ctor = callable_select::pick_constructor_by_types(
        module_->target.info, cls, arg_types, /*allow_udc=*/false, allow_explicit, &arg_is_null,
        brace_elems, /*arg_is_const=*/nullptr, veto, &tied, brace1_kinds,
        list_of_one_list);
    // The ctor the unfiltered pick would have crowned, when the
    // filtered one found nothing because it is `explicit`. Kept so the
    // program is diagnosed rather than silently falling through to the
    // bare-init path (a raw operand in a class slot).
    // One-sided (found by the self-interp sweep after #1071): the report
    // is provable only for NON-class arguments (the `V v = 5;` shapes).
    // A class-typed source can reach here through a DECOY instance —
    // src/compiler.cpp's `const std::vector<PreprocessedToken> tokens =
    // preprocessor.run(…)` was refused naming `vector<std::size_t>`'s
    // explicit ctor (#1095) — so a class/untyped source keeps the
    // accepting pre-#1071 selection. The guard lives HERE, in the one
    // selector, so the global / NSDMI route (#1092) inherits it.
    bool args_all_scalar = !arg_types.empty();
    for (TypePtr t : arg_types) {
        TypePtr u = t;
        if (u && u->kind == TypeKind::Reference) u = u->pointee;
        if (!u || u->kind == TypeKind::Struct) { args_all_scalar = false; break; }
    }
    if (!out.ctor && !allow_explicit && args_all_scalar) {
        // #1157 — with the null-constant bit, or this unfiltered probe
        // scores an `explicit C(nullptr_t)` -1 and finds nothing to
        // report for `C c = nullptr;`.
        out.blocked_explicit = callable_select::pick_constructor_by_types(
        module_->target.info, cls, arg_types, /*allow_udc=*/false, /*allow_explicit=*/true,
            &arg_is_null, brace_elems, /*arg_is_const=*/nullptr, veto,
            /*ambiguous=*/nullptr, brace1_kinds);
        if (out.blocked_explicit && !out.blocked_explicit->is_explicit) {
            out.blocked_explicit = nullptr;
        }
    }
    // #1128 — [over.ics.rank]/3.2.3: binding an rvalue argument to an
    // rvalue reference beats binding it to an lvalue reference, so a
    // forwarding constructor TEMPLATE wins over a concrete
    // `const X&` one. Neither half of that was modelled here: the
    // scorer peels one reference off both sides (a `const T2&` and a
    // `U2&&` parameter are indistinguishable to it), and a ctor
    // template has no `Function` on the class at all until something
    // instantiates it, so it was not even a candidate. The concrete
    // ctor therefore won every time —
    // `std::pair<K, std::unique_ptr<V>> p(k, std::move(u))` ran
    // pair's COPY-init `pair(const T1&, const T2&)` (std/utility:167)
    // instead of the forwarding `pair(U1&&, U2&&)`, and its
    // `: second(y)` over a non-copyable member fell through the
    // mem-init picker to the bitwise field Assign (#1050 B6's kept
    // bypass): the moved-from `unique_ptr` kept its pointer and both
    // objects owned the cell.
    //
    // Deliberately narrow, because `try_instantiate_ctor_template`
    // MATERIALISES an instance: it runs only when the crowned concrete
    // ctor binds a class-typed RVALUE argument to a parameter that is
    // not an rvalue reference, and its result is taken only if the
    // template's parameter at every such position IS one. Anything
    // else — an lvalue argument, a scalar, a ctor that already takes
    // `X&&` there — keeps the concrete pick untouched.
    //
    // #1265 — the leg lives in `prefer_forwarding_ctor_template` below
    // so the placement-new route can ask the SAME question; keeping a
    // second copy of it there is exactly what #1052 forbids.
    if (forwarding_tiebreak) {
        out.ctor = prefer_forwarding_ctor_template(
            cls, out.ctor, arg_types, /*arg_asts=*/nullptr, args_holder,
            loc_src, allow_explicit);
    }
    // #2179 / #1855 H1 — ONE argument of `cls` itself: the copy / move
    // constructor against a template binding it better (`C&` from a
    // non-const lvalue over `const C&`). A null pick is left to the
    // template rescue below, whose #2024 gate asks the same question.
    if (out.ctor && arg_irs.size() == 1) {
        out.ctor = prefer_same_class_ctor_template(
            cls, out.ctor, args_holder, arg_irs[0], loc_src,
            allow_explicit);
    }
    // #1944 — a better-matching constructor TEMPLATE beats the crowned
    // concrete ctor ([over.match.best]/2.1 before /2.4).
    out.ctor = prefer_better_ctor_template(cls, out.ctor, arg_types,
                                           &arg_is_null, args_holder,
                                           loc_src, allow_explicit, veto);
    // Member-template ctor fallback: when no concrete ctor
    // matches, walk the class's AST for `template<…> Cls(…)`
    // ctors, deduce template args from the arg expressions,
    // and instantiate via `instantiate_on_demand`. The
    // resulting concrete ctor lands in `fn_ast_to_ir_` after
    // the IR collection step that runs over the freshly-
    // materialised instance tree. CB-72 — `reference_wrapper`
    // shape `template<class U> refwrap(U&& u)`.
    if (!out.ctor && cls->ast_back) {
        out.ctor = try_ctor_template_for_init(cls, args_holder, loc_src, allow_explicit);
        // [over.match.copy]/1 admits only CONVERTING constructors to a
        // copy-initialisation, and the rescue deduces and instantiates
        // directly, so an `explicit` template is refused here exactly as
        // `convert_arg_via_ctor` refuses it (#1500): `V v = o;` with
        // `template<class R> explicit V(R&&)` and `O::operator V()` must
        // leave the conversion function to the caller instead of
        // running the explicit template (#3069: std::string_view's
        // range constructor stood in for `operator string_view()`).
        // A refused template is not reported as `blocked_explicit`:
        // that report stays scalar-only, as above.
        //
        // One-sided (#3069 round 2): the conversion step the refusal
        // hands over to (`apply_user_conversion`'s class arm) knows only
        // a conversion function yielding `cls` itself or a reference to
        // it. A source whose class (or a base) has a conversion
        // function TEMPLATE, or one yielding a class DERIVED from
        // `cls` (also [over.match.copy]/1.2 candidates), would be
        // refused there and then diagnosed as "only constructor …
        // explicit" — a false rejection of a valid program. Such a
        // source keeps the pre-refusal pick.
        auto source_conversion_unmodelled = [&]() {
            if (arg_types.size() != 1 || !arg_types[0]) return false;
            TypePtr s = arg_types[0];
            if (s->kind == TypeKind::Reference && s->pointee) s = s->pointee;
            if (!s || s->kind != TypeKind::Struct || !s->class_def
                || s->class_def == cls) {
                return false;
            }
            // A template that can only yield a POINTER (`template<class
            // X> operator X*()`) is no [over.match.copy]/1.2 candidate
            // for a class target, so it leaves the source modelled.
            // One that can yield `cls` is modelled once it deduces `cls`
            // (`apply_user_conversion`'s class arm instantiates it the
            // same way).
            if (callable_select::class_declares_conversion_template(
                    s->class_def, 0, /*class_yielding_only=*/true)
                && !instantiate_class_conversion_template(
                       s->class_def, module_->types.struct_of(cls),
                       loc_src)) {
                return true;
            }
            for (Function* m :
                 callable_select::conversion_functions_in_hierarchy(
                     s->class_def)) {
                if (!m) continue;
                TypePtr rt = m->return_type;
                if (!rt) return true;   // unknown: stay one-sided
                if (!is_conversion_op(m)) continue;
                if (rt->kind == TypeKind::Reference && rt->pointee) {
                    rt = rt->pointee;
                }
                // One yielding a class DERIVED from `cls` is modelled
                // inside a function body (`init_class_from_derived_
                // conversion`, which mints a full-expression temporary).
                if (rt->kind == TypeKind::Struct && rt->class_def
                    && rt->class_def != cls
                    && callable_select::class_is_base_of(cls,
                                                         rt->class_def)
                    && !current_fn_) {
                    return true;
                }
            }
            return false;
        };
        if (out.ctor && !allow_explicit && out.ctor->is_explicit
            && !source_conversion_unmodelled()) {
            out.ctor = nullptr;
        }
        // #3124 r3 — a template the rescue crowned through a
        // user-defined conversion meets the non-template the `allow_udc`
        // retry below would crown, ranked ([over.match.best]/2).
        if (out.ctor && ctor_args_need_udc(out.ctor, arg_types, &holder_args)) {
            Function* concrete = callable_select::pick_constructor_by_types(
                module_->target.info, cls, arg_types, /*allow_udc=*/true,
                allow_explicit, &arg_is_null, brace_elems, arg_is_const,
                veto, /*ambiguous=*/nullptr, brace1_kinds);
            if (concrete && concrete != out.ctor
                && !concrete->is_template_instance) {
                out.ctor = rank_udc_template_against_concrete(
                    out.ctor, concrete, arg_types, &arg_is_null);
            }
            out.needs_conversion = true;
        }
    }
    // A conversion function of the source that is better than the constructor is left to
    // the caller ([over.match.copy]/1).
    if (out.ctor && holder_args.size() == 1 && arg_types.size() == 1
        && holder_args[0]->kind != NodeKind::InitList) {
        const auto route = constructor_against_conversion(cls, arg_types[0], *holder_args[0], init_ctx);
        if (route == CopyRoute::Tie && !quiet) report_tied_conversion(cls, arg_types[0], *holder_args[0]);
        if (route == CopyRoute::Function) {
            out.ctor = nullptr;
            out.needs_conversion = false;
            return out;
        }
    }
    // #2962 — a COPY-initialisation from one `cls` source whose copy
    // constructor is `explicit` (filtered out above): the rescue's
    // #2024 gate declines a template that only ties the implicit copy
    // constructor, but there is no copy candidate left to tie with —
    // the template is the only one (`X g = n;` at namespace scope, an
    // NSDMI `X m = n;`, with `template<class U> X(const U&)`).
    // Only when the UNFILTERED pick is that explicit constructor: a class
    // with no copy constructor of its own has the implicit one, which
    // does tie the template and win ([over.match.best]/2.4).
    if (!out.ctor && !allow_explicit && arg_irs.size() == 1 && arg_irs[0]) {
        Function* unfiltered = callable_select::pick_constructor_by_types(
            module_->target.info, cls, arg_types, /*allow_udc=*/false,
            /*allow_explicit=*/true, &arg_is_null, brace_elems,
            /*arg_is_const=*/nullptr, veto, /*ambiguous=*/nullptr,
            brace1_kinds);
        if (unfiltered && unfiltered->is_explicit) {
            out.ctor = copy_init_ctor_template_only(cls, args_holder,
                                                    arg_irs[0], loc_src,
                                                    InitCategory::AsWritten);
        }
    }
    const bool nested = args_holder.kind == NodeKind::InitList;
    if (Function* const taker = list_ctor_of_the_argument(cls, out.ctor, holder_args, nested);
        taker != out.ctor && (!nested || allow_explicit || !taker->is_explicit)) {
        out.ctor = taker;
        out.needs_conversion = ctor_args_need_udc(taker, arg_types, &holder_args);
    }
    // #544 — last resort: a ctor whose class-typed parameter the
    // argument only reaches through that class's own converting ctor
    // (`istringstream is("ab")` — `const string&` param, `const
    // char*` argument). Ranked below every direct or deduced match by
    // running only after both picks above failed. The caller's
    // argument loop runs the conversion for real; without the pair, the
    // var-decl fell through to the bare-init path and the local held
    // the raw pointer where a struct belongs ("FieldAccess parent is
    // not a struct value" at the first member access).
    //
    // #2160 r2 — [over.best.ics]/4: NOT in COPY-initialisation `X x =
    // e;` from an expression of a class that is neither X nor derived
    // from it. There the converting constructors are candidates by
    // [over.match.copy] ("in all cases"), and the conversion at their
    // parameter may not itself be user-defined: `S` → `long` → `X(long)`
    // or `S` → `Y(const S&)` → `X(Y)` is TWO user-defined conversions,
    // ill-formed (clang: "no viable conversion"). `init_ctx == Copy`
    // reaches this selector only for `T t = e;` (the var-decl, the
    // namespace-scope and the NSDMI copy-init routes — one argument, no
    // braces; copy-LIST-init `X x = {s}` is [over.match.list], where
    // the exclusion covers only a nested braced list, and keeps the
    // leg). Direct-init `X x(s)`, `X(s)`, `new X(s)` and a
    // mem-initializer keep it too. A source of no known type keeps the
    // leg (one-sided).
    bool copy_init_from_unrelated_class = false;
    if (init_ctx == ConvInit::Copy && arg_types.size() == 1) {
        TypePtr u = arg_types[0];
        if (u && u->kind == TypeKind::Reference) u = u->pointee;
        if (u && u->kind == TypeKind::Struct && u->class_def
            && u->class_def != cls
            && !callable_select::class_is_base_of(cls, u->class_def)) {
            copy_init_from_unrelated_class = true;
        }
    }
    // An ellipsis conversion ranks below user-defined conversions too.
    // Finding it in the standard-conversion pass must not stop this retry.
    const bool uses_ellipsis = callable_select::ctor_ellipsis_takes_one_of(out.ctor, arg_types.size());
    if ((!out.ctor || uses_ellipsis) && !copy_init_from_unrelated_class) {
        // #1071 — the explicit filter follows the candidate here too;
        // a user-defined conversion feeding an `explicit` ctor is no
        // more reachable from copy-initialisation than a direct match.
        bool udc_tied = false;
        out.ctor = callable_select::pick_constructor_by_types(
        module_->target.info, cls, arg_types, /*allow_udc=*/true, allow_explicit,
            &arg_is_null, brace_elems, arg_is_const, veto, &udc_tied,
            brace1_kinds, list_of_one_list);
        out.needs_conversion = out.ctor != nullptr;
        tied = tied || udc_tied;
        // `T x(e)`: a function that converts `e` to `T` is better than each of these constructors, which
        // convert `e` first or take it by an ellipsis (CWG2327).
        if (init_ctx == ConvInit::Direct && holder_args.size() == 1 && arg_types.size() == 1
            && holder_args[0]->kind != NodeKind::InitList
            && conversion_function_yielding(cls, arg_types[0], *holder_args[0], init_ctx)) return InitCtorPick{};
    } else if (!out.ctor) {
        // What the leg WOULD have crowned: the program's only route
        // was the two-conversion one, so it is ill-formed — say so
        // instead of letting the caller store the raw source object
        // into an `X` (the prefix's run-time "FieldAccess index out of
        // range" trap, or a silent value). A source whose class has a
        // conversion function to a CLASS stays silent here: the
        // [over.match.copy]/1.2 conversion-function route
        // (`apply_user_conversion`'s class arm) is the caller's, and
        // this selector cannot tell whether it yields X.
        Function* two_udc = callable_select::pick_constructor_by_types(
        module_->target.info, cls, arg_types, /*allow_udc=*/true, allow_explicit,
            &arg_is_null, brace_elems, arg_is_const, veto,
            /*ambiguous=*/nullptr, brace1_kinds);
        TypePtr u = arg_types[0];
        if (u->kind == TypeKind::Reference) u = u->pointee;
        bool has_class_conversion = false;
        for (const Function* m : u->class_def->methods) {
            if (!m || !is_conversion_op(m) || !m->return_type) continue;
            TypePtr rt = m->return_type;
            if (rt->kind == TypeKind::Reference && rt->pointee) {
                rt = rt->pointee;
            }
            if (rt->kind == TypeKind::Struct) has_class_conversion = true;
        }
        if (!quiet && two_udc && !has_class_conversion
            && !callable_select::class_declares_conversion_template(
                   u->class_def)
            && !deleted_call_reported_.count(NodeKey{&loc_src})) {
            deleted_call_reported_.insert(NodeKey{&loc_src});
            std::string msg = "no viable conversion from '";
            msg.append(u->class_def->name.data(), u->class_def->name.size());
            msg += "' to '";
            msg.append(cls->name.data(), cls->name.size());
            msg += "' in copy-initialisation: constructor '";
            msg.append(two_udc->name.data(), two_udc->name.size());
            msg += "' is reachable only through a second user-defined "
                   "conversion ([over.best.ics]/4)";
            report_lowering_error(diag_loc(loc_src), std::move(msg));
        }
    }
    // #3124 r2 — a constructor-template instance crowned by a template
    // leg with a NON-DEDUCED class parameter the argument reaches only
    // through a user-defined conversion (`template<class U> B(U, Z)`
    // from `(2.5, 8)`): the caller's arg loop must run it, as it does
    // for the `allow_udc` retry's pick.
    if (!out.needs_conversion
        && template_ctor_needs_arg_conversion(out.ctor, arg_types)) {
        out.needs_conversion = true;
    }
    // An object of the class itself is copied or moved by the implicit constructor, which no requirement
    // refuses: `iterator(iterator<!Const>) requires Const` declares neither. The caller makes the copy.
    const auto copied_implicitly = [&] {
        if (arg_types.size() != 1 || !cls->ast_back) return false;
        const TypePtr from = arg_types[0]->kind == TypeKind::Reference ? arg_types[0]->pointee : arg_types[0];
        if (!from || from->kind != TypeKind::Struct || !from->class_def
            || (from->class_def != cls && !callable_select::class_is_base_of(cls, from->class_def))) return false;
        const Scope* const scope = st_.scope_for(cls->ast_back);
        const semantics::ConstructorFacts facts =
            semantics::constructor_facts(scope ? scope->owning_decl : nullptr, st_);
        return facts.known && ((facts.implicit_copy_declared && !facts.implicit_copy_deleted) || facts.implicit_move_usable);
    };
    // Nor is a requirement in the way of a conversion function, which the caller asks: `std::optional<int> o = s;` with
    // `operator std::optional<int>()`.
    const auto converts_itself = [&] {
        if (arg_types.size() != 1 || holder_args.size() != 1) return false;
        bool one = false;
        (void)conversion_function_yielding(cls, arg_types[0], *holder_args[0], init_ctx, &one);
        // `X x(s)` takes a reference by the copy constructor.
        if (!one && init_ctx == ConvInit::Direct)
            (void)conversion_function_yielding(cls, arg_types[0], *holder_args[0], ConvInit::Copy, &one);
        return one;
    };
    // Not for an argument without a type, `X(new M(t))` where the constructor of `M` is defined elsewhere.
    if (!quiet && !out.ctor && cls->has_unsatisfied_constructor
        && std::find(arg_types.begin(), arg_types.end(), nullptr) == arg_types.end() && !copied_implicitly()
        && !converts_itself()) {
        report_lowering_error(diag_loc(loc_src),
            "no viable constructor: associated constraints are not satisfied");
    }
    // #2283 / #2081 — the PARENTHESISED direct-initialisation of a
    // non-aggregate (`X x(y)`, `X(y)`, a mem-initializer `m(y)`, a
    // namespace-scope `X g(y)`) found no constructor: when no candidate
    // can be viable, say so instead of letting the caller fall into the
    // P0960 member-wise reading or a forced wrong call. Of braces, where an
    // initializer_list constructor sees the ELEMENTS ([over.match.list]), the
    // semantic side says it; copy-initialisation has its own diagnoses above.
    if (!quiet && !out.ctor && !out.blocked_explicit && init_ctx == ConvInit::Direct
        && args_holder.kind != NodeKind::InitList
        && holder_args.size() == arg_irs.size()) {
        report_no_viable_ctor(cls, arg_irs, holder_args, loc_src);
    }
    if (!quiet && !out.ctor && !out.blocked_explicit && args_holder.kind == NodeKind::InitList && !holder_args.empty())
        report_list_initialization_error(cls, args_holder);
    // #2940 — access is checked on the constructor overload resolution
    // selected ([over.match]/3), here for every route that shares this
    // selector: a declared object, `T(args)`, a namespace-scope object or
    // NSDMI, and a member's mem-initializer.
    if (check_access && out.ctor) {
        report_inaccessible_ctor_pick(loc_src, *out.ctor, cls);
        report_ambiguous_inherited_ctor_pick(loc_src, *out.ctor, arg_types.size());
    }
    out.ambiguous = !out.ctor && tied;
    return out;
}

// #2283 / #2081 — the PROOF that no constructor of `cls` can be viable
// for these arguments, one-sided like every cpplet diagnostic: it
// answers true only where each candidate fails on a fact the IR
// certainly knows, so a pick the scorer merely could not make (a gap,
// not an ill-formed program) never reaches it. The candidate set is
// [over.match.ctor]'s: every constructor of `cls`, the implicitly
// declared copy / move ones included (they are `Function`s on the
// class). It declines — "not provable" — when:
//   * `cls` is an aggregate or unstamped (P0960 paren-aggregate init
//     is then the meaning, not an error), declares a constructor
//     TEMPLATE, inherits constructors, or its declared constructors are
//     not all lowered yet (#2580: a late class's user ctor);
//   * an argument is a deferred brace list, or its type is not certain
//     (`ir_value_type_is_certain`: a call result's declared type is
//     never trusted, #2462).
// A candidate is unviable when its arity window excludes the count, or
// one argument provably cannot initialise its parameter: the refbind S5
// veto refuses the reference binding ([dcl.init.ref]/5); a class
// argument without any conversion function meets a non-class parameter,
// or a parameter of an unrelated class that has no converting
// constructor (one accepting a single argument) and no constructor
// template; a pointer argument meets an arithmetic parameter (no
// standard conversion, [conv]).
// #2283 — may an object of class `c` convert to ANYTHING? The shared
// `class_converts_somehow` reads the lowered conversion functions, whose
// return type may not be set yet where a namespace-scope initializer is
// lowered; the proofs below must not read that as "none". So also any
// member named `operator <type>` (own or inherited) whatever its return
// type, and a closure (its conversion to a function pointer is not a
// member).
static bool class_may_convert(const Class* c, int depth) {
    if (!c || depth > 16) return true;
    if (class_converts_somehow(c) || class_is_lambda_closure(c)) return true;
    for (const Function* m : c->methods) {
        if (!m) continue;
        const std::string_view n = m->name;
        if (n.size() > 9 && n.substr(0, 9) == "operator "
            && n.rfind("operator new", 0) != 0
            && n.rfind("operator delete", 0) != 0) {
            return true;
        }
    }
    for (const Class* b : c->bases) {
        if (class_may_convert(b, depth + 1)) return true;
    }
    return false;
}

// Contract in lower_internal.h.
bool Lowerer::no_conversion_to_class(Class* to, Class* from, const IrNode& object, const Node& e,
                                     InitCategory cat, bool allow_explicit) {
    if (!allow_explicit && !class_may_convert(from)) return true;
    if (class_is_lambda_closure(from) || class_is_lambda_closure(to)) return false;
    const bool is_const = cat == InitCategory::ConstRvalue || ast_receiver_is_const(e);
    const bool is_volatile = source_is_volatile(e);
    int category = conversion_source_category(&object, e);
    if (init_category_is_xvalue(cat) && category == 1) category = 0;   // `return x;`
    const auto takes_the_object = [&](const Function* m) {
        using Ref = Function::RefQualifier;
        return (allow_explicit || !m->is_explicit) && viable_on_object(m, is_const)
            && (!is_volatile || (m->ast_back && m->ast_back->is_volatile_method))
            && !(m->ref_qualifier == Ref::Lvalue && !m->is_const_method && category == 2)
            && !(m->ref_qualifier == Ref::Rvalue && category == 1);
    };
    std::vector<const Class*> classes{from};
    for (std::size_t i = 0; i < classes.size(); ++i) {
        for (const Function* m : classes[i]->methods)   // Not lowered yet: any type.
            if (m && !m->return_type && m->name.rfind("operator ", 0) == 0) return false;
        for (const Class* b : classes[i]->bases)
            if (b && std::find(classes.begin(), classes.end(), b) == classes.end()) classes.push_back(b);
    }
    for (const Function* m : callable_select::conversion_functions_in_hierarchy(from)) {
        const TypePtr t = m->return_type->kind == TypeKind::Reference ? m->return_type->pointee : m->return_type;
        if (!t) return false;
        if (t->kind != TypeKind::Struct) continue;
        if (!t->class_def) return false;
        if ((t->class_def == to || t->class_def->name == to->name
             || callable_select::class_is_base_of(to, t->class_def)) && takes_the_object(m)) return false;
    }
    if (!callable_select::class_declares_conversion_template(from, 0, /*class_yielding_only=*/true, allow_explicit))
        return true;
    const TypePtr target = module_->types.struct_of(to);
    const Function* made = instantiate_class_conversion_template(
        from, target, e, /*dst_bt=*/nullptr, /*dst_decl=*/nullptr, /*bound_to=*/{},
        [&](const Function& f) { return takes_the_object(&f); });
    if (!made) made = instantiate_class_conversion_template(from, target, e);   // one that does not take it, or none
    return made ? !takes_the_object(made)
                : !callable_select::class_declares_conversion_template(from, 0, /*class_yielding_only=*/true);
}

// Contract in lower_internal.h.
Lowerer::ElemConv Lowerer::element_conversion(TypePtr to, const Node& elem,
                                              int depth) {
    if (to && to->kind == TypeKind::Reference) to = to->pointee;
    if (!to || depth > 8) return ElemConv::Unknown;
    // An arithmetic type that is no enumeration and no pointer to data
    // member, whose IR kind is an integer's too.
    auto arith = [](const TypePtr& t) {
        return !t->enum_of && !t->member_of
            && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                || t->kind == TypeKind::Bool);
    };
    Class* const e = to->kind == TypeKind::Struct ? to->class_def : nullptr;
    if (elem.kind == NodeKind::DesignatedInit) return ElemConv::Unknown;
    if (elem.kind == NodeKind::InitList) {
        std::vector<const Node*> items;
        for (const auto& c : elem.children) if (c) items.push_back(c.get());
        auto all = [&](auto type_of) {
            for (std::size_t i = 0; i < items.size(); ++i) {
                const TypePtr t = type_of(i);
                if (!t || element_conversion(t, *items[i], depth + 1) != ElemConv::Yes)
                    return false;
            }
            return true;
        };
        if (!e) {
            return arith(to) && items.size() == 1
                    && all([&](std::size_t) { return to; })
                ? ElemConv::Yes : ElemConv::Unknown;
        }
        if (items.empty() || !e->ast_back) return ElemConv::Unknown;
        if (!class_has_declared_ctor(e)) {
            return e->bases.empty() && items.size() <= e->fields.size()
                    && all([&](std::size_t i) { return e->fields[i].type; })
                ? ElemConv::Yes : ElemConv::Unknown;
        }
        // `{1, 2}` to a class with a constructor of `initializer_list<int>`.
        for (const ListCtor& l : list_constructors(e)) {
            IlFields f;
            if (!l.fn->is_explicit && resolve_il_fields(l.list, f)
                && all([&](std::size_t) { return f.elem_type; }))
                return ElemConv::Yes;
        }
        for (const Function* m : e->methods) {
            if (!m || !m->is_constructor || m->owning_class != e || m->is_explicit
                || !callable_select::ctor_accepts_arity(*m, items.size())
                || m->params.size() < items.size() + 1) {
                continue;
            }
            if (all([&](std::size_t i) {
                    return m->params[i + 1] ? m->params[i + 1]->type : nullptr;
                })) {
                return ElemConv::Yes;
            }
        }
        return ElemConv::Unknown;
    }
    TypePtr a = nullptr;
    {
        FullExprFrame probe(*this, FrameKind::Speculative);   // dropped
        const IrNodePtr ir = lower_expr(elem);
        if (ir && ir->kind != IrKind::Placeholder) a = ir->type;
    }
    while (a && a->kind == TypeKind::Reference) a = a->pointee;
    if (!a) return ElemConv::Unknown;
    if (a == to) return ElemConv::Yes;
    const bool ptr = (a->kind == TypeKind::Pointer && !a->member_of)
                  || a->kind == TypeKind::Array;
    auto standard = [&](const TypePtr& t) {
        if (a == t) return true;
        if (arith(a) && arith(t)) return true;
        if (t->kind == TypeKind::Pointer && null_pointer_literal(elem)) return true;
        if (!ptr || t->kind != TypeKind::Pointer || t->member_of) return false;
        const TypePtr from = a->kind == TypeKind::Array ? a->array.elem : a->pointee;
        const TypePtr& at = t->pointee;
        return from && at && (from == at || (from->kind == TypeKind::Struct && at->kind == TypeKind::Struct
            && callable_select::class_is_base_of(at->class_def, from->class_def)));
    };
    if (!e) {
        if (standard(to)) return ElemConv::Yes;
        if (arith(to) && to->kind != TypeKind::Bool
            && (ptr || (a->kind == TypeKind::Struct && a->class_def
                        && !class_may_convert(a->class_def)))) {
            return ElemConv::No;
        }
        return ElemConv::Unknown;
    }
    if (a->kind == TypeKind::Struct && a->class_def
        && callable_select::class_is_base_of(e, a->class_def)) {
        return ElemConv::Yes;
    }
    // [over.match.copy]/1.1 — a converting constructor whose parameter
    // takes the element by a standard conversion.
    for (const Function* m : e->methods) {
        if (!m || !m->is_constructor || m->owning_class != e || m->is_explicit
            || m->is_template_instance
            || !callable_select::ctor_accepts_arity(*m, 1)
            || m->params.size() < 2 || !m->params[1] || !m->params[1]->type) {
            continue;
        }
        TypePtr q = m->params[1]->type;
        if (q->kind == TypeKind::Reference) q = q->pointee;
        if (!q) continue;
        if (standard(q)) return ElemConv::Yes;
        if (a->kind == TypeKind::Struct && q->kind == TypeKind::Struct
            && a->class_def && q->class_def
            && callable_select::class_is_base_of(q->class_def, a->class_def)) {
            return ElemConv::Yes;
        }
    }
    return ElemConv::Unknown;
}

// Contract in lower_internal.h.
bool Lowerer::list_init_phase_known(const Node& list, Class* cls) {
    if (!cls || list.children.empty()) return true;
    const std::vector<ListCtor> ctors = list_constructors(cls);
    if (ctors.empty()) return true;
    if (std::all_of(ctors.begin(), ctors.end(), [&](const ListCtor& c) {
            return list_taken(c, list).taken != ListArgument::Taken::Unknown;
        }))
        return true;
    if (ctors.size() > 1) return false;   // ranked by their conversions
    IlFields f;
    if (!resolve_il_fields(ctors[0].list, f) || !f.elem_type) return false;
    bool all_yes = true;
    for (const auto& c : list.children) {
        if (!c) continue;
        const ElemConv k = element_conversion(f.elem_type, *c);
        if (k == ElemConv::No) return true;
        if (k != ElemConv::Yes) all_yes = false;
    }
    return all_yes;
}

// See lower_internal.h. Can no implicit conversion sequence take an
// object of class `c` (which has no conversion function) to the class
// `p`? Only through one of
// `p`'s non-explicit converting constructors, whose parameter must then
// take `c` by a STANDARD conversion ([over.best.ics]/4 forbids a second
// user-defined one): the same class, or a base of it.
bool class_unreachable_from(Class* p, const Class* c) {
    // #2283 r3 — two DISTINCT classes that share a spelling (local
    // classes `L` of two overloads, both `ov()::L`, c5rv-gs) are a
    // keying collision elsewhere, not proof of an unconvertible pair.
    if (!p || !c || p == c || p->name == c->name
        || callable_select::class_is_base_of(p, c)
        || callable_select::class_is_base_of(c, p)
        || class_is_lambda_closure(p) || class_may_convert(c)
        || callable_select::class_declares_ctor_template(p)) {
        return false;
    }
    for (Function* f : ctors_accepting(p, 1)) {
        if (!f || f->is_explicit) continue;
        if (f->params.size() < 2 || !f->params[1] || !f->params[1]->type) {
            return false;
        }
        TypePtr q = f->params[1]->type;
        if (q->kind == TypeKind::Reference) q = q->pointee;
        if (!q) return false;
        if (q->kind == TypeKind::Struct
            && (q->class_def == c
                || callable_select::class_is_base_of(q->class_def, c))) {
            return false;
        }
        if (q->kind != TypeKind::Struct && q->kind != TypeKind::Int
            && q->kind != TypeKind::Float && q->kind != TypeKind::Bool
            && q->kind != TypeKind::Pointer) {
            return false;
        }
    }
    return true;
}

static bool ctor_param_provably_unviable(const Function& m, std::size_t i,
                                         const IrNode& arg,
                                         const SemanticBindingVeto& veto) {
    if (veto.refuses(m, i)) return true;
    const std::size_t k = i + 1;
    if (k >= m.params.size() || !m.params[k] || !m.params[k]->type) {
        return false;
    }
    if (!ir_value_type_is_certain(&arg)) return false;
    TypePtr pt = m.params[k]->type;
    if (pt->kind == TypeKind::Reference) pt = pt->pointee;
    TypePtr at = arg.type;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    if (!pt || !at) return false;
    if (at->kind == TypeKind::Struct) {
        const Class* c = at->class_def;
        if (!c || class_may_convert(c)) return false;
        if (pt->kind != TypeKind::Struct) {
            return pt->kind == TypeKind::Int || pt->kind == TypeKind::Float
                || pt->kind == TypeKind::Bool || pt->kind == TypeKind::Pointer;
        }
        return class_unreachable_from(pt->class_def, c)
            || (pt->class_def != c && !callable_select::class_is_base_of(pt->class_def, c)
                && veto.class_without_conversions(i)
                && veto.class_converts_from(m, i) == callable_select::BindingAnswer::Refuses);
    }
    if (at->kind == TypeKind::Pointer) {
        return pt->kind == TypeKind::Int || pt->kind == TypeKind::Float;
    }
    return false;
}

// #2283 — the class's constructor set is the one the proofs below may
// reason about: every constructor the class body declares has its
// `Function` (#2580: a late class's user ctor), none is inherited
// (`using B::B;` — modelled by a synthesis these proofs do not audit),
// and there is no constructor template. `or_empty`: a class that declares
// none counts too, it has the implicit ones.
static bool ctor_set_complete(const Class* cls, bool or_empty = false) {
    if (!cls || !cls->ast_back
        || callable_select::class_declares_ctor_template(cls)) {
        return false;
    }
    // Every constructor the class body declares has its `Function`
    // (#2580), and none is inherited (`using B::B;` — modelled by a
    // synthesis this proof does not audit).
    std::size_t declared = 0;
    for (const auto& ch : cls->ast_back->children) {
        if (!ch || ch->kind != NodeKind::ClassBody) continue;
        for (const auto& top : ch->children) {
            // `explicit X(…)` / `constexpr X(…)` sit under the
            // specifiers' DeclModifierList.
            const Node* mem = top.get();
            while (mem && mem->kind == NodeKind::DeclModifierList
                   && !mem->children.empty()) {
                mem = mem->children.back().get();
            }
            if (!mem) continue;
            if (mem->kind == NodeKind::UsingDecl) return false;
            if (mem->kind == NodeKind::CtorDecl
                || mem->kind == NodeKind::CtorDef) {
                ++declared;
            }
        }
    }
    std::size_t lowered = 0;
    for (const Function* m : cls->methods) {
        if (m && m->is_constructor && m->owning_class == cls
            && !m->implicitly_declared) {
            ++lowered;
        }
    }
    return (declared != 0 || or_empty) && lowered == declared;
}

// Is there provably no implicit conversion of `elem`, of type `a`, to `e`, an
// enumeration, a pointer or a class ([conv.integral], [conv.ptr]/1, [over.match.copy])?
static bool element_provably_not(const TypePtr& e, const Node& elem, const TypePtr& a) {
    const auto number = [](const TypePtr& t) {
        return !t->member_of && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                                 || t->kind == TypeKind::Bool);
    };
    if (number(e)) {
        // No number and no other enumeration converts to an enumeration, and a
        // scoped one ([dcl.enum]/10) converts to no number.
        if (!number(a) || e->enum_of == a->enum_of) return false;
        const auto* from = static_cast<const Node*>(a->enum_of);
        const auto* to = static_cast<const Node*>(e->enum_of);
        if (!from) return true;
        if (!to) return from->keyword_id == KeywordId::Class || from->keyword_id == KeywordId::Struct;
        const Node* fn = ast_helpers::enum_decl_parts(*from).name;
        const Node* tn = ast_helpers::enum_decl_parts(*to).name;
        return fn && tn && fn->text != tn->text;
    }
    if (e->kind == TypeKind::Pointer && !e->member_of) {
        if (number(a)) return !null_pointer_literal(elem);
        if (a->kind == TypeKind::Struct) return a->class_def && !class_may_convert(a->class_def);
        const TypePtr from = a->kind == TypeKind::Pointer && !a->member_of ? a->pointee
                           : a->kind == TypeKind::Array ? a->array.elem : nullptr;
        const TypePtr to = e->pointee;
        if (!from || !to || from == to) return false;
        if (number(from) && number(to)) return true;
        return from->kind == TypeKind::Struct && to->kind == TypeKind::Struct
            && from->class_def && to->class_def
            && !callable_select::class_is_base_of(to->class_def, from->class_def);
    }
    if (e->kind != TypeKind::Struct || !e->class_def) return false;
    if (a->kind == TypeKind::Struct)
        return a->class_def && class_unreachable_from(e->class_def, a->class_def);
    const bool ptr = (a->kind == TypeKind::Pointer && !a->member_of) || a->kind == TypeKind::Array;
    if (!number(a) && !ptr) return false;
    if (e->class_def->is_aggregate()) return true;
    if (!ctor_set_complete(e->class_def, /*or_empty=*/true)) return false;
    for (const Function* f : ctors_accepting(e->class_def, 1)) {
        if (!f || f->is_explicit) continue;
        const TypePtr p = f->params.size() > 1 && f->params[1] ? f->params[1]->type : nullptr;
        const TypePtr q = p && p->kind == TypeKind::Reference ? p->pointee : p;
        // A class parameter would need a second user-defined conversion.
        if (!q) return false;
        if (q->kind == TypeKind::Struct) continue;
        // Of the numbers only `bool` takes a pointer ([conv.bool]).
        if (ptr && number(q) && (q->enum_of || q->kind != TypeKind::Bool)) continue;
        if (!element_provably_not(q, elem, a)) return false;
    }
    return true;
}

bool Lowerer::no_ctor_provably_viable(Class* cls,
                                      const std::vector<const IrNode*>& arg_irs,
                                      const std::vector<const Node*>& arg_asts) {
    if (!cls || !class_has_declared_ctor(cls) || arg_irs.empty()
        || arg_asts.size() != arg_irs.size()
        || callable_select::class_declares_ctor_template(cls)
        || !cls->ast_back) {
        return false;
    }
    if (!ctor_set_complete(cls)) return false;
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        if (!arg_irs[i] || !arg_asts[i]
            || arg_asts[i]->kind == NodeKind::InitList) {
            return false;
        }
    }
    // The implicitly declared copy / move constructors are candidates
    // whether or not the synthesis kept a `Function` for them (a
    // trivial one is discarded): one argument of `cls` or of a class
    // derived from it — or of a type not known — may reach them, and so
    // may any class that converts to something.
    if (arg_irs.size() == 1) {
        TypePtr at = arg_irs[0]->type;
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        if (!at) return false;
        if (at->kind == TypeKind::Struct
            && (!at->class_def || at->class_def == cls
                || callable_select::class_is_base_of(cls, at->class_def)
                || !no_conversion_to_class(cls, at->class_def, *arg_irs[0], *arg_asts[0],
                                           InitCategory::AsWritten, /*allow_explicit=*/true))) {
            return false;
        }
    }
    const SemanticBindingVeto veto = binding_veto(arg_asts, arg_irs);
    for (const Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls) continue;
        if (!callable_select::ctor_accepts_arity(*m, arg_irs.size())) continue;
        bool unviable = false;
        for (std::size_t i = 0; i < arg_irs.size() && !unviable; ++i) {
            unviable = ctor_param_provably_unviable(*m, i, *arg_irs[i], veto);
        }
        if (!unviable) return false;
    }
    return true;
}

// #2283 r3 — is the body being lowered a template INSTANCE (a member of
// a class-template specialization, or a function-template
// specialization)? There an argument's lowered type comes out of the
// substituted AST, and that substitution is not a proof: `A() : t(T{})`
// in `A<A<int>>` lowers `T{}` as an `A<A<int>>` (the enclosing instance,
// not `A<int>` — 1192rv-base, pre-existing: the member init is then
// dropped), so a "no matching constructor" verdict would blame a valid
// program for cpplet's substitution. The no-viable-constructor proofs
// decline at such a site; the brace route's #1271 refusal is untouched.
bool Lowerer::lowering_template_instance_body() const {
    if (!current_fn_) return false;
    if (current_fn_->is_template_instance) return true;
    const Node* fa = current_fn_->ast_back;
    const Scope* fs = fa ? st_.scope_for(fa) : nullptr;
    for (const Scope* s = fs ? fs : current_scope_; s; s = s->parent) {
        if (s->kind == ScopeKind::Class && s->owning_decl
            && (s->owning_decl->is_specialization
                || s->owning_decl->is_template)) {
            return true;
        }
    }
    // A function-template specialization: its Declaration sits in the
    // enclosing scope, keyed by the node it was instantiated into.
    if (fs && fs->parent && fa) {
        for (const auto& entry : fs->parent->by_name) {
            for (const Declaration* d : entry.second) {
                if (d && d->ast_node == fa
                    && (d->is_specialization || d->is_template)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool Lowerer::report_no_viable_ctor(Class* cls,
                                    const std::vector<const IrNode*>& arg_irs,
                                    const std::vector<const Node*>& arg_asts,
                                    const Node& site) {
    if (deleted_call_reported_.count(NodeKey{&site})) return true;
    if (current_fn_ && current_fn_->ast_back
        && tree_has_dependent_name_ref(*current_fn_->ast_back)) {
        return false;
    }
    if (lowering_template_instance_body()) return false;
    if (!no_ctor_provably_viable(cls, arg_irs, arg_asts)) return false;
    deleted_call_reported_.insert(NodeKey{&site});
    std::string msg = "no matching constructor for initialization of '";
    msg.append(cls->name.data(), cls->name.size());
    msg += "' with argument types (";
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        if (i) msg += ", ";
        TypePtr t = arg_irs[i]->type;
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        // An array argument decays ([conv.array]) before it meets a
        // parameter; say what the candidates saw.
        if (t && t->kind == TypeKind::Array && t->array.elem) {
            t = module_->types.pointer_to(t->array.elem);
        }
        if (t && t->kind == TypeKind::Struct && t->class_def) {
            msg.append(t->class_def->name.data(), t->class_def->name.size());
        } else {
            msg += spell_ir_type_for_reason(t);
        }
    }
    msg += "): no constructor of '";
    msg.append(cls->name.data(), cls->name.size());
    msg += "' is viable ([over.match.ctor]), and a class with a "
           "user-declared constructor is not an aggregate";
    Module::UntypedSite s;
    const DiagnosticLocation loc = diag_loc(site);
    s.line = loc.line;
    s.column = loc.column;
    s.tu_index = loc.tu_index;
    s.fn = current_fn_;
    s.text = std::move(msg);
    module_->deferred_error_sites.push_back(std::move(s));
    return true;
}

// #2283 — the COPY-initialisation twin, for a NON-class source (`R f()
// { int i; return i; }`, P2266: `i` is an xvalue there): [over.match.copy]
// makes the candidates the converting (non-explicit) constructors of
// `cls`; its copy / move constructors would need a user-defined
// conversion at their first parameter, which [over.best.ics]/4 forbids.
// Provable when each such constructor is refused by the [dcl.init.ref]/5
// veto (asked with the operand's category `cat`) or takes an arithmetic
// parameter from a pointer. Reported once per `site`, deferred like
// `report_no_viable_ctor`. #2800: a source of an unrelated class that
// cannot convert is judged the same way (see below).
bool Lowerer::report_no_viable_copy_init(Class* cls, const IrNode& arg,
                                         const Node& arg_ast, InitCategory cat,
                                         const Node& site) {
    if (!cls || !ctor_set_complete(cls, /*or_empty=*/true)
        || !arg.type || deleted_call_reported_.count(NodeKey{&site})) {
        return false;
    }
    if (current_fn_ && current_fn_->ast_back
        && tree_has_dependent_name_ref(*current_fn_->ast_back)) {
        return false;
    }
    TypePtr at = arg.type;
    if (at->kind == TypeKind::Reference) at = at->pointee;
    // #1388 — in a template instance the operand's lowered type is a proof
    // only where the substitution cannot have mistaken it (see
    // `lowering_template_instance_body`): a named variable of an ordinary
    // class or of no class, converted to an ordinary class (`template<class
    // T> Box f(T& m) { return m; }` with only `Box(M&&)`).
    if (lowering_template_instance_body()
        && !(arg.kind == IrKind::VarRef && at
             && (at->kind != TypeKind::Struct
                 || (at->class_def
                     && at->class_def->name.find('<') == std::string_view::npos))
             && cls->name.find('<') == std::string_view::npos
             && cx_arm_proven_live())) {
        return false;
    }
    // #2949 — a CLASS source too, when nothing but `cls`'s converting
    // constructors can convert it: a class other than `cls` and not
    // derived from it (those reach the copy / move constructor), with no
    // conversion function of its own, own or inherited, and `cls` with no
    // constructor template (deduction is not a refusal this loop can
    // read). `Box b = static_cast<const M&&>(m);` with only `Box(M&&)`.
    const bool class_source = at && at->kind == TypeKind::Struct
        && at->class_def && at->class_def != cls && at->class_def->name != cls->name
        && !callable_select::class_is_base_of(cls, at->class_def)
        && !class_is_lambda_closure(cls)
        && !callable_select::class_declares_ctor_template(cls)
        && no_conversion_to_class(cls, at->class_def, arg, arg_ast, cat, /*allow_explicit=*/false);
    if (!at || (at->kind != TypeKind::Int && at->kind != TypeKind::Float
                && at->kind != TypeKind::Bool && at->kind != TypeKind::Pointer
                && !class_source)
        || (!class_has_declared_ctor(cls) && !class_source)) {
        return false;
    }
    const SemanticBindingVeto veto = binding_veto({&arg_ast}, {&arg}, cat);
    bool refused_by_binding = false;
    for (const Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls
            || m->is_explicit || !callable_select::ctor_accepts_arity(*m, 1)) {
            continue;
        }
        if (m->params.size() < 2 || !m->params[1] || !m->params[1]->type) {
            return false;
        }
        TypePtr pt = m->params[1]->type;
        if (pt->kind == TypeKind::Reference) pt = pt->pointee;
        if (pt && pt->kind == TypeKind::Struct && pt->class_def == cls) {
            continue;   // copy / move: /4, no user-defined conversion
        }
        if (veto.refuses(*m, 0)) { refused_by_binding = true; continue; }
        if (at->kind == TypeKind::Pointer && pt
            && (pt->kind == TypeKind::Int || pt->kind == TypeKind::Float)) {
            continue;
        }
        // Its parameter would need a user-defined conversion of its own ([over.best.ics]/4).
        if (class_source && pt
            && (pt->kind == TypeKind::Int || pt->kind == TypeKind::Float || pt->kind == TypeKind::Bool
                || pt->kind == TypeKind::Pointer
                || (pt->kind == TypeKind::Struct && pt->class_def && pt->class_def != at->class_def
                    && pt->class_def->name != at->class_def->name
                    && !callable_select::class_is_base_of(pt->class_def, at->class_def)))) continue;
        return false;
    }
    // A class source with NO converting constructor taking its type at all
    // is the always-on unrelated-class store check's (lower_byval.cpp,
    // `unrelated_class_store`); this proof speaks only where a constructor
    // takes the type and [dcl.init.ref]/5 refuses the category.
    if (class_source && !refused_by_binding && !class_may_convert(at->class_def)) return false;
    deleted_call_reported_.insert(NodeKey{&site});
    std::string msg = "no viable conversion from '";
    if (class_source) {
        // Preserve the implicit move's const qualification (#2800).
        if (cat == InitCategory::ConstRvalue) msg += "const ";
        msg.append(at->class_def->name.data(), at->class_def->name.size());
    } else {
        msg += spell_ir_type_for_reason(at);
    }
    msg += "' to '";
    msg.append(cls->name.data(), cls->name.size());
    msg += "' in copy-initialization: no converting constructor of '";
    msg.append(cls->name.data(), cls->name.size());
    msg += class_source && class_may_convert(at->class_def)
        ? "' accepts it, and no conversion function takes it ([over.match.copy])"
        : "' accepts it ([over.match.copy], [dcl.init.ref]/5)";
    Module::UntypedSite st;
    const DiagnosticLocation loc = diag_loc(site);
    st.line = loc.line;
    st.column = loc.column;
    st.tu_index = loc.tu_index;
    st.fn = current_fn_;
    st.needs_use_proof = lowering_template_instance_body();
    st.text = std::move(msg);
    module_->deferred_error_sites.push_back(std::move(st));
    return true;
}

// #1071 — every route to a constructor failed and the only match the
// unfiltered set had was `explicit`: the initialisation is ill-formed
// ([over.match.copy]/1). Diagnose it with the same wording
// `convert_arg_via_ctor` uses for the argument route instead of
// returning null and letting the caller drop the raw operand into the
// class slot.
// C8 / P2573 — picking a deleted ctor (e.g. `S b = a;` where
// `S(const S&) = delete("…")` is the matched overload) is ill-formed;
// surface the user-supplied reason, once per site. Shared since #1050 B5
// by `build_class_ctor_call_block` and the funnel's copy/move stage
// (`copy_or_move_into_slot`), so a declared object picks up the same
// diagnostic whichever route lowers it.
void Lowerer::report_deleted_ctor_pick(const Node& site, const Function& ctor) {
    // #1337 — either spelling of "deleted": the user's `= delete` on the
    // ctor's own AST node, or the IMPLICIT deletion the synthesis
    // recorded on the Function ([class.copy.ctor]/10). The second has no
    // node of its own to carry the flag (its `ast_back` is the class
    // anchor), so this used to return early and the ill-formed use went
    // silent.
    if (!callable_select::is_deleted_function(&ctor)
        || deleted_call_reported_.count(NodeKey{&site})) {
        return;
    }
    deleted_call_reported_.insert(NodeKey{&site});
    DiagnosticLocation loc;
    loc.line = site.start_loc.line;
    loc.column = site.start_loc.column;
    std::string msg = "call to deleted constructor '";
    msg.append(ctor.name.data(), ctor.name.size());
    msg += "'";
    if (ctor.ast_back && ctor.ast_back->is_deleted
        && !ctor.ast_back->deleted_reason.empty()) {
        msg += ": ";
        msg.append(ctor.ast_back->deleted_reason.data(),
                    ctor.ast_back->deleted_reason.size());
    } else if (!ctor.implicit_deleted_reason.empty()) {
        msg += " (implicitly deleted: ";
        msg += ctor.implicit_deleted_reason;
        msg += ")";
    }
    report_lowering_error(loc, std::move(msg));
}

const Declaration* Lowerer::access_declaration_of(const Node& n) {
    if (const Declaration* d = instance_decl_of(n)) return d;
    const auto& decls = st_.all_decls();
    for (; access_decls_indexed_ < decls.size(); ++access_decls_indexed_) {
        const Declaration* d = decls[access_decls_indexed_].get();
        if (d && d->ast_node
            && (semantics::is_ctor_node(*d->ast_node)
                || d->ast_node->kind == NodeKind::VarDecl)) {
            access_decl_by_ast_.emplace(d->ast_node, d);
        }
    }
    auto it = access_decl_by_ast_.find(&n);
    return it == access_decl_by_ast_.end() ? nullptr : it->second;
}

// #2927 / #2956 — the verdict for a constructor `ctor` names (an
// inherited one's base constructor, [namespace.udecl]/19) from an explicit
// context `from`: its Declaration when it is provably inaccessible there.
const Declaration* Lowerer::inaccessible_ctor_declaration(
        const Function& ctor, const Scope* from) {
    if (!from) return nullptr;
    const Function* named = &ctor;
    for (int hop = 0; named->inherited_from && hop < 16; ++hop) {
        named = named->inherited_from;
    }
    if (!named->is_constructor || !named->ast_back
        || !semantics::is_ctor_node(*named->ast_back)) {
        return nullptr;
    }
    const Declaration* decl = access_declaration_of(*named->ast_back);
    return decl && selected_conversion_provably_inaccessible(*decl, from)
        ? decl : nullptr;
}

// The scope whose access an initializer lowered now has; null: not known.
// A default argument is judged from the function declaring it, a
// static data member's initializer from its class (`access_context_`),
// and any other namespace-scope initializer from the variable's own
// scope: the scope `lower_global_initializers` leaves in force is the
// last body's, not the initializer's.
const Scope* Lowerer::initializer_access_scope() {
    if (written_elsewhere()) return access_context_.access;
    if (!cmp_current_global_ || current_scope_ != global_init_scope_) return current_scope_;
    const Declaration* const var = cmp_current_global_->ast_back
        ? access_declaration_of(*cmp_current_global_->ast_back) : nullptr;
    return var ? var->owning_scope : nullptr;
}

// #2940 — [class.access]/4 + [over.match]/3: the constructor overload
// resolution selected must be accessible where the object is created —
// `D a(3);`, `D b = x;`, `D(3)` or a member's `m(3)` through a private
// `D(int)` (or a protected one, from anywhere but `D` itself) is
// ill-formed. Asks the ONE predicate, `selected_conversion_provably_
// inaccessible`, whose constructor case knows that a protected
// constructor reached from a derived class's member is still out of
// reach; a base-subobject mem-initializer never comes here.
//
// One-sided, like the predicate: no verdict without a context scope or
// under a discarded `if constexpr` arm; an implicitly declared
// constructor has no access of its own; a copy or move constructor is
// left alone, because where C++17 elides the copy (`D d = make();`) no
// constructor is called at all and a lowering that still selects one
// must not reject the program; and an inherited constructor ([namespace.
// udecl]/19 — the base's access, judged from the base) is not judged,
// since its declaration lives in another class's scope — except through
// `Function::inherited_from` (#2927), which names the base constructor.
const Declaration* Lowerer::ctor_pick_provably_inaccessible(
        const Function& ctor, const Class* cls) {
    if (!cls || !current_scope_ || constexpr_if_depth_ != 0) return nullptr;
    const Scope* const from = initializer_access_scope();
    if (!from) return nullptr;
    // #2927 — an inherited constructor has the access of the base
    // constructor it names, judged from the context of the initialisation.
    // A protected one is within reach of the members and friends of the
    // constructed class: `struct S : F { using F::F; static S make() {
    // return S(1); } };` — not of a class derived from it.
    if (ctor.inherited_from) {
        const Declaration* base = inaccessible_ctor_declaration(ctor, from);
        const Scope* made = base && base->access == Declaration::Access::Protected && cls->ast_back
            ? st_.scope_for(cls->ast_back) : nullptr;
        if (!made) return base;
        if (may_be_a_friend(*cls->ast_back, from)) return nullptr;
        for (const Scope* s = from; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
            if (s == made) return nullptr;
        return base;
    }
    if (!cls->ast_back || !ctor.ast_back || ctor.owning_class != cls) {
        return nullptr;
    }
    const NodeKind kind = ctor.ast_back->kind;
    if (kind != NodeKind::CtorDef && kind != NodeKind::CtorDecl) return nullptr;
    if (ctor.params.size() >= 2 && ctor.params[1] && ctor.params[1]->type) {
        TypePtr p = ctor.params[1]->type;
        if (p->kind == TypeKind::Reference) p = p->pointee;
        if (p && p->kind == TypeKind::Struct && p->class_def == cls) return nullptr;
    }
    const Scope* cls_scope = st_.scope_for(cls->ast_back);
    if (!cls_scope) return nullptr;
    const Declaration* decl = instance_decl_of(*ctor.ast_back);
    if (!decl) {
        for (const auto& entry : cls_scope->by_name) {
            for (const Declaration* d : entry.second) {
                if (d && d->ast_node == ctor.ast_back) {
                    decl = d;
                    break;
                }
            }
            if (decl) break;
        }
    }
    if (!decl) return nullptr;
    const Scope* owner = decl->owning_scope;
    while (owner && owner->kind == ScopeKind::TemplateParams) owner = owner->parent;
    if (owner != cls_scope
        || !selected_conversion_provably_inaccessible(*decl, from)) {
        return nullptr;
    }
    return decl;
}

// #3334 — see the header.
void Lowerer::report_ambiguous_inherited_ctor_pick(const Node& site,
                                                   const Function& ctor,
                                                   std::size_t args) {
    if (args == 0 || !ctor.ambiguous_with || !ctor.owning_class
        || constexpr_if_depth_ != 0
        || (args == 1 && callable_select::inherited_ctor_excluded_for_one_argument(
                             *ctor.ambiguous_with, ctor.owning_class))
        || !deleted_call_reported_.insert(NodeKey{&site}).second)
        return;
    std::string msg = "call to constructor of class '";
    msg.append(ctor.owning_class->name);
    const Function& a = callable_select::declared_constructor(ctor);
    const Function& b = callable_select::declared_constructor(*ctor.ambiguous_with);
    if (&a == &b) {
        msg += "' is ambiguous: it is inherited from two base class subobjects of type '";
        msg.append(a.owning_class->name);
    } else {
        msg += "' is ambiguous: constructors with the same parameters are inherited from '";
        msg.append(a.owning_class->name);
        msg += "' and '";
        msg.append(b.owning_class->name);
    }
    msg += "'";
    report_lowering_error(diag_loc(site), std::move(msg));
}

void Lowerer::report_inaccessible_ctor_pick(const Node& site,
                                            const Function& ctor,
                                            const Class* cls,
                                            const char* what) {
    if (deleted_call_reported_.count(NodeKey{&site})) return;
    const Declaration* decl = ctor_pick_provably_inaccessible(ctor, cls);
    if (!decl) return;
    deleted_call_reported_.insert(NodeKey{&site});
    std::string msg;
    if (what) {
        msg = what;
    } else {
        msg = decl->access == Declaration::Access::Private
                  ? "calling a private constructor of class '"
                  : "calling a protected constructor of class '";
        const Scope* owner = decl->owning_scope;
        while (owner && owner->kind == ScopeKind::TemplateParams) {
            owner = owner->parent;
        }
        if (ctor.inherited_from && owner && owner->owning_decl) {
            // #2927 — the base whose constructor is named.
            msg.append(owner->owning_decl->name.data(),
                       owner->owning_decl->name.size());
        } else {
            msg.append(cls->name.data(), cls->name.size());
        }
        msg += "'";
    }
    report_lowering_error(diag_loc(site), std::move(msg));
}

// C8 / P2573, the non-constructor half: picking a deleted member
// function is ill-formed. Factored out of the member-call arm in
// `lower_call` (#1147) so the OPERATOR routes report it in the same
// words — `c1 = c2` on two closures resolves to
// `__lambda_N::operator=`, which [expr.prim.lambda.closure]/13 deletes,
// and used to reach the interpreter as "function has no body".
void Lowerer::report_deleted_call_pick(const Node& site,
                                       const Function& fn) {
    if (!fn.ast_back || !fn.ast_back->is_deleted
        || deleted_call_reported_.count(NodeKey{&site})) {
        return;
    }
    deleted_call_reported_.insert(NodeKey{&site});
    DiagnosticLocation loc;
    loc.line = site.start_loc.line;
    loc.column = site.start_loc.column;
    // A non-member `operator@` reaches this through
    // `lower_overloaded_bin_op` too (#1368), and calling it a "member
    // function" would be a lie; the member wording is kept for
    // everything else so the existing goldens (and the member-call
    // arm's own copy in `lower_call`) stay word-for-word.
    std::string msg = fn.owning_class
                          ? "call to deleted member function '"
                          : "call to deleted function '";
    msg.append(fn.name.data(), fn.name.size());
    msg += "'";
    if (!fn.ast_back->deleted_reason.empty()) {
        msg += ": ";
        msg.append(fn.ast_back->deleted_reason.data(),
                   fn.ast_back->deleted_reason.size());
    }
    report_lowering_error(loc, std::move(msg));
}

void Lowerer::report_blocked_explicit_init(const Node& site, Class* cls) {
    if (!cls || deleted_call_reported_.count(NodeKey{&site})) return;
    deleted_call_reported_.insert(NodeKey{&site});
    DiagnosticLocation bloc;
    bloc.line = site.start_loc.line;
    bloc.column = site.start_loc.column;
    std::string bmsg =
        "no viable conversion in copy-initialisation: the only"
        " constructor of '";
    bmsg.append(cls->name.data(), cls->name.size());
    bmsg += "' that matches is explicit";
    report_lowering_error(bloc, std::move(bmsg));
}

IrNodePtr Lowerer::build_class_ctor_call_block(const Node& var_decl_ast,
                                       Variable* v_ptr,
                                       const Node& args_holder,
                                       ConvInit init_ctx) {
    Class* cls = v_ptr->type ? v_ptr->type->class_def : nullptr;
    if (!cls) return nullptr;
    // Filter out designated-init shapes — those still want
    // aggregate semantics ([dcl.init.aggr]/3).
    for (const auto& c : args_holder.children) {
        if (c && c->kind == NodeKind::DesignatedInit) return nullptr;
    }
    // #1160 — [dcl.init.aggr]/1: only a USER-DECLARED (or inherited)
    // constructor makes a class a non-aggregate. An IMPLICIT copy /
    // move constructor never does, and neither does a user
    // destructor. `stamp_aggregate_verdicts` already stores that
    // predicate's answer on the Class (verdict 0 = the stamp pass
    // never reached this Class, which stays on the conservative path),
    // and `class_needs_ctor_call` is the arity half of the same
    // question with the copy/move carve-out (#466) already in it — so
    // this asks the two predicates that exist, and adds none.
    //
    // Without the guard, a BRACED element that is itself a
    // braced-init-list lowers to the `Placeholder "multi-element
    // brace-init not yet supported"` this probe cheerfully accepts as
    // an untyped argument, and the implicit copy constructor is then
    // the sole arity-1 candidate: `struct W { I a[2]; ~W(){} }; W
    // w{{I(3), I(4)}};` ran `W(const W&)` over a placeholder instead
    // of initialising the array. It only surfaced once #1158 gave such
    // a `W` a synthesized copy constructor at all — and only with the
    // user destructor, because WITHOUT it the copy AND move ctors were
    // both viable, the pick came out ambiguous, and the aggregate
    // route was reached by accident.
    //
    // [dcl.init.list]/3.2's copy leg (`W w{other};`, a single element
    // of the class's own or a derived type) is what the ctor route is
    // still needed for here, and a braced-init-list HAS no type, so
    // requiring one such element is exactly the discriminator: every
    // other brace shape keeps today's ctor-first order untouched.
    if (args_holder.kind == NodeKind::InitList
        && cls->aggregate_verdict
               == static_cast<signed char>(
                      semantics::AggregateVerdict::Aggregate)) {
        std::size_t live = 0;
        bool any_braced_elem = false;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            ++live;
            if (c->kind == NodeKind::InitList) any_braced_elem = true;
        }
        if (any_braced_elem && !class_needs_ctor_call(cls, live)) {
            return nullptr;
        }
    }
    // Lower args once up-front (un-decayed) so we can both type-
    // rank the candidate ctors and reuse the IR nodes for the
    // call. Bail on null lowerings to mirror the previous
    // arg-eval guard.
    // #1012 — this is a PROBE: it lowers the whole argument list and
    // only then discovers whether any constructor matches. For an
    // aggregate (`One o{T(1), 2}`) no ctor does, the IR built here is
    // thrown away, and the caller's aggregate route lowers the same
    // elements again — but a class prvalue among them has already
    // registered its result slot for scope-exit destruction, leaving a
    // `~T` on storage no surviving statement ever constructs. Commit
    // the frame on the two paths that KEEP the lowered arguments.
    FullExprFrame spec_args(*this, FrameKind::Speculative);
    std::vector<IrNodePtr> arg_irs;
    std::vector<TypePtr>   arg_types;
    std::vector<const Node*> arg_asts;
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        // #1731 — a braced-init-list of two or more elements has no
        // expression value either: `lower_expr` answers it with the
        // `Placeholder "multi-element brace-init not yet supported"`,
        // which the call then carried to run time (`C c(1, {2, 3});`
        // over `C(int, std::vector<int>)`). Like the empty list below,
        // it list-initialises whatever the chosen parameter is
        // ([dcl.init.list]/3), so it is deferred to the binding loop
        // and built there by the ONE builder the call route uses.
        const bool braced_arg = is_deferred_brace_arg(*c);
        IrNodePtr ir = braced_arg ? nullptr : lower_expr(*c);
        // #751 — an EMPTY braced argument (`C c({});`) has no type of
        // its own: `{}` value-initialises whatever the chosen
        // parameter turns out to be ([dcl.init.list]/3.4), so it
        // cannot be lowered before the ctor is picked and
        // `lower_expr` correctly answers null for it. Bailing on that
        // null dropped the whole ctor route and left the caller's
        // aggregate fallback to write the empty list into FIELD 0 —
        // `C c({})` on a class with a user ctor zero-filled `C::v`
        // and never ran a constructor at all. Carry an untyped slot
        // instead (the pickers score a null arg type as a
        // conservative accept) and build the argument from the picked
        // parameter's type in the binding loop below.
        if (!ir && !braced_arg) return nullptr;
        // #1506 — [expr.ref]/6.2: `E1.E2` with an XVALUE E1 and a
        // plain data member E2 is an xvalue, so `C d(std::move(s).m)`
        // must pick the MOVE constructor. The proof of "plain data
        // member" is not on the AST (no `resolved_decl` on a member
        // NameRef) — it is on the LOWERED value, which is exactly what
        // `member_proof_of` reads (#1129). This route lowered the
        // argument and then threw that datum away, passing the default
        // `Unknown`, so every member access stayed the historical
        // lvalue and the copy ctor won.
        arg_types.push_back(ir ? ctor_pick_arg_type(*c, ir->type,
                                                    member_proof_of(ir.get(), *c))
                               : nullptr);
        arg_asts.push_back(c.get());
        arg_irs.push_back(std::move(ir));
    }
    // #2046 — `T t(e)` with `e` a PRVALUE of `T` itself:
    // [dcl.init.general]/16.6.1 — the initializer expression initialises
    // `t` directly, before any constructor is considered, so neither a
    // copy nor a move constructor runs (a deleted one included). The
    // ctor pick below chose the move (or copy) constructor and built the
    // prvalue in a temporary first: `S d(S(3))` moved once and `P
    // d(make())` ran `P(const P&)`. The prvalue goes through the
    // declared-object funnel like `T t = e;` (lower_stmt.cpp), which
    // builds it in `t`.
    // #3178 — so is a class PRVALUE conditional (`T t(c ? T(4) : throw
    // 5)`, `T t(c ? s : T(2))`), which that funnel builds in `t` arm by
    // arm (`elide_prvalue_into`, #1000): the pick materialised it into
    // a temporary and copied that, destroying the arm's temporary and
    // the copy's source both. A GLVALUE conditional (`c ? s1 : s2`)
    // names an object and is copied by the pick as before.
    // The funnel builds a GLVALUE arm by COPYING it, which is right for
    // an lvalue arm of the conditional itself and for nothing else:
    // [expr.cond]/2.1 gives a conditional with a throw arm the OTHER
    // arm's category, so `c ? std::move(a) : throw 5` is an xvalue the
    // pick MOVES from (the funnel ran the copy constructor, and a
    // move-only class was rejected), and a nested conditional arm
    // naming objects (`c ? (d ? std::move(a) : std::move(b)) : throw
    // 5`) reached it as a bitwise image — no constructor at all. Those
    // stay with the pick: an xvalue arm anywhere, and a nested
    // conditional that is itself a glvalue. A nested conditional with a
    // throw arm and an lvalue arm (`c ? (d ? throw 5 : a) : b`) is an
    // lvalue arm too, and the funnel copies it.
    std::function<bool(const IrNode&)> arms_fit_funnel =
        [&](const IrNode& t) -> bool {
        if (t.children.size() != 3) return false;
        for (int i = 1; i <= 2; ++i) {
            const IrNode* arm = t.children[i].get();
            // The arm's own category, under the read a prvalue
            // conditional wraps a glvalue arm in.
            while (arm && arm->kind == IrKind::LValueToRValue
                   && arm->children.size() == 1)
                arm = arm->children[0].get();
            if (!arm) return false;
            if (arm->kind == IrKind::Throw) continue;
            if (arm->kind == IrKind::Ternary) {
                if (is_glvalue_ternary(*arm) || !arms_fit_funnel(*arm))
                    return false;
                continue;
            }
            if (ternary_arm_category(*arm) == TernaryArmCategory::XValue)
                return false;
        }
        return true;
    };
    auto prvalue_conditional = [&] {
        if (arg_irs.size() != 1 || !arg_irs[0]) return false;
        const IrNode* e = &prvalue_behind_commas(*arg_irs[0]);
        return e->kind == IrKind::Ternary && e->type
            && e->type->kind == TypeKind::Struct && e->type->class_def == cls
            && !is_glvalue_ternary(*e) && arms_fit_funnel(*e);
    };
    if (arg_asts.size() == 1 && arg_asts[0]
        && (same_class_prvalue(arg_irs, cls) || prvalue_conditional())) {
        auto blk = make_node(IrKind::Block, var_decl_ast);
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = v_ptr;
        OwnedValue owned = own_declared_object(std::move(arg_irs[0]), v_ptr,
                                               *arg_asts[0]);
        if (owned.decision() == OwnDecision::Constructed
            || owned.decision() == OwnDecision::Elided) {
            mark_ctor_progress(*vd, v_ptr, 0);
        }
        vd->children.push_back(to_rvalue(owned.release()));
        blk->children.push_back(std::move(vd));
        spec_args.commit();
        return blk;
    }
    // #1092 — one selector, shared with the namespace-scope / NSDMI
    // route (`build_global_ctor_construct`): the [over.match.copy]/1
    // filter, the blocked-explicit record, the CB-72/#776 ctor-template
    // rescue and the #544 one-UDC-hop pick, in that order.
    InitCtorPick pick = select_init_ctor(cls, arg_types, arg_irs,
                                         args_holder, var_decl_ast,
                                         init_ctx);
    Function* ctor = pick.ctor;
    Function* blocked_explicit = pick.blocked_explicit;
    const bool ctor_needs_conversion = pick.needs_conversion;
    // No user-defined ctor matches AND the class has base
    // classes with user-defined default ctors — synthesize a
    // bare default-init VarDecl followed by per-base default-
    // ctor calls. Without this, `B obj;` for `struct B : A {};`
    // with `A() : a(7) {}` leaves the inherited subobject at
    // zero. Caller's downstream paths already cover the no-base
    // case via plain default-init zero-fill.
    if (!ctor && cls && arg_irs.empty()
        && (!cls->bases.empty() || !cls->virtual_subobjects.empty())) {
        std::vector<IrNodePtr> base_calls;
        auto emit_one = [&](Class* base) {
            if (!base) return;
            Function* bctor = pick_constructor(base, /*args=*/{});
            // #466: a body is the real callability signal now —
            // filled `= default` and synthesized implicit ctors
            // carry one; declared-only ctors never do.
            if (!bctor || !bctor->body) return;
            std::size_t base_slot = SIZE_MAX;
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size()
                    && cls->field_origin[i] == base) {
                    base_slot = i;
                    break;
                }
            }
            if (base_slot == SIZE_MAX) return;
            auto var_ref = make_node(IrKind::VarRef, var_decl_ast);
            var_ref->var_ref = v_ptr;
            var_ref->type = v_ptr->type;
            auto fa = make_node(IrKind::FieldAccess, var_decl_ast);
            fa->class_ref = cls;
            fa->field_index = static_cast<std::uint32_t>(base_slot);
            fa->type = module_->types.struct_of(base);
            fa->children.push_back(std::move(var_ref));
            auto addr = make_node(IrKind::UnaryOp, var_decl_ast);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(fa->type);
            addr->children.push_back(std::move(fa));
            auto call = make_node(IrKind::Call, var_decl_ast);
            call->callee = bctor;
            call->type = module_->types.void_t();
            // Base subobject ctor — `__most_derived = false` so the
            // callee's prologue skips its virtual-base init.
            call->ctor_subobject_call = true;
            call->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(call));
            base_calls.push_back(std::move(stmt));
        };
        // Phase 1: most-derived class initialises every transitive
        // virtual subobject exactly once ([class.base.init]/13).
        // The synthesized-default path here IS the most-derived
        // ctor for this `T obj;` declaration.
        for (Class* vb : cls->virtual_subobjects) emit_one(vb);
        // Phase 2: direct non-virtual bases.
        for (std::size_t bi = 0; bi < cls->bases.size(); ++bi) {
            if (bi < cls->base_is_virtual.size()
                && cls->base_is_virtual[bi]) continue;
            emit_one(cls->bases[bi]);
        }
        if (!base_calls.empty()) {
            auto block = make_node(IrKind::Block, var_decl_ast);
            auto vd = make_node(IrKind::VarDecl, var_decl_ast);
            vd->var_ref = v_ptr;
            block->children.push_back(std::move(vd));
            for (auto& bc : base_calls) {
                block->children.push_back(std::move(bc));
            }
            spec_args.commit();
            return block;
        }
    }
    // #1071 — every route to a constructor failed and the only match
    // the unfiltered set had was `explicit`: ill-formed
    // ([over.match.copy]/1), diagnosed rather than left to the caller's
    // bare-init path (a raw operand in a class slot).
    if (!ctor && blocked_explicit) {
        report_blocked_explicit_init(var_decl_ast, cls);
    }
    // #1488 — the declaration twin of `build_class_init_prvalue`'s leg:
    // `T t(e)` / `T t{e}` with `e` of an UNRELATED class and no
    // constructor of `T` accepting it is `T`'s copy/move constructor
    // bound through `e`'s own `operator T()` ([over.match.ctor], the
    // result elided into `t`). Returning null here sent it to the
    // caller's aggregate fallback, which wrote `e` POSITIONALLY into
    // `t`'s first field and ran (`V a(s);` beside `Str::operator V()`:
    // `a.p` held the `Str`, `a.n` stayed 0 — silent). The converted
    // prvalue goes through the declared-object funnel exactly like the
    // generic `T t = e;` tail (lower_stmt.cpp), so it is elided into
    // `t` and marked constructed.
    if (!ctor && !blocked_explicit && arg_irs.size() == 1 && arg_irs[0]
        && arg_asts.size() == 1 && arg_asts[0]
        && direct_init_reaches_conversion_fn(cls, args_holder)
        && convert_via_source_conversion_fn(arg_irs[0], v_ptr->type,
                                            var_decl_ast, init_ctx,
                                            arg_asts[0])) {
        auto blk = make_node(IrKind::Block, var_decl_ast);
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = v_ptr;
        OwnedValue owned = own_declared_object(std::move(arg_irs[0]), v_ptr,
                                               *arg_asts[0]);
        if (owned.decision() == OwnDecision::Constructed
            || owned.decision() == OwnDecision::Elided) {
            mark_ctor_progress(*vd, v_ptr, 0);
        }
        vd->children.push_back(to_rvalue(owned.release()));
        blk->children.push_back(std::move(vd));
        spec_args.commit();
        return blk;
    }
    if (!ctor) return nullptr;
    // C8 / P2573 — picking a deleted ctor (e.g. `S b = a;` where
    // `S(const S&) = delete("…")` is the matched overload) is
    // ill-formed; surface the user-supplied reason.
    report_deleted_ctor_pick(var_decl_ast, *ctor);
    report_inaccessible_ctor_pick(var_decl_ast, *ctor, cls);   // #2940
    // Declared-only (`C();`) and BODY-LESS defaulted ctors have no
    // executable body — calling them would later trip "function has
    // no body" in the interp; the plain default-init / bitwise path
    // is the right lowering for those. #466: a `= default` ctor
    // whose body WAS filled by `synthesize_implicit_constructors`
    // (memberwise) is a real call target now, as is a synthesized
    // implicit ctor (its `ast_back` is the ClassDecl — neither a
    // `CtorDecl` nor `is_defaulted`). CB-116.
    if (!ctor->ast_back) {
        return nullptr;
    }
    {
        const Node& cb = *ctor->ast_back;
        if ((cb.kind == NodeKind::CtorDecl || cb.is_defaulted)
            && !ctor->body && !ctor->has_pending_definition) {
            // #1095 — the two "no body" cases are not alike. A
            // body-less `= default` ctor is the memberwise synthesis
            // declining to write a body (nothing to construct), and
            // the bitwise default-init path below IS its meaning. A
            // DECLARED-ONLY ctor (`P(int, int);` defined in another
            // translation unit, or never) is a real constructor this
            // TU cannot run — and its class is not an aggregate
            // ([dcl.init.aggr]/1: a user-declared ctor disqualifies
            // it), so declining here sent `P p(7, 3)` down the
            // aggregate route, which ASSIGNED THE ARGUMENTS TO THE
            // FIELDS POSITIONALLY: `struct P { int b; int a; P(int,
            // int); }` came back with `b == 7`, and cpplet's own
            // `Preprocessor preprocessor(fs, diags, path, contents,
            // standard)` (ctor in preprocessor.cpp) put the path
            // string into `cpp_standard_` and the standard into a
            // `vector<size_t>` — the decoy the #1071 report then
            // named. The declared object is built and the site says
            // loudly what it cannot do; whole-program lowering
            // (`--program`, the ladder and the rungs) never gets
            // here because the definition is merged in.
            // (`is_explicitly_defaulted` — either spelling of
            // `= default`, in-class or out-of-line, #1053.) A DELETED
            // ctor is neither: its diagnosis is the C8 report above,
            // which stays one-sided inside eagerly instantiated
            // template members (`vector<unique_ptr<T>>::push_back(
            // const T&)` is instantiated though never called), and
            // this site must not turn that silence into a Placeholder
            // the whole-program ladder would count.
            if (callable_select::ctor_is_declared_only(ctor)) {
                auto blk = make_node(IrKind::Block, var_decl_ast);
                auto vd = make_node(IrKind::VarDecl, var_decl_ast);
                vd->var_ref = v_ptr;
                blk->children.push_back(std::move(vd));
                auto st = make_node(IrKind::ExprStmt, var_decl_ast);
                st->children.push_back(hard_placeholder(
                    var_decl_ast,
                    callable_select::declared_only_ctor_reason(cls, ctor)));
                blk->children.push_back(std::move(st));
                return blk;
            }
            return nullptr;
        }
    }
    auto block = make_node(IrKind::Block, var_decl_ast);
    // 1) Bare default-init VarDecl. #704: the ctor call below
    //    re-evaluates every sibling-reading default member
    //    initializer in its prologue, so the storage build must not
    //    evaluate them too.
    auto vd = make_node(IrKind::VarDecl, var_decl_ast);
    vd->var_ref = v_ptr;
    vd->ctor_init_storage = true;
    // #2300 T7c — `T v{};` / `T v();`-shaped VALUE-initialisation by a
    // default constructor that is not user-provided zero-INITIALISES the
    // object first ([dcl.init]/9 → /6: padding included), a `ZeroFill`
    // between the storage and the constructor call. The cell model's
    // zero cells hid that nothing did.
    //
    // Only a WRITTEN empty brace list (`T v{};` — `T v();` declares a
    // function) is that: `T v;` reaches this function with an empty
    // InitList SYNTHESISED by the caller, not one of the declaration's
    // own children, and is DEFAULT-initialisation — its members stay
    // indeterminate ([dcl.init]/7.1; review r1: the old shape test
    // zeroed `D d;` for a `D() = default`).
    bool written_empty_braces = false;
    for (const auto& c : var_decl_ast.children)
        if (c && (c.get() == &args_holder || &initializer_of(cls, *c) == &args_holder))   // (`T v({});`)
            written_empty_braces = true;
    // A written EMPTY `ParenExpr` is `T v(args...)` whose pack expanded
    // to nothing — `()`, value-initialisation as well ([dcl.init.general]).
    bool zero_first = false;
    if (arg_irs.empty() && written_empty_braces
        && (args_holder.kind == NodeKind::InitList
            || (args_holder.kind == NodeKind::ParenExpr
                && args_holder.children.empty()))
        && (ctor->implicitly_declared
            || callable_select::is_explicitly_defaulted(ctor)
            || (ctor->ast_back && ctor->ast_back == cls->ast_back)))
        zero_first = true;
    block->children.push_back(std::move(vd));
    if (zero_first) {
        auto vr = make_node(IrKind::VarRef, var_decl_ast);
        vr->var_ref = v_ptr;
        vr->type = v_ptr->type;
        emit_zero_fill(*block, std::move(vr), var_decl_ast);
    }
    // 2) Call(ctor, &a, args...). Per-arg: bind_ref when the
    //    corresponding param's IR type is Reference (copy / move
    //    ctor param), else to_rvalue. Mirrors `lower_call_args`.
    auto var_ref = make_node(IrKind::VarRef, var_decl_ast);
    var_ref->var_ref = v_ptr;
    var_ref->type = v_ptr->type;
    auto this_addr = make_node(IrKind::UnaryOp, var_decl_ast);
    this_addr->un_op = UnOp::AddrOf;
    this_addr->type = module_->types.pointer_to(v_ptr->type);
    this_addr->children.push_back(std::move(var_ref));
    auto call = make_node(IrKind::Call, var_decl_ast);
    call->callee = ctor;
    call->type = ctor->return_type;
    call->children.push_back(std::move(this_addr));
    // #751 / #1731 — the braced arguments deferred above, now that the
    // ctor (hence each parameter's type) is known: an
    // `initializer_list<E>` parameter takes the list as an il, a class
    // one as `T{...}`, and `{}` at a scalar is its zero — the one
    // builder the written call route asks (#1290).
    build_deferred_brace_args(arg_irs, arg_asts, *ctor);
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        TypePtr param_type = nullptr;
        const std::size_t pidx = i + 1;  // +1 for synth `this`
        if (pidx < ctor->params.size()) {
            const Variable* p = ctor->params[pidx].get();
            if (p) param_type = p->type;
        }
        // #751 / #1731 — a deferred braced argument (`{}`, or two or
        // more elements) was built against THIS ctor's parameter by
        // `build_deferred_brace_args` above; a `{}` no builder could
        // value-initialise leaves the route.
        if (!arg_irs[i]) return nullptr;
        // #544 — run the parameter class's converting ctor into a
        // temp when that is how this candidate was crowned. The
        // converted temp is a prvalue this lowering owns, so it still
        // goes through the funnel below.
        // #1920 — a CLASS argument too (`F f(closure)` through the
        // parameter class's converting ctor template), deduced from the
        // argument's own AST, not the declaration's.
        if (ctor_needs_conversion) {
            convert_arg_for_udc_ctor(arg_irs[i], param_type, var_decl_ast,
                                     arg_asts[i], ctor, pidx);
        }
        // D3 (lower_byval.cpp) — one funnel. The `bind_ref` /
        // `slice_to_base_subobject` + `copy_construct_by_value_arg` +
        // `to_rvalue` fork (#643/#469/#475) all lives inside
        // `pass_arg` now, and a by-value class parameter gets the D2
        // caller-owned temp passed BY ADDRESS instead of a `Value`
        // copy that aliases the argument's heap members.
        const Node& asrc = arg_asts[i] ? *arg_asts[i] : var_decl_ast;
        call->children.push_back(
            pass_arg(std::move(arg_irs[i]), param_type, asrc, InitCategory::AsWritten, ctor, pidx));
    }
    append_ctor_default_args(*call, *ctor, arg_irs.size());
    auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
    stmt->children.push_back(std::move(call));
    // [except.ctor]/2 (#696) — reaching the end of this statement is
    // what makes `v_ptr` a constructed object; the scope-exit dtor is
    // guarded on it.
    mark_ctor_progress(*stmt, v_ptr, 0);
    block->children.push_back(std::move(stmt));
    spec_args.commit();
    return block;
}

// Fill in trailing default arguments — `pick_constructor` accepts a
// ctor with more params than supplied args when the trailing params
// carry default-init expressions. Lower each missing param's default
// from the ctor's AST. CB-46: `complex<T>(T r = 0, T i = 0)` called as
// `complex<double>(5.0)` — without this `im_` defaulted to zero-init
// of the struct (which happened to be 0) rather than the explicit
// `= 0` initialiser, and any non-zero default (`T i = 77`) would
// silently bind 0. Every hand-built ctor `Call` needs it: a missing
// `const Allocator& a = Allocator()` slot leaves the ctor body reading
// an uninitialised reference (#267).
void Lowerer::append_ctor_default_args(IrNode& call, const Function& ctor,
                                       std::size_t supplied) {
    const std::size_t user_params = ctor.params.size() >= 1
                                      ? ctor.params.size() - 1
                                      : 0;
    if (supplied >= user_params) return;
    for (std::size_t k = supplied; k < user_params; ++k) {
        const Node* init = callable_select::default_arg_for_param(*module_, ctor, k);
        if (!init) break;
        const Node& init_ast = *init;
        TypePtr pt = nullptr;
        const std::size_t pidx = k + 1;
        if (pidx < ctor.params.size()) {
            const Variable* p = ctor.params[pidx].get();
            if (p) pt = p->type;
        }
        // #1322 — a braced default argument (`C(int, std::vector<int> k
        // = {2, 3})`) list-initialises the parameter exactly like a
        // written braced argument does (#1290 / #1731).
        // docs/design/on-use-units.md — this call site USES the default
        // argument; its code is the default argument's unit.
        UnitScope defarg_unit(*this, UnitKey::default_arg(&ctor, static_cast<int>(k)),
                              /*edge=*/true);
        IrNodePtr lowered = init_ast.kind == NodeKind::InitList
            ? build_brace_list_for_param(init_ast, pt) : nullptr;
        if (!lowered) lowered = lower_expr(init_ast);
        if (!lowered) break;
        // D3 (lower_byval.cpp) — one funnel for every argument child.
        // A default argument is evaluated in the CALLER's
        // full-expression ([intro.execution]/5), so a by-value class
        // parameter's D2 temp belongs to the frame the call sits in;
        // the `if (ref_type) bind_ref else to_rvalue` tail is what
        // `pass_arg` now does, plus that construction.
        // #983 — a default initializer is an ARGUMENT like any other:
        // `string_view n = "rule-fixpoint"` reaches the class-typed
        // parameter only through its converting ctor, exactly as the
        // explicit-argument loops run it (#267/#516). Without this the
        // parameter slot held the raw `const char*` where a struct
        // belongs and the first member read trapped.
        maybe_convert_arg_via_ctor(lowered, pt, init_ast,
                                   /*bind_reference=*/true,
                                   /*allow_class_arg=*/true, ConvInit::Copy,
                                   nullptr, InitCategory::AsWritten, &ctor, pidx);
        call.children.push_back(
            pass_arg(std::move(lowered), pt, init_ast,
                     InitCategory::AsWritten, &ctor, pidx));
    }
}

IrNodePtr Lowerer::with_ctor_default_args(IrNodePtr stmt, const Node& src) {
    IrNode& call = *stmt->children[0];
    const std::size_t supplied = call.children.size() - 1;
    if (supplied + 1 >= call.callee->params.size()) return stmt;
    FullExprFrame frame(*this, FrameKind::FullExpr);
    append_ctor_default_args(call, *call.callee, supplied);
    return frame.close_around(std::move(stmt), src);
}

void Lowerer::add_new_array_element_ctor(IrNode& array_new, const Node& src, bool braced) {
    Function* ctor = array_new.callee;
    TypePtr elem = array_new.type->pointee;
    while (elem->kind == TypeKind::Array) elem = elem->array.elem;
    // `new V[n]{}`: each element is initialised from `{}`, by the
    // `initializer_list` constructor of a class without a default one.
    Class* list_cls = nullptr;
    const bool by_list = braced && !ctor && elem->kind == TypeKind::Struct && elem->class_def
        && !elem->class_def->is_aggregate() && !has_default_ctor(elem->class_def)
        && (ctor = pick_il_constructor(elem->class_def, list_cls));
    if (!ctor || ctor->params.size() < 2) return;
    TypePtr ptr = module_->types.pointer_to(elem);
    // Set by the backend before each element; nothing owns or destroys it.
    Variable* at = mint_temp(ptr, src, SlotPolicy::ConsumerOwns,
                             TempSpec{"__new_elem_", /*numbered=*/true,
                                      /*is_temp=*/false});
    auto ref = make_node(IrKind::VarRef, src);
    ref->var_ref = at;
    ref->type = ptr;
    if (by_list) {
        auto empty = std::make_unique<Node>();
        empty->kind = NodeKind::InitList;
        empty->start_loc = src.start_loc;
        empty->end_loc = src.end_loc;
        empty->tu_index = src.tu_index;
        const Node& list = own_synth_node(std::move(empty));
        auto object = make_node(IrKind::UnaryOp, list);
        object->un_op = UnOp::Deref;
        object->type = elem;
        object->children.push_back(to_rvalue(std::move(ref)));
        auto block = make_node(IrKind::Block, list);
        if (!emit_member_ctor_call(*block, elem->class_def, *object, list, /*check_access=*/true, false,
                                   NsdmiMode::CtorOwned)) return;
        array_new.callee = ctor;
        array_new.var_ref = at;
        array_new.children.push_back(std::move(block));
        return;
    }
    auto call = make_node(IrKind::Call, src);
    call->callee = ctor;
    call->type = module_->types.void_t();
    call->children.push_back(to_rvalue(std::move(ref)));
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(call));
    array_new.var_ref = at;
    array_new.children.push_back(with_ctor_default_args(std::move(stmt), src));
}

void Lowerer::emit_value_init_store(IrNode& block, Class* cls,
                                    const IrNode& lvalue, const Node& src) {
    // Value-initialisation's zero step only: the default member
    // initialisers the storage build applied keep their values (#2300 T7c
    // review: a value-initialising `Construct` here evaluated them again).
    if (!cls) return;
    IrNodePtr dst = clone_lvalue_ir(lvalue, src);
    if (!dst) return;
    emit_zero_fill(block, std::move(dst), src);
}

void Lowerer::emit_zero_fill(IrNode& block, IrNodePtr lvalue, const Node& src,
                             int mode) {
    if (!lvalue) return;
    auto z = make_node(IrKind::ZeroFill, src);
    z->int_value = mode;
    z->children.push_back(std::move(lvalue));
    block.children.push_back(std::move(z));
}

IrNodePtr Lowerer::clone_lvalue_ir(const IrNode& n, const Node& src) {
    auto out = make_node(n.kind, src);
    // #477 — whole payload in one assignment (copy_ir_payload, ir.h);
    // the clone belongs to the NEW site, so keep make_node's
    // start_loc / ast_back stamps rather than the original's.
    const SourceLocation clone_loc = out->start_loc;
    const std::uint32_t clone_tu = out->tu_index;   // #951: one fact with the loc
    const ::Node* clone_back = out->ast_back;
    copy_ir_payload(*out, n);
    out->start_loc = clone_loc;
    out->tu_index = clone_tu;
    out->ast_back = clone_back;
    for (const auto& c : n.children) {
        if (c) out->children.push_back(clone_lvalue_ir(*c, src));
    }
    return out;
}

// #2431 — see lower_internal.h. The block route default-initialises the
// variable FIRST (its storage build applies every default member
// initializer) and then stores the list's elements: a supplied member's
// initializer ran for nothing (`H h{5}` with `int a = mk();`), an
// unsupplied scalar one ran twice (the storage build, then #910's
// re-emitted assign), and a class-typed one whose class has a
// constructor ran nowhere. The prvalue `Construct` has none of that:
// `assemble_construct` builds each element once, at its offset in the
// variable (the lend `own_declared_object` sets up). The order is the
// prvalue route's own (lower_call.cpp: `lower_class_construct`, then the
// block only on a decline), so the two spellings stay one initialisation.
IrNodePtr Lowerer::build_declared_aggregate_init(const Node& var_decl_ast,
                                                 Variable* v_ptr,
                                                 const Node& args_holder) {
    Class* cls = v_ptr && v_ptr->type ? v_ptr->type->class_def : nullptr;
    if (!cls) return nullptr;
    // A class proved NOT an aggregate (a user-declared constructor, …)
    // reaches here only when no constructor claimed the initializer: the
    // block route's refusal (`nonaggregate_refusal_reason`) is the
    // answer, never a member-wise `Construct` (`X x(closure)` with only
    // `X(int)` ran).
    if (cls->aggregate_verdict
        > static_cast<signed char>(semantics::AggregateVerdict::Aggregate))
        return build_class_brace_init_block(var_decl_ast, v_ptr, args_holder);
    // The temporaries of a `Construct` that is not used are never built.
    FullExprFrame tried(*this, FrameKind::Speculative);
    IrNodePtr built = lower_class_construct(args_holder, cls, v_ptr->type);
    if (built) tried.commit();
    else tried.drop();
    if (built) {
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = v_ptr;
        if (built->kind == IrKind::Placeholder) {
            vd->children.push_back(std::move(built));
            return vd;
        }
        // The same funnel and progress mark as the generic tail gives
        // `A a = A{1};` (lower_var_decl): an elided / constructed
        // initializer runs a constructor into `v`.
        OwnedValue owned = own_declared_object(std::move(built), v_ptr, args_holder);
        if (owned.decision() == OwnDecision::Constructed
            || owned.decision() == OwnDecision::Elided)
            mark_ctor_progress(*vd, v_ptr, 0);
        vd->children.push_back(to_rvalue(owned.release()));
        return vd;
    }
    return build_class_brace_init_block(var_decl_ast, v_ptr, args_holder);
}

IrNodePtr Lowerer::build_class_brace_init_block(const Node& var_decl_ast,
                                         Variable* v_ptr,
                                         const Node& init_list) {
    Class* cls = v_ptr->type ? v_ptr->type->class_def : nullptr;
    if (!cls) return nullptr;

    auto block = make_node(IrKind::Block, var_decl_ast);
    block->type = nullptr;

    // 1) Bare VarDecl for the local — interp's default_value will
    // construct the class instance.
    auto vd_node = make_node(IrKind::VarDecl, var_decl_ast);
    vd_node->var_ref = v_ptr;
    // #2300 T7c — member-wise zeroed storage (`bool_value`, as an array's
    // brace list, T7b): a member the list does not reach and that has no
    // default member initializer is value-initialised ([dcl.init.aggr]/5),
    // i.e. zero — a class object in bytes otherwise starts uninitialised,
    // as a default-initialised one must. Its PADDING stays uninitialised:
    // aggregate initialisation is not zero-initialisation (review r1).
    vd_node->bool_value = true;
    IrNode* vd_raw = vd_node.get();
    block->children.push_back(std::move(vd_node));

    // 2) Per-member Assigns against the local's own lvalue.
    auto base = make_node(IrKind::VarRef, var_decl_ast);
    base->var_ref = v_ptr;
    base->type = v_ptr->type;
    bool sibling_covered = false;
    // #3173 — the list's `NsdmiInit`s assume the `CtorOwned` storage
    // build below; withdrawn when it ends up evaluating the initialisers
    // itself (not every sibling slot covered).
    std::vector<const IrNode*> emitted;
    std::vector<const IrNode*>* saved_sink = aggr_nsdmi_emitted_;
    aggr_nsdmi_emitted_ = &emitted;
    const bool outer_unbuilt = std::exchange(base_elements_unbuilt_, false);
    const bool ok = emit_class_aggregate_assigns(
        *block, cls, *base, init_list, &sibling_covered, false,
        NsdmiMode::CtorOwned);
    aggr_nsdmi_emitted_ = saved_sink;
    base_elements_unbuilt_ = outer_unbuilt;
    if (!ok) return nullptr;
    // #704 — only when EVERY sibling-reading slot was either supplied
    // by the list or got its re-emit assign may the storage build
    // skip the eager evaluation; a partially covered class keeps
    // today's evaluate-twice behaviour over a silently zeroed field.
    if (sibling_covered) {
        vd_raw->ctor_init_storage = true;
    } else if (!emitted.empty()) {
        std::vector<IrNodePtr> kept;
        for (IrNodePtr& k : block->children) {
            if (std::find(emitted.begin(), emitted.end(), k.get())
                == emitted.end())
                kept.push_back(std::move(k));
        }
        block->children = std::move(kept);
    }
    ladder_aggregate_init(*block, 1, v_ptr, var_decl_ast);
    return block;
}

// #1369 / #1174 — see lower_internal.h. [except.ctor]/3 + [dcl.init.aggr]
// (C++23 [dcl.init.aggr]/9): when an element's initialization exits by
// an exception, the elements already initialized are destroyed, last
// first — and the aggregate itself, never fully constructed, is not
// ([except.ctor]/2). Before this the declared object's scope-exit
// destructor ran unguarded over the whole object: `Two t{T(1), T(99)}`
// destroyed `a` and the never-built `b`.
//
// The ladder is pure IR, like the constructor's (#764,
// `wrap_ctors_for_subobject_unwind`): which elements are live is
// encoded in WHERE the throw came from, so it needs no runtime
// bookkeeping and a loop's second turn cannot see the first turn's
// elements. Each statement's target is read off the lvalue it
// initialises — an `Assign` to it, a constructor `Call` on its address,
// or an `NsdmiInit` through the `__aggr_nsdmi_this_` pointer the
// statement before it set — as a path of member / element steps from
// `v`. Statements are grouped by the path's first step; a group whose
// statements reach deeper (a nested aggregate decomposed member-wise,
// an array element by element) is laddered recursively and, once
// complete, destroyed whole: through its complete destructor (a member
// is a most-derived object; a base with no virtual base destroys
// exactly what its base-object destructor would), or element-wise, last
// first, for an array.
// A base subobject is an element like a member, destroyed whole through
// its destructor. Anything else — a statement with no recognised target,
// a target that is a base class's flattened member, a union member or
// under a virtual base, a group that is not contiguous — leaves the block
// as it was.
bool Lowerer::ladder_aggregate_init(IrNode& block, std::size_t first,
                                    Variable* v, const Node& src,
                                    bool element_marks, const IrNode* root) {
    // `v` is a class object, or (#1145) an array whose elements the
    // statements build one by one; or `root` is the class lvalue a
    // mem-initializer builds (C03 r2).
    if (root ? (v || !root->type
                || !((root->type->kind == TypeKind::Struct
                      && root->type->class_def)
                     || root->type->kind == TypeKind::Array))
             : (!v || !v->type
                || !((v->type->kind == TypeKind::Struct && v->type->class_def)
                     || v->type->kind == TypeKind::Array))) {
        return false;
    }
    if (first > block.children.size()) return false;
    // Is `lv` the very lvalue `root` (`this->p`: the same member steps
    // over the same `*this`)?
    std::function<bool(const IrNode*, const IrNode*)> same_lv;
    same_lv = [&](const IrNode* a, const IrNode* b) -> bool {
        if (!a || !b || a->kind != b->kind
            || a->children.size() != b->children.size()) return false;
        switch (a->kind) {
        case IrKind::VarRef:
            return a->var_ref && a->var_ref == b->var_ref;
        case IrKind::IntConst:
            return a->int_value == b->int_value;
        case IrKind::FieldAccess:
            if (a->class_ref != b->class_ref
                || a->field_index != b->field_index) return false;
            break;
        case IrKind::UnaryOp:
            if (a->un_op != b->un_op) return false;
            break;
        case IrKind::Subscript:
        case IrKind::LValueToRValue:
            break;
        default:
            return false;
        }
        for (std::size_t i = 0; i < a->children.size(); ++i)
            if (!same_lv(a->children[i].get(), b->children[i].get()))
                return false;
        return true;
    };
    struct Step { const IrNode* lv; };   // the lvalue AT this depth
    struct Entry { IrNodePtr stmt; std::vector<Step> path; bool neutral; };
    // The path of lvalue `lv` from `v`, outermost step first.
    // `ptr_paths`: the path each `__aggr_nsdmi_this_` pointer was set to.
    std::map<const Variable*, std::vector<Step>> ptr_paths;
    auto path_of = [&](const IrNode* lv, std::vector<Step>& out) -> bool {
        std::vector<Step> rev;
        while (lv) {
            if (root && same_lv(lv, root)) break;
            if (lv->kind == IrKind::FieldAccess && lv->children.size() == 1
                && lv->children[0] && lv->class_ref) {
                const Class* c = lv->class_ref;
                const std::size_t fi = lv->field_index;
                if (fi >= c->fields.size()) return false;
                // A direct non-virtual BASE slot is an element of its own
                // ([dcl.init.aggr]/2: the direct bases come first), its
                // `fields` entry filed with the base itself as the origin;
                // any other non-own entry is a base's flattened member. A
                // virtual base anywhere keeps the block as it was.
                if (fi < c->field_origin.size() && c->field_origin[fi] != c) {
                    const Class* o = c->field_origin[fi];
                    const TypePtr& ft = c->fields[fi].type;
                    if (!o || !ft || ft->kind != TypeKind::Struct
                        || ft->class_def != o || !c->virtual_subobjects.empty()
                        || !o->virtual_subobjects.empty()) {
                        return false;
                    }
                }
                if (fi < c->field_union_rep.size() && c->field_union_rep[fi] >= 0)
                    return false;   // a union member
                rev.push_back({lv});
                lv = lv->children[0].get();
                continue;
            }
            if (lv->kind == IrKind::Subscript && lv->children.size() == 2
                && lv->children[0] && lv->children[1]
                && lv->children[1]->kind == IrKind::IntConst
                && lv->children[1]->int_value >= 0) {
                rev.push_back({lv});
                lv = lv->children[0].get();
                continue;
            }
            break;
        }
        if (root ? !same_lv(lv, root)
                 : (!lv || lv->kind != IrKind::VarRef || lv->var_ref != v))
            return false;
        out.assign(rev.rbegin(), rev.rend());
        return true;
    };
    std::vector<Entry> entries;
    for (std::size_t i = first; i < block.children.size(); ++i) {
        IrNode* s = block.children[i].get();
        if (!s) return false;
        Entry e{nullptr, {}, false};
        if (s->kind == IrKind::NsdmiInit) {
            auto it = ptr_paths.find(s->var_ref);
            const Class* c = s->class_ref;
            if (it == ptr_paths.end() || !c || s->field_index >= c->fields.size())
                return false;
            // The member itself: not a base's, not a union's (as above).
            if (s->field_index < c->field_origin.size()
                && c->field_origin[s->field_index] != c) return false;
            if (s->field_index < c->field_union_rep.size()
                && c->field_union_rep[s->field_index] >= 0) return false;
            e.path = it->second;
            // A synthetic step: the NsdmiInit node stands for the member
            // lvalue; it is only compared by (class, index) below and
            // never cloned, since a member an `NsdmiInit` builds is
            // destroyed through the group of its enclosing object.
            e.path.push_back({s});
            entries.push_back(std::move(e));
            continue;
        }
        if (s->kind != IrKind::ExprStmt || s->children.size() != 1
            || !s->children[0]) {
            return false;
        }
        const IrNode& x = *s->children[0];
        const IrNode* lv = nullptr;
        if (x.kind == IrKind::Assign && x.children.size() == 2 && x.children[0]) {
            lv = x.children[0].get();
            // `__aggr_nsdmi_this_ = &<lvalue>` (#3173): no element of
            // `v`, but it names the object the next `NsdmiInit` builds in.
            if (lv->kind == IrKind::VarRef && lv->var_ref != v) {
                const IrNode* r = x.children[1].get();
                std::vector<Step> p;
                if (r && r->kind == IrKind::UnaryOp && r->un_op == UnOp::AddrOf
                    && r->children.size() == 1
                    && path_of(r->children[0].get(), p)) {
                    ptr_paths[lv->var_ref] = std::move(p);
                    e.neutral = true;
                    entries.push_back(std::move(e));
                    continue;
                }
                return false;
            }
        } else if (x.kind == IrKind::Call && x.callee
                   && x.callee->is_constructor && !x.children.empty()
                   && x.children[0] && x.children[0]->kind == IrKind::UnaryOp
                   && x.children[0]->un_op == UnOp::AddrOf
                   && x.children[0]->children.size() == 1) {
            lv = x.children[0]->children[0].get();
        }
        if (!lv || !path_of(lv, e.path) || e.path.empty()) return false;
        entries.push_back(std::move(e));
    }
    // Same step at one depth: the same member of the same class, or the
    // same element index.
    auto same_step = [](const IrNode* a, const IrNode* b) {
        auto key = [](const IrNode* n, const Class*& c, std::int64_t& k) {
            if (n->kind == IrKind::Subscript) {
                c = nullptr; k = n->children[1]->int_value; return;
            }
            c = n->class_ref; k = n->field_index;
        };
        const Class* ca; const Class* cb; std::int64_t ka, kb;
        key(a, ca, ka); key(b, cb, kb);
        return ca == cb && ka == kb;
    };
    // The destruction of the subobject the lvalue `lv` names, or null
    // when destroying it runs nothing.
    auto destroy = [&](const IrNode& lv) -> IrNodePtr {
        TypePtr t = lv.type;
        if (!t) return nullptr;
        if (t->kind == TypeKind::Array) {
            if (!array_element_needs_dtor_call(t)) return nullptr;
            auto seq = make_node(IrKind::Block, src);
            emit_array_dtor_calls(*seq, lv, t, src, nullptr, 0);
            if (seq->children.empty()) return nullptr;
            return seq;
        }
        if (t->kind != TypeKind::Struct || !t->class_def) return nullptr;
        if (!class_needs_destruction(t->class_def)) return nullptr;
        Function* d = find_dtor(t->class_def);
        if (!d) return nullptr;
        return build_complete_destruction(
            t->class_def, t, d, [&]() { return clone_lvalue_ir(lv, src); },
            src);
    };
    // The member lvalue an `NsdmiInit` step builds: `encl` (the
    // enclosing object's lvalue, null for `v` itself) `.` its member.
    auto nsdmi_member_lv = [&](const IrNode* encl, const IrNode& ni) {
        auto fa = make_node(IrKind::FieldAccess, src);
        fa->class_ref = ni.class_ref;
        fa->field_index = ni.field_index;
        fa->type = ni.class_ref->fields[ni.field_index].type;
        if (encl) {
            fa->children.push_back(clone_lvalue_ir(*encl, src));
        } else if (root) {
            fa->children.push_back(clone_lvalue_ir(*root, src));
        } else {
            auto vr = make_node(IrKind::VarRef, src);
            vr->var_ref = v;
            vr->type = v->type;
            fa->children.push_back(std::move(vr));
        }
        return fa;
    };
    // Group `es` at `depth`: a neutral statement joins the group after
    // it; trailing neutral statements belong to no group.
    struct Group { std::vector<Entry*> es; const IrNode* lv = nullptr; };
    auto group = [&](const std::vector<Entry*>& es, std::size_t depth,
                     std::vector<Group>& groups,
                     std::vector<Entry*>& trailing) -> bool {
        std::vector<Entry*> pending;
        for (Entry* e : es) {
            if (e->neutral) { pending.push_back(e); continue; }
            if (e->path.size() <= depth) return false;
            const IrNode* step = e->path[depth].lv;
            if (groups.empty() || !same_step(groups.back().lv, step)) {
                for (const Group& g : groups)
                    if (same_step(g.lv, step)) return false;   // not contiguous
                groups.push_back({});
                groups.back().lv = step;
            }
            for (Entry* p : pending) groups.back().es.push_back(p);
            pending.clear();
            groups.back().es.push_back(e);
        }
        trailing = std::move(pending);
        return true;
    };
    // Does `g` build its subobject whole (true) or member-wise / element-
    // wise (false)? A mix is refused.
    auto whole_of = [&](const Group& g, std::size_t depth, bool& whole) {
        bool w = false, deeper = false;
        for (const Entry* e : g.es) {
            if (e->neutral) continue;
            (e->path.size() == depth + 1 ? w : deeper) = true;
        }
        whole = w;
        return !(w && deeper);
    };
    // Validate the whole shape before touching a statement.
    std::function<bool(const std::vector<Entry*>&, std::size_t)> check;
    check = [&](const std::vector<Entry*>& es, std::size_t depth) {
        std::vector<Group> groups;
        std::vector<Entry*> trailing;
        if (!group(es, depth, groups, trailing)) return false;
        for (const Group& g : groups) {
            bool whole = false;
            if (!whole_of(g, depth, whole)) return false;
            if (!whole && g.lv->kind == IrKind::NsdmiInit) return false;
            if (!whole && !check(g.es, depth + 1)) return false;
        }
        return true;
    };
    std::vector<Entry*> all;
    for (Entry& e : entries) all.push_back(&e);
    if (!check(all, 0)) return false;
    // Ladder `es` at `depth`; returns the statements in order, each
    // destructible group's successors nested in the `Try` its handler
    // guards. `encl`: the lvalue of the object this level builds (null
    // at depth 0: `v`).
    // `chain`: this level's groups are elements of an automatic array
    // under `element_marks` (still inside its Subscript chain).
    std::vector<IrNodePtr> synth_lvs;   // the lvalues of statement-less groups
    std::function<std::vector<IrNodePtr>(const std::vector<Entry*>&,
                                         std::size_t, const IrNode*, bool)> level;
    level = [&](const std::vector<Entry*>& es, std::size_t depth,
                const IrNode* encl, bool chain) -> std::vector<IrNodePtr> {
        std::vector<Group> groups;
        std::vector<Entry*> trailing;
        group(es, depth, groups, trailing);
        // C03 r2 — a direct base no statement builds (`D1 d{{}, T(1),
        // T(99)}` with an empty `struct EB { ~EB(); }`: nothing to run)
        // is still an element built in its place ([dcl.init.aggr]/2: the
        // bases first, in order), so it gets a group of its own, with no
        // statement — its handler destroys it when a later element throws.
        const Class* here = nullptr;
        {
            const TypePtr& ht = encl ? encl->type
                              : root ? root->type : v->type;
            if (ht && ht->kind == TypeKind::Struct) here = ht->class_def;
        }
        if (here && here->virtual_subobjects.empty()) {
            for (std::size_t fi = 0; fi < here->fields.size()
                                     && fi < here->field_origin.size(); ++fi) {
                const Class* o = here->field_origin[fi];
                const TypePtr& ft = here->fields[fi].type;
                if (o == here || !o || !ft || ft->kind != TypeKind::Struct
                    || ft->class_def != o || !o->virtual_subobjects.empty()
                    || !class_needs_destruction(ft->class_def)) continue;
                if (fi < here->field_union_rep.size()
                    && here->field_union_rep[fi] >= 0) continue;
                std::size_t at = groups.size();
                bool seen = false;
                for (std::size_t gi = 0; gi < groups.size(); ++gi) {
                    const IrNode* l = groups[gi].lv;
                    if (l->kind == IrKind::Subscript || l->class_ref != here)
                        continue;
                    if (static_cast<std::size_t>(l->field_index) == fi)
                        seen = true;
                    else if (static_cast<std::size_t>(l->field_index) > fi
                             && at == groups.size())
                        at = gi;
                }
                if (seen) continue;
                auto fa = make_node(IrKind::FieldAccess, src);
                fa->class_ref = const_cast<Class*>(here);
                fa->field_index = static_cast<std::uint32_t>(fi);
                fa->type = ft;
                if (encl) {
                    fa->children.push_back(clone_lvalue_ir(*encl, src));
                } else if (root) {
                    fa->children.push_back(clone_lvalue_ir(*root, src));
                } else {
                    auto vr = make_node(IrKind::VarRef, src);
                    vr->var_ref = v;
                    vr->type = v->type;
                    fa->children.push_back(std::move(vr));
                }
                Group sg;
                sg.lv = fa.get();
                synth_lvs.push_back(std::move(fa));
                groups.insert(groups.begin() + static_cast<std::ptrdiff_t>(at),
                              std::move(sg));
            }
        }
        // Built innermost-out: a group's handler covers every later one.
        std::vector<IrNodePtr> tail;
        for (Entry* p : trailing) tail.push_back(std::move(p->stmt));
        for (std::size_t gi = groups.size(); gi-- > 0;) {
            const Group& g = groups[gi];
            bool whole = false;
            whole_of(g, depth, whole);
            const bool elem = chain && g.lv->kind == IrKind::Subscript;
            std::vector<IrNodePtr> mine;
            if (g.es.empty()) {
                // A base no statement builds (above): nothing to run.
            } else if (whole) {
                for (Entry* e : g.es) mine.push_back(std::move(e->stmt));
            } else {
                mine = level(g.es, depth + 1, g.lv,
                             elem && g.lv->type
                                 && g.lv->type->kind == TypeKind::Array);
            }
            if (elem) {
                // An automatic array's element: no handler — the scope-
                // exit destruction, guarded on this element's mark, is
                // what destroys it once it is complete.
                std::size_t flat = 0;
                const TypePtr& et = g.lv->type;
                bool marked = true;   // a ctor-call element carries one (#705)
                if (!v) {
                    // `root`, an array MEMBER (`: ps{{T(1), T(2)}, …}`):
                    // the constructor's element ladder (#3171,
                    // `collect_member_element_inits`) marks the ONE
                    // statement that completes each element. An element
                    // built member by member gets one: `&this->ps[i];`,
                    // evaluated for nothing once its last member is built.
                    if (et && et->kind == TypeKind::Struct && et->class_def
                        && class_needs_destruction(et->class_def)
                        && !(whole && mine.size() == 1)) {
                        auto addr = make_node(IrKind::UnaryOp, src);
                        addr->un_op = UnOp::AddrOf;
                        addr->type = module_->types.pointer_to(et);
                        addr->children.push_back(clone_lvalue_ir(*g.lv, src));
                        auto done = make_node(IrKind::ExprStmt, src);
                        done->children.push_back(std::move(addr));
                        mine.push_back(std::move(done));
                    }
                } else if (et && et->kind == TypeKind::Struct && et->class_def
                    && class_needs_destruction(et->class_def)
                    && array_lvalue_flat_index(*g.lv, flat)) {
                    marked = false;
                    for (const auto& st : mine)
                        if (st && st->ctor_progress_var == v
                            && !st->ctor_progress_guard
                            && st->ctor_progress_index == static_cast<int>(flat))
                            marked = true;
                }
                if (!marked) {
                    auto zero = make_node(IrKind::IntConst, src);
                    zero->int_value = 0;
                    zero->type = module_->types.int_t(::target::IntKind::Int);
                    auto mark = make_node(IrKind::ExprStmt, src);
                    mark->children.push_back(std::move(zero));
                    mark_ctor_progress(*mark, v, flat);
                    mine.push_back(std::move(mark));
                }
                for (auto& t : tail) mine.push_back(std::move(t));
                tail = std::move(mine);
                continue;
            }
            IrNodePtr d;
            if (g.lv->kind == IrKind::NsdmiInit) {
                IrNodePtr lv = nsdmi_member_lv(encl, *g.lv);
                d = destroy(*lv);
            } else {
                d = destroy(*g.lv);
            }
            if (d && !tail.empty()) {
                auto body = make_node(IrKind::Block, src);
                body->children = std::move(tail);
                auto handler_body = make_node(IrKind::Block, src);
                handler_body->children.push_back(std::move(d));
                // The exception goes on: the next cleanup out destroys the
                // elements before.
                tail.clear();
                tail.push_back(guard_with_unwind_cleanup(
                    std::move(body), std::move(handler_body), src));
            }
            for (auto& t : tail) mine.push_back(std::move(t));
            tail = std::move(mine);
        }
        return tail;
    };
    for (std::size_t i = first; i < block.children.size(); ++i)
        entries[i - first].stmt = std::move(block.children[i]);
    std::vector<IrNodePtr> out =
        level(all, 0, nullptr,
              element_marks
                  && (v ? v->type : root->type)->kind == TypeKind::Array);
    block.children.resize(first);
    for (auto& s : out) block.children.push_back(std::move(s));
    if (!v) return true;   // `root`: the constructor's ladder owns it now
    // [except.ctor]/2 (#696): `v` is a constructed object once the last
    // element is; its scope-exit destructor is guarded on this mark. (An
    // array's elements carry marks of their own.)
    Class* cls = v->type->kind == TypeKind::Struct ? v->type->class_def : nullptr;
    if (cls && class_needs_destruction(cls)) {
        auto zero = make_node(IrKind::IntConst, src);
        zero->int_value = 0;
        zero->type = module_->types.int_t(::target::IntKind::Int);
        auto mark = make_node(IrKind::ExprStmt, src);
        mark->children.push_back(std::move(zero));
        mark_ctor_progress(*mark, v, 0);
        block.children.push_back(std::move(mark));
    }
    return true;
}

// Copy-initialise ONE subobject through its own constructor:
//
//   ExprStmt(Call(ctor, AddrOf(<member lvalue>), args…))
//
// The enclosing `VarDecl` has already default-initialised the whole
// object, so the member's storage exists and only needs the ctor run
// over it — the same shape `build_class_ctor_call_block` emits for a
// base subobject, with a `FieldAccess` / `Subscript` lvalue in place
// of the whole-variable `VarRef`.
bool Lowerer::emit_member_ctor_call(IrNode& block, Class* member_cls,
                                    const IrNode& member_lvalue,
                                    const Node& init_list,
                                    bool check_access, bool default_init, NsdmiMode storage) {
    if (!member_cls) return false;
    // Designators name the MEMBER's fields, i.e. aggregate semantics;
    // a class with a user-declared ctor is not an aggregate, so this
    // shape is ill-formed rather than something to route into a call.
    for (const auto& c : init_list.children) {
        if (c && c->kind == NodeKind::DesignatedInit) return false;
    }
    // `{}` on an aggregate whose implicit default constructor leaves a member
    // alone: element by element.
    if (init_list.children.empty() && !default_init && !empty_list_extends_temps(member_cls)
        && empty_list_builds_elements(member_cls))
        return emit_class_aggregate_assigns(block, member_cls, member_lvalue, init_list);
    // So is one whose storage has none of the default member initializers
    // inside its members: that constructor applies only those of its class.
    if (init_list.children.empty() && !default_init && storage == NsdmiMode::None && member_cls->is_aggregate()
        && !empty_list_extends_temps(member_cls))
        for (std::size_t i = 0; i < member_cls->fields.size(); ++i)
            if (!(i < member_cls->field_init_ast.size() && member_cls->field_init_ast[i])
                && storage_applies_any_initializer(member_cls->fields[i].type))
                return emit_class_aggregate_assigns(block, member_cls, member_lvalue, init_list,
                                                    nullptr, false, storage);
    // #932, [over.match.list]/1 phase 1 — a ctor taking
    // `initializer_list<E>` is considered BEFORE the rest of the
    // overload set, so it has to be tried before the arity-ranked
    // `pick_constructor` below. This is the sixth spelling of
    // list-initialisation and the only one that never asked
    // `select_il_ctor`: `std::vector<std::vector<int>> g =
    // {{1,2},{3}}` reached here for each inner element and matched
    // `vector(size_type, const T&)` by arity, so `{1,2}` became a
    // one-element vector holding 2. Same block shape the call-argument
    // spelling uses (`build_il_call_arg_block`), with this slot's
    // lvalue as the ctor's `this`. Falling THROUGH on a failed build
    // is deliberate: it leaves the shape on the pre-#932 path rather
    // than failing the whole aggregate.
    //
    // #1251 — this is also the site the same bug came back at when the
    // NSDMI route started building its backing array here: the
    // predicate below used to refuse whenever there was no enclosing
    // `current_fn_`, which is exactly how a default member initializer
    // is lowered, so `struct N { std::vector<std::vector<int>>
    // v_{{1, 2}, {3}}; };` lost phase 1 on its INNER element. Nothing
    // in this builder needs a function — `build_il_call_arg_block`
    // parks its slots with the module when there is none — so the
    // predicate stopped asking.
    {
        Class* il_cls = nullptr;
        Function* il_ctor = select_il_ctor(member_cls, init_list,
                                           /*arg_types=*/nullptr, il_cls);
        if (il_ctor && check_access) {
            report_inaccessible_ctor_pick(init_list, *il_ctor, member_cls);
        }
        if (il_ctor) {
            TypePtr il_type = module_->types.struct_of(il_cls);
            if (IrNodePtr il_arg = build_il_call_arg_block(init_list,
                                                           il_type)) {
                TypePtr obj_t = module_->types.struct_of(member_cls);
                auto this_addr = make_node(IrKind::UnaryOp, init_list);
                this_addr->un_op = UnOp::AddrOf;
                this_addr->type = module_->types.pointer_to(obj_t);
                this_addr->children.push_back(
                    clone_lvalue_ir(member_lvalue, init_list));
                auto call = make_node(IrKind::Call, init_list);
                call->callee = il_ctor;
                call->type = il_ctor->return_type;
                call->children.push_back(std::move(this_addr));
                call->children.push_back(pass_list_object(std::move(il_arg), *il_ctor, init_list));
                append_ctor_default_args(*call, *il_ctor, 1);
                auto stmt = make_node(IrKind::ExprStmt, init_list);
                stmt->children.push_back(std::move(call));
                block.children.push_back(std::move(stmt));
                return true;
            }
        }
    }
    // Lower the args once, un-decayed, so they can both rank the
    // candidate ctors and be reused as the call's arguments — same
    // order of operations as `build_class_ctor_call_block`.
    std::vector<IrNodePtr> arg_irs;
    std::vector<TypePtr>   arg_types;
    std::vector<const Node*> arg_asts;
    for (const auto& c : init_list.children) {
        if (!c) continue;
        const bool braced_arg = is_deferred_brace_arg(*c);
        IrNodePtr ir = braced_arg ? nullptr : lower_expr(*c);
        if (!ir && !braced_arg) return false;
        arg_types.push_back(ir ? ctor_pick_arg_type(*c, ir->type, member_proof_of(ir.get(), *c)) : nullptr);
        arg_asts.push_back(c.get());
        arg_irs.push_back(std::move(ir));
    }
    // #2458 — a COMPLETE object (`check_access`: a member, an aggregate's
    // member or an array element, never a base subobject) initialised
    // from a prvalue of its own class is that prvalue's result object
    // ([dcl.init.general]/16.6.1): `: s{S(2)}` and the array element
    // `S(S(1))` ran the move constructor on a temporary. The member's
    // constructing store, as the parenthesised mem-initializer's
    // (lower_bodies.cpp); a `[[no_unique_address]]` member may overlap
    // and keeps the constructor.
    const bool overlapping_member =
        member_lvalue.kind == IrKind::FieldAccess && member_lvalue.class_ref
        && member_lvalue.field_index < member_lvalue.class_ref->fields.size()
        && member_lvalue.class_ref->fields[member_lvalue.field_index]
               .no_unique_address;
    if (check_access && !overlapping_member && arg_asts.size() == 1
        && arg_asts[0] && same_class_prvalue(arg_irs, member_cls)) {
        TypePtr obj_t = module_->types.struct_of(member_cls);
        auto assign = make_node(IrKind::Assign, init_list);
        assign->type = obj_t;
        assign->children.push_back(clone_lvalue_ir(member_lvalue, init_list));
        assign->children.push_back(
            own_into(std::move(arg_irs[0]), obj_t, *arg_asts[0],
                     ConsumerKind::AssignRhs, SlotPolicy::ConsumerOwns)
                .as_value(*this, *arg_asts[0]));
        auto stmt = make_node(IrKind::ExprStmt, init_list);
        stmt->children.push_back(std::move(assign));
        block.children.push_back(std::move(stmt));
        return true;
    }
    // The selector every other spelling of the initialisation asks. A braced
    // argument is built against the chosen parameter below.
    const InitCtorPick pick = select_init_ctor(member_cls, arg_types, arg_irs, init_list,
                                               init_list, ConvInit::Direct,
                                               /*forwarding_tiebreak=*/true, check_access);
    Function* const ctor = pick.ctor;
    const bool ctor_needs_conversion = pick.needs_conversion;
    if (!ctor) return false;
    if (check_access) {
        report_inaccessible_ctor_pick(init_list, *ctor, member_cls);
        report_ambiguous_inherited_ctor_pick(init_list, *ctor, arg_types.size());
    }
    // Declared-only (`C();`) and body-less defaulted ctors have no
    // executable body — bail so the caller falls back. A `CtorDef`
    // with real source IS callable even though `ctor->body` is still
    // null HERE: class-template members queue their body-lowering
    // job lazily (on first use), which for a member reached only
    // through this synthesized nested-init path can land LATER in
    // `pending_bodies_` than the caller's own job — `ctor->body` gets
    // filled before the interpreter ever runs, just not yet at this
    // point in lowering (#564). Mirrors `build_class_ctor_call_block`.
    if (!ctor->ast_back) return false;
    {
        const Node& cb = *ctor->ast_back;
        if ((cb.kind == NodeKind::CtorDecl || cb.is_defaulted)
            && !ctor->body) {
            return false;
        }
    }

    TypePtr obj_type = module_->types.struct_of(member_cls);
    auto addr = make_node(IrKind::UnaryOp, init_list);
    addr->un_op = UnOp::AddrOf;
    addr->type = module_->types.pointer_to(obj_type);
    addr->children.push_back(clone_lvalue_ir(member_lvalue, init_list));

    auto call = make_node(IrKind::Call, init_list);
    call->callee = ctor;
    call->type = ctor->return_type;
    call->children.push_back(std::move(addr));
    build_deferred_brace_args(arg_irs, arg_asts, *ctor);
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        TypePtr param_type = nullptr;
        const std::size_t pidx = i + 1;  // +1 for synth `this`
        if (pidx < ctor->params.size()) {
            const Variable* p = ctor->params[pidx].get();
            if (p) param_type = p->type;
        }
        if (!arg_irs[i]) return false;
        if (ctor_needs_conversion) {                      // #1920
            convert_arg_for_udc_ctor(arg_irs[i], param_type, init_list,
                                     arg_asts[i], ctor, pidx);
        }
        // D3 (lower_byval.cpp) — one funnel. `bind_ref` /
        // `slice_to_base_subobject` + `copy_construct_by_value_arg` +
        // `to_rvalue` (#643) are all inside `pass_arg`, which also
        // gives a by-value class parameter its D2 caller-owned temp.
        const Node& asrc = arg_asts[i] ? *arg_asts[i] : init_list;
        call->children.push_back(
            pass_arg(std::move(arg_irs[i]), param_type, asrc, InitCategory::AsWritten, ctor, pidx));
    }
    append_ctor_default_args(*call, *ctor, arg_irs.size());

    auto stmt = make_node(IrKind::ExprStmt, init_list);
    stmt->children.push_back(std::move(call));
    block.children.push_back(std::move(stmt));
    return true;
}

bool Lowerer::rebind_minit_receiver(IrNodePtr& n, const Variable* self,
                                    const IrNode& base_lvalue,
                                    const Node& src) {
    if (!n) return true;
    // `synthesize_this_field_access` builds `FieldAccess(Deref(VarRef(
    // this)))`; some paths wrap the pointer read in an explicit
    // `LValueToRValue`. Both spell "the object under construction".
    if (n->kind == IrKind::UnaryOp && n->un_op == UnOp::Deref
        && n->children.size() == 1 && n->children[0]) {
        const IrNode* inner = n->children[0].get();
        if (inner->kind == IrKind::LValueToRValue
            && inner->children.size() == 1 && inner->children[0]) {
            inner = inner->children[0].get();
        }
        if (inner->kind == IrKind::VarRef && inner->var_ref == self) {
            n = clone_lvalue_ir(base_lvalue, src);
            return true;
        }
    }
    // A surviving mention of the receiver in any other shape (taking
    // its address, passing `this` to a member call, …) has no meaning
    // in this frame — bail instead of emitting a read of an
    // undeclared variable.
    if (n->var_ref == self) return false;
    for (auto& c : n->children) {
        if (!rebind_minit_receiver(c, self, base_lvalue, src)) return false;
    }
    return true;
}

bool Lowerer::member_storage_ctor_owned(const Class* k) {
    return member_ctor_owns_nsdmi(k);
}

NsdmiMode Lowerer::member_storage_mode(const Class* cls, std::size_t fi, NsdmiMode mode) {
    if (mode == NsdmiMode::None) return mode;
    if (fi < cls->field_init_ast.size() && cls->field_init_ast[fi])
        return own_initializer_left_out(cls, mode) ? NsdmiMode::None : NsdmiMode::Eager;
    // (A base subobject has the mode of the whole object.)
    if (mode == NsdmiMode::Eager || (fi < cls->field_origin.size() && cls->field_origin[fi] != cls)) return mode;
    TypePtr t = cls->fields[fi].type;
    const bool skips = t && t->kind == TypeKind::Array
        ? cls->array_field_owned_by_ctor(fi)
        : t && t->kind == TypeKind::Struct && member_storage_ctor_owned(t->class_def);
    return skips ? NsdmiMode::CtorOwned : NsdmiMode::Eager;
}

bool Lowerer::storage_applies_any_initializer(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    const Class* c = t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
    if (!c) return false;
    for (std::size_t i = 0; i < c->fields.size(); ++i)
        if ((i < c->field_init_ast.size() && c->field_init_ast[i])
            || storage_applies_any_initializer(c->fields[i].type))
            return true;
    return false;
}

void Lowerer::apply_member_nsdmi_without_ctor(IrNode& block, Class* owner,
                                              std::size_t fi,
                                              const IrNode& member_lv,
                                              const Node& at) {
    if (!owner || fi >= owner->fields.size()) return;
    TypePtr ft = owner->fields[fi].type;
    if (!ft || ft->kind != TypeKind::Struct || !ft->class_def) return;
    Class* k = ft->class_def;
    // A default constructor that runs applies them itself.
    if (Function* dc = default_ctor_or_template(k, at))
        if (callable_select::ctor_has_runtime_body(dc)) return;
    // No storage build applies the initialisers of a union member's class
    // (`member_default`: which member is active is not known there), so
    // `: d()` applies all of them, by value.
    if (fi < owner->field_union_rep.size() && owner->field_union_rep[fi] >= 0) {
        auto value = make_node(IrKind::Construct, at);
        value->class_ref = k;
        value->type = ft;
        auto asg = make_node(IrKind::Assign, at);
        asg->type = ft;
        asg->children.push_back(clone_lvalue_ir(member_lv, at));
        asg->children.push_back(std::move(value));
        auto st = make_node(IrKind::ExprStmt, at);
        st->children.push_back(std::move(asg));
        block.children.push_back(std::move(st));
        return;
    }
    // The member's storage took the skipping mode only if the owner's did
    // — which holds whenever a non-copy constructor of the owner runs —
    // and only by the class-level rule (a member the owner's own default
    // member initializer replaces is skipped whole, and stays as before).
    if (!member_ctor_owns_nsdmi(owner)) return;
    if (fi < owner->field_init_ast.size() && owner->field_init_ast[fi]) return;
    if (!k->nsdmi_ctor_owned || !member_ctor_owns_nsdmi(k)) return;
    std::vector<bool> supplied(k->fields.size(), false);
    emit_unsupplied_sibling_nsdmi(block, k, member_lv, supplied,
                                  /*nsdmi_applied=*/false,
                                  NsdmiMode::CtorOwned);
}

bool Lowerer::emit_unsupplied_sibling_nsdmi(
        IrNode& block, Class* cls, const IrNode& base_lvalue,
        const std::vector<bool>& supplied, bool nsdmi_applied,
        NsdmiMode storage) {
    // #2300 T7c — `nsdmi_applied`: the object's storage build already
    // evaluated its default member initialisers (a mem-initializer's
    // member, initialised in a constructor prologue): an unsupplied
    // member keeps that value — evaluating the initialiser again here
    // ran its side effects twice (`H() : m{}` bumped a counter twice).
    if (nsdmi_applied) return true;
    // Returns true when every sibling-reading slot is COVERED — i.e.
    // supplied by the list or given its re-emit assign here — which
    // is what licenses the #704 `ctor_init_storage` skip of the
    // eager evaluation in the caller's VarDecl.
    if (!cls) return true;
    bool covered = true;
    // #3173 — the object's address, for the `NsdmiInit` below: one
    // pointer slot per decomposed object, minted on first use.
    Variable* self_ptr = nullptr;
    for (std::size_t fi = 0; fi < cls->fields.size(); ++fi) {
        if (fi < cls->field_origin.size()
            && cls->field_origin[fi] != cls) continue;
        if (cls->is_union_shadow_slot(fi)) continue;
        if (fi < supplied.size() && supplied[fi]) continue;
        if (fi >= cls->field_init_ast.size()) continue;
        const Node* init = cls->field_init_ast[fi];
        if (!init) continue;
        TypePtr ft = cls->fields[fi].type;
        // Same carve-out as the constructor prologue
        // (`emit_sibling_reading_member_init`): assigning over a
        // class- or array-typed slot is not the same as constructing
        // it, and a reference member binds once.
        if (own_initializer_left_out(cls, storage) && type_may_hold_binding(ft)) {
            // The object extends the life of a temporary of the initializer
            // (`struct N { S a; IL l = {S(7)}; }; N n{S(1)};`).
            FullExprFrame tried(*this, FrameKind::Speculative);
            IrNodePtr value = lower_default_element(cls, fi, &base_lvalue);
            if (value && element_extends_temps(*value, ft)) {
                tried.commit();
                auto fa = make_node(IrKind::FieldAccess, *init);
                fa->class_ref = cls;
                fa->field_index = static_cast<std::uint32_t>(fi);
                fa->type = ft;
                fa->children.push_back(clone_lvalue_ir(base_lvalue, *init));
                auto assign = make_node(IrKind::Assign, *init);
                assign->type = ft;
                assign->children.push_back(std::move(fa));
                assign->children.push_back(std::move(value));
                auto stmt = make_node(IrKind::ExprStmt, *init);
                stmt->children.push_back(std::move(assign));
                if (aggr_nsdmi_emitted_) aggr_nsdmi_emitted_->push_back(stmt.get());
                block.children.push_back(std::move(stmt));
                continue;
            }
            tried.drop();
        }
        if (ft && (ft->kind == TypeKind::Struct || ft->kind == TypeKind::Array)
            && own_initializer_left_out(cls, storage)) {
            // #3173 — the storage build skipped this initializer (the
            // class's constructors own it) and no constructor runs: the
            // list is the object's whole initialisation, so it applies
            // the initializer here, through the node a constructor
            // prologue uses, which builds the member in place.
            // `struct M { int a; T c = T(7); }; struct MI { M m; int z =
            // 4; }; MI y{{2}};` never built `y.m.c`, then destroyed it.
            if (!self_ptr) {
                self_ptr = mint_temp(
                    module_->types.pointer_to(module_->types.struct_of(cls)),
                    *init, SlotPolicy::ConsumerOwns,
                    TempSpec{"__aggr_nsdmi_this_", /*numbered=*/true,
                             /*is_temp=*/false});
                auto ref = make_node(IrKind::VarRef, *init);
                ref->var_ref = self_ptr;
                ref->type = self_ptr->type;
                auto addr = make_node(IrKind::UnaryOp, *init);
                addr->un_op = UnOp::AddrOf;
                addr->type = self_ptr->type;
                addr->children.push_back(clone_lvalue_ir(base_lvalue, *init));
                auto asg = make_node(IrKind::Assign, *init);
                asg->type = self_ptr->type;
                asg->children.push_back(std::move(ref));
                asg->children.push_back(std::move(addr));
                auto st = make_node(IrKind::ExprStmt, *init);
                st->children.push_back(std::move(asg));
                if (aggr_nsdmi_emitted_) aggr_nsdmi_emitted_->push_back(st.get());
                block.children.push_back(std::move(st));
            }
            auto ni = make_node(IrKind::NsdmiInit, *init);
            ni->class_ref = cls;
            ni->field_index = static_cast<std::uint32_t>(fi);
            ni->var_ref = self_ptr;
            ni->bool_value = storage == NsdmiMode::None;
            if (aggr_nsdmi_emitted_) aggr_nsdmi_emitted_->push_back(ni.get());
            block.children.push_back(std::move(ni));
            continue;
        }
        if (!ft || ft->kind == TypeKind::Struct
            || ft->kind == TypeKind::Array
            || ft->kind == TypeKind::Reference) continue;
        // #910 — this route (an aggregate that needs per-member
        // constructor calls, so no `Construct` node) applies EVERY
        // unsupplied scalar default member initialiser here, not only
        // the sibling-reading ones: nothing else does. `U u{1}` with
        // `struct U { int a; C c; int b = 7; }` left `b` at 0.
        if (!cls->ast_back) { covered = false; continue; }

        // Lower the initializer the way `lower_member_initializers`
        // does — against a synthetic receiver of the class's own type
        // — then rewrite that receiver into the object we are
        // initialising here. Re-lowering (rather than reusing
        // `Class::field_init_ir`) is required: member-initializer
        // lowering runs AFTER function bodies, so the class-wide copy
        // does not exist yet at this point.
        // A synthetic RECEIVER for re-lowering the member
        // initializer, not an object: `is_temp` stays false and the
        // slot parks with the module (#1050 B8).
        Variable* self = mint_temp(
            module_->types.pointer_to(module_->types.struct_of(cls)),
            *init, SlotPolicy::ModuleStatic,
            TempSpec{"__aggr_minit_this_", /*numbered=*/true,
                     /*is_temp=*/false});

        Scope* saved_scope = current_scope_;
        Function* saved_fn = current_fn_;
        Class* saved_cls = current_class_;
        Variable* saved_this = this_var_;
        // docs/design/on-use-units.md — the aggregate initialisation USES
        // the NSDMI it fills in; the re-lowered code is the NSDMI's unit.
        UnitScope nsdmi_unit(*this, UnitKey::nsdmi(cls, static_cast<int>(fi)),
                             /*edge=*/true);
        current_scope_ = st_.scope_for(cls->ast_back);
        current_fn_ = nullptr;
        current_class_ = cls;
        this_var_ = self;
        // #1050 B3 — the value lands in a FIELD of the object being
        // initialised, so it goes through the element entry of the
        // ownership funnel like every other field store, rather than
        // through a private `to_rvalue`. It DECLINES on everything this
        // loop can reach today: the carve-out above skips class-,
        // array- and reference-typed slots, so `ft` is always a scalar
        // here and `own_into` passes the value through decayed —
        // byte-identical IR. The call is the contract, so that lifting
        // that carve-out (the class-typed NSDMI this route still leaves
        // uncovered) cannot reintroduce a bitwise field image.
        IrNodePtr rhs = own_converted_aggregate_element(lower_expr(*init),
                                                        ft, *init, destination_field_type(cls, fi));
        current_scope_ = saved_scope;
        current_fn_ = saved_fn;
        current_class_ = saved_cls;
        this_var_ = saved_this;

        if (!rhs || rhs->kind == IrKind::Placeholder) {
            covered = false;
            continue;
        }
        if (!rebind_minit_receiver(rhs, self, base_lvalue, *init)) {
            covered = false;
            continue;
        }

        auto fa = make_node(IrKind::FieldAccess, *init);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(fi);
        fa->type = ft;
        fa->children.push_back(clone_lvalue_ir(base_lvalue, *init));
        auto assign = make_node(IrKind::Assign, *init);
        assign->type = ft;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(rhs));
        auto stmt = make_node(IrKind::ExprStmt, *init);
        stmt->children.push_back(std::move(assign));
        block.children.push_back(std::move(stmt));
    }
    return covered;
}

bool Lowerer::emit_class_aggregate_assigns(IrNode& block, Class* cls,
                                           const IrNode& base_lvalue,
                                           const Node& init_list,
                                           bool* sibling_covered,
                                           bool nsdmi_applied,
                                           NsdmiMode storage) {
    if (!cls) return false;
    if (const Node& list = initializer_of(cls, init_list); &list != &init_list)
        return emit_class_aggregate_assigns(block, cls, base_lvalue, list, sibling_covered, nsdmi_applied,
                                            storage);
    // #2383 — a brace-elided list reads as the braced one it means.
    normalize_brace_elision(init_list, module_->types.struct_of(cls));
    // [dcl.init.list]/3.2 first: `: P{o}`, `m{p}`, `Agg a{other}` with
    // `o` of the class or a derived one copy-initialises the WHOLE
    // object — a constructing store of the funnel's copy, never `o` in
    // member 0 (#2300 T7d-2a review r2: `Assign(P.a, o)`).
    {
        IrNodePtr ir;
        if (const Node* only = list_init_whole_object(init_list, cls, ir)) {
            IrNodePtr val = list_whole_object_value(std::move(ir), cls, *only);
            if (!val) return false;
            auto assign = make_node(IrKind::Assign, *only);
            assign->type = module_->types.struct_of(cls);
            assign->children.push_back(clone_lvalue_ir(base_lvalue, *only));
            assign->children.push_back(std::move(val));
            auto stmt = make_node(IrKind::ExprStmt, *only);
            stmt->children.push_back(std::move(assign));
            block.children.push_back(std::move(stmt));
            // Every slot is written by the copy: no default member
            // initializer is re-evaluated after it.
            if (sibling_covered) *sibling_covered = true;
            return true;
        }
    }
    // #2532 — the block twin of `lower_class_construct`'s #1271
    // refusal: everything below is the AGGREGATE reading of the list
    // (fields written in declaration order), and a class with a
    // user-declared constructor is not an aggregate ([dcl.init.aggr]/1
    // leg 1). Reaching here with one means every constructor route of
    // the caller declined — the program is ill-formed (no viable or no
    // best constructor) or cpplet could not select — and the old
    // behaviour was a SILENT positional write: `O o{"x"}` over
    // `O(const Str&)` + `O(Str&&)` stored the literal into `O`'s
    // leading `bool` and default-constructed the `Str`. Same predicate
    // and same exemptions (an empty list, a nested brace element) as
    // the prvalue route, same hard Placeholder: loud where it runs.
    if (brace_list_is_ctor_selection(cls, init_list)) {
        trace_aggregate_gate("block", cls, init_list.children.size(),
                             "refused-nonaggregate");
        report_list_initialization_error(cls, init_list);
        auto stmt = make_node(IrKind::ExprStmt, init_list);
        stmt->children.push_back(hard_placeholder(
            init_list, nonaggregate_refusal_reason(cls, init_list)));
        block.children.push_back(std::move(stmt));
        return true;
    }
    trace_aggregate_gate("block", cls, init_list.children.size(),
                         "positional");
    // Own slots this list actually writes — the complement drives the
    // #702 re-evaluation of sibling-reading default member
    // initializers at the end of this function.
    std::vector<bool> supplied(cls->fields.size(), false);

    // Compute the object's own-field index → field type map by
    // walking `cls->fields` and skipping vbase / base-subobject
    // slots. cpplet stores virtual bases first, then non-virtual
    // base subobjects, then own data members; the
    // `field_origin` parallel-vector says which class
    // contributes each slot.
    auto own_field_index = [&](std::string_view name,
                                std::size_t& out_index,
                                TypePtr& out_type) -> bool {
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] != cls) continue;
            if (cls->fields[i].name == name) {
                out_index = i;
                out_type = cls->fields[i].type;
                return true;
            }
        }
        return false;
    };
    // [dcl.init.aggr]/2 — the ELEMENTS of an aggregate are its direct
    // base classes in declaration order, FOLLOWED BY its direct
    // non-static data members. cpplet lays a class out as [virtual
    // base slots][direct non-virtual base slots][own members] and
    // marks every inherited slot with `field_origin[i] != cls`, so
    // the positional element list is exactly "base slots, then own
    // slots". Before #667 the base slots were skipped outright and
    // `X x{{1}, 2}` mapped element 0 onto the first OWN member —
    // wrong slot for element 0 and one element too many overall, so
    // the whole initialiser bailed to a Placeholder.
    //
    // A class with a VIRTUAL base is never an aggregate
    // ([dcl.aggr]/1), and its vbase slots sit in the same
    // `field_origin != cls` band. Keep those classes on the legacy
    // own-members-only mapping rather than feeding vbase slots to an
    // aggregate initialiser.
    const bool bases_are_elements = cls->virtual_subobjects.empty();
    std::vector<std::size_t> positional_slots;
    std::size_t base_slot_count = 0;
    if (bases_are_elements) {
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] != cls) {
                positional_slots.push_back(i);
            }
        }
        base_slot_count = positional_slots.size();
    }
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size()
            && cls->field_origin[i] != cls) continue;
        // A union — named, or an anonymous one flattened into this
        // layout — is ONE element, so only its representative slot
        // takes an initializer (#675).
        if (cls->is_union_shadow_slot(i)) continue;
        positional_slots.push_back(i);
    }
    auto positional_field_at = [&](std::size_t pos,
                                    std::size_t& out_index,
                                    TypePtr& out_type,
                                    bool& out_is_base) -> bool {
        if (pos >= positional_slots.size()) return false;
        out_index = positional_slots[pos];
        out_type = cls->fields[out_index].type;
        out_is_base = pos < base_slot_count;
        return true;
    };

    // Count own (non-base) fields up-front so we can detect the
    // brace-elision shape: a class with exactly one own data
    // member that itself is an aggregate (array / nested struct)
    // accepts `{e0, e1, e2, …}` as shorthand for `{ {e0, e1, e2,
    // …} }` ([dcl.init.aggr]/16). std::array is the canonical
    // case — single `T elems[N]` field, and users write
    // `array{1, 2, 3}` instead of the doubled-brace form.
    std::size_t own_field_count = 0;
    std::size_t elision_field_idx = SIZE_MAX;
    TypePtr elision_field_type = nullptr;
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size()
            && cls->field_origin[i] != cls) continue;
        if (cls->is_union_shadow_slot(i)) continue;
        if (own_field_count == 0) {
            elision_field_idx = i;
            elision_field_type = cls->fields[i].type;
        }
        ++own_field_count;
    }

    // Brace-elision: own_field_count == 1, the single field is
    // an array, and the init-list has more than one element (the
    // already-canonical `array{ {1, 2, 3} }` form has a single
    // InitList child that the generic per-element loop below
    // handles via the nested-init path the caller may invoke).
    // #1205 — two single-element shapes are NOT brace elision and must
    // fall through to the positional loop below, which knows the FIELD
    // they name:
    //  * a string literal (`struct S { char d[4]; }; S a{"abc"}`) —
    //    [dcl.init.string] initialises the whole member element-wise;
    //    elision handed the literal to `d[0]` and the member kept the
    //    zero image (a `char` slot holding a `StringConst` pointer).
    //  * a designator (`S a{.d = "abc"}` / `S a{.d = {1, 2}}`) — the
    //    element names the array member itself, and lowering the
    //    `DesignatedInit` node as an array ELEMENT yielded a
    //    `Placeholder "unsupported expression kind: DesignatedInit"`.
    const Node* elision_only =
        init_list.children.size() == 1 ? init_list.children[0].get() : nullptr;
    const bool elision_blocked =
        elision_only
        && ((elision_only->kind == NodeKind::StringLit
             && string_lit_for_array_init(*elision_only,
                                          elision_field_type))
            || elision_only->kind == NodeKind::DesignatedInit);
    // (A base is an element before the array.)
    if (own_field_count == 1 && base_slot_count == 0
        && elision_field_type
        && elision_field_type->kind == TypeKind::Array
        && init_list.children.size() >= 1
        && !elision_blocked
        && (init_list.children.size() > 1
             || (init_list.children[0]
                  && init_list.children[0]->kind != NodeKind::InitList))) {
        // Emit per-element array-subscript Assigns into the
        // class's single array field. Layout:
        //   Assign Subscript(FieldAccess(v, idx), k) = e_k
        const std::uint32_t arr_len = elision_field_type->array.size;
        TypePtr elem_type = elision_field_type->array.elem;
        for (std::size_t k = 0;
             k < init_list.children.size() && k < arr_len; ++k) {
            const Node* elem = init_list.children[k].get();
            if (!elem) continue;
            auto fa = make_node(IrKind::FieldAccess, *elem);
            fa->class_ref = cls;
            fa->field_index =
                static_cast<std::uint32_t>(elision_field_idx);
            fa->type = elision_field_type;
            fa->children.push_back(clone_lvalue_ir(base_lvalue, *elem));
            auto subscript = make_node(IrKind::Subscript, *elem);
            subscript->type = elem_type;
            subscript->children.push_back(std::move(fa));
            {
                auto idx_const = make_node(IrKind::IntConst, *elem);
                idx_const->int_value = static_cast<std::int64_t>(k);
                idx_const->type = module_->types.int_t(::target::IntKind::Int);
                subscript->children.push_back(std::move(idx_const));
            }
            // #1013 — declaration half of the same gap: `Pair pr{c,
            // mv(d)}` with `struct Pair { T a[2]; }` distributes its
            // elements into the array member through THIS loop, which
            // the #1004 element funnel never reached (it was added to
            // the array-FIELD loop in `emit_class_aggregate_assigns`).
            // Same tail as that loop, and since #1042 the same ORDER as
            // every other element site: convert on the way IN, so the
            // funnel classifies the `T` prvalue a converting `T(int)`
            // builds for `Pair p{1, 2}` and revokes the registration on
            // its result slot. Converting AFTER the funnel left the
            // slot registered — the array element took the object over
            // and the declaration's full-expression frame destroyed it
            // anyway (2 ctors / 4 dtors, a use-after-free read).
            auto value_ir = own_converted_aggregate_element(
                lower_expr(*elem), elem_type, *elem, destination_field_type(cls, elision_field_idx));
            if (!value_ir) return false;
            auto assign = make_node(IrKind::Assign, *elem);
            assign->type = elem_type;
            assign->children.push_back(std::move(subscript));
            assign->children.push_back(std::move(value_ir));
            auto stmt = make_node(IrKind::ExprStmt, *elem);
            stmt->children.push_back(std::move(assign));
            block.children.push_back(std::move(stmt));
        }
        return true;
    }

    // 2) Per-element Assigns. `pos` is the POSITIONAL element index —
    // decoupled from `k` (the child index) because brace elision into
    // a base consumes several children for one slot (#677).
    std::size_t pos = 0;
    for (std::size_t k = 0; k < init_list.children.size(); ++k) {
        const Node* elem = init_list.children[k].get();
        if (!elem) continue;
        std::size_t field_idx = 0;
        TypePtr field_type = nullptr;
        bool slot_is_base = false;
        const Node* value_ast = elem;
        if (elem->kind == NodeKind::DesignatedInit) {
            if (elem->children.size() < 2) return false;
            const Node& fname = *elem->children[0];
            if (fname.kind != NodeKind::NameRef) return false;
            // Designators name direct non-static data MEMBERS
            // ([dcl.init.list]/3.1) — never a base subobject. Without such
            // a member the list initialises nothing, whoever asks.
            if (!own_field_index(fname.text, field_idx, field_type)) {
                auto ph_stmt = make_node(IrKind::ExprStmt, fname);
                ph_stmt->children.push_back(hard_placeholder(
                    fname, "no member named '" + std::string(fname.text) + "' in '"
                               + std::string(cls->name) + "'"));
                block.children.push_back(std::move(ph_stmt));
                return true;
            }
            value_ast = elem->children[1].get();
        } else {
            if (!positional_field_at(pos, field_idx, field_type,
                                      slot_is_base)) {
                return false;
            }
            ++pos;
        }
        if (!slot_is_base && field_idx < supplied.size()) {
            supplied[field_idx] = true;
        }
        if (!value_ast) return false;
        // A base-subobject element is initialised from its own braced
        // list (`X x{{1}, 2}` — handled by the nested-struct recursion
        // below), from an expression of that same class type
        // (`X x{a_obj, 2}`), or via brace ELISION
        // ([dcl.init.aggr]/15): `X x{1, 2}` hands the scalars to the
        // base's own elements. Elision is modelled for FLAT bases
        // (no sub-bases, no virtual bases) — deeper shapes still bail
        // loudly rather than emit a silently mistyped store (#677).
        if (slot_is_base && value_ast->kind != NodeKind::InitList) {
            // #1013, declaration half of the base-slot rule above.
            // #1039, ditto: a NON-aggregate base is copy-initialised
            // from the element through a converting constructor, never
            // brace-elided into its own members.
            const bool base_not_aggregate =
                field_type && field_type->class_def
                && field_type->class_def->aggregate_verdict >= 2;
            IrNodePtr probe =
                base_not_aggregate
                    ? own_converted_aggregate_element(lower_expr(*value_ast),
                                                      field_type, *value_ast)
                    : own_aggregate_element(
                          convert_class_to_class(lower_expr(*value_ast), field_type,
                                                 *value_ast),
                          field_type, *value_ast);
            // #1125 — statement-route twin of the declaration route's
            // base-slot class test: `class_of_operand` peels the
            // reference so `return {std::move(bb), 7};` stores the
            // base object instead of brace-eliding it.
            if (probe && probe_denotes_base_object(*probe, field_type)) {
                auto base_fa = make_node(IrKind::FieldAccess, *elem);
                base_fa->class_ref = cls;
                base_fa->field_index = static_cast<std::uint32_t>(field_idx);
                base_fa->type = field_type;
                base_fa->children.push_back(
                    clone_lvalue_ir(base_lvalue, *elem));
                auto base_assign = make_node(IrKind::Assign, *elem);
                base_assign->type = field_type;
                base_assign->children.push_back(std::move(base_fa));
                base_assign->children.push_back(std::move(probe));
                auto base_stmt = make_node(IrKind::ExprStmt, *elem);
                base_stmt->children.push_back(std::move(base_assign));
                block.children.push_back(std::move(base_stmt));
                continue;
            }
            // #1051 C5 — the statement-shaped twin of the prvalue
            // route's base-slot guard above, same reasoning and same
            // two halves (funnel refusal propagated, bitwise-copied
            // base refused here). This function returns `bool`, so the
            // loud form is EMITTED into the block as its own statement
            // rather than returned: falling back with `false` would
            // hand the whole aggregate to the generic var-decl path,
            // which drops the Placeholder just as silently as the
            // elision arm did.
            if (probe && field_type && field_type->kind == TypeKind::Struct
                && field_type->class_def) {
                IrNodePtr ph;
                if (probe->kind == IrKind::Placeholder) {
                    ph = std::move(probe);
                } else {
                    ph = require_typed(*this, *probe,
                                       TypePos::AggregateElement,
                                       "base subobject of ",
                                       field_type->class_def, *value_ast);
                }
                if (ph) {
                    auto ph_stmt = make_node(IrKind::ExprStmt, *value_ast);
                    ph_stmt->children.push_back(std::move(ph));
                    block.children.push_back(std::move(ph_stmt));
                    continue;
                }
            }
            // #1245 — statement-shaped twin of the prvalue route's
            // right-type guard, same predicate and the same EMITTED
            // form as the C5 refusal above it: returning `false` would
            // hand the aggregate to the generic var-decl path, which
            // drops the Placeholder as silently as the elision arm did.
            if (probe && base_slot_element_cannot_elide(*probe, field_type)) {
                auto ph_stmt = make_node(IrKind::ExprStmt, *value_ast);
                ph_stmt->children.push_back(hard_placeholder(
                    *value_ast,
                    base_slot_refusal_reason(*probe, field_type)));
                block.children.push_back(std::move(ph_stmt));
                continue;
            }
            // Elision: the next children fill the base's own fields
            // through a two-level FieldAccess; `k` then resumes at the
            // first unconsumed element (an empty base consumes zero —
            // the same element maps onto the next slot).
            Class* base_cls = field_type ? field_type->class_def : nullptr;
            if (!base_cls || !base_cls->virtual_subobjects.empty()) {
                return false;
            }
            for (const Class* org : base_cls->field_origin) {
                if (org != base_cls) return false;
            }
            std::size_t f = 0;
            std::size_t kk = k;
            while (f < base_cls->fields.size()
                   && kk < init_list.children.size()) {
                const Node* e2 = init_list.children[kk].get();
                if (!e2) { ++kk; continue; }
                if (e2->kind == NodeKind::DesignatedInit) break;
                TypePtr bft = base_cls->fields[f].type;
                // #1039 — the brace-ELIDED base's own elements are
                // aggregate elements like any other and must go
                // through the ownership funnel: `to_rvalue` stored a
                // bitwise IMAGE of a class-typed element into the
                // base's field (`struct BA { int x; T t; }; struct DA
                // : BA { int y; }; DA d{1, t0, 2}` left `d.t` aliasing
                // `t0`'s heap — both destructors then freed it), and it
                // skipped the converting-constructor tail every other
                // element site runs. This is the elision half of the
                // base row in docs/design/consolidation/ownership.md;
                // the prvalue route's own elision arm already funnels
                // through `lower_aggregate_element`.
                IrNodePtr v =
                    own_converted_aggregate_element(lower_expr(*e2), bft, *e2, destination_field_type(base_cls, f));
                if (!v) return false;
                auto outer_fa = make_node(IrKind::FieldAccess, *e2);
                outer_fa->class_ref = cls;
                outer_fa->field_index =
                    static_cast<std::uint32_t>(field_idx);
                outer_fa->type = field_type;
                outer_fa->children.push_back(
                    clone_lvalue_ir(base_lvalue, *e2));
                auto inner_fa = make_node(IrKind::FieldAccess, *e2);
                inner_fa->class_ref = base_cls;
                inner_fa->field_index = static_cast<std::uint32_t>(f);
                inner_fa->type = bft;
                inner_fa->children.push_back(std::move(outer_fa));
                auto assign = make_node(IrKind::Assign, *e2);
                assign->type = bft;
                assign->children.push_back(std::move(inner_fa));
                assign->children.push_back(std::move(v));
                auto stmt = make_node(IrKind::ExprStmt, *e2);
                stmt->children.push_back(std::move(assign));
                block.children.push_back(std::move(stmt));
                ++f;
                ++kk;
            }
            k = kk - 1;
            continue;
        }

        // Build `FieldAccess(<base lvalue>, field_idx)`.
        auto fa = make_node(IrKind::FieldAccess, *elem);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(field_idx);
        fa->type = field_type;
        fa->children.push_back(clone_lvalue_ir(base_lvalue, *elem));

        // The storage build gave the member the value of its default initializer. The clause
        // replaces it whole: what the clause leaves out has the value of the member's own
        // initializers or zero ([dcl.init.aggr]/5), as in `T m = {…}`.
        TypePtr member_leaf = field_type;
        while (member_leaf && member_leaf->kind == TypeKind::Array) member_leaf = member_leaf->array.elem;
        if (!slot_is_base && value_ast->kind == NodeKind::InitList
            && field_idx < cls->field_init_ast.size() && cls->field_init_ast[field_idx]
            && !own_initializer_left_out(cls, storage) && member_leaf
            && member_leaf->kind == TypeKind::Struct && member_leaf->class_def
            && member_leaf->class_def->is_aggregate() && !class_needs_destruction(member_leaf->class_def)
            && !type_may_hold_binding(field_type)) {
            FullExprFrame tried(*this, FrameKind::Speculative);
            IrNodePtr value = default_member_initializer_value(cls, field_idx, *value_ast);
            if (value && value->kind != IrKind::Placeholder) {
                tried.commit();
                auto store = make_node(IrKind::Assign, *elem);
                store->type = field_type;
                store->children.push_back(std::move(fa));
                store->children.push_back(std::move(value));
                auto stmt = make_node(IrKind::ExprStmt, *elem);
                stmt->children.push_back(std::move(store));
                block.children.push_back(std::move(stmt));
                continue;
            }
            tried.drop();
        }

        // Nested array-field init: `T xs[N]` field with an
        // `InitList` value. Expand element-wise as
        // `Subscript(FieldAccess(v, i), k) = value_ast[k]`
        // so the per-slot assignment flows through Subscript
        // (the IR has no class-level array-Assign).
        // #1205 — `struct S { char d[4]; }; S a{"abc"}` (and the
        // designated `S a{.d = "abc"}`): a string literal initialises
        // the array MEMBER element-wise, the same leg the local
        // `char d[4] = "abc"` uses.
        if (const Node* str_lit =
                string_lit_for_array_init(*value_ast, field_type)) {
            emit_string_lit_array_init(block, *str_lit, *fa, field_type,
                                        *str_lit);
            continue;
        }
        if (value_ast->kind == NodeKind::InitList
            && field_type
            && field_type->kind == TypeKind::Array) {
            const std::uint32_t arr_len = field_type->array.size;
            TypePtr arr_elem_type = field_type->array.elem;
            // #3173 — the interpreter's array arm: the elements of a
            // member array keep the skipping mode only when the class's
            // constructors own its array members (or its own initializer,
            // when it has one).
            const bool own_nsdmi = fa->field_index < cls->field_init_ast.size()
                                   && cls->field_init_ast[fa->field_index];
            const NsdmiMode elem_storage = member_storage_mode(cls, fa->field_index, storage);
            // The clause replaces the member's own initializer: a number it
            // leaves out is zero ([dcl.init.aggr]/5.2), not what that gives.
            TypePtr leaf = arr_elem_type;
            while (leaf && leaf->kind == TypeKind::Array) leaf = leaf->array.elem;
            const auto plain = [&](const auto& plain, const TypePtr& t) -> bool {
                if (t->kind == TypeKind::Array) return plain(plain, t->array.elem);
                if (t->kind != TypeKind::Struct) return t->kind != TypeKind::Reference;
                const Class* k = t->class_def;
                return k && k->is_aggregate() && !member_ctor_owns_nsdmi(k)
                    && !class_needs_destruction(k)
                    && std::all_of(k->fields.begin(), k->fields.end(),
                                   [&](const Field& f) { return plain(plain, f.type); });
            };
            if (own_nsdmi && leaf && plain(plain, leaf)
                && (leaf != arr_elem_type || value_ast->children.size() < arr_len)) {
                auto zero = make_node(IrKind::Construct, *value_ast);
                zero->type = field_type;
                auto asg = make_node(IrKind::Assign, *value_ast);
                asg->type = field_type;
                asg->children.push_back(clone_lvalue_ir(*fa, *value_ast));
                asg->children.push_back(std::move(zero));
                auto st = make_node(IrKind::ExprStmt, *value_ast);
                st->children.push_back(std::move(asg));
                block.children.push_back(std::move(st));
            }
            struct StorageScope {
                NsdmiMode& mode;
                const NsdmiMode saved;
                StorageScope(NsdmiMode& m, NsdmiMode v) : mode(m), saved(m) { m = v; }
                ~StorageScope() { mode = saved; }
            } storage_scope(array_storage_, elem_storage);
            for (std::size_t kk = 0;
                 kk < value_ast->children.size() && kk < arr_len;
                 ++kk) {
                const Node* el = value_ast->children[kk].get();
                if (!el) continue;
                auto subs = make_node(IrKind::Subscript, *el);
                subs->type = arr_elem_type;
                subs->children.push_back(clone_lvalue_ir(*fa, *el));
                auto idx_const = make_node(IrKind::IntConst, *el);
                idx_const->int_value = static_cast<std::int64_t>(kk);
                idx_const->type = module_->types.int_t(::target::IntKind::Int);
                subs->children.push_back(std::move(idx_const));
                // #1205 — an array-of-arrays member whose element is
                // a string literal: `struct S { char n[2][4]; };
                // S s{{"ab", "cd"}}`.
                if (const Node* str_lit =
                        string_lit_for_array_init(*el, arr_elem_type)) {
                    emit_string_lit_array_init(block, *str_lit, *subs,
                                                arr_elem_type, *str_lit);
                    continue;
                }
                // A row of an array of arrays.
                if (el->kind == NodeKind::InitList && arr_elem_type
                    && arr_elem_type->kind == TypeKind::Array) {
                    emit_array_assigns(block, *el, std::move(subs), arr_elem_type, *el, destination_field_type(cls, field_idx));
                    continue;
                }
                // An array of aggregates (`Inner xs[2] = {{1,2},…}`)
                // decomposes one more level (#272).
                IrNodePtr val_ir = lower_list_element(*el, arr_elem_type);
                if (!val_ir && el->kind == NodeKind::InitList
                    && arr_elem_type
                    && arr_elem_type->kind == TypeKind::Struct
                    && arr_elem_type->class_def) {
                    if (list_init_needs_call(arr_elem_type->class_def,
                                             *el)) {
                        if (!emit_member_ctor_call(
                                block, arr_elem_type->class_def, *subs, *el,
                                /*check_access=*/true, false, elem_storage)) {   // #2956
                            return false;
                        }
                        continue;
                    }
                    if (!emit_class_aggregate_assigns(
                            block, arr_elem_type->class_def, *subs, *el,
                            nullptr, false, elem_storage)) {
                        return false;
                    }
                    continue;
                }
                // #1004 — an array-field element is an aggregate
                // element too: copy/move-constructed when it names a
                // live object of the element class, decayed otherwise.
                //
                // #924, array-FIELD half: `struct W { V a[2]; };
                // W w = {{1, 2}};` reaches an array field's element
                // through a bare expression, matching neither the
                // nested-InitList arm just above nor anything else, and
                // stored the raw value into a `Struct` slot. #1042 —
                // the conversion moved INSIDE the funnel; running it
                // after left the converted prvalue's slot registered
                // with the full-expression frame while the element
                // owned the same object (`Q q{{1, 2}, 3}` double-freed).
                if (!val_ir)
                    val_ir = own_converted_aggregate_element(
                        lower_expr(*el), arr_elem_type, *el, destination_field_type(cls, field_idx));
                if (!val_ir) return false;
                auto assn = make_node(IrKind::Assign, *el);
                assn->type = arr_elem_type;
                assn->children.push_back(std::move(subs));
                assn->children.push_back(std::move(val_ir));
                auto st = make_node(IrKind::ExprStmt, *el);
                st->children.push_back(std::move(assn));
                block.children.push_back(std::move(st));
            }
            // The elements the list leaves to `{}` (#2464).
            if (value_ast->children.size() < arr_len)
                emit_array_default_ctors(block, *fa, field_type,
                                         value_ast->children.size(), *value_ast);
            continue;
        }

        // Nested struct-field init: `Inner a` field with its own
        // `InitList` value — `Outer o{{1,2}, 3}` / the designated
        // `Outer o{.a = {.p = 1}, .b = 3}` (#272). Recurse with the
        // field access as the new base lvalue; the IR has no
        // class-level aggregate Assign, so the leaves must be
        // scalar assignments into `FieldAccess(FieldAccess(v, a), p)`.
        // Trailing members left out of the nested list keep the
        // zero-fill the enclosing `VarDecl` already gave them
        // ([dcl.init.aggr]/5). A member class that has a ctor the
        // list can reach is NOT an aggregate — it gets the call
        // instead of the decomposition.
        if (value_ast->kind == NodeKind::InitList
            && field_type
            && field_type->kind == TypeKind::Struct
            && field_type->class_def
            && (value_ast->children.empty()
                || !callable_select::is_initializer_list_type(field_type))) {
            if (list_init_needs_call(field_type->class_def,
                                     *value_ast)) {
                if (!emit_member_ctor_call(block, field_type->class_def,
                                            *fa, *value_ast, /*check_access=*/true, false,   // #2956
                                            member_storage_mode(cls, fa->field_index, storage))) {
                    return false;
                }
                continue;
            }
            // #3173 — the interpreter's member arm: a member with a default
            // member initializer of its own is skipped whole when the
            // enclosing class's constructors own its initialisers, and
            // built whole otherwise; any other member keeps the skipping
            // mode by `member_storage_mode`.
            if (!emit_class_aggregate_assigns(
                    block, field_type->class_def, *fa, *value_ast, nullptr,
                    false, member_storage_mode(cls, fa->field_index, storage))) {
                return false;
            }
            continue;
        }

        // A reference member binds, it does not copy (#641) — the
        // slot holds a `Value*` at the referent. Same rule as
        // `lower_aggregate_element` and the ctor mem-init path.
        IrNodePtr value_ir;
        if (field_type && field_type->kind == TypeKind::Reference) {
            value_ir = bind_reference_member(*value_ast, field_type,
                                             spelled_field_type(fa->class_ref, fa->field_index));
        } else if (value_ast->kind == NodeKind::InitList
                   && value_ast->children.empty()) {
            // #865, declaration half — an EMPTY `{}` element
            // value-initialises a SCALAR member. The class and array
            // field branches above already absorbed `{}` (an empty
            // nested list recurses with nothing supplied, so the
            // member's NSDMI / the enclosing VarDecl's zero-fill
            // stands), but a scalar field fell through to `lower_expr`,
            // whose `InitList` arm answers null for the empty list —
            // and null here means "this element does not lower", so
            // `emit_class_aggregate_assigns` failed, then
            // `build_class_brace_init_block` returned null and
            // `lower_var_decl` bottomed out at `lower_expr(InitList)`'s
            // `Placeholder "multi-element brace-init not yet
            // supported"`. `U u{1, {}, 3}` trapped while `U u{1, 0, 3}`
            // ran. Shares `zero_init_const` with the prvalue half in
            // `lower_aggregate_element` so `U u{1, {}, 3}` and
            // `U u = U{1, {}, 3}` cannot answer differently. A field
            // type with no zero constant of its own still yields null
            // and keeps its Placeholder — a loud miss beats a wrong
            // value.
            value_ir = zero_init_const(field_type, *value_ast);
        } else if (IrNodePtr list = lower_list_element(*value_ast, field_type)) {
            value_ir = std::move(list);
        } else {
            // #1004 — a same-class glvalue / alias image element is
            // copy- or move-constructed into an unregistered slot whose
            // image the field takes over (`RR r = {2, std::move(rep)}`
            // bit-copied the pointer and left `rep` to delete it); any
            // other element is decayed as before. The plain `Assign`
            // below then stores the funnel's result — the #960
            // `operator=` route that used to sit between them is gone
            // (#1339: it move-ASSIGNED onto an unconstructed field).
            //
            // #924, member half — same gap as `emit_array_assigns`'
            // element tail. The branches above recognise a class field
            // spelled with a nested brace list and an array field; a
            // class field given a BARE EXPRESSION that needs a
            // converting ctor (`struct W { V v; int k; }; W w = {1,
            // 5};`, `struct W { std::string s; }; W w = {"ab"};`) fell
            // through to the generic `Assign` below and stored the
            // unconverted value into a `Struct` slot. One-sided: it
            // declines a class-typed source, so `W w = {other_v, 5}`
            // keeps today's copy path. #1042 moved it inside the funnel
            // (the two branches above are a Reference member and a
            // SCALAR `{}`, neither of which the conversion ever fired
            // for).
            value_ir = own_converted_aggregate_element(
                lower_expr(*value_ast), field_type, *value_ast, destination_field_type(cls, field_idx));
        }
        if (!value_ir) return false;

        // #1339 — there is NO `operator=` route here, and no
        // class-shape gate at all: an aggregate ELEMENT is
        // INITIALISED, never assigned ([dcl.init.aggr]/4), so a
        // class-typed element goes through the ownership funnel above
        // (`own_converted_aggregate_element` -> `own_aggregate_element`
        // -> `own_into(.., AggregateElement, ConsumerOwns)`) exactly
        // like every other element and the `Assign` below stores the
        // object the funnel built.
        //
        // #960 used to store a same-class element THROUGH the class's
        // own `operator=(C&&)` — `Call operator=(&agg.f, &tmp)` — to
        // stop the element's prvalue temporary from being destroyed
        // behind the aggregate's back (`struct S { std::unique_ptr<T>
        // p; }; S s{std::unique_ptr<T>(new U)}` deleted the `U`
        // immediately). Two bugs came with it: an `operator=` ran
        // where the program has none (its side effects are observable
        // — `Box x{T(3), 1}` counted a move-assignment), and it ran on
        // a slot NO constructor had ever initialised, so every owning
        // `operator=` (`if (p) delete p;`) read an unconstructed
        // `this` — it "worked" only because a fresh interpreter cell
        // happens to read 0, which `CPPLET_HEAP_POISON` cannot even
        // see (the cell was never freed).
        //
        // The lifetime problem it was working around is #1004's, and
        // #1004 fixed it at the root one branch up: the funnel builds
        // the element in an UNREGISTERED slot (`ConsumerOwns`) whose
        // image the field takes over, so nothing destroys a temporary
        // behind the aggregate and the field is the one owner. A
        // prvalue is elided into that slot, an xvalue move-constructed
        // into it, an lvalue copy-constructed into it — which is
        // [dcl.init.aggr]/4 + [class.copy.elision] as written.
        auto assign = make_node(IrKind::Assign, *elem);
        assign->type = field_type;
        assign->children.push_back(std::move(fa));
        assign->children.push_back(std::move(value_ir));

        auto stmt = make_node(IrKind::ExprStmt, *elem);
        stmt->children.push_back(std::move(assign));
        block.children.push_back(std::move(stmt));
    }

    // [dcl.init.aggr]/5 — an element with no initialiser and no
    // default member initialiser is copy-initialised from an EMPTY
    // initializer list, which for a class type value-initialises it
    // and therefore RUNS its default constructor. cpplet left the
    // storage zeroed instead: `U{1}` on `struct U { int a; C c; };`
    // reported `c.v == 0` where the ctor sets 9 — silently, with no
    // Placeholder and no trap, so neither the suites nor the
    // whole-program Placeholder metric could see it (#881).
    //
    // The spelled form `U{1, {}}` already did the right thing (#865),
    // one loop up: an empty `InitList` element reaches
    // `class_needs_ctor_call` and routes into `emit_member_ctor_call`.
    // Two spellings of the same C++ semantics were diverging, so this
    // hands the omitted element the SAME empty list and the same
    // route rather than inventing a second construction path.
    for (std::size_t fi = 0; fi < cls->fields.size(); ++fi) {
        // (A base the clauses do not reach is one of them, where the implicit
        // default constructor does not deal with it.)
        if (fi < cls->field_origin.size() && cls->field_origin[fi] != cls) {
            const auto slot = std::find(positional_slots.begin(), positional_slots.end(), fi);
            if (slot == positional_slots.end() || static_cast<std::size_t>(slot - positional_slots.begin()) < pos
                || !(empty_list_builds_elements(cls) || base_elements_unbuilt_
                     || (storage == NsdmiMode::None && storage_applies_any_initializer(cls->fields[fi].type))))
                continue;
        }
        if (cls->is_union_shadow_slot(fi)) continue;
        if (fi < supplied.size() && supplied[fi]) continue;
        // A default member initialiser wins over value-initialisation
        // ([dcl.init.aggr]/5.1) and is applied by the NSDMI machinery
        // (#787), not here.
        if (fi < cls->field_init_ast.size() && cls->field_init_ast[fi]) {
            continue;
        }
        TypePtr ft = cls->fields[fi].type;
        TypePtr innermost = ft;
        while (innermost && innermost->kind == TypeKind::Array) innermost = innermost->array.elem;
        if (!innermost || innermost->kind != TypeKind::Struct || !innermost->class_def) continue;
        const bool by_elements = ft->kind == TypeKind::Array
            ? empty_list_runs_ctor(innermost->class_def) || empty_list_builds_elements(innermost->class_def)
            : empty_list_builds_elements(innermost->class_def);
        // (In storage that nothing built, one whose empty list applies a
        // default member initializer is built member by member as well.)
        const bool unbuilt = !by_elements && storage == NsdmiMode::None && !empty_list_runs_ctor(innermost->class_def)
            && storage_applies_any_initializer(innermost);
        if (!by_elements && !unbuilt && (ft->kind == TypeKind::Array || !empty_list_runs_ctor(ft->class_def)))
            continue;

        auto empty_list = std::make_unique<Node>();
        empty_list->kind = NodeKind::InitList;
        empty_list->start_loc = init_list.start_loc;
        empty_list->end_loc = init_list.end_loc;
        const Node& synth = own_synth_node(std::move(empty_list));

        auto fa = make_node(IrKind::FieldAccess, synth);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(fi);
        fa->type = ft;
        fa->children.push_back(clone_lvalue_ir(base_lvalue, synth));
        if (by_elements || unbuilt) {
            const NsdmiMode outer_storage = std::exchange(array_storage_, member_storage_mode(cls, fi, storage));
            emit_array_assigns(block, synth, std::move(fa), ft, synth, destination_field_type(cls, fi));
            array_storage_ = outer_storage;
            continue;
        }
        if (!emit_member_ctor_call(block, ft->class_def, *fa, synth, /*check_access=*/true, false,   // #2956
                                   member_storage_mode(cls, fi, storage))) {
            return false;
        }
    }

    {
        const bool cov =
            emit_unsupplied_sibling_nsdmi(block, cls, base_lvalue, supplied,
                                          nsdmi_applied, storage);
        if (sibling_covered) *sibling_covered = cov;
    }
    return true;
}

// [dcl.init.general]/16.6.3 — contract in lower_internal.h.
IrNodePtr Lowerer::init_class_from_derived_conversion(IrNodePtr expr,
                                                      Class* src_cls,
                                                      Function* fn,
                                                      TypePtr dst,
                                                      const Node& src,
                                                      const Node& operand) {
    expr = materialize_if_class_prvalue(std::move(expr), src);
    auto this_addr = make_node(IrKind::UnaryOp, src);
    this_addr->un_op = UnOp::AddrOf;
    this_addr->type = module_->types.pointer_to(
        module_->types.struct_of(src_cls));
    this_addr->children.push_back(std::move(expr));
    IrNodePtr call = make_conversion_call(fn, src_cls, std::move(this_addr), src);
    // `static_cast<RET>(operand)`: typed and categorised as the call's
    // result (a prvalue of the derived class, or the glvalue a
    // reference-returning function yields).
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::NamedCast;
    cast->keyword_id = KeywordId::StaticCast;
    cast->start_loc = operand.start_loc;
    cast->end_loc = operand.end_loc;
    cast->children.push_back(deep_copy(*fn->ret_type_ast));
    cast->children.push_back(deep_copy(operand));
    auto holder = std::make_unique<Node>();
    holder->kind = NodeKind::ArgList;
    holder->start_loc = operand.start_loc;
    holder->end_loc = operand.end_loc;
    holder->children.push_back(std::move(cast));
    const Node& args = own_synth_node(std::move(holder));
    const Node& arg_ast = *args.children[0];
    std::vector<IrNodePtr> arg_irs;
    arg_irs.push_back(std::move(call));
    std::vector<TypePtr> arg_types{ctor_pick_arg_type(
        arg_ast, arg_irs[0]->type, member_proof_of(arg_irs[0].get(), arg_ast))};
    InitCtorPick pick = select_init_ctor(dst->class_def, arg_types, arg_irs,
                                         args, src, ConvInit::Direct);
    if (callable_select::is_deleted_function(pick.ctor)) {
        report_deleted_ctor_pick(src, *pick.ctor);
        return placeholder(src, "conversion to a derived class: the "
                                "selected constructor is deleted");
    }
    if (pick.ctor && callable_select::ctor_has_runtime_body(pick.ctor)) {
        std::vector<const Node*> arg_asts{&arg_ast};
        return emit_ctor_prvalue(src, dst, pick.ctor, arg_irs, arg_asts,
                                 pick.needs_conversion);
    }
    // No constructor with a body: a trivial copy / move of `dst` —
    // implicitly declared or explicitly defaulted (`T(const T&) =
    // default;`) — i.e. the derived result SLICED: the whole-object
    // funnel's derived arm copies the `dst` subobject out of it. Any
    // other bodiless pick takes the same slice, the initialisation
    // this path replaced, rather than a Placeholder: a program the
    // previous lowering ran must never trap here.
    return own_class_prvalue(std::move(arg_irs[0]), dst, arg_ast);
}

}  // namespace detail
}  // namespace ir
